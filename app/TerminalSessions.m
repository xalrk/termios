//
//  TerminalSessions.m
//

#import "TerminalSessions.h"
#import "TerminalBarLayout.h"
#import "SessionsDashboard.h"
#import "AppDelegate.h"
#import "TerminalViewController.h"

@interface TerminalSession ()
@property (readwrite) BOOL ended;
@end

@implementation TerminalSession

- (instancetype)initWithTerminal:(Terminal *)terminal pid:(int)pid number:(NSUInteger)number {
    if (self = [super init]) {
        _identifier = NSUUID.UUID.UUIDString;
        _terminal = terminal;
        _pid = pid;
        _number = number;
        _startUptime = NSProcessInfo.processInfo.systemUptime;
    }
    return self;
}

- (NSString *)statusLine {
    NSMutableArray<NSString *> *parts = [NSMutableArray new];
    Terminal *terminal = self.terminal;
    switch (terminal.progressState) {
        case 1: [parts addObject:[NSString stringWithFormat:@"%d%%", terminal.progressValue]]; break;
        case 2: [parts addObject:[NSString stringWithFormat:@"error at %d%%", terminal.progressValue]]; break;
        case 3: [parts addObject:@"working"]; break;
        case 4: [parts addObject:[NSString stringWithFormat:@"paused at %d%%", terminal.progressValue]]; break;
    }
    NSString *state = terminal.shellState;
    if ([state isEqualToString:@"A"] || [state isEqualToString:@"B"])
        [parts addObject:@"waiting at the prompt"];
    else if ([state isEqualToString:@"C"])
        [parts addObject:@"running a command"];
    if (self.attentionReason.length > 0)
        [parts addObject:self.attentionReason];
    NSDate *last = terminal.lastOutputDate;
    if (last != nil) {
        NSTimeInterval age = MAX(0, -last.timeIntervalSinceNow);
        if (age < 5)
            [parts addObject:@"output now"];
        else if (age < 60)
            [parts addObject:[NSString stringWithFormat:@"output %d s ago", (int) age]];
        else if (age < 3600)
            [parts addObject:[NSString stringWithFormat:@"output %d min ago", (int) (age / 60)]];
        else
            [parts addObject:[NSString stringWithFormat:@"output %d h ago", (int) (age / 3600)]];
    }
    return [parts componentsJoinedByString:@" · "];
}

- (NSString *)displayTitle {
    if (self.customTitle.length > 0)
        return self.customTitle;
    if (self.terminal.title.length > 0)
        return self.terminal.title;
    if (self.restoredTitle.length > 0)
        return self.restoredTitle;
    return [NSString stringWithFormat:@"Shell %lu", (unsigned long) self.number];
}

@end

@implementation TerminalSessionRegistry

static NSMutableArray<NSMutableArray<TerminalSession *> *> *groups;
// The same groups by window. The terminal a window last reported is not
// enough to find its group: that session can end in the background, and a
// console terminal belongs to no group.
static NSMutableDictionary<NSString *, NSMutableArray<TerminalSession *> *> *groupsByWindow;

+ (void)registerGroup:(NSMutableArray<TerminalSession *> *)group window:(NSString *)window {
    if (groupsByWindow == nil)
        groupsByWindow = [NSMutableDictionary new];
    if (window != nil)
        groupsByWindow[window] = group;
    if (groups == nil) {
        groups = [NSMutableArray new];
#if !ISH_LINUX
        // The system can disconnect a window in the background and keep its
        // sessions here; one that exits meanwhile has no view controller to
        // take it out.
        [NSNotificationCenter.defaultCenter addObserverForName:ProcessExitedNotification object:nil queue:nil
                                                    usingBlock:^(NSNotification *notification) {
            int pid = [notification.userInfo[@"pid"] intValue];
            for (TerminalSession *session in [self allSessions]) {
                if (session.pid == pid)
                    session.ended = YES;
            }
        }];
#endif
    }
    for (NSMutableArray *existing in groups) {
        if (existing == group)
            return;
    }
    [groups addObject:group];
}

+ (void)unregisterGroup:(NSMutableArray<TerminalSession *> *)group {
    NSUInteger index = [groups indexOfObjectIdenticalTo:group];
    if (index != NSNotFound)
        [groups removeObjectAtIndex:index];
    for (NSString *window in groupsByWindow.allKeys) {
        if (groupsByWindow[window] == group)
            [groupsByWindow removeObjectForKey:window];
    }
}

+ (NSMutableArray<TerminalSession *> *)groupForWindow:(NSString *)window {
    return window != nil ? groupsByWindow[window] : nil;
}

+ (NSMutableArray<TerminalSession *> *)groupContainingTerminalUUID:(NSUUID *)uuid {
    for (NSMutableArray<TerminalSession *> *group in groups) {
        for (TerminalSession *session in group) {
            if ([session.terminal.uuid isEqual:uuid])
                return group;
        }
    }
    return nil;
}

+ (void)endWindow:(NSString *)window terminalUUID:(NSUUID *)uuid {
    NSMutableArray<TerminalSession *> *group = [self groupForWindow:window];
    if (group == nil && uuid != nil)
        group = [self groupContainingTerminalUUID:uuid];
    if (group == nil) {
        if (uuid != nil)
            [[Terminal terminalWithUUID:uuid] destroy];
        return;
    }
    // Only here, for a window closed while the app runs: a discard told at a
    // launch can come while its screens are being restored.
    [TerminalViewController removeSavedScreensForWindow:window];
    NSArray<TerminalSession *> *sessions = [group copy];
    // Emptied first: a view controller not yet released must not open a new
    // session when it hears that its last one exited.
    [group removeAllObjects];
    [self unregisterGroup:group];
    for (TerminalSession *session in sessions)
        [session.terminal destroy];
}

+ (NSArray<TerminalSession *> *)allSessions {
    NSMutableArray<TerminalSession *> *all = [NSMutableArray new];
    for (NSMutableArray<TerminalSession *> *group in groups)
        [all addObjectsFromArray:group];
    return all;
}

@end

#pragma mark Tab strip

// One session's tab, kept while the session is there: titles and progress
// change many times a second, and a new button each time would end a touch
// on it, close its menu, and move the VoiceOver cursor away.
@interface TerminalSessionTab : UIButton
@property TerminalSession *session;
// The attention dot and the progress bar.
@property (copy) NSArray<UIView *> *decorations;
@end

@implementation TerminalSessionTab
@end

@interface TerminalSessionStrip ()
@property UIScrollView *scroll;
@property (weak) TerminalSession *shownActive;
@property UIStackView *tabs;
@property NSArray<TerminalSession *> *sessions;
@property UIButton *addButton;
@end

@implementation TerminalSessionStrip

- (instancetype)initWithFrame:(CGRect)frame {
    if (self = [super initWithFrame:frame]) {
        self.clipsToBounds = YES;
        UIScrollView *scroll = self.scroll = [UIScrollView new];
        scroll.showsHorizontalScrollIndicator = NO;
        scroll.translatesAutoresizingMaskIntoConstraints = NO;
        UIStackView *tabs = self.tabs = [UIStackView new];
        tabs.axis = UILayoutConstraintAxisHorizontal;
        tabs.spacing = TERMINAL_TABS_SPACING;
        tabs.translatesAutoresizingMaskIntoConstraints = NO;
        [scroll addSubview:tabs];

        UIButton *add = self.addButton = [self toolButtonWithSymbol:@"plus" label:@"New Session" action:@selector(add:)];
        add.accessibilityHint = @"Touch and hold to start it in the current directory";
        __weak TerminalSessionStrip *weakSelf = self;
        // Touch and hold for the menu; a tap still adds a session.
        add.menu = [UIMenu menuWithChildren:@[
            [UIAction actionWithTitle:@"New Session" image:[UIImage systemImageNamed:@"plus"] identifier:nil handler:^(UIAction *action) {
                [weakSelf.delegate addSession];
            }],
            [UIAction actionWithTitle:@"New Session Here" image:[UIImage systemImageNamed:@"folder"] identifier:nil handler:^(UIAction *action) {
                [weakSelf.delegate addSessionHere];
            }],
        ]];
        UIButton *list = [self toolButtonWithSymbol:@"square.on.square" label:@"All Sessions" action:@selector(list:)];
        UIStackView *row = [[UIStackView alloc] initWithArrangedSubviews:@[scroll, add, list]];
        row.axis = UILayoutConstraintAxisHorizontal;
        row.spacing = TERMINAL_TABS_SPACING;
        row.translatesAutoresizingMaskIntoConstraints = NO;
        [self addSubview:row];
        [NSLayoutConstraint activateConstraints:@[
            [row.leadingAnchor constraintEqualToAnchor:self.safeAreaLayoutGuide.leadingAnchor constant:TERMINAL_TABS_PADDING],
            [row.trailingAnchor constraintEqualToAnchor:self.safeAreaLayoutGuide.trailingAnchor constant:-TERMINAL_TABS_PADDING],
            [row.topAnchor constraintEqualToAnchor:self.topAnchor constant:2],
            [row.bottomAnchor constraintEqualToAnchor:self.bottomAnchor constant:-2],
            [tabs.leadingAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.leadingAnchor],
            [tabs.trailingAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.trailingAnchor],
            [tabs.topAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.topAnchor],
            [tabs.bottomAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.bottomAnchor],
            [tabs.heightAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.heightAnchor],
        ]];
    }
    return self;
}

- (UIButton *)toolButtonWithSymbol:(NSString *)symbol label:(NSString *)label action:(SEL)action {
    UIButton *button = [UIButton buttonWithType:UIButtonTypeSystem];
    [button setImage:[UIImage systemImageNamed:symbol] forState:UIControlStateNormal];
    button.accessibilityLabel = label;
    [button addTarget:self action:action forControlEvents:UIControlEventPrimaryActionTriggered];
    [button.widthAnchor constraintEqualToConstant:TERMINAL_TABS_TOOL_WIDTH].active = YES;
    [button setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
    return button;
}

- (TerminalSessionTab *)newTabForSession:(TerminalSession *)session {
    TerminalSessionTab *tab = [TerminalSessionTab buttonWithType:UIButtonTypeSystem];
    tab.session = session;
    tab.layer.cornerRadius = 6;
    tab.accessibilityHint = @"Touch and hold for more";
    [tab addTarget:self action:@selector(select:) forControlEvents:UIControlEventPrimaryActionTriggered];
    __weak TerminalSessionStrip *weakSelf = self;
    tab.menu = [UIMenu menuWithChildren:@[
        [UIAction actionWithTitle:@"Rename" image:[UIImage systemImageNamed:@"pencil"] identifier:nil handler:^(UIAction *action) {
            [weakSelf.delegate renameSession:session];
        }],
        [UIAction actionWithTitle:@"Close" image:[UIImage systemImageNamed:@"xmark"] identifier:nil handler:^(UIAction *action) {
            [weakSelf.delegate closeSession:session];
        }],
    ]];
    [tab.widthAnchor constraintGreaterThanOrEqualToConstant:TERMINAL_TABS_MIN_TAB_WIDTH].active = YES;
    return tab;
}

- (void)showSessions:(NSArray<TerminalSession *> *)sessions active:(TerminalSession *)active {
    self.sessions = sessions;
    // Without the fade of a system button whose title changes.
    [UIView performWithoutAnimation:^{
        [self updateTabsForActive:active];
    }];
    if (active == self.shownActive)
        return;
    self.shownActive = active;
    // Once the tabs have their places.
    dispatch_async(dispatch_get_main_queue(), ^{
        [self showActiveTab];
    });
}

- (void)showActiveTab {
    if (self.hidden || self.window == nil)
        return;
    [self layoutIfNeeded];
    for (TerminalSessionTab *tab in self.tabs.arrangedSubviews) {
        if (tab.session == self.shownActive)
            [self.scroll scrollRectToVisible:[self.scroll convertRect:tab.bounds fromView:tab]
                                    animated:!UIAccessibilityIsReduceMotionEnabled()];
    }
}

- (void)updateTabsForActive:(TerminalSession *)active {
    NSArray<TerminalSession *> *sessions = self.sessions;
    NSMapTable<TerminalSession *, TerminalSessionTab *> *existing = [NSMapTable strongToStrongObjectsMapTable];
    for (TerminalSessionTab *tab in self.tabs.arrangedSubviews) {
        if ([sessions indexOfObjectIdenticalTo:tab.session] != NSNotFound) {
            [existing setObject:tab forKey:tab.session];
        } else {
            [self.tabs removeArrangedSubview:tab];
            [tab removeFromSuperview];
        }
    }
    for (NSUInteger i = 0; i < sessions.count; i++) {
        TerminalSession *session = sessions[i];
        TerminalSessionTab *tab = [existing objectForKey:session] ?: [self newTabForSession:session];
        if (i >= self.tabs.arrangedSubviews.count || self.tabs.arrangedSubviews[i] != tab)
            [self.tabs insertArrangedSubview:tab atIndex:i];
        NSString *title = session.displayTitle;
        if (title.length > 18)
            title = [[title substringToIndex:[title rangeOfComposedCharacterSequenceAtIndex:17].location] stringByAppendingString:@"…"];
        if (![title isEqualToString:[tab titleForState:UIControlStateNormal]]) {
            [tab setTitle:title forState:UIControlStateNormal];
            [tab layoutIfNeeded];
        }
        UIFont *font = [UIFont systemFontOfSize:13 weight:session == active ? UIFontWeightSemibold : UIFontWeightRegular];
        tab.titleLabel.font = [[UIFontMetrics metricsForTextStyle:UIFontTextStyleFootnote] scaledFontForFont:font maximumPointSize:20];
        tab.titleLabel.adjustsFontForContentSizeCategory = YES;
        // The active tab is filled with the accent (the foreground ink when
        // the accent is monochrome); the title keeps the strip's tint, black
        // or white to match the keyboard, so it reads on light and dark themes.
        UIColor *fill = self.accentColor ?: self.tintColor;
        CGFloat alpha = self.accentColor && self.accentFillAlpha > 0 ? self.accentFillAlpha : 0.22;
        tab.backgroundColor = session == active ? [fill colorWithAlphaComponent:alpha] : UIColor.clearColor;
        tab.accessibilityTraits = UIAccessibilityTraitButton | (session == active ? UIAccessibilityTraitSelected : 0);
        [self decorateTab:tab forSession:session];
    }
}

// A dot when the session wants attention, and a thin bar along the tab's
// bottom edge for OSC 9;4 progress.
- (void)decorateTab:(TerminalSessionTab *)tab forSession:(TerminalSession *)session {
    for (UIView *view in tab.decorations)
        [view removeFromSuperview];
    tab.decorations = nil;
    NSMutableArray<UIView *> *decorations = [NSMutableArray new];
    tab.accessibilityLabel = session.displayTitle;
    tab.accessibilityValue = session.attentionReason.length ? [NSString stringWithFormat:@"Needs attention, %@", session.attentionReason] : nil;
    if (session.attentionReason.length > 0) {
        UIView *dot = [UIView new];
        dot.translatesAutoresizingMaskIntoConstraints = NO;
        dot.userInteractionEnabled = NO;
        dot.backgroundColor = UIColor.systemOrangeColor;
        dot.layer.cornerRadius = 3.5;
        [tab addSubview:dot];
        [decorations addObject:dot];
        tab.decorations = decorations;
        [NSLayoutConstraint activateConstraints:@[
            [dot.widthAnchor constraintEqualToConstant:7],
            [dot.heightAnchor constraintEqualToConstant:7],
            [dot.topAnchor constraintEqualToAnchor:tab.topAnchor constant:3],
            [dot.trailingAnchor constraintEqualToAnchor:tab.trailingAnchor constant:-3],
        ]];
    }
    int state = session.terminal.progressState;
    if (state == 0)
        return;
    UIView *track = [UIView new];
    track.translatesAutoresizingMaskIntoConstraints = NO;
    track.userInteractionEnabled = NO;
    UIView *bar = [UIView new];
    bar.translatesAutoresizingMaskIntoConstraints = NO;
    bar.backgroundColor = state == 2 ? UIColor.systemRedColor : state == 4 ? UIColor.systemOrangeColor : self.tintColor;
    [track addSubview:bar];
    [tab addSubview:track];
    [decorations addObject:track];
    tab.decorations = decorations;
    CGFloat fraction = state == 3 ? 1 : MAX(0.02, MIN(1, session.terminal.progressValue / 100.0));
    if (state == 3)
        bar.alpha = 0.5;
    [NSLayoutConstraint activateConstraints:@[
        [track.leadingAnchor constraintEqualToAnchor:tab.leadingAnchor constant:4],
        [track.trailingAnchor constraintEqualToAnchor:tab.trailingAnchor constant:-4],
        [track.bottomAnchor constraintEqualToAnchor:tab.bottomAnchor],
        [track.heightAnchor constraintEqualToConstant:2],
        [bar.leadingAnchor constraintEqualToAnchor:track.leadingAnchor],
        [bar.topAnchor constraintEqualToAnchor:track.topAnchor],
        [bar.bottomAnchor constraintEqualToAnchor:track.bottomAnchor],
        [bar.widthAnchor constraintEqualToAnchor:track.widthAnchor multiplier:fraction],
    ]];
    NSString *progress = state == 3 ? @"In progress" : [NSString stringWithFormat:@"%d percent%@", session.terminal.progressValue,
                                                         state == 2 ? @", error" : state == 4 ? @", paused" : @""];
    tab.accessibilityValue = tab.accessibilityValue ? [NSString stringWithFormat:@"%@, %@", progress, tab.accessibilityValue] : progress;
}

- (void)select:(TerminalSessionTab *)tab {
    [self.delegate selectSession:tab.session];
}

- (void)add:(id)sender {
    [self.delegate addSession];
}

- (void)list:(id)sender {
    [self.delegate showSessionList];
}

@end

#pragma mark Session list

@interface TerminalSessionListViewController ()
@property NSArray<TerminalSession *> *sessions;
@property (weak) TerminalSession *active;
@property (weak) id<TerminalSessionsDelegate> delegate;
@property NSMutableDictionary<NSString *, NSString *> *previews;
@end

@implementation TerminalSessionListViewController

- (instancetype)initWithSessions:(NSArray<TerminalSession *> *)sessions active:(TerminalSession *)active
                        delegate:(id<TerminalSessionsDelegate>)delegate {
    if (self = [super initWithStyle:UITableViewStyleInsetGrouped]) {
        _sessions = [sessions copy];
        _active = active;
        _delegate = delegate;
        _previews = [NSMutableDictionary new];
    }
    return self;
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"Sessions";
    self.navigationItem.leftBarButtonItem = [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemDone
                                                                                          target:self action:@selector(done:)];
    UIBarButtonItem *dashboard = [[UIBarButtonItem alloc] initWithImage:[UIImage systemImageNamed:@"gauge.with.dots.needle.33percent"]
                                                                  style:UIBarButtonItemStylePlain target:self action:@selector(dashboard:)];
    dashboard.accessibilityLabel = @"Dashboard";
    self.navigationItem.rightBarButtonItems = @[[[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemAdd
                                                                                              target:self action:@selector(add:)],
                                                dashboard];
    for (TerminalSession *session in self.sessions) {
        __weak TerminalSessionListViewController *weakSelf = self;
        [session.terminal lastLineWithCompletion:^(NSString *line) {
            if (line.length == 0)
                return;
            weakSelf.previews[session.identifier] = line;
            [weakSelf.tableView reloadData];
        }];
    }
}

- (void)done:(id)sender {
    [self dismissViewControllerAnimated:YES completion:nil];
}

- (void)add:(id)sender {
    id<TerminalSessionsDelegate> delegate = self.delegate;
    [self dismissViewControllerAnimated:YES completion:^{
        [delegate addSession];
    }];
}

// Kept programs, jobs and questions beside the sessions (SessionsDashboard.m).
- (void)dashboard:(id)sender {
    [self.navigationController pushViewController:[[SessionsDashboardViewController alloc] initWithDelegate:self.delegate]
                                         animated:YES];
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    return (NSInteger) self.sessions.count;
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath {
    UITableViewCell *cell = [tableView dequeueReusableCellWithIdentifier:@"Session"] ?:
        [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:@"Session"];
    TerminalSession *session = self.sessions[(NSUInteger) indexPath.row];
    cell.textLabel.text = session.displayTitle;
    cell.textLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
    cell.textLabel.adjustsFontForContentSizeCategory = YES;
    NSString *status = session.statusLine;
    NSString *preview = self.previews[session.identifier];
    NSMutableAttributedString *detail = [NSMutableAttributedString new];
    UIFont *statusFont = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
    UIFont *previewFont = [[UIFontMetrics metricsForTextStyle:UIFontTextStyleFootnote]
                           scaledFontForFont:[UIFont monospacedSystemFontOfSize:12 weight:UIFontWeightRegular]];
    if (status.length > 0)
        [detail appendAttributedString:[[NSAttributedString alloc] initWithString:status attributes:@{NSFontAttributeName: statusFont}]];
    if (preview.length > 0)
        [detail appendAttributedString:[[NSAttributedString alloc] initWithString:[NSString stringWithFormat:@"%@%@", detail.length ? @"\n" : @"", preview]
                                                                       attributes:@{NSFontAttributeName: previewFont}]];
    cell.detailTextLabel.attributedText = detail.length ? detail : [[NSAttributedString alloc] initWithString:@" "];
    cell.detailTextLabel.numberOfLines = 2;
    cell.detailTextLabel.textColor = UIColor.secondaryLabelColor;
    cell.detailTextLabel.adjustsFontForContentSizeCategory = YES;
    cell.accessoryType = session == self.active ? UITableViewCellAccessoryCheckmark : UITableViewCellAccessoryNone;
    if (session.attentionReason.length > 0 && session != self.active) {
        UIImageView *badge = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"bell.badge.fill"]];
        badge.tintColor = UIColor.systemOrangeColor;
        cell.accessoryView = badge;
    } else {
        cell.accessoryView = nil;
    }
    cell.accessibilityLabel = [NSString stringWithFormat:@"%@%@", session.displayTitle,
                               session.attentionReason.length ? @", needs attention" : @""];
    cell.accessibilityValue = [@[status ?: @"", preview ?: @""] componentsJoinedByString:@", "];
    cell.accessibilityTraits = UIAccessibilityTraitButton | (session == self.active ? UIAccessibilityTraitSelected : 0);
    return cell;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath {
    TerminalSession *session = self.sessions[(NSUInteger) indexPath.row];
    id<TerminalSessionsDelegate> delegate = self.delegate;
    [self dismissViewControllerAnimated:YES completion:^{
        [delegate selectSession:session];
    }];
}

- (UISwipeActionsConfiguration *)tableView:(UITableView *)tableView trailingSwipeActionsConfigurationForRowAtIndexPath:(NSIndexPath *)indexPath {
    TerminalSession *session = self.sessions[(NSUInteger) indexPath.row];
    id<TerminalSessionsDelegate> delegate = self.delegate;
    __weak TerminalSessionListViewController *weakSelf = self;
    UIContextualAction *close = [UIContextualAction contextualActionWithStyle:UIContextualActionStyleDestructive title:@"Close"
                                                                      handler:^(UIContextualAction *action, UIView *view, void (^done)(BOOL)) {
        done(YES);
        [weakSelf dismissViewControllerAnimated:YES completion:^{
            [delegate closeSession:session];
        }];
    }];
    UIContextualAction *rename = [UIContextualAction contextualActionWithStyle:UIContextualActionStyleNormal title:@"Rename"
                                                                       handler:^(UIContextualAction *action, UIView *view, void (^done)(BOOL)) {
        done(YES);
        [weakSelf dismissViewControllerAnimated:YES completion:^{
            [delegate renameSession:session];
        }];
    }];
    return [UISwipeActionsConfiguration configurationWithActions:@[close, rename]];
}

@end
