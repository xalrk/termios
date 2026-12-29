// The sessions screen and termios-sessions; see SessionsDashboard.h and
// docs/SESSIONS.md.
//
// Text from the guest (titles, program names, directories, job labels,
// questions) reaches the screen only through sessions_clean_text and
// sessions_clean_path, as plain text in labels and alerts, and inside the
// app's own sentences only between directional isolates. What a row is comes
// from the app (a session's number) or from a name or ID checked to be plain
// ASCII (kept programs, jobs); the buttons and their styles are the app's.
// Commands typed into a terminal or run for an action are built only from
// such checked names and IDs.

#import "SessionsDashboard.h"
#import "SessionsPure.h"
#import "Terminal.h"
#import "TerminalSessions.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
#define SESSIONS_GUEST 1
#import "GuestCommandsSupport.h"
#import "KeepAliveInternal.h"
#import "NotifyStore.h"
#import "ShortcutsRun.h"
#include "kernel/task.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#else
#define SESSIONS_GUEST 0
#endif

// How often the screen reads the app's own state, and how long it waits
// between two runs of termios sessions in the guest (which start Python for
// termios job, so not every few seconds).
#define REFRESH_SECONDS 2.0
#define GUEST_REFRESH_SECONDS 6.0
#define GUEST_RUN_TIMEOUT 15
#define OUTPUT_LINES 40
#define APP_WAIT_SECONDS 3.0

// --- Gathering ---

// The app's sessions as report rows, with the TerminalSession under
// "session" and the Terminal under "terminal" (dropped from the report).
// Main thread.
static NSArray<NSMutableDictionary *> *session_snapshots(NSArray<TerminalSession *> *sessions,
        TerminalSession *active) {
    NSMutableArray *rows = [NSMutableArray array];
    for (TerminalSession *session in sessions) {
        Terminal *terminal = session.terminal;
        NSMutableDictionary *row = [@{
            @"id": @(session.number),
            @"title": session.displayTitle ?: @"",
            @"pid": @(session.pid),
            @"active": @((BOOL) (active != nil ? session == active : terminal.onScreen)),
            @"session": session,
            @"terminal": terminal,
        } mutableCopy];
        if (terminal.workingDirectory.length > 0)
            row[@"directory"] = terminal.workingDirectory;
        NSDate *last = terminal.lastOutputDate;
        if (last != nil)
            row[@"idle_seconds"] = @(MAX(0, -last.timeIntervalSinceNow));
        NSString *state = terminal.shellState;
        if ([state isEqualToString:@"A"] || [state isEqualToString:@"B"])
            row[@"state"] = @"prompt";
        else if ([state isEqualToString:@"C"])
            row[@"state"] = @"running";
        if (session.attentionReason.length > 0)
            row[@"attention"] = session.attentionReason;
        [rows addObject:row];
    }
    return rows;
}

// The program in the foreground of a session's terminal, as the guest's
// /proc would show it: the command name and working directory of the
// foreground process group's leader. Any thread but the main thread.
#if SESSIONS_GUEST
static NSString *text_of(const char *bytes) {
    NSString *text = [NSString stringWithUTF8String:bytes];
    return text ?: [NSString stringWithCString:bytes encoding:NSISOLatin1StringEncoding] ?: @"";
}
#endif

static void add_foreground(NSMutableDictionary *row) {
#if SESSIONS_GUEST
    Terminal *terminal = row[@"terminal"];
    int group = terminal.foregroundProcessGroup;
    if (group <= 0)
        return;
    char comm[sizeof(((struct task *) NULL)->comm) + 1];
    memset(comm, 0, sizeof(comm));
    struct fd *pwd = NULL;
    bool found = false;
    lock(&pids_lock);
    struct task *task = pid_get_task((dword_t) group);
    if (task != NULL && !task->exiting && task->sighand != NULL && task->group != NULL) {
        found = true;
        lock(&task->general_lock);
        memcpy(comm, task->comm, sizeof(task->comm));
        unlock(&task->general_lock);
        if (task->fs != NULL) {
            lock(&task->fs->lock);
            pwd = task->fs->pwd != NULL ? fd_retain(task->fs->pwd) : NULL;
            unlock(&task->fs->lock);
        }
    }
    unlock(&pids_lock);
    // A group whose leader has exited (the first command of a pipeline)
    // still runs: the group without a name.
    row[@"program_pid"] = @(group);
    if (!found)
        return;
    row[@"program"] = text_of(comm);
    if (pwd != NULL) {
        // Without holding pids_lock: getpath can take other locks.
        char *path = malloc(MAX_PATH);
        if (path != NULL && generic_getpath(pwd, path) == 0)
            row[@"directory"] = text_of(path);
        free(path);
        fd_close(pwd);
    }
#endif
}

// Whether a program other than the session's shell is in the foreground.
static BOOL program_running(NSDictionary *row) {
    NSNumber *program = row[@"program_pid"];
    return program != nil ? ![program isEqual:row[@"pid"]] : [row[@"state"] isEqual:@"running"];
}

// The same, read from the terminal now rather than at the last refresh,
// just before an action that depends on it.
static BOOL program_running_now(TerminalSession *session) {
    int group = session.terminal.foregroundProcessGroup;
    return group > 0 && group != session.pid;
}

// Whether the session has a process besides its shell, such as a job in the
// background. login may run the shell as a child instead of becoming it.
static BOOL has_other_processes(TerminalSession *session) {
    BOOL found = NO;
#if SESSIONS_GUEST
    if (session.startFailed)
        return NO; // gone, and another process can have its number
    lock(&pids_lock);
    for (int id = 1; id <= MAX_PID && !found; id++) {
        struct task *task = id != session.pid ? pid_get_task((dword_t) id) : NULL;
        if (task == NULL || task->exiting || task->group == NULL || task->group->leader != task ||
                task->group->sid != session.pid)
            continue;
        struct task *parent = task->parent;
        found = parent == NULL || parent->pid != session.pid ||
                strncmp(parent->comm, "login", sizeof(parent->comm)) != 0;
    }
    unlock(&pids_lock);
#endif
    return found;
}

#if SESSIONS_GUEST

// --- termios-sessions ---

#define SESSIONS_USAGE "usage: %s [--json] [--timeout SECONDS]\n"

int guest_sessions_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        guest_printf(stdout_fd, SESSIONS_USAGE
                "Lists the terminal sessions, kept programs (termios keep), queued and running jobs\n"
                "(termios job) and busy work (termios busy): a table, or with --json one JSON object.\n"
                "termios keep and termios job each have --timeout seconds to answer (default 8).\n"
                "Run as termios-sessions, it lists only what the app knows. See docs/SESSIONS.md.\n", name);
        return 0;
    }
    bool json = false, sources = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            json = true;
        } else if (strcmp(argv[i], "--sources") == 0 && i + 1 < argc && strcmp(argv[i + 1], "-") == 0) {
            sources = true;
            i++;
        } else {
            guest_printf(stderr_fd, SESSIONS_USAGE, name);
            return GUEST_EXIT_USAGE;
        }
    }
    @autoreleasepool {
        NSDictionary *frames = @{};
        if (sources && stdin_fd >= 0) {
            enum guest_read_end end;
            NSData *input = guest_read_stream(stdin_fd, 2 * SESSIONS_SOURCE_LIMIT + ((size_t) 256 << 10), 15, ^bool {
                return guest_cancelled();
            }, &end);
            if (end == GUEST_READ_CANCELLED)
                return 1;
            NSString *problem = end == GUEST_READ_EOF ? nil : @"the input was too long or stopped";
            NSDictionary *parsed = problem == nil ? sessions_parse_sources(input, &problem) : nil;
            if (parsed != nil)
                frames = parsed;
            else
                guest_printf(stderr_fd, "%s: the guest's sources could not be read: %s\n", name, problem.UTF8String);
        }
        __block NSArray<NSMutableDictionary *> *sessions = nil;
        __block NSArray *busy = nil;
        bool answered = guest_on_main(APP_WAIT_SECONDS, ^{
            sessions = session_snapshots(TerminalSessionRegistry.allSessions, nil);
            busy = keepalive_status()[@"busy_jobs"];
        });
        if (!answered)
            guest_printf(stderr_fd, "%s: the app did not answer in time; sessions are left out\n", name);
        NSArray *rows = answered ? sessions : @[];
        for (NSMutableDictionary *row in rows)
            add_foreground(row);
        NSDictionary *report = sessions_report(rows, answered ? busy : @[], frames, NSDate.date.timeIntervalSince1970);
        if (json) {
            guest_print_json(stdout_fd, report);
        } else {
            guest_print_data(stdout_fd, [sessions_table(report) dataUsingEncoding:NSUTF8StringEncoding]);
        }
    }
    return 0;
}

#endif

// --- Job output ---

@interface SessionsOutputViewController : UIViewController
@property (copy) NSString *text;
@end

@implementation SessionsOutputViewController

- (void)viewDidLoad {
    [super viewDidLoad];
    UITextView *view = [[UITextView alloc] initWithFrame:self.view.bounds];
    view.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    view.editable = NO;
    view.dataDetectorTypes = UIDataDetectorTypeNone;
    view.font = [[UIFontMetrics metricsForTextStyle:UIFontTextStyleFootnote]
            scaledFontForFont:[UIFont monospacedSystemFontOfSize:12 weight:UIFontWeightRegular]];
    view.adjustsFontForContentSizeCategory = YES;
    view.text = self.text;
    view.backgroundColor = UIColor.systemBackgroundColor;
    [self.view addSubview:view];
}

@end

// --- The screen ---

typedef NS_ENUM(NSInteger, SessionsSection) {
    SessionsSectionQuestions,
    SessionsSectionSessions,
    SessionsSectionKept,
    SessionsSectionJobs,
    SessionsSectionBusy,
};

@interface SessionsDashboardViewController ()
@property (weak) id<TerminalSessionsDelegate> delegate;
@property NSArray<NSNumber *> *sections;
@property NSArray<NSDictionary *> *sessionRows;
@property NSArray<NSDictionary *> *busyRows;
@property NSArray<NSDictionary *> *questions;
@property NSArray<NSDictionary *> *keptRows;
@property NSArray<NSDictionary *> *jobRows;
// {"state", "detail"} of the guest's sources; nil before the first answer.
@property NSDictionary *keepSource;
@property NSDictionary *jobSource;
@property NSString *footer;
@property NSTimer *timer;
@property BOOL visible;
@property BOOL guestRunning;
@property NSTimeInterval nextGuestRefresh;
// Session rows are gathered off the main thread: a slower, older gathering
// must not replace a newer one.
@property NSUInteger sessionsAsked;
@property NSUInteger sessionsShown;
// A row is swiped open or its menu is shown: reloading would close it.
@property BOOL interacting;
@property BOOL reloadPending;
// The sections and rows on screen (see shape).
@property NSArray *shownShape;
@end

@implementation SessionsDashboardViewController

- (instancetype)initWithDelegate:(id<TerminalSessionsDelegate>)delegate {
    if (self = [super initWithStyle:UITableViewStyleInsetGrouped]) {
        _delegate = delegate;
        _sections = @[];
        _sessionRows = @[];
        _busyRows = @[];
        _questions = @[];
        _keptRows = @[];
        _jobRows = @[];
        _footer = @"";
    }
    return self;
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"Dashboard";
    UIRefreshControl *refresh = [UIRefreshControl new];
    [refresh addTarget:self action:@selector(pulled:) forControlEvents:UIControlEventValueChanged];
    self.refreshControl = refresh;
    [self updateSections];
}

- (void)viewWillAppear:(BOOL)animated {
    [super viewWillAppear:animated];
    self.visible = YES;
    [self refreshApp];
    [self refreshGuest];
    __weak SessionsDashboardViewController *weakSelf = self;
    self.timer = [NSTimer scheduledTimerWithTimeInterval:REFRESH_SECONDS repeats:YES block:^(NSTimer *timer) {
        [weakSelf tick];
    }];
    self.timer.tolerance = 0.5;
}

- (void)viewDidDisappear:(BOOL)animated {
    [super viewDidDisappear:animated];
    self.visible = NO;
    [self.timer invalidate];
    self.timer = nil;
}

- (void)tick {
    // Paused while the app is in the background or another screen covers this one.
    if (!self.visible || UIApplication.sharedApplication.applicationState != UIApplicationStateActive)
        return;
    [self refreshApp];
    if (NSProcessInfo.processInfo.systemUptime >= self.nextGuestRefresh)
        [self refreshGuest];
}

- (void)pulled:(UIRefreshControl *)control {
    [self refreshApp];
    self.nextGuestRefresh = 0;
    [self refreshGuest];
    [control endRefreshing];
}

#pragma mark Refreshing

- (NSArray<TerminalSession *> *)liveSessions {
    id<TerminalSessionsDelegate> delegate = self.delegate;
    if ([delegate respondsToSelector:@selector(currentSessions)])
        return [delegate currentSessions];
    return TerminalSessionRegistry.allSessions;
}

- (void)refreshApp {
    id<TerminalSessionsDelegate> delegate = self.delegate;
    TerminalSession *active = [delegate respondsToSelector:@selector(currentActiveSession)] ?
            [delegate currentActiveSession] : nil;
    NSArray<NSMutableDictionary *> *rows = session_snapshots([self liveSessions], active);
    __weak SessionsDashboardViewController *weakSelf = self;
    NSUInteger asked = ++self.sessionsAsked;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        for (NSMutableDictionary *row in rows)
            add_foreground(row);
        dispatch_async(dispatch_get_main_queue(), ^{
            SessionsDashboardViewController *strongSelf = weakSelf;
            if (strongSelf == nil || asked < strongSelf.sessionsShown)
                return;
            strongSelf.sessionsShown = asked;
            strongSelf.sessionRows = rows;
            [strongSelf reload];
        });
    });
#if SESSIONS_GUEST
    NSDictionary *status = keepalive_status();
    self.busyRows = sessions_busy_rows(status[@"busy_jobs"]);
    NSArray *held = [status[@"held"] isKindOfClass:NSArray.class] ? status[@"held"] : @[];
    NSString *mode = [status[@"mode"] isKindOfClass:NSString.class] ? status[@"mode"] : @"?";
    NSString *keepalive = held.count > 0 ?
            [NSString stringWithFormat:@"Keep-alive: %@, holding the app (%@).", mode,
                    [held componentsJoinedByString:@", "]] :
            [NSString stringWithFormat:@"Keep-alive: %@, not holding the app.", mode];
    unsigned long long available = [journal_memory_status()[@"available"] unsignedLongLongValue];
    NSString *memory = available > 0 ? [NSByteCountFormatter stringFromByteCount:(long long) available
            countStyle:NSByteCountFormatterCountStyleMemory] : @"unknown";
    self.footer = [NSString stringWithFormat:@"%@ Memory headroom: %@.", keepalive, memory];
    guest_notify_pending(^(NSArray<NSDictionary *> *questions) {
        weakSelf.questions = questions;
        [weakSelf reload];
    });
#endif
}

- (void)refreshGuest {
#if SESSIONS_GUEST
    if (self.guestRunning || !self.visible)
        return;
    self.guestRunning = YES;
    TermiosRunRequest *request = [TermiosRunRequest new];
    request.action = TermiosRunActionCommand;
    request.command = @"exec termios sessions --json";
    request.timeout = GUEST_RUN_TIMEOUT;
    __weak SessionsDashboardViewController *weakSelf = self;
    termios_run_for_app(request, ^(TermiosRunResult *result, NSError *error) {
        NSString *problem = nil;
        NSDictionary *report = nil;
        if (result != nil && result.exitStatus == 0)
            report = sessions_parse_report([result.standardOutput dataUsingEncoding:NSUTF8StringEncoding], &problem);
        else
            problem = result != nil ? sessions_last_lines(result.standardError, 1, SESSIONS_LINE_CHARS).firstObject :
                    error.localizedDescription;
        dispatch_async(dispatch_get_main_queue(), ^{
            SessionsDashboardViewController *strongSelf = weakSelf;
            if (strongSelf == nil)
                return;
            strongSelf.guestRunning = NO;
            strongSelf.nextGuestRefresh = NSProcessInfo.processInfo.systemUptime + GUEST_REFRESH_SECONDS;
            if (report != nil) {
                strongSelf.keptRows = report[@"kept"];
                strongSelf.jobRows = report[@"jobs"];
                strongSelf.keepSource = report[@"sources"][@"keep"];
                strongSelf.jobSource = report[@"sources"][@"jobs"];
            } else {
                NSDictionary *failed = @{@"state": @"failed", @"detail": [@"termios sessions: " stringByAppendingString:
                        sessions_clean_text(problem ?: @"no answer", SESSIONS_LINE_CHARS)]};
                strongSelf.keepSource = failed;
                strongSelf.jobSource = failed;
            }
            [strongSelf reload];
        });
    });
#else
    NSDictionary *none = @{@"state": @"absent", @"detail": @"This build of Termios cannot run guest commands."};
    self.keepSource = none;
    self.jobSource = none;
#endif
}

- (void)updateSections {
    NSMutableArray *sections = [NSMutableArray array];
    if (self.questions.count > 0)
        [sections addObject:@(SessionsSectionQuestions)];
    [sections addObjectsFromArray:@[@(SessionsSectionSessions), @(SessionsSectionKept), @(SessionsSectionJobs)]];
    if (self.busyRows.count > 0)
        [sections addObject:@(SessionsSectionBusy)];
    self.sections = sections;
}

- (void)reload {
    if (!self.isViewLoaded)
        return;
    if (self.interacting || self.presentedViewController != nil) {
        self.reloadPending = YES;
        return;
    }
    self.reloadPending = NO;
    [self updateSections];
    // The same rows only get their new texts: a reload every two seconds
    // would take VoiceOver's place in the list and the position of a touch.
    NSArray *shape = [self shape];
    if ([shape isEqualToArray:self.shownShape]) {
        [self updateShownRows];
    } else {
        self.shownShape = shape;
        [self.tableView reloadData];
    }
    [self scrollToHighlightedKept];
}

// Which rows there are, in order, without what they say.
- (NSArray *)shape {
    NSMutableArray *shape = [NSMutableArray array];
    for (NSNumber *section in self.sections) {
        NSMutableArray *names = [NSMutableArray arrayWithObject:section];
        for (NSDictionary *row in [self rowsOf:(SessionsSection) section.integerValue])
            [names addObject:row[@"id"] ?: row[@"name"] ?: row[@"title"] ?: @""];
        [shape addObject:names];
    }
    [shape addObject:@(self.footer.length > 0)];
    return shape;
}

- (void)updateShownRows {
    BOOL changed = NO;
    for (NSIndexPath *path in self.tableView.indexPathsForVisibleRows) {
        UITableViewCell *cell = [self.tableView cellForRowAtIndexPath:path];
        if (cell == nil)
            continue;
        NSString *text = cell.textLabel.text, *detail = cell.detailTextLabel.text;
        [self fillCell:cell atIndexPath:path];
        changed = changed || ![text ?: @"" isEqualToString:cell.textLabel.text ?: @""] ||
                ![detail ?: @"" isEqualToString:cell.detailTextLabel.text ?: @""];
        if (changed)
            [cell setNeedsLayout];
    }
    UITableViewHeaderFooterView *footer = [self.tableView footerViewForSection:(NSInteger) self.sections.count - 1];
    if (footer != nil && self.footer.length > 0 && ![footer.textLabel.text isEqualToString:self.footer]) {
        footer.textLabel.text = self.footer;
        [footer setNeedsLayout];
        changed = YES;
    }
    if (changed)
        [self.tableView performBatchUpdates:nil completion:nil]; // the heights
}

// Once: the kept program a widget's link named, when the list has it.
- (void)scrollToHighlightedKept {
    if (self.highlightKept == nil)
        return;
    NSUInteger section = [self.sections indexOfObject:@(SessionsSectionKept)];
    NSUInteger row = [self.keptRows indexOfObjectPassingTest:^BOOL(NSDictionary *kept, NSUInteger index, BOOL *stop) {
        return [kept[@"name"] isEqual:self.highlightKept];
    }];
    if (section == NSNotFound || row == NSNotFound)
        return;
    self.highlightKept = nil;
    NSIndexPath *path = [NSIndexPath indexPathForRow:(NSInteger) row inSection:(NSInteger) section];
    [self.tableView selectRowAtIndexPath:path animated:YES scrollPosition:UITableViewScrollPositionMiddle];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        [self.tableView deselectRowAtIndexPath:path animated:YES];
    });
}

- (void)endInteraction {
    self.interacting = NO;
    if (self.reloadPending)
        dispatch_async(dispatch_get_main_queue(), ^{
            [self reload];
        });
}

#pragma mark Table

- (SessionsSection)kindOf:(NSInteger)section {
    return (SessionsSection) self.sections[(NSUInteger) section].integerValue;
}

- (NSArray<NSDictionary *> *)rowsOf:(SessionsSection)kind {
    switch (kind) {
        case SessionsSectionQuestions: return self.questions;
        case SessionsSectionSessions: return self.sessionRows;
        case SessionsSectionKept: return self.keptRows;
        case SessionsSectionJobs: return self.jobRows;
        case SessionsSectionBusy: return self.busyRows;
    }
    return @[];
}

// The row at indexPath, or nil for the line that stands in for an empty list.
- (NSDictionary *)rowAt:(NSIndexPath *)indexPath {
    NSArray *rows = [self rowsOf:[self kindOf:indexPath.section]];
    return (NSUInteger) indexPath.row < rows.count ? rows[(NSUInteger) indexPath.row] : nil;
}

- (NSInteger)numberOfSectionsInTableView:(UITableView *)tableView {
    return (NSInteger) self.sections.count;
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    return (NSInteger) MAX([self rowsOf:[self kindOf:section]].count, (NSUInteger) 1);
}

- (NSString *)tableView:(UITableView *)tableView titleForHeaderInSection:(NSInteger)section {
    switch ([self kindOf:section]) {
        case SessionsSectionQuestions: return @"Questions";
        case SessionsSectionSessions: return @"Sessions";
        case SessionsSectionKept: return @"Kept Programs";
        case SessionsSectionJobs: return @"Jobs";
        case SessionsSectionBusy: return @"Busy";
    }
    return nil;
}

- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section {
    return section == (NSInteger) self.sections.count - 1 && self.footer.length > 0 ? self.footer : nil;
}

// The line for an empty section: loading, none, or why the source failed.
- (NSString *)emptyTextFor:(SessionsSection)kind {
    NSDictionary *source = kind == SessionsSectionKept ? self.keepSource : kind == SessionsSectionJobs ? self.jobSource : nil;
    if ((kind == SessionsSectionKept || kind == SessionsSectionJobs) && source == nil)
        return @"Loading…";
    if (source != nil && ![source[@"state"] isEqual:@"ok"])
        return sessions_clean_text(source[@"detail"], SESSIONS_LINE_CHARS);
    switch (kind) {
        case SessionsSectionSessions: return @"No sessions";
        case SessionsSectionKept: return @"Nothing is kept (termios keep)";
        case SessionsSectionJobs: return @"No queued or running jobs";
        default: return @"None";
    }
}

static NSString *join(NSArray<NSString *> *parts) {
    NSMutableArray *kept = [NSMutableArray array];
    for (NSString *part in parts)
        if (part.length > 0)
            [kept addObject:part];
    return [kept componentsJoinedByString:@" · "];
}

- (NSString *)ageSince:(id)when {
    if (![when isKindOfClass:NSNumber.class])
        return @"";
    return sessions_age_text(NSDate.date.timeIntervalSince1970 - [when doubleValue]);
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath {
    UITableViewCell *cell = [tableView dequeueReusableCellWithIdentifier:@"Row"] ?:
            [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:@"Row"];
    [self fillCell:cell atIndexPath:indexPath];
    return cell;
}

- (void)fillCell:(UITableViewCell *)cell atIndexPath:(NSIndexPath *)indexPath {
    cell.textLabel.attributedText = nil;
    cell.textLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
    cell.textLabel.textColor = UIColor.labelColor;
    cell.textLabel.numberOfLines = 1;
    cell.textLabel.adjustsFontForContentSizeCategory = YES;
    cell.detailTextLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
    cell.detailTextLabel.textColor = UIColor.secondaryLabelColor;
    cell.detailTextLabel.numberOfLines = 2;
    cell.detailTextLabel.adjustsFontForContentSizeCategory = YES;
    cell.accessoryType = UITableViewCellAccessoryNone;
    cell.selectionStyle = UITableViewCellSelectionStyleDefault;
    SessionsSection kind = [self kindOf:indexPath.section];
    NSDictionary *row = [self rowAt:indexPath];
    if (row == nil) {
        cell.textLabel.text = [self emptyTextFor:kind];
        cell.textLabel.textColor = UIColor.secondaryLabelColor;
        cell.textLabel.numberOfLines = 0;
        cell.detailTextLabel.text = nil;
        cell.selectionStyle = UITableViewCellSelectionStyleNone;
        return;
    }
    switch (kind) {
        case SessionsSectionQuestions: {
            NSString *title = sessions_clean_text(row[@"title"], SESSIONS_TITLE_CHARS);
            cell.textLabel.text = title.length > 0 ? title : @"Question from a program";
            NSString *body = sessions_clean_text(row[@"body"], 300);
            cell.detailTextLabel.text = join(@[body.length > 0 ? body : @"(the notification is no longer shown)",
                    [NSString stringWithFormat:@"asked %@ ago", [self ageSince:row[@"time"]]]]);
            cell.detailTextLabel.numberOfLines = 3;
            cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
            break;
        }
        case SessionsSectionSessions: {
            // The number is the app's; the title is the program's.
            NSMutableAttributedString *text = [[NSMutableAttributedString alloc]
                    initWithString:[NSString stringWithFormat:@"%@  ", row[@"id"]]
                    attributes:@{NSFontAttributeName: [UIFont monospacedDigitSystemFontOfSize:
                            [UIFont preferredFontForTextStyle:UIFontTextStyleBody].pointSize weight:UIFontWeightSemibold]}];
            [text appendAttributedString:[[NSAttributedString alloc]
                    initWithString:sessions_isolate(sessions_clean_text(row[@"title"], SESSIONS_TITLE_CHARS))
                    attributes:@{NSFontAttributeName: [UIFont preferredFontForTextStyle:UIFontTextStyleBody]}]];
            cell.textLabel.attributedText = text;
            NSString *program = sessions_clean_text(row[@"program"], 32);
            NSString *doing = program_running(row) ?
                    [NSString stringWithFormat:@"running %@", program.length > 0 ? sessions_isolate(program) : @"a program"] :
                    @"at the prompt";
            NSNumber *idle = row[@"idle_seconds"];
            cell.detailTextLabel.text = join(@[doing, sessions_clean_text(row[@"attention"], SESSIONS_TITLE_CHARS),
                    idle != nil ? [@"output " stringByAppendingString:sessions_age_text(idle.doubleValue)] : @"",
                    sessions_clean_path(row[@"directory"], 60)]);
            cell.accessoryType = [row[@"active"] boolValue] ? UITableViewCellAccessoryCheckmark :
                    UITableViewCellAccessoryNone;
            break;
        }
        case SessionsSectionKept: {
            cell.textLabel.text = row[@"name"];
            NSString *state = row[@"state"];
            NSString *shown = [state isEqual:@"alive"] ? ([row[@"attached"] boolValue] ? @"running, attached" :
                    @"running, detached") : [state isEqual:@"stopped"] ? @"stopped; tap to resume" :
                    [state isEqual:@"ended"] ? @"ended by itself" : @"state unknown";
            if ([row[@"warm"] boolValue])
                shown = [shown stringByAppendingString:@", warm"];
            NSString *output = [self ageSince:row[@"last_output"]];
            // Waiting for you (termios keep waiting) comes first, with the
            // program's question, isolated as other guest text is.
            NSString *waiting = @"";
            if ([row[@"waiting"] boolValue]) {
                NSString *question = row[@"waiting_text"];
                waiting = [question length] > 0 ?
                        [@"waiting for you: " stringByAppendingString:sessions_isolate(question)] : @"waiting for you";
            }
            cell.detailTextLabel.text = join(@[waiting, shown,
                    output.length > 0 ? [@"output " stringByAppendingString:output] : @"",
                    sessions_clean_path(row[@"directory"], 60)]);
            break;
        }
        case SessionsSectionJobs: {
            cell.textLabel.text = row[@"id"];
            NSString *what = sessions_clean_text(row[@"label"] ?: row[@"command"], SESSIONS_TITLE_CHARS);
            cell.detailTextLabel.text = join(@[sessions_clean_text(row[@"state"], 24), what,
                    row[@"started"] != nil ? [@"started " stringByAppendingString:row[@"started"]] : @""]);
            cell.accessoryType = UITableViewCellAccessoryDetailButton;
            break;
        }
        case SessionsSectionBusy: {
            cell.textLabel.text = sessions_clean_text(row[@"label"], SESSIONS_TITLE_CHARS);
            NSNumber *seconds = row[@"seconds"], *progress = row[@"progress"];
            cell.detailTextLabel.text = join(@[[NSString stringWithFormat:@"busy job %@", row[@"id"]],
                    seconds != nil ? [@"for " stringByAppendingString:sessions_age_text(seconds.doubleValue)] : @"",
                    progress != nil ? [NSString stringWithFormat:@"%@%%", progress] : @""]);
            cell.selectionStyle = UITableViewCellSelectionStyleNone;
            break;
        }
    }
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath {
    [tableView deselectRowAtIndexPath:indexPath animated:YES];
    NSDictionary *row = [self rowAt:indexPath];
    if (row == nil)
        return;
    switch ([self kindOf:indexPath.section]) {
        case SessionsSectionQuestions: [self answer:row]; break;
        case SessionsSectionSessions: [self switchTo:row[@"session"]]; break;
        case SessionsSectionKept: [self attachInNewSession:row[@"name"]]; break;
        case SessionsSectionJobs: [self showOutput:row[@"id"]]; break;
        case SessionsSectionBusy: break;
    }
}

- (void)tableView:(UITableView *)tableView accessoryButtonTappedForRowWithIndexPath:(NSIndexPath *)indexPath {
    NSDictionary *row = [self rowAt:indexPath];
    if (row != nil && [self kindOf:indexPath.section] == SessionsSectionJobs)
        [self showOutput:row[@"id"]];
}

#pragma mark Row actions

- (NSArray<UIContextualAction *> *)swipeActionsFor:(NSDictionary *)row kind:(SessionsSection)kind {
    __weak SessionsDashboardViewController *weakSelf = self;
    UIContextualAction *(^action)(NSString *, UIContextualActionStyle, dispatch_block_t) =
            ^(NSString *title, UIContextualActionStyle style, dispatch_block_t block) {
        return [UIContextualAction contextualActionWithStyle:style title:title
                handler:^(UIContextualAction *contextual, UIView *view, void (^done)(BOOL)) {
            done(YES);
            block();
        }];
    };
    switch (kind) {
        case SessionsSectionSessions:
            return @[action(@"Close", UIContextualActionStyleDestructive, ^{
                [weakSelf close:row];
            })];
        case SessionsSectionKept:
            if ([row[@"state"] isEqual:@"alive"])
                return @[action(@"Stop", UIContextualActionStyleDestructive, ^{
                    [weakSelf stopKept:row[@"name"]];
                })];
            return @[];
        case SessionsSectionJobs:
            if ([self cancellable:row])
                return @[action(@"Cancel", UIContextualActionStyleDestructive, ^{
                    [weakSelf cancelJob:row[@"id"]];
                })];
            return @[];
        default:
            return @[];
    }
}

- (UISwipeActionsConfiguration *)tableView:(UITableView *)tableView
        trailingSwipeActionsConfigurationForRowAtIndexPath:(NSIndexPath *)indexPath {
    NSDictionary *row = [self rowAt:indexPath];
    NSArray *actions = row != nil ? [self swipeActionsFor:row kind:[self kindOf:indexPath.section]] : @[];
    UISwipeActionsConfiguration *configuration = [UISwipeActionsConfiguration configurationWithActions:actions];
    configuration.performsFirstActionWithFullSwipe = NO;
    return configuration;
}

- (void)tableView:(UITableView *)tableView willBeginEditingRowAtIndexPath:(NSIndexPath *)indexPath {
    self.interacting = YES;
}

- (void)tableView:(UITableView *)tableView didEndEditingRowAtIndexPath:(NSIndexPath *)indexPath {
    [self endInteraction];
}

- (UIContextMenuConfiguration *)tableView:(UITableView *)tableView
        contextMenuConfigurationForRowAtIndexPath:(NSIndexPath *)indexPath point:(CGPoint)point {
    NSDictionary *row = [self rowAt:indexPath];
    SessionsSection kind = [self kindOf:indexPath.section];
    if (row == nil || kind == SessionsSectionBusy)
        return nil;
    __weak SessionsDashboardViewController *weakSelf = self;
    return [UIContextMenuConfiguration configurationWithIdentifier:nil previewProvider:nil
            actionProvider:^UIMenu *(NSArray<UIMenuElement *> *suggested) {
        return [weakSelf menuFor:row kind:kind];
    }];
}

- (void)tableView:(UITableView *)tableView willDisplayContextMenuWithConfiguration:(UIContextMenuConfiguration *)configuration
        animator:(id<UIContextMenuInteractionAnimating>)animator API_AVAILABLE(ios(14.0)) {
    self.interacting = YES;
}

- (void)tableView:(UITableView *)tableView willEndContextMenuInteractionWithConfiguration:(UIContextMenuConfiguration *)configuration
        animator:(id<UIContextMenuInteractionAnimating>)animator API_AVAILABLE(ios(14.0)) {
    [self endInteraction];
}

- (UIMenu *)menuFor:(NSDictionary *)row kind:(SessionsSection)kind {
    __weak SessionsDashboardViewController *weakSelf = self;
    UIAction *(^item)(NSString *, NSString *, BOOL, dispatch_block_t) =
            ^(NSString *title, NSString *symbol, BOOL destructive, dispatch_block_t block) {
        UIAction *action = [UIAction actionWithTitle:title image:[UIImage systemImageNamed:symbol] identifier:nil
                handler:^(UIAction *chosen) {
            block();
        }];
        if (destructive)
            action.attributes = UIMenuElementAttributesDestructive;
        return action;
    };
    NSMutableArray<UIMenuElement *> *items = [NSMutableArray array];
    switch (kind) {
        case SessionsSectionQuestions: {
            [items addObject:item(@"Answer…", @"bubble.left", NO, ^{
                [weakSelf answer:row];
            })];
            break;
        }
        case SessionsSectionSessions: {
            TerminalSession *session = row[@"session"];
            [items addObject:item(@"Switch to Session", @"arrow.right.square", NO, ^{
                [weakSelf switchTo:session];
            })];
            [items addObject:item(@"Close Session…", @"xmark", YES, ^{
                [weakSelf close:row];
            })];
            break;
        }
        case SessionsSectionKept: {
            NSString *name = row[@"name"];
            [items addObject:item(@"Attach in New Session", @"plus.square", NO, ^{
                [weakSelf attachInNewSession:name];
            })];
            NSMutableArray<UIMenuElement *> *existing = [NSMutableArray array];
            for (NSDictionary *session in self.sessionRows) {
                if (program_running(session))
                    continue;
                TerminalSession *target = session[@"session"];
                [existing addObject:item([NSString stringWithFormat:@"Session %@", session[@"id"]], @"terminal", NO, ^{
                    [weakSelf attach:name inSession:target];
                })];
            }
            if (existing.count > 0)
                [items addObject:[UIMenu menuWithTitle:@"Attach in Session at the Prompt"
                        image:[UIImage systemImageNamed:@"terminal"] identifier:nil options:0 children:existing]];
            if ([row[@"state"] isEqual:@"alive"])
                [items addObject:item(@"Stop…", @"stop.circle", YES, ^{
                    [weakSelf stopKept:name];
                })];
            break;
        }
        case SessionsSectionJobs: {
            NSString *identifier = row[@"id"];
            [items addObject:item(@"Show Last Output", @"text.alignleft", NO, ^{
                [weakSelf showOutput:identifier];
            })];
            if ([self cancellable:row])
                [items addObject:item(@"Cancel Job…", @"xmark.circle", YES, ^{
                    [weakSelf cancelJob:identifier];
                })];
            break;
        }
        case SessionsSectionBusy:
            break;
    }
    return [UIMenu menuWithTitle:@"" children:items];
}

- (BOOL)cancellable:(NSDictionary *)row {
    return [@[@"submitted", @"queued", @"waiting", @"running", @"checking-condition"] containsObject:row[@"state"]] &&
            ![row[@"cancel_requested"] boolValue];
}

- (void)alert:(NSString *)title message:(NSString *)message {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:title message:message
            preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleCancel handler:nil]];
    [self presentViewController:alert animated:YES completion:nil];
}

// Asks before a destructive action; the button's words and style are the app's.
- (void)confirm:(NSString *)title message:(NSString *)message button:(NSString *)button action:(dispatch_block_t)action {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:title message:message
            preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    [alert addAction:[UIAlertAction actionWithTitle:button style:UIAlertActionStyleDestructive
            handler:^(UIAlertAction *chosen) {
        action();
    }]];
    [self presentViewController:alert animated:YES completion:nil];
}

- (void)switchTo:(TerminalSession *)session {
    id<TerminalSessionsDelegate> delegate = self.delegate;
    if (session == nil || delegate == nil)
        return;
    [self dismissViewControllerAnimated:YES completion:^{
        [delegate selectSession:session];
    }];
}

- (void)close:(NSDictionary *)row {
    TerminalSession *session = row[@"session"];
    id<TerminalSessionsDelegate> delegate = self.delegate;
    if (session == nil || delegate == nil)
        return;
    __weak SessionsDashboardViewController *weakSelf = self;
    dispatch_block_t close = ^{
        if ([delegate respondsToSelector:@selector(closeSessionWithoutAsking:)])
            [delegate closeSessionWithoutAsking:session];
        [weakSelf refreshApp];
    };
    if (!program_running(row) && !program_running_now(session) && !has_other_processes(session)) {
        close();
        return;
    }
    // At the prompt the name is the shell's, not that of what still runs.
    NSString *program = program_running(row) ? sessions_clean_text(row[@"program"], 32) : @"";
    [self confirm:[NSString stringWithFormat:@"Close Session %@?", row[@"id"]]
            message:[NSString stringWithFormat:@"%@ is running in it and will be stopped.",
                    program.length > 0 ? sessions_isolate(program) : @"A program"]
            button:@"Close Session" action:close];
}

- (void)attachInNewSession:(NSString *)name {
    id<TerminalSessionsDelegate> delegate = self.delegate;
    if (!sessions_valid_keep_name(name) || ![delegate respondsToSelector:@selector(openSessionRunningCommand:inDirectory:)])
        return;
    if (![delegate openSessionRunningCommand:[@"termios keep " stringByAppendingString:name] inDirectory:nil]) {
        [self alert:@"No New Session" message:@"Termios could not open a new session; a window holds up to nine, so close one first."];
        return;
    }
    [self dismissViewControllerAnimated:YES completion:nil];
}

- (void)attach:(NSString *)name inSession:(TerminalSession *)session {
    id<TerminalSessionsDelegate> delegate = self.delegate;
    if (!sessions_valid_keep_name(name) || session == nil || delegate == nil)
        return;
    // A program may have started there since the menu was built: it would
    // get the line instead of the shell.
    if (program_running_now(session)) {
        [self alert:@"Session Is Busy" message:[NSString stringWithFormat:@"A program is running in Session %lu; "
                "attach in a new session instead.", (unsigned long) session.number]];
        return;
    }
    // Ctrl-U first clears anything typed at the prompt.
    NSString *line = [NSString stringWithFormat:@"\025termios keep %@\r", name];
    [session.terminal sendInput:[line dataUsingEncoding:NSUTF8StringEncoding]];
    [self dismissViewControllerAnimated:YES completion:^{
        [delegate selectSession:session];
    }];
}

// Runs a guest command for an action (name and ID checked by the caller),
// then refreshes; an error goes into an alert titled title.
- (void)runCommand:(NSString *)command failure:(NSString *)title then:(void (^)(NSString *output))then {
#if SESSIONS_GUEST
    TermiosRunRequest *request = [TermiosRunRequest new];
    request.action = TermiosRunActionCommand;
    request.command = command;
    request.timeout = GUEST_RUN_TIMEOUT;
    __weak SessionsDashboardViewController *weakSelf = self;
    termios_run_for_app(request, ^(TermiosRunResult *result, NSError *error) {
        dispatch_async(dispatch_get_main_queue(), ^{
            SessionsDashboardViewController *strongSelf = weakSelf;
            if (strongSelf == nil)
                return;
            if (result == nil || result.exitStatus != 0) {
                NSString *message = result != nil ?
                        sessions_last_lines(result.standardError, 1, SESSIONS_LINE_CHARS).firstObject :
                        error.localizedDescription;
                [strongSelf alert:title message:sessions_clean_text(message ?: @"The command failed.", SESSIONS_LINE_CHARS)];
            } else if (then != nil) {
                then(result.standardOutput ?: @"");
            }
            strongSelf.nextGuestRefresh = 0;
            [strongSelf refreshGuest];
        });
    });
#else
    [self alert:title message:@"This build of Termios cannot run guest commands."];
#endif
}

- (void)stopKept:(NSString *)name {
    if (!sessions_valid_keep_name(name))
        return;
    __weak SessionsDashboardViewController *weakSelf = self;
    [self confirm:[NSString stringWithFormat:@"Stop %@?", name]
            message:[NSString stringWithFormat:@"The program ends. Its record stays: termios keep %@ starts it again, "
                    "with its resume command when it has one.", name]
            button:@"Stop" action:^{
        [weakSelf runCommand:[NSString stringWithFormat:@"exec termios keep stop '%@'", name]
                failure:[NSString stringWithFormat:@"%@ Was Not Stopped", name] then:nil];
    }];
}

- (void)cancelJob:(NSString *)identifier {
    if (!sessions_valid_job_id(identifier))
        return;
    __weak SessionsDashboardViewController *weakSelf = self;
    [self confirm:[NSString stringWithFormat:@"Cancel Job %@?", identifier]
            message:@"A waiting job is removed; a running one is stopped." button:@"Cancel Job" action:^{
        [weakSelf runCommand:[NSString stringWithFormat:@"exec termios job cancel '%@'", identifier]
                failure:@"The Job Was Not Cancelled" then:nil];
    }];
}

- (void)showOutput:(NSString *)identifier {
    if (!sessions_valid_job_id(identifier))
        return;
    __weak SessionsDashboardViewController *weakSelf = self;
    [self runCommand:[NSString stringWithFormat:@"exec termios job logs '%@' --all", identifier]
            failure:@"No Output" then:^(NSString *output) {
        NSArray<NSString *> *lines = sessions_last_lines(output, OUTPUT_LINES, SESSIONS_LINE_CHARS);
        SessionsOutputViewController *view = [SessionsOutputViewController new];
        view.title = identifier;
        view.text = lines.count > 0 ? [lines componentsJoinedByString:@"\n"] : @"(no output yet)";
        [weakSelf.navigationController pushViewController:view animated:YES];
    }];
}

- (void)answer:(NSDictionary *)question {
#if SESSIONS_GUEST
    NSString *identifier = question[@"id"], *nonce = question[@"nonce"];
    NSArray *options = [question[@"options"] isKindOfClass:NSArray.class] ? question[@"options"] : @[];
    NSString *title = sessions_clean_text(question[@"title"], SESSIONS_TITLE_CHARS);
    NSString *body = sessions_clean_text(question[@"body"], 600);
    // The app's words frame the program's, so the question cannot pass for
    // one the app asks.
    NSMutableArray<NSString *> *asked = [NSMutableArray arrayWithObject:@"A Linux program asks:"];
    if (title.length > 0)
        [asked addObject:sessions_isolate(title)];
    if (body.length > 0)
        [asked addObject:sessions_isolate(body)];
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Question from a Program"
            message:[asked componentsJoinedByString:@"\n"] preferredStyle:UIAlertControllerStyleAlert];
    __weak SessionsDashboardViewController *weakSelf = self;
    void (^send)(NSString *, NSString *) = ^(NSString *kind, NSString *value) {
        if (!guest_notify_answer(identifier, nonce, kind, value))
            [weakSelf alert:@"Not Answered" message:@"The question is no longer waiting for an answer."];
        [weakSelf refreshApp];
    };
    for (NSString *option in options) {
        if (![option isKindOfClass:NSString.class])
            continue;
        // The program gets the label it gave; the button shows it cleaned.
        [alert addAction:[UIAlertAction actionWithTitle:sessions_clean_text(option, 40) style:UIAlertActionStyleDefault
                handler:^(UIAlertAction *chosen) {
            send(NotifyAnswerOption, option);
        }]];
    }
    if ([question[@"reply"] boolValue]) {
        [alert addAction:[UIAlertAction actionWithTitle:@"Reply…" style:UIAlertActionStyleDefault
                handler:^(UIAlertAction *chosen) {
            UIAlertController *reply = [UIAlertController alertControllerWithTitle:@"Reply to the Program"
                    message:@"The text goes to the Linux program that asked." preferredStyle:UIAlertControllerStyleAlert];
            [reply addTextFieldWithConfigurationHandler:nil];
            __weak UIAlertController *weakReply = reply;
            [reply addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
            [reply addAction:[UIAlertAction actionWithTitle:@"Send" style:UIAlertActionStyleDefault
                    handler:^(UIAlertAction *sent) {
                send(NotifyAnswerReply, weakReply.textFields.firstObject.text ?: @"");
            }]];
            [weakSelf presentViewController:reply animated:YES completion:nil];
        }]];
    }
    [alert addAction:[UIAlertAction actionWithTitle:@"Not Now" style:UIAlertActionStyleCancel handler:nil]];
    [self presentViewController:alert animated:YES completion:nil];
#endif
}

@end
