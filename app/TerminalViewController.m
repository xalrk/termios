//
//  ViewController.m
//  iSH
//
//  Created by Theodore Dubois on 10/17/17.
//

#import "TerminalViewController.h"
@import GameController;
#import "AppDelegate.h"
#import "TerminalView.h"
#import "BarButton.h"
#import "ArrowBarButton.h"
#import "UserPreferences.h"
#import "AboutViewController.h"
#import "NSObject+SaneKVO.h"
#import "LinuxInterop.h"
#import "TerminalKeyBar.h"
#import "TerminalKeySpec.h"
#import "TerminalPaste.h"
#import "TerminalCompose.h"
#import "TerminalSessions.h"
#import "SessionStart.h"
#import "SessionsDashboard.h"
#import "KeptWidgets.h"
#import "TerminalBarLayout.h"
#import "InboundFiles.h"
#import "DevMode.h"
#import "LinuxUserSetup.h"
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
#import "GuestConsent.h"
#endif
#import <UserNotifications/UserNotifications.h>
#include "SigningExpiry.h"
#include "kernel/init.h"
#include "kernel/task.h"
#include "kernel/calls.h"
#include "fs/devices.h"
#include "fs/path.h"

static void scheduleSigningExpiryNotification(void);

// Where the launch command can be changed, for messages about it.
#define CHANGE_LAUNCH_COMMAND @"To change it, hold the Settings button for five seconds and edit Launch cmd."

// Lets a drag that starts on a key scroll the extra keys.
@interface BarKeyScrollView : UIScrollView
@end
@implementation BarKeyScrollView
- (BOOL)touchesShouldCancelInContentView:(UIView *)view {
    return YES;
}
@end

@interface TerminalViewController () <UIGestureRecognizerDelegate, TerminalComposeDelegate, TerminalSessionsDelegate, TerminalLayoutReporting>
@property NSLayoutConstraint *terminalAboveKeyboard;
@property NSLayoutConstraint *composeAboveKeyboard;
// How far the key bar reaches above the keyboard layout guide's top (see
// updateKeyBarOverlap); 0 when the guide counts the key bar.
@property (nonatomic) CGFloat keyBarOverlap;
@property (nonatomic) BOOL keyBarCheckPending;
// While a finger drags the terminal, its bottom edge is held where it was
// (see terminalDragChanged:).
@property NSLayoutConstraint *frozenTerminalBottom;
@property (nonatomic) BOOL terminalDragging;
@property NSUInteger dragGeneration;
// Keyboard repairs (see repairKeyboardIfNeeded), for the rate limit.
@property NSMutableArray<NSDate *> *keyboardRepairs;
@property TerminalComposeView *composeView;
// The session the compose box was opened for ended, and another one took its
// place without the user choosing it.
@property BOOL composeSessionEnded;

@property UITapGestureRecognizer *tapRecognizer;
@property (weak, nonatomic) IBOutlet TerminalView *termView;
@property (weak, nonatomic) IBOutlet NSLayoutConstraint *bottomConstraint;

@property (weak, nonatomic) IBOutlet UIButton *tabKey;
@property (weak, nonatomic) IBOutlet UIButton *controlKey;
@property (weak, nonatomic) IBOutlet UIButton *escapeKey;
@property (strong, nonatomic) IBOutletCollection(id) NSArray *barButtons;
@property (strong, nonatomic) IBOutletCollection(id) NSArray *barControls;

@property (weak, nonatomic) IBOutlet UIInputView *barView;
@property (weak, nonatomic) IBOutlet UIStackView *bar;
@property (weak, nonatomic) IBOutlet NSLayoutConstraint *barTop;
@property (weak, nonatomic) IBOutlet NSLayoutConstraint *barBottom;
@property (weak, nonatomic) IBOutlet NSLayoutConstraint *barLeading;
@property (weak, nonatomic) IBOutlet NSLayoutConstraint *barTrailing;
@property (weak, nonatomic) IBOutlet NSLayoutConstraint *barButtonWidth;
@property (weak, nonatomic) IBOutlet NSLayoutConstraint *barHeight;

@property (weak, nonatomic) IBOutlet UIButton *infoButton;
@property (weak, nonatomic) IBOutlet UIButton *pasteButton;
@property (weak, nonatomic) IBOutlet UIButton *hideKeyboardButton;

// The window's sessions; shared with TerminalSessionRegistry so a window
// reconnected in the same process gets them back.
@property (nonatomic) NSMutableArray<TerminalSession *> *sessions;
@property (nonatomic) TerminalSession *activeSession;
@property (readonly) Terminal *sessionTerminal;
@property NSUInteger sessionCounter;
// Sessions in a row that ended by themselves (SessionStart.h), and
// whether the next one runs plainShellCommand instead of the launch command.
@property unsigned endsInRow;
@property BOOL startsPlainShell;
// The last start failed because its program could not be run.
@property BOOL programNotRun;
@property TerminalSessionStrip *sessionStrip;
@property NSLayoutConstraint *sessionStripHeight;
@property BOOL sessionStripReloadPending;
@property NSTimer *saveTimer;
@property UIView *restoreHint;
// Where the next session's login shell should start (OSC 7 of another one).
@property (copy) NSString *pendingStartDirectory;
// A command the next session's login shell runs first (Shortcuts' Open
// Terminal with Command).
@property (copy) NSString *pendingStartCommand;

@property NSArray<NSDictionary<NSString *, NSString *> *> *extraKeys;
@property (weak) UIStackView *extraKeyStack;
@property NSArray *askedGuestKeys;
@property NSArray *fixedBarButtons;
@property unsigned arrowModifiers;
@property BOOL arrowModifiersHeld;

@property BOOL ignoreKeyboardMotion;
@property (nonatomic) BOOL hasExternalKeyboard;

// Full screen (Settings > Terminal): no key bar and no status bar.
@property (nonatomic) BOOL fullScreen;
@property UITapGestureRecognizer *fullScreenRecognizer;
// A sideways swipe on the terminal: the next or previous session.
@property UIPanGestureRecognizer *sessionSwipeRecognizer;
// Where the finger of a session swipe landed.
@property CGPoint sessionSwipeStart;
@property UILabel *fullScreenHint;
@property BOOL fullScreenHintShownAtStart;

@end

@implementation TerminalViewController

- (void)viewDidLoad {
    [super viewDidLoad];

    if (@available(iOS 15.0, *)) {
        self.bottomConstraint.active = NO;
        self.terminalAboveKeyboard = [self.termView.bottomAnchor constraintEqualToAnchor:self.view.keyboardLayoutGuide.topAnchor];
        self.terminalAboveKeyboard.active = YES;
        __weak typeof(self) weakSelf = self;
        self.termView.dragChanged = ^(BOOL dragging) {
            [weakSelf terminalDragChanged:dragging];
        };
        self.termView.dragMoved = ^(CGPoint location) {
            [weakSelf terminalDragMovedTo:location];
        };
    }

#if !ISH_LINUX
    int bootError = [AppDelegate bootError];
    if (bootError < 0) {
        NSString *message = [NSString stringWithFormat:@"could not boot"];
        NSString *subtitle = [NSString stringWithFormat:@"error code %d", bootError];
        if (bootError == _EINVAL)
            subtitle = [NSString stringWithFormat:@"Linux could not start (error %d). Install the newest build over this one. Do not delete Termios: that deletes your files.", bootError];
        if (bootError == _E2BIG)
            subtitle = @"The boot command is too long: with its arguments it must fit in 4096 bytes. Shorten it in Settings.";
        if (bootError == _ENOSPC)
            subtitle = @"There is no space left on this device to open the Linux file system. Nothing in it was changed. Free some space, then close Termios and open it again.";
        [self showMessage:message subtitle:subtitle];
        NSLog(@"boot failed with code %d", bootError);
    }
#endif

    self.terminal = self.terminal;
    __weak TerminalViewController *weakController = self;
    self.termView.terminalTaken = ^{
        [weakController terminalWasTaken];
    };
    [self.termView becomeFirstResponder];

    NSNotificationCenter *center = [NSNotificationCenter defaultCenter];
    [center addObserver:self
               selector:@selector(keyboardDidSomething:)
                   name:UIKeyboardWillChangeFrameNotification
                 object:nil];
    [center addObserver:self
               selector:@selector(keyboardDidSomething:)
                   name:UIKeyboardDidChangeFrameNotification
                 object:nil];
    [self orderBar];
    [self installExtraKeys];
    [self installSessionStrip];
    [self installSessionSwipe];
    [self installFullScreen];
    kept_widgets_start();
    scheduleSigningExpiryNotification();
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(signingExpiryMayHaveChanged:)
                                               name:UIApplicationWillEnterForegroundNotification object:nil];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(scheduleKeyboardRepairCheck)
                                               name:UIApplicationDidBecomeActiveNotification object:nil];
    [self startPeriodicSaves];
    [self showRestoreHintIfNeeded];
#if TERMIOS_DEV_MODE
    dev_mode_attach(self, self.termView);
#endif
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(terminalDidChange:)
                                               name:TerminalDidChangeNotification object:nil];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(terminalRequestedNotification:)
                                               name:TerminalNotificationRequestNotification object:nil];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(terminalRangBell:)
                                               name:TerminalBellNotification object:nil];
    [NSNotificationCenter.defaultCenter addObserver:self
                                           selector:@selector(sceneDidEnterBackground:)
                                               name:UISceneDidEnterBackgroundNotification
                                             object:nil];
    [self _updateStyleFromPreferences:NO];
    
    if (UIDevice.currentDevice.userInterfaceIdiom == UIUserInterfaceIdiomPad) {
        [self.bar removeArrangedSubview:self.hideKeyboardButton];
        [self.hideKeyboardButton removeFromSuperview];
    }
    if (UIDevice.currentDevice.userInterfaceIdiom == UIUserInterfaceIdiomPhone) {
        self.barHeight.constant = 36;
    } else {
        self.barHeight.constant = 43;
    }
    
    // SF Symbols is cool
    if (@available(iOS 13, *)) {
        [self.infoButton setImage:[UIImage systemImageNamed:@"gear"] forState:UIControlStateNormal];
        [self.pasteButton setImage:[UIImage systemImageNamed:@"doc.on.clipboard"] forState:UIControlStateNormal];
        [self.hideKeyboardButton setImage:[UIImage systemImageNamed:@"keyboard.chevron.compact.down"] forState:UIControlStateNormal];
        
        [self.tabKey setTitle:nil forState:UIControlStateNormal];
        [self.tabKey setImage:[UIImage systemImageNamed:@"arrow.right.to.line.alt"] forState:UIControlStateNormal];
        [self.controlKey setTitle:nil forState:UIControlStateNormal];
        [self.controlKey setImage:[UIImage systemImageNamed:@"control"] forState:UIControlStateNormal];
        [self.escapeKey setTitle:nil forState:UIControlStateNormal];
        [self.escapeKey setImage:[UIImage systemImageNamed:@"escape"] forState:UIControlStateNormal];
    }
    
    [UserPreferences.shared observe:@[@"hideStatusBar"] options:0 owner:self usingBlock:^(typeof(self) self) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self setNeedsStatusBarAppearanceUpdate];
        });
    }];
    [UserPreferences.shared observe:@[@"colorScheme", @"theme", @"accent", @"hideExtraKeysWithExternalKeyboard"]
                            options:0 owner:self usingBlock:^(typeof(self) self) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self _updateStyleFromPreferences:YES];
        });
    }];
}

- (void)awakeFromNib {
    [super awakeFromNib];
#if !ISH_LINUX
    [NSNotificationCenter.defaultCenter addObserver:self
                                           selector:@selector(processExited:)
                                               name:ProcessExitedNotification
                                             object:nil];
#else
    [NSNotificationCenter.defaultCenter addObserver:self
                                           selector:@selector(kernelPanicked:)
                                               name:KernelPanicNotification
                                             object:nil];
#endif
}

- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    [self scheduleKeyboardRepairCheck];
    [self askAboutGuestKeys];
    // A start in full screen says once how to leave it.
    if (self.fullScreen && !self.fullScreenHintShownAtStart)
        [self showFullScreenHint:@"Full screen. Two-finger double tap to leave."];
    self.fullScreenHintShownAtStart = YES;
}

#pragma mark Sessions

static const NSUInteger kMaximumSessions = 9;

- (NSMutableArray<TerminalSession *> *)sessions {
    if (_sessions == nil) {
        _sessions = [NSMutableArray new];
        [TerminalSessionRegistry registerGroup:_sessions window:self.sceneSession.persistentIdentifier];
    }
    return _sessions;
}

- (void)setSceneSession:(UISceneSession *)sceneSession {
    _sceneSession = sceneSession;
    if (_sessions != nil)
        [TerminalSessionRegistry registerGroup:_sessions window:sceneSession.persistentIdentifier];
}

// The window's terminal went to another window: back to its own session.
- (void)terminalWasTaken {
    if (self.activeSession != nil && self.terminal != self.activeSession.terminal)
        self.terminal = self.activeSession.terminal;
}

- (Terminal *)sessionTerminal {
    return self.activeSession.terminal;
}

// Called when the window connects and when its last session ends.
- (void)startNewSession {
#if !ISH_LINUX
    // Without a file system nothing can start: viewDidLoad says why, and the
    // saved screens stay for the next launch.
    lock(&pids_lock);
    BOOL booted = pid_get_task(1) != NULL;
    unlock(&pids_lock);
    if ([AppDelegate bootError] < 0 && !booted)
        return;
#endif
    if ([self restoreSavedSessions])
        return;
    // A new Linux system shows its setup screen before the first session.
    if (linux_setup_needed()) {
        __weak TerminalViewController *weakSelf = self;
        linux_setup_present(self, ^{
            [weakSelf openSessionPreparing:nil];
        });
        return;
    }
    [self openSessionPreparing:nil];
}

- (TerminalSession *)openSessionPreparing:(void (^)(TerminalSession *session))prepare {
    TerminalSession *session = nil;
    int err = [self startSession:&session preparing:prepare];
    if (err < 0 && self.programNotRun && !self.startsPlainShell && [self plainShellCommand] != nil) {
        // Once, so that there is a way to repair it. The same user's shell.
        int launchError = err;
        BOOL hadCommand = self.pendingStartCommand != nil;
        self.startsPlainShell = YES;
        err = [self startSession:&session preparing:^(TerminalSession *started) {
            if (prepare)
                prepare(started);
            NSString *message = [NSString stringWithFormat:@"[The launch command could not be started (error %d), so this "
                                 "is a plain shell (/bin/sh).%@ " CHANGE_LAUNCH_COMMAND "]\r\n", launchError,
                                 hadCommand ? @" The command for this session was not run." : @""];
            NSData *utf8 = [message dataUsingEncoding:NSUTF8StringEncoding];
            [started.terminal sendOutput:utf8.bytes length:(int) utf8.length];
        }];
        self.startsPlainShell = NO;
    }
    if (err < 0) {
        NSLog(@"could not start session: %d", err);
        NSString *subtitle = [NSString stringWithFormat:@"error code %d", err];
        if (err == _E2BIG)
            subtitle = @"The launch command is too long: with its arguments it must fit in 4096 bytes. Shorten it in Settings.";
        else if (self.programNotRun)
            subtitle = [NSString stringWithFormat:@"The launch command could not be started (error code %d). " CHANGE_LAUNCH_COMMAND, err];
        [self showMessage:@"could not start session" subtitle:subtitle];
        return nil;
    }
    return session;
}

- (void)reconnectSessionFromTerminalUUID:(NSUUID *)uuid {
    NSMutableArray<TerminalSession *> *group = uuid ? [TerminalSessionRegistry groupContainingTerminalUUID:uuid] : nil;
    // The session on screen when the window last said so may have ended since.
    if (group.count == 0)
        group = [TerminalSessionRegistry groupForWindow:self.sceneSession.persistentIdentifier];
    if (group.count == 0) {
        [self startNewSession];
        return;
    }
    if (_sessions != nil && _sessions != group)
        [TerminalSessionRegistry unregisterGroup:_sessions];
    _sessions = group;
    [TerminalSessionRegistry registerGroup:group window:self.sceneSession.persistentIdentifier];
    for (TerminalSession *session in group)
        self.sessionCounter = MAX(self.sessionCounter, session.number);
    // Sessions that ended while there was no window for them.
    for (TerminalSession *session in [group copy]) {
        if (!session.ended)
            continue;
        [session.terminal destroy];
        [group removeObjectIdenticalTo:session];
        [NSFileManager.defaultManager removeItemAtURL:[self snapshotURLForSession:session] error:nil];
    }
    if (group.count == 0) {
        [self openSessionPreparing:nil];
        return;
    }
    TerminalSession *active = group.firstObject;
    for (TerminalSession *session in group) {
        if ([session.terminal.uuid isEqual:uuid])
            active = session;
    }
    [self activateSession:active];
}

- (NSUUID *)sessionTerminalUUID {
    return self.terminal.uuid;
}

- (void)activateSession:(TerminalSession *)session {
    // A console terminal picked with Command+Option+Shift stays on screen.
    BOOL showingSession = self.terminal == nil || self.terminal == _activeSession.terminal;
    _activeSession = session;
    if (showingSession)
        self.terminal = session.terminal;
    [self reloadSessionStrip];
}

- (TerminalSession *)sessionWithPid:(int)pid {
    for (TerminalSession *session in self.sessions) {
        if (session.pid == pid && !session.startFailed)
            return session;
    }
    return nil;
}

// Takes a session out of the window; the window always keeps one.
- (void)removeSession:(TerminalSession *)session {
    NSUInteger index = [self.sessions indexOfObjectIdenticalTo:session];
    if (index == NSNotFound)
        return;
    [self.sessions removeObjectAtIndex:index];
    [NSFileManager.defaultManager removeItemAtURL:[self snapshotURLForSession:session] error:nil];
    if (self.sessions.count == 0) {
        _activeSession = nil;
        self.composeSessionEnded = self.composeView.superview != nil;
        [self openSessionPreparing:nil];
        return;
    }
    if (session == self.activeSession) {
        self.composeSessionEnded = self.composeView.superview != nil;
        [self activateSession:self.sessions[index > 0 ? index - 1 : 0]];
    }
    else
        [self reloadSessionStrip];
}

// The environment of a session's first process. login keeps only TERM, so
// /etc/profile.d/termios-terminal.sh sets the others again for login shells.
- (NSArray<NSString *> *)sessionEnvironment {
    NSMutableArray<NSString *> *environment = [@[
        @"TERM=xterm-256color",
        @"COLORTERM=truecolor",
        @"TERM_PROGRAM=Termios",
        @"LANG=C.UTF-8",
    ] mutableCopy];
    NSString *version = [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"];
    if ([version isKindOfClass:NSString.class] && version.length > 0)
        [environment addObject:[@"TERM_PROGRAM_VERSION=" stringByAppendingString:version]];
    // The zone name needs the guest's tzdata package; without it the C
    // library falls back to UTC, as it would with no TZ.
    NSString *zone = NSTimeZone.localTimeZone.name;
    if (zone.length > 0 && [zone rangeOfCharacterFromSet:[NSCharacterSet characterSetWithCharactersInString:@" =\n"]].location == NSNotFound)
        [environment addObject:[@"TZ=" stringByAppendingString:zone]];
#if defined(GUEST_ARM64) && !ISH_LINUX
    [environment addObject:@"PYTHONMALLOC=malloc"];
#endif
    return environment;
}

#if !ISH_LINUX
// login keeps only TERM from the environment above, so values a login shell
// should still get go in a file that /etc/profile.d/termios-terminal.sh
// reads and deletes: /run/termios-session/session-<pid>, one NAME=value per
// line. The pid is login's: the shell has it too if login execs the shell,
// and is its child if login forks, so the profile looks for both.
// The directory is only used for this; /run/termios is where the session
// journal mounts its status files.
//
// The files are written by the session's first task, which is still root,
// and read by the login shell, which runs as the user the terminal logs in
// as. So the directory is root's with mode 1733, like /tmp but not listable:
// the user can reach and delete its own files and no one else's; each file
// is made new (never through a name that exists, which could be a link the
// user planted) and given to that user.
static int write_session_file(NSString *path, NSData *data, int uid, int gid) {
    generic_unlinkat(AT_PWD, path.fileSystemRepresentation);
    struct fd *fd = generic_open(path.fileSystemRepresentation, O_WRONLY_ | O_CREAT_ | O_EXCL_ | O_NOFOLLOW_, 0600);
    if (IS_ERR(fd))
        return (int) PTR_ERR(fd);
    fd->ops->write(fd, data.bytes, data.length);
    fd_close(fd);
    if (uid != 0) {
        generic_setattrat(AT_PWD, path.fileSystemRepresentation, make_attr(uid, (uid_t_) uid), false);
        generic_setattrat(AT_PWD, path.fileSystemRepresentation, make_attr(gid, (uid_t_) gid), false);
    }
    return 0;
}

- (void)writeSessionStartFileForPid:(int)pid {
    NSMutableString *contents = [NSMutableString new];
    for (NSString *variable in self.sessionEnvironment) {
        if ([variable hasPrefix:@"TZ="] || [variable hasPrefix:@"TERM_PROGRAM_VERSION="])
            [contents appendFormat:@"%@\n", variable];
    }
    NSString *directory = self.pendingStartDirectory;
    self.pendingStartDirectory = nil;
    if ([directory hasPrefix:@"/"] && directory.length < 4096 &&
        [directory rangeOfCharacterFromSet:NSCharacterSet.newlineCharacterSet].location == NSNotFound)
        [contents appendFormat:@"TERMIOS_START_DIR=%@\n", directory];
    NSString *command = self.pendingStartCommand;
    self.pendingStartCommand = nil;
    if (contents.length == 0 && command == nil)
        return;
    int uid = 0, gid = 0;
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP)
    NSString *home = nil;
    inbound_default_user(&uid, &gid, &home, NULL);
#endif
    generic_mkdirat(AT_PWD, "/run", 0755);
    generic_mkdirat(AT_PWD, "/run/termios-session", 01733);
    struct statbuf info;
    if (generic_statat(AT_PWD, "/run/termios-session", &info, false) < 0 || (info.mode & S_IFMT) != S_IFDIR)
        return;
    generic_setattrat(AT_PWD, "/run/termios-session", make_attr(uid, (uid_t_) 0), false);
    generic_setattrat(AT_PWD, "/run/termios-session", make_attr(mode, (mode_t_) 01733), false);
    // The command is data for the guest shell: it goes into a file of its
    // own, which the profile runs with sh and removes.
    if (command != nil) {
        NSString *commandPath = [NSString stringWithFormat:@"/run/termios-session/command-%d", pid];
        NSData *text = [[command stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
        if (write_session_file(commandPath, text, uid, gid) == 0)
            [contents appendFormat:@"TERMIOS_START_COMMAND=%@\n", commandPath];
    }
    NSString *path = [NSString stringWithFormat:@"/run/termios-session/session-%d", pid];
    write_session_file(path, [contents dataUsingEncoding:NSUTF8StringEncoding], uid, gid);
}
#endif

#if !ISH_LINUX
// The task that current still names on the main thread, for all windows: the
// one that started it can be gone when it exits, and current must not outlive
// it. Main thread only.
static int lastStartedPid;

// For a session that could not be started.
static void discard_current_task(void) {
    task_discard_unstarted(current);
    current = NULL;
}

static void remember_started_pid(int pid) {
    lastStartedPid = pid;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        [NSNotificationCenter.defaultCenter addObserverForName:ProcessExitedNotification object:nil queue:nil
                                                    usingBlock:^(NSNotification *notification) {
            if ([notification.userInfo[@"pid"] intValue] != lastStartedPid || lastStartedPid == 0)
                return;
            current = NULL; // it's been freed
            lastStartedPid = 0;
        }];
    });
}
#endif

- (int)startSession:(TerminalSession **)sessionOut preparing:(void (^)(TerminalSession *session))prepare {
    self.programNotRun = NO;
    BOOL plain = self.startsPlainShell && [self plainShellCommand] != nil;
    NSArray<NSString *> *command = plain ? [self plainShellCommand] : linux_setup_launch_command();
    if (command.count == 0) {
        NSLog(@"terminal session launch command is empty");
        return _EINVAL;
    }
    NSLog(@"starting terminal session with command: %@", [command componentsJoinedByString:@" "]);

#if !ISH_LINUX
    // Before anything is set up: a command that does not fit is refused, and
    // openSessionPreparing: says so.
    char argv[4096];
    if (![Terminal convertCommand:command toArgs:argv limitSize:sizeof(argv)]) {
        NSLog(@"terminal session launch command does not fit in %zu bytes", sizeof(argv));
        return _E2BIG;
    }
    int err = become_new_init_child();
    if (err < 0)
        return err;
    struct tty *tty;
    Terminal *terminal = [Terminal createPseudoTerminal:&tty];
    if (terminal == nil) {
        NSAssert(IS_ERR(tty), @"tty should be error");
        discard_current_task();
        return (int) PTR_ERR(tty);
    }
    [self setInitialWindowSizeForTerminal:terminal];
    NSString *stdioFile = [NSString stringWithFormat:@"/dev/pts/%d", tty->num];
    err = create_stdio(stdioFile.fileSystemRepresentation, TTY_PSEUDO_SLAVE_MAJOR, tty->num);
    // The session's standard streams hold the tty now, or nothing does.
    lock(&ttys_lock);
    tty_release(tty);
    unlock(&ttys_lock);
    if (err < 0) {
        discard_current_task();
        return err;
    }
    // The user Set Up asked for, for login-as to create.
    if (!plain)
        linux_setup_write_request();

    // NUL-separated, ending with an empty string.
    NSMutableData *envp = [NSMutableData new];
    for (NSString *variable in self.sessionEnvironment) {
        const char *bytes = variable.UTF8String;
        [envp appendBytes:bytes length:strlen(bytes) + 1];
    }
    [envp appendBytes:"" length:1];
    err = do_execve(command[0].UTF8String, command.count, argv, envp.bytes);
    if (err < 0) {
        self.programNotRun = YES;
        discard_current_task();
        return err;
    }
    int pid = current->pid;
    // Only a login shell reads and removes that file.
    if (!plain)
        [self writeSessionStartFileForPid:pid];
    TerminalSession *session = [[TerminalSession alloc] initWithTerminal:terminal pid:pid number:++self.sessionCounter];
    session.plainShell = plain;
    if (prepare)
        prepare(session);
    [self.sessions addObject:session];
    [self activateSession:session];
    NSLog(@"started terminal session pid %d on %@", pid, stdioFile);
    err = task_start(current);
    if (err < 0) {
        discard_current_task();
        [self.sessions removeObjectIdenticalTo:session];
        if (self.activeSession == session)
            _activeSession = self.sessions.lastObject;
        [self reloadSessionStrip];
        return err;
    }
    remember_started_pid(pid);
#else
    const char *argv_arr[command.count + 1];
    for (NSUInteger i = 0; i < command.count; i++)
        argv_arr[i] = command[i].UTF8String;
    argv_arr[command.count] = NULL;
    NSArray<NSString *> *environment = self.sessionEnvironment;
    const char *envp_arr[environment.count + 1];
    for (NSUInteger i = 0; i < environment.count; i++)
        envp_arr[i] = environment[i].UTF8String;
    envp_arr[environment.count] = NULL;
    const char *const *argv = argv_arr;
    const char *const *envp = envp_arr;
    __block Terminal *terminal = nil;
    __block int sessionPid = 0;
    __block int err = 1;
    sync_do_in_workqueue(^(void (^done)(void)) {
        linux_start_session(argv[0], argv, envp, ^(int retval, int pid, nsobj_t term) {
            err = retval;
            if (term)
                terminal = CFBridgingRelease(term);
            sessionPid = pid;
            done();
        });
    });
    NSAssert(err <= 0, @"session start did not finish??");
    if (err < 0)
        return err;
    TerminalSession *session = [[TerminalSession alloc] initWithTerminal:terminal pid:sessionPid number:++self.sessionCounter];
    if (prepare)
        prepare(session);
    [self.sessions addObject:session];
    [self activateSession:session];
    NSLog(@"started terminal session pid %d", sessionPid);
#endif
    if (sessionOut)
        *sessionOut = session;
    return 0;
}

#pragma mark Session switching

- (void)installSessionStrip {
    TerminalSessionStrip *strip = self.sessionStrip = [TerminalSessionStrip new];
    strip.delegate = self;
    strip.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:strip];
    // The terminal's top moves from the safe area to below the strip, which
    // has no height while there is one session.
    for (NSLayoutConstraint *constraint in [self.view.constraints copy]) {
        if ((constraint.firstItem == self.termView && constraint.firstAttribute == NSLayoutAttributeTop) ||
            (constraint.secondItem == self.termView && constraint.secondAttribute == NSLayoutAttributeTop))
            constraint.active = NO;
    }
    self.sessionStripHeight = [strip.heightAnchor constraintEqualToConstant:0];
    [NSLayoutConstraint activateConstraints:@[
        [strip.topAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.topAnchor],
        [strip.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor],
        [strip.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor],
        [self.termView.topAnchor constraintEqualToAnchor:strip.bottomAnchor],
        self.sessionStripHeight,
    ]];
    [self reloadSessionStrip];
}

- (void)reloadSessionStrip {
    if (!self.isViewLoaded)
        return;
    BOOL several = self.sessions.count > 1;
    // Taller with larger text sizes, within reason.
    CGFloat height = MIN(48, [[UIFontMetrics metricsForTextStyle:UIFontTextStyleFootnote] scaledValueForValue:32]);
    self.sessionStripHeight.constant = several ? height : 0;
    self.sessionStrip.hidden = !several;
    [self.sessionStrip showSessions:self.sessions active:self.activeSession];
    self.view.window.windowScene.title = self.sessions.count > 0 ? self.activeSession.displayTitle : nil;
}

- (void)selectSession:(TerminalSession *)session {
    [self showSession:session];
    [self.termView becomeFirstResponder];
}

- (void)showSession:(TerminalSession *)session {
    if ([self.sessions indexOfObjectIdenticalTo:session] == NSNotFound)
        return;
    self.composeSessionEnded = NO;
    _activeSession = nil; // show it even if a console terminal was on screen
    session.attentionReason = nil;
    self.terminal = session.terminal;
    [self activateSession:session];
}

// The setup screen of a new Linux system is up: the first session opens when
// it is done, as the user it makes. One opened behind it would run as root.
- (BOOL)waitsForSetup {
    return self.sessions.count == 0 && linux_setup_needed();
}

- (BOOL)openSessionRunningCommand:(NSString *)command inDirectory:(NSString *)directory {
    if (self.sessions.count >= kMaximumSessions || self.waitsForSetup)
        return NO;
    self.pendingStartDirectory = directory;
    self.pendingStartCommand = command;
    TerminalSession *session = [self openSessionPreparing:nil];
    self.pendingStartDirectory = nil;
    self.pendingStartCommand = nil;
    if (session == nil)
        return NO;
    [self selectSession:session];
    return YES;
}

// A new session in the directory the active session's shell last reported.
- (void)addSessionHere {
    self.pendingStartDirectory = self.activeSession.terminal.workingDirectory;
    [self addSession];
    self.pendingStartDirectory = nil;
}

- (void)newSessionHereCommand:(UIKeyCommand *)command {
    [self addSessionHere];
}

- (void)addSession {
    if (self.waitsForSetup)
        return;
    if (self.sessions.count >= kMaximumSessions) {
        [self showMessage:@"Too many sessions" subtitle:[NSString stringWithFormat:@"Close one first; a window holds up to %lu.", (unsigned long) kMaximumSessions]];
        return;
    }
    [self openSessionPreparing:nil];
    [self.termView becomeFirstResponder];
}

- (void)closeSession:(TerminalSession *)session {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:[NSString stringWithFormat:@"Close %@?", session.displayTitle]
                                                                   message:@"Programs running in this session will be stopped."
                                                            preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    [alert addAction:[UIAlertAction actionWithTitle:@"Close" style:UIAlertActionStyleDestructive handler:^(UIAlertAction *action) {
        // Hanging up the tty ends the shell; the exit is then ignored here.
        [session.terminal destroy];
        [self removeSession:session];
        [self.termView becomeFirstResponder];
    }]];
    [self presentViewController:alert animated:YES completion:nil];
}

// For the sessions screen (SessionsDashboard.m), which asks first itself.
- (NSArray<TerminalSession *> *)currentSessions {
    return [self.sessions copy];
}

- (TerminalSession *)currentActiveSession {
    return self.activeSession;
}

- (void)closeSessionWithoutAsking:(TerminalSession *)session {
    [session.terminal destroy];
    [self removeSession:session];
}

- (void)renameSession:(TerminalSession *)session {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Rename Session"
                                                                   message:@"Leave empty to use the program's title."
                                                            preferredStyle:UIAlertControllerStyleAlert];
    [alert addTextFieldWithConfigurationHandler:^(UITextField *field) {
        field.text = session.customTitle;
        field.placeholder = session.displayTitle;
        field.clearButtonMode = UITextFieldViewModeWhileEditing;
    }];
    __weak UIAlertController *weakAlert = alert;
    [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    [alert addAction:[UIAlertAction actionWithTitle:@"Rename" style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
        NSString *title = [weakAlert.textFields.firstObject.text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
        session.customTitle = title.length > 0 ? [title substringToIndex:MIN(title.length, (NSUInteger) 60)] : nil;
        [self reloadSessionStrip];
    }]];
    [self presentViewController:alert animated:YES completion:nil];
}

- (void)showSessionList {
    TerminalSessionListViewController *list = [[TerminalSessionListViewController alloc] initWithSessions:self.sessions
                                                                                                  active:self.activeSession
                                                                                                delegate:self];
    UINavigationController *navigation = [[UINavigationController alloc] initWithRootViewController:list];
    navigation.modalPresentationStyle = UIModalPresentationPageSheet;
    if (@available(iOS 15.0, *))
        navigation.sheetPresentationController.detents = @[UISheetPresentationControllerDetent.mediumDetent,
                                                            UISheetPresentationControllerDetent.largeDetent];
    [self presentViewController:navigation animated:YES completion:nil];
}

- (void)showKeptProgramNamed:(NSString *)name {
    // Whatever is already shown (a permission prompt, Settings) stays: a
    // link must not close it.
    if (self.presentedViewController != nil || !self.isViewLoaded)
        return;
    TerminalSessionListViewController *list =
        [[TerminalSessionListViewController alloc] initWithSessions:self.sessions active:self.activeSession delegate:self];
    SessionsDashboardViewController *dashboard = [[SessionsDashboardViewController alloc] initWithDelegate:self];
    dashboard.highlightKept = name;
    UINavigationController *navigation = [[UINavigationController alloc] initWithRootViewController:list];
    [navigation pushViewController:dashboard animated:NO];
    navigation.modalPresentationStyle = UIModalPresentationPageSheet;
    [self presentViewController:navigation animated:YES completion:nil];
}

- (TerminalSession *)sessionForTerminal:(Terminal *)terminal {
    for (TerminalSession *session in self.sessions) {
        if (session.terminal == terminal)
            return session;
    }
    return nil;
}

// Titles and progress change often; redraw the tabs once per turn.
- (void)terminalDidChange:(NSNotification *)notification {
    if ([self sessionForTerminal:notification.object] == nil || self.sessionStripReloadPending)
        return;
    self.sessionStripReloadPending = YES;
    dispatch_async(dispatch_get_main_queue(), ^{
        self.sessionStripReloadPending = NO;
        [self reloadSessionStrip];
    });
}

// Notifications from programs show only when their session is not on
// screen: another session is, or the app is in the background.
- (BOOL)sessionIsOnScreen:(TerminalSession *)session {
    return self.terminal == session.terminal && self.view.window.windowScene != nil &&
        self.view.window.windowScene.activationState == UISceneActivationStateForegroundActive;
}

- (void)terminalRequestedNotification:(NSNotification *)notification {
    TerminalSession *session = [self sessionForTerminal:notification.object];
    if (session == nil || [self sessionIsOnScreen:session])
        return;
    [self markSession:session needsAttention:@"posted a notification"];
    NSString *title = notification.userInfo[@"title"];
    TerminalPostGuestNotification(title.length > 0 ? title : session.displayTitle, notification.userInfo[@"body"]);
}

// A bell from a session that is not on screen marks it, and with the
// setting on posts a notification, at most one per session every 30 s.
- (void)terminalRangBell:(NSNotification *)notification {
    TerminalSession *session = [self sessionForTerminal:notification.object];
    if (session == nil)
        return;
    if ([self sessionIsOnScreen:session]) {
        // A program can ring the bell in a loop: two taps a second at most.
        static NSDate *lastTap;
        NSDate *now = NSDate.date;
        if (![NSUserDefaults.standardUserDefaults boolForKey:TerminalBellHapticKey] ||
                (lastTap != nil && [now timeIntervalSinceDate:lastTap] < 0.5))
            return;
        lastTap = now;
        [[[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleLight] impactOccurred];
        return;
    }
    [self markSession:session needsAttention:@"rang the bell"];
    if (![NSUserDefaults.standardUserDefaults boolForKey:TerminalBellNotificationsKey])
        return;
    NSDate *now = NSDate.date;
    if (session.lastBellNotification != nil && [now timeIntervalSinceDate:session.lastBellNotification] < 30)
        return;
    session.lastBellNotification = now;
    TerminalPostGuestNotification(session.displayTitle, @"Rang the bell");
}

- (void)markSession:(TerminalSession *)session needsAttention:(NSString *)reason {
    if ([session.attentionReason isEqualToString:reason])
        return;
    session.attentionReason = reason;
    [self reloadSessionStrip];
}

- (void)findCommand:(UIKeyCommand *)command {
    [self.termView showFindBar];
}

- (void)findNextCommand:(UIKeyCommand *)command {
    [self.termView findNext:YES];
}

- (void)findPreviousCommand:(UIKeyCommand *)command {
    [self.termView findNext:NO];
}

- (void)previousPromptCommand:(UIKeyCommand *)command {
    [self.terminal jumpToPrompt:-1];
}

- (void)nextPromptCommand:(UIKeyCommand *)command {
    [self.terminal jumpToPrompt:1];
}

- (void)copyLastOutputCommand:(UIKeyCommand *)command {
    [self.terminal lastCommandOutputSelecting:NO completion:^(NSString *output) {
        if (output.length > 0)
            UIPasteboard.generalPasteboard.string = output;
    }];
}

- (void)newSessionCommand:(UIKeyCommand *)command {
    [self addSession];
}

- (void)closeSessionCommand:(UIKeyCommand *)command {
    if (self.activeSession != nil)
        [self closeSession:self.activeSession];
}

- (void)selectSessionCommand:(UIKeyCommand *)command {
    NSInteger number = command.input.integerValue;
    if (number >= 1 && (NSUInteger) number <= self.sessions.count)
        [self selectSession:self.sessions[(NSUInteger) number - 1]];
}

- (void)nextSessionCommand:(UIKeyCommand *)command {
    [self selectSessionAtOffset:1];
}

- (void)previousSessionCommand:(UIKeyCommand *)command {
    [self selectSessionAtOffset:-1];
}

- (void)selectSessionAtOffset:(NSInteger)offset {
    NSInteger count = (NSInteger) self.sessions.count;
    NSInteger index = (NSInteger) [self.sessions indexOfObjectIdenticalTo:self.activeSession];
    if (count < 2 || index == NSNotFound)
        return;
    [self selectSession:self.sessions[(NSUInteger) (((index + offset) % count + count) % count)]];
}

#pragma mark Swiping between sessions

// A permission prompt says which tab it came from: the tab stays while one
// is showing, also at the end of a swipe that had begun.
static BOOL permissionPromptShowing(void) {
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
    return guest_consent_showing();
#else
    return NO;
#endif
}

- (void)installSessionSwipe {
    UIPanGestureRecognizer *swipe = self.sessionSwipeRecognizer =
        [[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(sessionSwiped:)];
    swipe.maximumNumberOfTouches = 1;
    swipe.delegate = self;
    [self.termView addGestureRecognizer:swipe];
}

// The session beside the active one, in the order of the tabs; nil at the
// ends of the strip.
- (TerminalSession *)sessionBesideActive:(NSInteger)offset {
    NSUInteger index = [self.sessions indexOfObjectIdenticalTo:self.activeSession];
    if (index == NSNotFound)
        return nil;
    NSInteger beside = (NSInteger) index + offset;
    return beside >= 0 && beside < (NSInteger) self.sessions.count ? self.sessions[(NSUInteger) beside] : nil;
}

- (BOOL)gestureRecognizer:(UIGestureRecognizer *)gestureRecognizer shouldReceiveTouch:(UITouch *)touch {
    if (gestureRecognizer != self.sessionSwipeRecognizer)
        return YES;
    if (![self.termView touchIsOnTerminal:touch])
        return NO;
    if (gestureRecognizer.numberOfTouches == 0)
        self.sessionSwipeStart = [touch locationInView:self.view];
    return YES;
}

- (BOOL)gestureRecognizerShouldBegin:(UIGestureRecognizer *)gestureRecognizer {
    if (gestureRecognizer != self.sessionSwipeRecognizer)
        return YES;
    CGPoint moved = [self.sessionSwipeRecognizer translationInView:self.termView];
    return (self.sessions.count > 1 || moved.x < 0) && !permissionPromptShowing() && fabs(moved.x) > 1.5 * fabs(moved.y);
}

// Scrolling waits the few points it takes to tell the two apart.
- (BOOL)gestureRecognizer:(UIGestureRecognizer *)gestureRecognizer
        shouldBeRequiredToFailByGestureRecognizer:(UIGestureRecognizer *)other {
    return gestureRecognizer == self.sessionSwipeRecognizer && [other isKindOfClass:UIPanGestureRecognizer.class] &&
        [other.view isDescendantOfView:self.termView];
}

- (void)sessionSwiped:(UIPanGestureRecognizer *)swipe {
    TerminalView *view = self.termView;
    CGFloat width = view.bounds.size.width;
    CGFloat moved = [swipe translationInView:self.view].x;
    // A swipe recognized late, while the web view is busy, has a translation
    // shorter than the finger's way.
    if (swipe.state == UIGestureRecognizerStateEnded)
        moved = [swipe locationInView:self.view].x - self.sessionSwipeStart.x;
    // Moving left brings in the session to the right.
    NSInteger offset = moved < 0 ? 1 : -1;
    TerminalSession *beside = [self sessionBesideActive:offset];
    // Past the last session is a new one.
    BOOL opens = beside == nil && offset > 0 && self.sessions.count < kMaximumSessions;
    BOOL slides = !UIAccessibilityIsReduceMotionEnabled();
    switch (swipe.state) {
        case UIGestureRecognizerStateBegan:
            [view.layer removeAllAnimations];
        case UIGestureRecognizerStateChanged:
            if (slides)
                view.transform = CGAffineTransformMakeTranslation(beside != nil || opens ? moved : moved / 4, 0);
            return;
        case UIGestureRecognizerStateEnded: {
            CGFloat velocity = [swipe velocityInView:self.view].x;
            BOOL onward = velocity * moved >= 0;
            // A new session takes more than a flick.
            BOOL far = !opens || fabs(moved) > width * 0.2;
            if ((beside != nil || opens) && far && !permissionPromptShowing() && ((fabs(velocity) > 400 && onward) || (fabs(moved) > width * 0.35 && (onward || fabs(velocity) < 400))))
                break;
        }
        default:
            [UIView animateWithDuration:0.2 delay:0 options:UIViewAnimationOptionAllowUserInteraction | UIViewAnimationOptionCurveEaseOut animations:^{
                view.transform = CGAffineTransformIdentity;
            } completion:nil];
            return;
    }

    // Swiping with the keyboard hidden leaves it hidden.
    UIView *leaving = slides ? [view snapshotViewAfterScreenUpdates:NO] : nil;
    if (leaving != nil) {
        leaving.bounds = view.bounds;
        leaving.center = view.center;
        leaving.transform = view.transform;
        leaving.userInteractionEnabled = NO;
        [self.view insertSubview:leaving aboveSubview:view];
    }
    if (opens)
        beside = [self openSessionPreparing:nil];
    else
        [self showSession:beside];
    if (beside == nil) {
        [leaving removeFromSuperview];
        view.transform = CGAffineTransformIdentity;
        return;
    }
    if (!slides)
        return;
    CGFloat side = offset > 0 ? width : -width;
    view.transform = CGAffineTransformMakeTranslation(view.transform.tx + side, 0);
    [UIView animateWithDuration:0.22 delay:0 options:UIViewAnimationOptionAllowUserInteraction | UIViewAnimationOptionCurveEaseOut animations:^{
        view.transform = CGAffineTransformIdentity;
        leaving.transform = CGAffineTransformMakeTranslation(-side, 0);
    } completion:^(BOOL finished) {
        [leaving removeFromSuperview];
    }];
}

#pragma mark Screen restore

// Guest programs cannot outlive the app, but what was on screen can: each
// session's screen and recent scrollback, and the list of sessions with
// their titles, are saved when the window goes to the background, and the
// sessions are opened again with their screens, under a note, at the next
// launch.
static const int kSnapshotScrollback = 2000;
static const NSUInteger kSnapshotLimit = 4 * 1024 * 1024;

- (NSURL *)snapshotDirectory {
    return [TerminalViewController snapshotDirectoryForWindow:self.sceneSession.persistentIdentifier ?: @"default"];
}

+ (void)removeSavedScreensForWindow:(NSString *)identifier {
    NSURL *directory = identifier.length > 0 ? [self snapshotDirectoryForWindow:identifier] : nil;
    // Never the folder that holds the screens of all windows.
    if (directory != nil && ![directory.lastPathComponent isEqualToString:@"terminal-snapshots"])
        [NSFileManager.defaultManager removeItemAtURL:directory error:nil];
}

+ (NSURL *)snapshotDirectoryForWindow:(NSString *)identifier {
    NSCharacterSet *allowed = [NSCharacterSet characterSetWithCharactersInString:
                               @"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"];
    identifier = [[identifier componentsSeparatedByCharactersInSet:allowed.invertedSet] componentsJoinedByString:@""];
    NSURL *support = [NSFileManager.defaultManager URLForDirectory:NSApplicationSupportDirectory inDomain:NSUserDomainMask
                                                 appropriateForURL:nil create:YES error:nil];
    return [[support URLByAppendingPathComponent:@"terminal-snapshots" isDirectory:YES]
            URLByAppendingPathComponent:identifier isDirectory:YES];
}

- (NSURL *)snapshotURLForSession:(TerminalSession *)session {
    return [self.snapshotDirectory URLByAppendingPathComponent:[session.identifier stringByAppendingPathExtension:@"txt"]];
}

// Off unless the user turns it on: it writes screen contents to storage.
static BOOL restoreScreensEnabled(void) {
    return [NSUserDefaults.standardUserDefaults boolForKey:TerminalRestoreScreensKey];
}

static NSString *const kSessionsWereRunningKey = @"Terminal Sessions Running";
static NSString *const kRestoreHintDismissedKey = @"Restore Hint Dismissed";

// Whether the previous run ended without the app being told it would
// terminate (a kill or crash), read once per launch. The session journal
// knows best: when it has set TerminalPreviousRunEndDescription, a
// description means an unclean end and nil a clean one (or no record).
// Without it, a flag set while sessions run and cleared when the app is told
// it terminates stands in.
static BOOL previousRunEndedUncleanly(void) {
    static BOOL unclean;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        BOOL flag = [NSUserDefaults.standardUserDefaults boolForKey:kSessionsWereRunningKey];
        if (TerminalPreviousRunEndDescription != nil)
            unclean = TerminalPreviousRunEndDescription().length > 0;
        else
            unclean = flag;
        [NSUserDefaults.standardUserDefaults setBool:YES forKey:kSessionsWereRunningKey];
        [NSNotificationCenter.defaultCenter addObserverForName:UIApplicationWillTerminateNotification object:nil queue:nil
                                                    usingBlock:^(NSNotification *notification) {
            [NSUserDefaults.standardUserDefaults setBool:NO forKey:kSessionsWereRunningKey];
        }];
    });
    return unclean;
}

// After an unclean end with restore off: one line saying restore exists and
// where to turn it on, until the user closes it or turns restore on.
- (void)showRestoreHintIfNeeded {
    if (!previousRunEndedUncleanly() || restoreScreensEnabled() ||
        [NSUserDefaults.standardUserDefaults boolForKey:kRestoreHintDismissedKey] || self.restoreHint != nil || !self.isViewLoaded)
        return;
    UIView *hint = self.restoreHint = [UIView new];
    hint.translatesAutoresizingMaskIntoConstraints = NO;
    hint.backgroundColor = UIColor.secondarySystemBackgroundColor;
    UILabel *label = [UILabel new];
    label.text = @"Screens from the last run were not kept. Settings › Terminal › Restore Screens can keep them.";
    label.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
    label.adjustsFontForContentSizeCategory = YES;
    label.numberOfLines = 0;
    label.textColor = UIColor.labelColor;
    UIButton *open = [UIButton buttonWithType:UIButtonTypeSystem];
    [open setTitle:@"Settings" forState:UIControlStateNormal];
    open.titleLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
    open.titleLabel.adjustsFontForContentSizeCategory = YES;
    [open addTarget:self action:@selector(openTerminalSettings:) forControlEvents:UIControlEventPrimaryActionTriggered];
    UIButton *close = [UIButton buttonWithType:UIButtonTypeSystem];
    [close setImage:[UIImage systemImageNamed:@"xmark"] forState:UIControlStateNormal];
    close.accessibilityLabel = @"Dismiss";
    [close addTarget:self action:@selector(dismissRestoreHint:) forControlEvents:UIControlEventPrimaryActionTriggered];
    [open setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
    [close setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
    [close.widthAnchor constraintGreaterThanOrEqualToConstant:44].active = YES;
    UIStackView *row = [[UIStackView alloc] initWithArrangedSubviews:@[label, open, close]];
    row.spacing = 8;
    row.alignment = UIStackViewAlignmentCenter;
    row.translatesAutoresizingMaskIntoConstraints = NO;
    [hint addSubview:row];
    [self.view addSubview:hint];
    [NSLayoutConstraint activateConstraints:@[
        [row.leadingAnchor constraintEqualToAnchor:hint.safeAreaLayoutGuide.leadingAnchor constant:12],
        [row.trailingAnchor constraintEqualToAnchor:hint.safeAreaLayoutGuide.trailingAnchor constant:-4],
        [row.topAnchor constraintEqualToAnchor:hint.topAnchor constant:6],
        [row.bottomAnchor constraintEqualToAnchor:hint.bottomAnchor constant:-6],
        [hint.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor],
        [hint.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor],
        [hint.topAnchor constraintEqualToAnchor:self.termView.topAnchor],
    ]];
    UIAccessibilityPostNotification(UIAccessibilityLayoutChangedNotification, label);
}

- (void)dismissRestoreHint:(id)sender {
    [NSUserDefaults.standardUserDefaults setBool:YES forKey:kRestoreHintDismissedKey];
    [self.restoreHint removeFromSuperview];
    self.restoreHint = nil;
}

- (void)openTerminalSettings:(id)sender {
    [self.restoreHint removeFromSuperview];
    self.restoreHint = nil;
    UINavigationController *navigation = [[UINavigationController alloc] initWithRootViewController:[TerminalSettingsViewController new]];
    navigation.topViewController.navigationItem.leftBarButtonItem =
        [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemDone target:self action:@selector(dismissKeyEditor:)];
    [self presentViewController:navigation animated:YES completion:nil];
    [self.termView resignFirstResponder];
}

- (void)sceneDidEnterBackground:(NSNotification *)notification {
    if (notification.object != self.view.window.windowScene)
        return;
    [self saveSessionsChangedOnly:NO];
}

// While the app is in use, screens that changed are saved every 30 seconds,
// so a crash or a kill without a background step loses little.
- (void)startPeriodicSaves {
    __weak TerminalViewController *weakSelf = self;
    self.saveTimer = [NSTimer scheduledTimerWithTimeInterval:30 repeats:YES block:^(NSTimer *timer) {
        TerminalViewController *strongSelf = weakSelf;
        if (strongSelf == nil) {
            [timer invalidate];
            return;
        }
        if (restoreScreensEnabled() &&
            strongSelf.view.window.windowScene.activationState == UISceneActivationStateForegroundActive)
            [strongSelf saveSessionsChangedOnly:YES];
    }];
    self.saveTimer.tolerance = 10;
}

- (void)saveSessionsChangedOnly:(BOOL)changedOnly {
    if (self.sessions.count == 0)
        return;
    NSURL *directory = self.snapshotDirectory;
    if (!restoreScreensEnabled()) {
        [NSFileManager.defaultManager removeItemAtURL:directory error:nil];
        return;
    }
    NSDataWritingOptions options = [self writeSessionIndex];
    UIApplication *application = UIApplication.sharedApplication;
    __block UIBackgroundTaskIdentifier task = [application beginBackgroundTaskWithName:@"Save terminal screens" expirationHandler:^{
        [application endBackgroundTask:task];
        task = UIBackgroundTaskInvalid;
    }];
    NSMutableArray<TerminalSession *> *changed = [NSMutableArray new];
    for (TerminalSession *session in self.sessions) {
        if (!changedOnly || session.terminal.outputCount != session.savedOutputCount)
            [changed addObject:session];
    }
    if (changed.count == 0) {
        [application endBackgroundTask:task];
        return;
    }
    __block NSUInteger remaining = changed.count;
    for (TerminalSession *session in changed) {
        NSURL *url = [self snapshotURLForSession:session];
        NSUInteger outputCount = session.terminal.outputCount;
        [session.terminal serializeWithScrollback:kSnapshotScrollback completion:^(NSString *snapshot) {
            // Saved only once it is written: a page that is still loading has
            // no screen, and one over the limit or a failed write leaves an
            // older screen in the file. Next time tries again.
            NSData *data = [snapshot dataUsingEncoding:NSUTF8StringEncoding];
            if ((snapshot != nil && data.length == 0) || (data.length > 0 && data.length <= kSnapshotLimit &&
                    [data writeToURL:url options:options error:nil]))
                session.savedOutputCount = outputCount;
            if (--remaining == 0 && task != UIBackgroundTaskInvalid) {
                [application endBackgroundTask:task];
                task = UIBackgroundTaskInvalid;
            }
        }];
    }
}

// The list of this window's sessions, which names their saved screens.
// Returns the options to write those with.
- (NSDataWritingOptions)writeSessionIndex {
    NSURL *directory = self.snapshotDirectory;
    [NSFileManager.defaultManager createDirectoryAtURL:directory withIntermediateDirectories:YES attributes:nil error:nil];
    NSMutableArray *entries = [NSMutableArray new];
    for (TerminalSession *session in self.sessions) {
        NSMutableDictionary *entry = [@{@"id": session.identifier, @"title": session.displayTitle} mutableCopy];
        if (session.customTitle != nil)
            entry[@"custom"] = @YES;
        NSString *working = session.terminal.workingDirectory;
        entry[@"cwd"] = working.length > 0 ? working : session.restoredDirectory;
        [entries addObject:entry];
    }
    NSDictionary *index = @{@"version": @1, @"active": self.activeSession.identifier ?: @"", @"sessions": entries};
    NSData *indexData = [NSJSONSerialization dataWithJSONObject:index options:0 error:nil];
    // Screen contents: readable only while the phone is unlocked, and kept
    // out of backups.
    NSDataWritingOptions options = NSDataWritingAtomic | NSDataWritingFileProtectionComplete;
    [directory setResourceValue:@YES forKey:NSURLIsExcludedFromBackupKey error:nil];
    [indexData writeToURL:[directory URLByAppendingPathComponent:@"index.json"] options:options error:nil];
    return options;
}

// Opens the sessions saved by the previous run of this window, once per
// launch. Returns NO if there were none.
- (BOOL)restoreSavedSessions {
    static NSMutableSet<NSString *> *restored;
    if (restored == nil)
        restored = [NSMutableSet new];
    NSURL *directory = self.snapshotDirectory;
    if (directory == nil || [restored containsObject:directory.path])
        return NO;
    [restored addObject:directory.path];
    previousRunEndedUncleanly();
    if (!restoreScreensEnabled()) {
        [NSFileManager.defaultManager removeItemAtURL:directory error:nil];
        [NSFileManager.defaultManager removeItemAtURL:[directory URLByAppendingPathExtension:@"txt"] error:nil];
        return NO;
    }

    NSData *indexData = [NSData dataWithContentsOfURL:[directory URLByAppendingPathComponent:@"index.json"]];
    NSDictionary *index = indexData ? [NSJSONSerialization JSONObjectWithData:indexData options:0 error:nil] : nil;
    NSArray *entries = [index isKindOfClass:NSDictionary.class] && [index[@"sessions"] isKindOfClass:NSArray.class] ? index[@"sessions"] : nil;
    // Round 2 kept one screen per window in <window>.txt.
    NSURL *legacy = [directory URLByAppendingPathExtension:@"txt"];
    if (entries.count == 0 && [NSFileManager.defaultManager fileExistsAtPath:legacy.path]) {
        [NSFileManager.defaultManager createDirectoryAtURL:directory withIntermediateDirectories:YES attributes:nil error:nil];
        [NSFileManager.defaultManager moveItemAtURL:legacy toURL:[directory URLByAppendingPathComponent:@"legacy.txt"] error:nil];
        entries = @[@{@"id": @"legacy"}];
    }
    if (entries.count == 0)
        return NO;

    NSString *ending = TerminalPreviousRunEndDescription ? TerminalPreviousRunEndDescription() : nil;
    TerminalSession *active = nil;
    NSMutableSet<NSString *> *kept = [NSMutableSet setWithObject:@"index.json"];
    for (id entry in [entries subarrayWithRange:NSMakeRange(0, MIN(entries.count, kMaximumSessions))]) {
        if (![entry isKindOfClass:NSDictionary.class] || ![entry[@"id"] isKindOfClass:NSString.class])
            continue;
        NSString *identifier = [[entry[@"id"] componentsSeparatedByCharactersInSet:
                                 [NSCharacterSet characterSetWithCharactersInString:@"/."]] componentsJoinedByString:@""];
        NSURL *url = [directory URLByAppendingPathComponent:[identifier stringByAppendingPathExtension:@"txt"]];
        NSDictionary *attributes = [NSFileManager.defaultManager attributesOfItemAtPath:url.path error:nil];
        NSData *data = attributes != nil && attributes.fileSize <= kSnapshotLimit ? [NSData dataWithContentsOfURL:url] : nil;
        NSString *snapshot = data ? [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] : nil;
        NSString *title = [entry[@"title"] isKindOfClass:NSString.class] ? entry[@"title"] : nil;
        BOOL custom = [entry[@"custom"] boolValue];
        NSString *saved = [NSDateFormatter localizedStringFromDate:attributes.fileModificationDate ?: NSDate.date
                                                         dateStyle:NSDateFormatterShortStyle
                                                         timeStyle:NSDateFormatterShortStyle];
        NSString *note = ending.length > 0 ?
            [NSString stringWithFormat:@"Previous session ended: %@. Screen saved %@; its programs are no longer running", ending, saved] :
            [NSString stringWithFormat:@"Previous session ended. Screen saved %@; its programs are no longer running", saved];
        // Back in the directory it was in, if that still exists (the login
        // profile checks).
        self.pendingStartDirectory = [entry[@"cwd"] isKindOfClass:NSString.class] ? entry[@"cwd"] : nil;
        TerminalSession *session = [self openSessionPreparing:^(TerminalSession *opened) {
            if (custom)
                opened.customTitle = title;
            else
                opened.restoredTitle = title;
            if (snapshot.length > 0)
                [opened.terminal restoreSnapshot:snapshot note:note];
        }];
        self.pendingStartDirectory = nil;
        if (session == nil)
            continue;
        session.restoredDirectory = [entry[@"cwd"] isKindOfClass:NSString.class] ? entry[@"cwd"] : nil;
        // The saved screen stays, as this session's, until its next save: the
        // app can be ended again before that.
        if (snapshot.length > 0 && [NSFileManager.defaultManager moveItemAtURL:url
                toURL:[self snapshotURLForSession:session] error:nil])
            [kept addObject:[self snapshotURLForSession:session].lastPathComponent];
        if ([entry[@"id"] isEqual:index[@"active"]])
            active = session;
    }
    if (active != nil)
        [self activateSession:active];
    if (self.sessions.count > 0)
        [self writeSessionIndex];
    for (NSString *name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:directory.path error:nil]) {
        if (![kept containsObject:name])
            [NSFileManager.defaultManager removeItemAtURL:[directory URLByAppendingPathComponent:name] error:nil];
    }
    return self.sessions.count > 0;
}

// The web view reports the real size once it has loaded; until then the
// guest gets an estimate from the view, or the window, and the font.
- (void)setInitialWindowSizeForTerminal:(Terminal *)terminal {
    CGSize size = CGSizeZero;
    if (self.isViewLoaded && self.view.window != nil) {
        [self.view layoutIfNeeded];
        size = self.termView.bounds.size;
    }
    UIWindowScene *scene = nil;
    if ([self.sceneSession.scene isKindOfClass:UIWindowScene.class])
        scene = (UIWindowScene *) self.sceneSession.scene;
    if (size.width <= 0 || size.height <= 0)
        size = scene ? scene.coordinateSpace.bounds.size : UIScreen.mainScreen.bounds.size;
    CGFloat scale = scene ? scene.screen.scale : UIScreen.mainScreen.scale;
    CGFloat fontSize = self.isViewLoaded ? self.termView.effectiveFontSize : UserPreferences.shared.fontSize.doubleValue;
    int columns, rows;
    if ([TerminalView estimateGridForSize:size scale:scale fontSize:fontSize columns:&columns rows:&rows])
        [terminal setInitialWindowSizeColumns:columns rows:rows];
}

#if !ISH_LINUX
- (void)processExited:(NSNotification *)notif {
    int pid = [notif.userInfo[@"pid"] intValue];
    TerminalSession *session = [self sessionWithPid:pid];
    if (session == nil)
        return;

    int code = [notif.userInfo[@"code"] intValue];
    NSLog(@"terminal session pid %d exited with code %d", pid, code);
    BOOL typed = session.terminal.userTyped;
    NSTimeInterval seconds = NSProcessInfo.processInfo.systemUptime - session.startUptime;
    BOOL failed = session_start_failed(seconds, code, typed, self.endsInRow);
    self.endsInRow = session_ended_by_itself(seconds, code, typed) ? self.endsInRow + 1 : 0;
    [session.terminal destroy];
    if (failed && session.plainShell)
        [self showMessage:@"The plain shell ended too"
                 subtitle:[NSString stringWithFormat:@"Exit code %d. " CHANGE_LAUNCH_COMMAND, session_exit_code(code)]];
    if (failed)
        [self keepFailedSession:session exitCode:session_exit_code(code)];
    else
        [self removeSession:session];
}

// Leaves the screen of a session that ended by itself, with what it said, and
// starts the next one only when the user asks: another would end the same way.
- (void)keepFailedSession:(TerminalSession *)session exitCode:(int)code {
    session.startFailed = YES;
    BOOL offersPlain = self.endsInRow > 1 && [self plainShellCommand] != nil;
    // On the normal screen, with the normal keyboard.
    NSString *message = [NSString stringWithFormat:@"\x1b[?1049l\x1b[<99u\x1b[>4;0m\x1b[?25h\x1b[0m\r\n"
                         "[The session ended (exit code %d). Press Enter to start it again%@.]\r\n",
                         code, offersPlain ? @", or S for a plain shell (/bin/sh)" : @""];
    NSData *utf8 = [message dataUsingEncoding:NSUTF8StringEncoding];
    [session.terminal sendOutput:utf8.bytes length:(int) utf8.length];
    __weak TerminalViewController *weakSelf = self;
    __weak TerminalSession *weakSession = session;
    session.terminal.endedInput = ^(NSData *input) {
        NSString *typed = [[NSString alloc] initWithData:input encoding:NSUTF8StringEncoding];
        if ([typed isEqualToString:@"\r"] || [typed isEqualToString:@"\n"])
            [weakSelf restartSession:weakSession plain:NO];
        else if (offersPlain && [typed.lowercaseString isEqualToString:@"s"])
            [weakSelf restartSession:weakSession plain:YES];
    };
}

// A new session in the place of one that ended.
- (void)restartSession:(TerminalSession *)ended plain:(BOOL)plain {
    if (ended == nil || [self.sessions indexOfObjectIdenticalTo:ended] == NSNotFound)
        return;
    self.startsPlainShell = plain;
    TerminalSession *session = [self openSessionPreparing:^(TerminalSession *started) {
        started.customTitle = ended.customTitle;
    }];
    self.startsPlainShell = NO;
    if (session == nil)
        return; // said so; the ended one still waits
    NSUInteger index = [self.sessions indexOfObjectIdenticalTo:ended];
    [self.sessions removeObjectIdenticalTo:session];
    self.sessions[index] = session;
    [NSFileManager.defaultManager removeItemAtURL:[self snapshotURLForSession:ended] error:nil];
    [self reloadSessionStrip];
}

// /bin/sh without a login shell's start files, in the home folder of the user
// the launch command logs in as and as that user; nil when that user cannot
// be told. su fails, and does not stay root, if there is no such user.
- (NSArray<NSString *> *)plainShellCommand {
    NSArray<NSString *> *command = linux_setup_launch_command();
    if (command.count == 0 || command.count > 3)
        return nil;
    const char *arguments[3];
    for (NSUInteger i = 0; i < command.count; i++)
        arguments[i] = command[i].UTF8String;
    const char *user = session_login_user(command.count, arguments);
    if (user == NULL)
        return nil;
    return @[@"/bin/sh", @"-c", @"eval \"cd ~$1\" 2>/dev/null; exec su -s /bin/sh \"$1\"", @"sh", @(user)];
}
#endif

#if ISH_LINUX
- (void)kernelPanicked:(NSNotification *)notif {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"panik" message:notif.userInfo[@"message"] preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
    [self presentViewController:alert animated:YES completion:nil];
}
#endif

- (void)showMessage:(NSString *)message subtitle:(NSString *)subtitle {
    dispatch_async(dispatch_get_main_queue(), ^{
        UIAlertController *alert = [UIAlertController alertControllerWithTitle:message message:subtitle preferredStyle:UIAlertControllerStyleAlert];
        [alert addAction:[UIAlertAction actionWithTitle:@"OK"
                                                  style:UIAlertActionStyleDefault
                                                handler:nil]];
        [self presentMessage:alert tries:20];
    });
}

// Over whatever screen is open, since a controller presents only one; and
// after one that is just opening or closing, which would swallow the alert.
- (void)presentMessage:(UIAlertController *)alert tries:(int)tries {
    UIViewController *top = self;
    while (top.presentedViewController != nil && !top.isBeingPresented && !top.presentedViewController.isBeingDismissed)
        top = top.presentedViewController;
    if ((top.isBeingPresented || top.presentedViewController != nil) && tries > 0) {
        __weak TerminalViewController *weakSelf = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (NSEC_PER_SEC / 10)), dispatch_get_main_queue(), ^{
            [weakSelf presentMessage:alert tries:tries - 1];
        });
        return;
    }
    [top presentViewController:alert animated:YES completion:nil];
}

- (void)observeValueForKeyPath:(NSString *)keyPath ofObject:(id)object change:(NSDictionary *)change context:(void *)context {
    if (object == [UserPreferences shared]) {
        [self _updateStyleFromPreferences:YES];
    } else {
        [super observeValueForKeyPath:keyPath ofObject:object change:change context:context];
    }
}

- (void)_updateStyleFromPreferences:(BOOL)animated {
    NSAssert(NSThread.isMainThread, @"This method needs to be called on the main thread");
    NSTimeInterval duration = animated ? 0.1 : 0;
    [UIView animateWithDuration:duration animations:^{
        self.view.backgroundColor = [[UIColor alloc] ish_initWithHexString:UserPreferences.shared.palette.backgroundColor];
        UIKeyboardAppearance keyAppearance = UserPreferences.shared.keyboardAppearance;
        self.termView.keyboardAppearance = keyAppearance;
        BOOL darkKeys = keyAppearance != UIKeyboardAppearanceLight;
        UIColor *accent = [UserPreferences.shared accentColorOnDarkBackground:darkKeys];
        UIColor *accentInk = [UserPreferences.shared inkOnAccentOnDarkBackground:darkKeys];
        for (BarButton *button in self.barButtons) {
            button.keyAppearance = keyAppearance;
            if ([button isKindOfClass:BarButton.class]) {
                button.accentColor = accent;
                button.accentInkColor = accentInk;
            }
        }
        UIColor *tintColor = keyAppearance == UIKeyboardAppearanceLight ? UIColor.blackColor : UIColor.whiteColor;
        for (UIControl *control in self.barControls) {
            control.tintColor = tintColor;
        }
        self.sessionStrip.tintColor = tintColor;
        self.sessionStrip.accentColor = accent;
        self.sessionStrip.accentFillAlpha = UserPreferences.shared.accentFillAlpha;
        [self reloadSessionStrip];
    }];
    UIView *oldBarView = self.termView.inputAccessoryView;
    if (self.fullScreen || (UserPreferences.shared.hideExtraKeysWithExternalKeyboard && self.hasExternalKeyboard)) {
        self.termView.inputAccessoryView = nil;
    } else {
        self.termView.inputAccessoryView = self.barView;
    }
    if (self.termView.inputAccessoryView != oldBarView && self.termView.isFirstResponder) {
        dispatch_async(dispatch_get_main_queue(), ^{
            self.ignoreKeyboardMotion = YES; // avoid infinite recursion
            [self.termView reloadInputViews];
            self.ignoreKeyboardMotion = NO;
        });
    }
}
- (void)_updateStyleAnimated {
    [self _updateStyleFromPreferences:YES];
}

- (UIStatusBarStyle)preferredStatusBarStyle {
    return UserPreferences.shared.statusBarStyle;
}

- (BOOL)prefersStatusBarHidden {
    return UserPreferences.shared.hideStatusBar || self.fullScreen;
}

- (BOOL)prefersHomeIndicatorAutoHidden {
    return self.fullScreen;
}

#pragma mark Signing expiry

// A sideloaded build stops opening when its provisioning profile expires
// (7 days after signing on a free account). One local notification two days
// before, only where notifications were already allowed: this never asks.
// The request is scheduled ahead, so it arrives without the app running; a
// launch inside the two days posts it at once unless it was already handled
// for this expiry date. Read again at every launch and return to the front,
// so a re-signed build moves it to its new date.
static NSString *const kSigningExpiryRequest = @SIGNING_EXPIRY_REQUEST;
static NSString *const kSigningExpiryHandledKey = @"Signing Expiry Notified";

// One run at a time (launch and return to the front can come together, and
// each window of an iPad asks), so the warning posts once.
static void scheduleSigningExpiryNotification(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = dispatch_queue_create("termios.signing-expiry", DISPATCH_QUEUE_SERIAL);
    });
    dispatch_async(queue, ^{
        UNUserNotificationCenter *center = UNUserNotificationCenter.currentNotificationCenter;
        NSString *path = [NSBundle.mainBundle pathForResource:@"embedded" ofType:@"mobileprovision"];
        int64_t expiry = 0;
        if (path == nil || !signing_expiry_read(path.fileSystemRepresentation, &expiry)) {
            [center removePendingNotificationRequestsWithIdentifiers:@[kSigningExpiryRequest]];
            return;
        }
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block UNAuthorizationStatus status = UNAuthorizationStatusNotDetermined;
        [center getNotificationSettingsWithCompletionHandler:^(UNNotificationSettings *settings) {
            status = settings.authorizationStatus;
            dispatch_semaphore_signal(done);
        }];
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * (int64_t) NSEC_PER_SEC)) != 0)
            return;
        if (status != UNAuthorizationStatusAuthorized && status != UNAuthorizationStatusProvisional &&
                status != UNAuthorizationStatusEphemeral)
            return;
        NSTimeInterval now = NSDate.date.timeIntervalSince1970;
        NSTimeInterval end = (NSTimeInterval) expiry;
        NSTimeInterval warn = end - 2 * 86400;
        if (now >= end)
            return;
        NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
        NSNumber *handled = [defaults objectForKey:kSigningExpiryHandledKey];
        BOOL sameDate = [handled isKindOfClass:NSNumber.class] && handled.longLongValue == expiry;
        UNNotificationTrigger *trigger = nil;
        if (warn > now + 1)
            trigger = [UNTimeIntervalNotificationTrigger triggerWithTimeInterval:warn - now repeats:NO];
        else if (sameDate)
            return;
        UNMutableNotificationContent *content = [UNMutableNotificationContent new];
        NSString *when = [NSDateFormatter localizedStringFromDate:[NSDate dateWithTimeIntervalSince1970:end]
                dateStyle:NSDateFormatterMediumStyle timeStyle:NSDateFormatterShortStyle];
        content.title = @"Termios signing expires soon";
        content.body = [NSString stringWithFormat:@"This build stops opening at %@, when its provisioning "
                "profile expires. Sign and install it again before then.", when];
        // Marked before it posts: a warning shows at most once per date.
        if (trigger == nil)
            [defaults setObject:@(expiry) forKey:kSigningExpiryHandledKey];
        [center addNotificationRequest:[UNNotificationRequest requestWithIdentifier:kSigningExpiryRequest
                content:content trigger:trigger] withCompletionHandler:^(NSError *error) {
            if (error == nil && trigger != nil)
                [defaults setObject:@(expiry) forKey:kSigningExpiryHandledKey];
        }];
    });
}

- (void)signingExpiryMayHaveChanged:(NSNotification *)notification {
    scheduleSigningExpiryNotification();
}

#pragma mark Full screen

// Full screen hides the key bar (with the Settings button on it) and the
// status bar; the terminal view grows and the guest's terminal size follows
// it. Three ways out, none needing a hardware keyboard: a two-finger double
// tap on the terminal, the switch in Settings > Terminal (also through ⌘,)
// and the Full Screen switch for Termios in the iOS Settings app, which is
// read again whenever the app comes to the front.
- (void)installFullScreen {
    UITapGestureRecognizer *tap = self.fullScreenRecognizer =
        [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(toggleFullScreen:)];
    tap.numberOfTouchesRequired = 2;
    tap.numberOfTapsRequired = 2;
    tap.delegate = self;
    [self.termView addGestureRecognizer:tap];
    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    [center addObserver:self selector:@selector(fullScreenSettingMayHaveChanged:)
                   name:NSUserDefaultsDidChangeNotification object:nil];
    [center addObserver:self selector:@selector(fullScreenSettingMayHaveChanged:)
                   name:UISceneWillEnterForegroundNotification object:nil];
    _fullScreen = [NSUserDefaults.standardUserDefaults boolForKey:TerminalFullScreenKey];
}

- (BOOL)gestureRecognizer:(UIGestureRecognizer *)gestureRecognizer
        shouldRecognizeSimultaneouslyWithGestureRecognizer:(UIGestureRecognizer *)other {
    return gestureRecognizer == self.fullScreenRecognizer;
}

- (void)toggleFullScreen:(UITapGestureRecognizer *)recognizer {
    if (recognizer.state != UIGestureRecognizerStateRecognized)
        return;
    BOOL on = !self.fullScreen;
    [NSUserDefaults.standardUserDefaults setBool:on forKey:TerminalFullScreenKey];
    [self applyFullScreen];
    [self showFullScreenHint:on ? @"Full screen. Two-finger double tap to leave." : @"Full screen off."];
}

// With VoiceOver on, a two-finger double tap is the Magic Tap and does not
// reach the terminal; here it leaves full screen. It never turns it on.
- (BOOL)accessibilityPerformMagicTap {
    if (!self.fullScreen)
        return NO;
    [NSUserDefaults.standardUserDefaults setBool:NO forKey:TerminalFullScreenKey];
    [self applyFullScreen];
    [self showFullScreenHint:@"Full screen off."];
    return YES;
}

- (void)fullScreenSettingMayHaveChanged:(NSNotification *)notification {
    // Defaults change on any thread; the view only on the main one.
    dispatch_async(dispatch_get_main_queue(), ^{
        [self applyFullScreen];
    });
}

- (void)applyFullScreen {
    BOOL on = [NSUserDefaults.standardUserDefaults boolForKey:TerminalFullScreenKey];
    if (on == self.fullScreen)
        return;
    self.fullScreen = on;
    [self setNeedsStatusBarAppearanceUpdate];
    [self setNeedsUpdateOfHomeIndicatorAutoHidden];
    [self _updateStyleFromPreferences:YES];
}

- (void)showFullScreenHint:(NSString *)text {
    [self.fullScreenHint removeFromSuperview];
    UILabel *hint = self.fullScreenHint = [UILabel new];
    hint.text = text;
    hint.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
    hint.adjustsFontForContentSizeCategory = YES;
    hint.numberOfLines = 0;
    hint.textAlignment = NSTextAlignmentCenter;
    hint.textColor = UIColor.labelColor;
    hint.backgroundColor = UIColor.secondarySystemBackgroundColor;
    hint.layer.cornerRadius = 8;
    hint.layer.masksToBounds = YES;
    hint.translatesAutoresizingMaskIntoConstraints = NO;
    hint.userInteractionEnabled = NO;
    [self.view addSubview:hint];
    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [hint.centerXAnchor constraintEqualToAnchor:safe.centerXAnchor],
        [hint.topAnchor constraintEqualToAnchor:self.termView.topAnchor constant:8],
        [hint.widthAnchor constraintLessThanOrEqualToAnchor:safe.widthAnchor constant:-32],
    ]];
    [hint.heightAnchor constraintGreaterThanOrEqualToConstant:32].active = YES;
    UIAccessibilityPostNotification(UIAccessibilityAnnouncementNotification, text);
    __weak UILabel *weakHint = hint;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (2.5 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        [UIView animateWithDuration:0.3 animations:^{
            weakHint.alpha = 0;
        } completion:^(BOOL finished) {
            [weakHint removeFromSuperview];
        }];
    });
}

- (void)keyboardDidSomething:(NSNotification *)notification {
    if (self.ignoreKeyboardMotion)
        return;

    CGRect screenKeyboardFrame = [notification.userInfo[UIKeyboardFrameEndUserInfoKey] CGRectValue];
    UIScreen *screen = self.view.window.screen ?: UIScreen.mainScreen;
    // notification.object is nil before iOS 16.1 and the correct UIScreen after iOS 16.1
    if ([notification.object isKindOfClass:UIScreen.class])
        screen = notification.object;
    CGRect keyboardFrame = [self.view convertRect:screenKeyboardFrame fromCoordinateSpace:screen.coordinateSpace];
    if (CGRectEqualToRect(keyboardFrame, CGRectZero))
        return;
    CGRect intersection = CGRectIntersection(keyboardFrame, self.view.bounds);
    BOOL intersects = !CGRectIsNull(intersection) && !CGRectIsEmpty(intersection);
    self.hasExternalKeyboard = !intersects || intersection.size.height < 100;
    if (@available(iOS 15.0, *)) {
        // UIKit's layout guide handles keyboard movement and safe areas; the
        // key bar is checked once the keyboard has settled.
        // A keyboard coming up ends any lowering past a stale guide at
        // once, so the terminal moves up with it.
        if (!intersects || self.keyBarOverlap < 0)
            self.keyBarOverlap = 0;
        if ([notification.name isEqualToString:UIKeyboardDidChangeFrameNotification]) {
            if (!self.terminalDragging)
                [self updateKeyBarOverlap];
            [self scheduleKeyboardRepairCheck];
        }
        return;
    }

    keyboardFrame = intersects ? intersection : CGRectZero;
    CGFloat pad = self.view.safeAreaInsets.bottom;
    // The keyboard appears to be undocked. This means it can either be split or
    // truly floating. In the former case we want to keep the pad, but in the
    // latter we should fall back to the input accessory view instead of the
    // keyboard.
    if (intersects) {
        pad = CGRectGetMaxY(self.view.bounds) - CGRectGetMinY(keyboardFrame);
    }
    if (intersects && pad != keyboardFrame.size.height && keyboardFrame.size.width != self.view.bounds.size.width) {
        pad = MAX(self.view.safeAreaInsets.bottom, self.termView.inputAccessoryView.frame.size.height);
    }
    self.bottomConstraint.constant = pad;

    BOOL initialLayout = self.termView.needsUpdateConstraints;
    [self.view setNeedsUpdateConstraints];
    if (!initialLayout) {
        // if initial layout hasn't happened yet, the terminal view is going to be at a really weird place, so animating it is going to look really bad
        NSNumber *interval = notification.userInfo[UIKeyboardAnimationDurationUserInfoKey];
        NSNumber *curve = notification.userInfo[UIKeyboardAnimationCurveUserInfoKey];
        [UIView animateWithDuration:interval.doubleValue
                              delay:0
                            options:curve.integerValue << 16
                         animations:^{
                             [self.view layoutIfNeeded];
                         }
                         completion:nil];
    }
}

// For termios doctor terminal: what holds the terminal's bottom edge, in
// the window's points.
- (NSArray<NSString *> *)terminalLayoutReportLines {
    NSMutableArray<NSString *> *lines = [NSMutableArray array];
    NSString *guide = @"none";
    if (@available(iOS 15.0, *)) {
        UILayoutGuide *keyboardGuide = self.view.keyboardLayoutGuide;
        CGRect frame = [self.view convertRect:keyboardGuide.layoutFrame toView:nil];
        guide = [NSString stringWithFormat:@"x %.1f y %.1f, %.1f x %.1f (top %.1f)", frame.origin.x, frame.origin.y,
                frame.size.width, frame.size.height, CGRectGetMinY(frame)];
    }
    NSString *edge = self.composeView.superview != nil ? @"compose box" :
            self.terminalAboveKeyboard.active ?
                [NSString stringWithFormat:@"keyboard layout guide, raised %.1f for the key bar", MAX(0, self.keyBarOverlap)] :
            [NSString stringWithFormat:@"keyboard notifications (%.1f from the bottom)", self.bottomConstraint.constant];
    [lines addObject:[NSString stringWithFormat:@"keyboard layout guide: %@", guide]];
    UIView *bar = self.termView.inputAccessoryView;
    NSString *barText = @"none";
    if (bar != nil && bar.window == nil)
        barText = @"not in a window";
    else if (bar != nil) {
        CGRect frame = [bar convertRect:bar.bounds toView:nil];
        barText = [NSString stringWithFormat:@"x %.1f y %.1f, %.1f x %.1f%@", frame.origin.x, frame.origin.y,
                frame.size.width, frame.size.height, bar.hidden ? @" (hidden)" : @""];
    }
    [lines addObject:[NSString stringWithFormat:@"keyboard focus: %@; key bar: %@; safe area bottom %.1f; "
            "terminal lowered %.1f past a stale guide",
            self.termView.isFirstResponder ? @"terminal" : @"elsewhere", barText, self.view.safeAreaInsets.bottom,
            MAX(0, -self.keyBarOverlap)]];
    [lines addObject:[NSString stringWithFormat:@"terminal bottom follows: %@; hardware keyboard: %@; full screen: %@",
            edge, self.hasExternalKeyboard ? @"yes" : @"no", self.fullScreen ? @"yes" : @"no"]];
    return lines;
}

// On iOS 26 the keyboard layout guide can end at the keyboard's top rather
// than the key bar's (Apple developer forums thread 792086, with third-party
// keyboards), which leaves the key bar over the terminal's last lines. Once
// the keyboard has settled, the key bar's own frame says how far it reaches
// above the guide, and the terminal ends that much higher; the distance
// stays while the bar moves with the keyboard (an interactive dismissal). A
// key bar narrower than the view (a floating keyboard) is left to the guide.
// On the first keyboard of a launch on iOS 26.5 the guide started at the
// keyboard's keys, 12 points below the key bar's bottom edge (the gap above
// the keys), and moved up to the bar later with no keyboard notification;
// so the distance may exceed the bar's height by that gap, and the check is
// repeated after every layout of the view.
- (void)viewDidLayoutSubviews {
    [super viewDidLayoutSubviews];
    if (@available(iOS 15.0, *)) {
        // Also once the keyboard has gone: the room kept for the key bar
        // must go with it, or the terminal ends short of the screen's bottom.
        if (self.keyBarCheckPending || self.terminalDragging)
            return;
        self.keyBarCheckPending = YES;
        dispatch_async(dispatch_get_main_queue(), ^{
            self.keyBarCheckPending = NO;
            [self updateKeyBarOverlap];
        });
    }
}

- (void)updateKeyBarOverlap API_AVAILABLE(ios(15.0)) {
    UIView *bar = self.termView.inputAccessoryView;
    UIScreen *screen = self.view.window.screen;
    CGFloat overlap = 0;
    if (bar.window != nil && !bar.hidden && screen != nil && self.termView.isFirstResponder) {
        [self.view layoutIfNeeded];
        CGRect onScreen = [bar convertRect:bar.bounds toCoordinateSpace:screen.coordinateSpace];
        CGRect frame = [self.view convertRect:onScreen fromCoordinateSpace:screen.coordinateSpace];
        CGFloat guideTop = CGRectGetMinY(self.view.keyboardLayoutGuide.layoutFrame);
        if (frame.size.width >= self.view.bounds.size.width - 1)
            overlap = MIN(MAX(0, guideTop - CGRectGetMinY(frame)), frame.size.height + 24);
    } else if (!self.termView.isFirstResponder && self.hasExternalKeyboard) {
        // After the hide button the guide can keep the key bar's room (82
        // points on a phone: the bar and the bottom safe area) with the bar
        // gone and no keyboard notification to follow. With no software
        // keyboard on screen, the terminal reaches the safe area instead:
        // a negative overlap lowers it.
        [self.view layoutIfNeeded];
        CGFloat guideTop = CGRectGetMinY(self.view.keyboardLayoutGuide.layoutFrame);
        CGFloat safeBottom = CGRectGetMaxY(self.view.safeAreaLayoutGuide.layoutFrame);
        overlap = MIN(0, guideTop - safeBottom);
    }
    if (fabs(overlap - self.keyBarOverlap) < 0.5)
        return;
    self.keyBarOverlap = overlap;
    [UIView animateWithDuration:0.2 animations:^{
        [self.view layoutIfNeeded];
    }];
}

// A drag that reaches the keyboard moves it with the finger (the
// interactive dismissal), and the keyboard layout guide follows. Were the
// terminal to follow the guide too, the scroll view under the finger would
// change size on every frame, the terminal would refit and move its scroll
// position, and the key bar check would animate, all inside the gesture;
// a slow drag could then leave the keyboard stopped partway down. So the
// terminal keeps its size until the finger lifts and the keyboard has
// settled, and follows the guide again from there. Its page alone grows, once,
// when the finger gets to the key bar (terminalDragMovedTo:), so there is text
// where the keyboard was.
- (void)terminalDragChanged:(BOOL)dragging API_AVAILABLE(ios(15.0)) {
    self.terminalDragging = dragging;
    NSUInteger generation = ++self.dragGeneration;
    if (dragging) {
        if (self.frozenTerminalBottom != nil || !self.terminalAboveKeyboard.active ||
                self.composeView.superview != nil || !self.termView.isFirstResponder)
            return;
        [self.view layoutIfNeeded];
        CGRect frame = [self.view convertRect:self.termView.bounds fromView:self.termView];
        self.frozenTerminalBottom = [self.termView.bottomAnchor constraintEqualToAnchor:self.view.topAnchor
                                                                              constant:CGRectGetMaxY(frame)];
        self.terminalAboveKeyboard.active = NO;
        self.frozenTerminalBottom.active = YES;
        return;
    }
    if (self.frozenTerminalBottom == nil)
        return;
    BOOL extended = self.termView.extensionBelow > 0;
    // The keyboard finishes its own animation (down, or back up) first.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (0.35 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        if (self.terminalDragging || self.dragGeneration != generation || self.frozenTerminalBottom == nil)
            return;
        self.frozenTerminalBottom.active = NO;
        self.frozenTerminalBottom = nil;
        if (self.composeView.superview == nil)
            self.terminalAboveKeyboard.active = YES;
        // An extended page already has the text; only the view around it
        // changes, at once, or it would be uncovered a second time.
        [UIView animateWithDuration:extended ? 0 : 0.2 animations:^{
            [self.view layoutIfNeeded];
        }];
        self.termView.extensionBelow = 0;
        [self updateKeyBarOverlap];
        [self scheduleKeyboardRepairCheck];
    });
}

- (void)terminalDragMovedTo:(CGPoint)location API_AVAILABLE(ios(15.0)) {
    if (self.frozenTerminalBottom == nil || !self.terminalDragging || self.termView.extensionBelow > 0)
        return;
    // A little early: the page takes a frame or two to draw its new rows.
    static const CGFloat kLead = 30;
    CGFloat bottom = self.frozenTerminalBottom.constant;
    if ([self.view convertPoint:location fromView:nil].y < bottom - kLead)
        return;
    CGFloat below = CGRectGetMaxY(self.view.bounds) - self.view.safeAreaInsets.bottom - bottom;
    if (below > 1)
        self.termView.extensionBelow = below;
}

// Sometimes iOS shows the key bar alone at the bottom, without the
// keyboard, as it does with a hardware keyboard, though none is attached:
// on opening the app, for one. Taking the keyboard focus away and giving it
// back brings the keyboard. At most three times a minute, in case a
// keyboard the system does not report is attached after all.
- (void)scheduleKeyboardRepairCheck {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (0.6 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        [self repairKeyboardIfNeeded];
    });
}

- (BOOL)keyBarAloneAtBottom {
    UIView *bar = self.termView.inputAccessoryView;
    UIScreen *screen = self.view.window.screen;
    if (bar == nil || bar.window == nil || bar.hidden || screen == nil)
        return NO;
    CGRect onScreen = [bar convertRect:bar.bounds toCoordinateSpace:screen.coordinateSpace];
    return CGRectGetMaxY(onScreen) >= CGRectGetMaxY(screen.bounds) - 60;
}

- (void)repairKeyboardIfNeeded {
    // On an iPad a floating keyboard leaves the key bar at the bottom.
    if (UIDevice.currentDevice.userInterfaceIdiom != UIUserInterfaceIdiomPhone)
        return;
    if (self.terminalDragging || !self.termView.isFirstResponder || self.fullScreen ||
            UIApplication.sharedApplication.applicationState != UIApplicationStateActive ||
            self.presentedViewController != nil)
        return;
    if (@available(iOS 14.0, *)) {
        if (GCKeyboard.coalescedKeyboard != nil)
            return;
    }
    if (!self.keyBarAloneAtBottom)
        return;
    if (self.keyboardRepairs == nil)
        self.keyboardRepairs = [NSMutableArray array];
    NSDate *minuteAgo = [NSDate dateWithTimeIntervalSinceNow:-60];
    [self.keyboardRepairs filterUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(NSDate *date, NSDictionary *bindings) {
        return [date compare:minuteAgo] == NSOrderedDescending;
    }]];
    if (self.keyboardRepairs.count >= 3)
        return;
    [self.keyboardRepairs addObject:[NSDate date]];
    NSLog(@"terminal: key bar shown without the keyboard; asking for the keyboard again");
    [self.termView resignFirstResponder];
    [self.termView becomeFirstResponder];
}

- (void)setKeyBarOverlap:(CGFloat)keyBarOverlap {
    _keyBarOverlap = keyBarOverlap;
    self.terminalAboveKeyboard.constant = -keyBarOverlap;
    self.composeAboveKeyboard.constant = -keyBarOverlap;
}

// Called for every keyboard notification; the style (colours, key bar,
// session strip) is redone only when the answer changes, not each time the
// keyboard moves.
- (void)setHasExternalKeyboard:(BOOL)hasExternalKeyboard {
    if (_hasExternalKeyboard == hasExternalKeyboard)
        return;
    _hasExternalKeyboard = hasExternalKeyboard;
    [self _updateStyleFromPreferences:YES];
}

- (void)prepareForSegue:(UIStoryboardSegue *)segue sender:(id)sender {
    if ([segue.identifier isEqualToString:@"embed"]) {
        // You might want to check if this is your embed segue here
        // in case there are other segues triggered from this view controller.
        segue.destinationViewController.view.translatesAutoresizingMaskIntoConstraints = NO;
    }
}

- (void)traitCollectionDidChange:(UITraitCollection *)previousTraitCollection {
    [super traitCollectionDidChange:previousTraitCollection];
    // The strip's height follows the text size.
    if (![previousTraitCollection.preferredContentSizeCategory isEqualToString:self.traitCollection.preferredContentSizeCategory])
        [self reloadSessionStrip];
    // Hack to resolve a layering mismatch between the UI and preferences.
    if (@available(iOS 12.0, *)) {
        if (previousTraitCollection.userInterfaceStyle != self.traitCollection.userInterfaceStyle) {
            // Ensure that the relevant things listening for this will update.
            UserPreferences.shared.colorScheme = UserPreferences.shared.colorScheme;
        }
    }
}

#pragma mark Bar

- (IBAction)showAbout:(id)sender {
    UINavigationController *navigationController = [[UIStoryboard storyboardWithName:@"About" bundle:nil] instantiateInitialViewController];
    if ([sender isKindOfClass:[UIGestureRecognizer class]]) {
        UIGestureRecognizer *recognizer = sender;
        if (recognizer.state == UIGestureRecognizerStateBegan) {
            AboutViewController *aboutViewController = (AboutViewController *) navigationController.topViewController;
            aboutViewController.includeDebugPanel = YES;
        } else {
            return;
        }
    }
    [self presentViewController:navigationController animated:YES completion:nil];
    [self.termView resignFirstResponder];
}

- (void)resizeBar {
    CGSize bar = self.barView.bounds.size;
    // set sizing parameters on bar
    // numbers stolen from iVim and modified somewhat
    if (UIDevice.currentDevice.userInterfaceIdiom == UIUserInterfaceIdiomPhone) {
        // phone
        [self setBarHorizontalPadding:TERMINAL_BAR_PHONE_PADDING verticalPadding:6 buttonWidth:TERMINAL_BAR_PHONE_KEY_WIDTH];
    } else if (bar.width >= 450) {
        // wide ipad
        [self setBarHorizontalPadding:15 verticalPadding:8 buttonWidth:43];
    } else {
        // narrow ipad (slide over)
        [self setBarHorizontalPadding:10 verticalPadding:8 buttonWidth:36];
    }
    [UIView performWithoutAnimation:^{
        [self.barView layoutIfNeeded];
    }];
}

- (void)setBarHorizontalPadding:(CGFloat)horizontal verticalPadding:(CGFloat)vertical buttonWidth:(CGFloat)buttonWidth {
    self.barLeading.constant = self.barTrailing.constant = horizontal;
    self.barTop.constant = self.barBottom.constant = vertical;
    self.barButtonWidth.constant = buttonWidth;
}

- (IBAction)pressEscape:(id)sender {
    [self.termView sendKey:TerminalKeyEscape modifiers:[self.termView consumeStickyModifiers]];
}
- (IBAction)pressTab:(id)sender {
    [self.termView sendKey:TerminalKeyTab modifiers:[self.termView consumeStickyModifiers]];
}

- (IBAction)pressControl:(id)sender {
    self.controlKey.selected = !self.controlKey.selected;
}
    
- (IBAction)pressArrow:(ArrowBarButton *)sender {
    TerminalKey key;
    switch (sender.direction) {
        case ArrowUp: key = TerminalKeyUp; break;
        case ArrowDown: key = TerminalKeyDown; break;
        case ArrowLeft: key = TerminalKeyLeft; break;
        case ArrowRight: key = TerminalKeyRight; break;
        default: return;
    }
    // Sticky Control or Alt applies to every repeat of one swipe.
    if (!sender.isTracking || !self.arrowModifiersHeld) {
        self.arrowModifiers = [self.termView consumeStickyModifiers];
        self.arrowModifiersHeld = sender.isTracking;
    }
    [self.termView sendKey:key modifiers:self.arrowModifiers];
}

- (void)arrowTrackingEnded:(id)sender {
    self.arrowModifiersHeld = NO;
}

#pragma mark Extra keys

// The user's keys (TerminalKeyBar) in a strip that scrolls sideways in the
// bar's flexible space; long-press the strip to edit them.
// The keys that are sent, then the user's own, then the buttons for the app:
// Escape, Tab, Control, arrows, the strip, paste, settings, hide keyboard.
- (void)orderBar {
    UIStackView *bar = self.bar;
    NSArray<UIView *> *arranged = bar.arrangedSubviews;
    if ([arranged containsObject:self.escapeKey])
        [bar insertArrangedSubview:self.escapeKey atIndex:0];
    // Settings sits in a view of its own in the bar.
    for (UIView *view in arranged) {
        if ([self.infoButton isDescendantOfView:view] && [arranged containsObject:self.pasteButton]) {
            [bar removeArrangedSubview:self.pasteButton];
            [bar insertArrangedSubview:self.pasteButton atIndex:[bar.arrangedSubviews indexOfObject:view]];
            break;
        }
    }
}

- (void)installExtraKeys {
    ArrowBarButton *arrows = nil;
    for (id button in self.barButtons) {
        if ([button isKindOfClass:ArrowBarButton.class])
            arrows = button;
    }
    if (arrows == nil)
        return;
    [arrows addTarget:self action:@selector(arrowTrackingEnded:)
     forControlEvents:UIControlEventTouchUpInside | UIControlEventTouchUpOutside | UIControlEventTouchCancel];
    self.fixedBarButtons = self.barButtons;

    // The flexible spacer after the arrows hosts the strip.
    NSArray<UIView *> *arranged = self.bar.arrangedSubviews;
    NSUInteger arrowsIndex = [arranged indexOfObject:arrows];
    if (arrowsIndex == NSNotFound || arrowsIndex + 1 >= arranged.count)
        return;
    UIView *spacer = arranged[arrowsIndex + 1];
    if (spacer.class != UIView.class || spacer.subviews.count != 0)
        return;

    UIStackView *keys = [UIStackView new];
    keys.axis = UILayoutConstraintAxisHorizontal;
    keys.spacing = self.bar.spacing;
    keys.translatesAutoresizingMaskIntoConstraints = NO;
    BarKeyScrollView *strip = [BarKeyScrollView new];
    strip.translatesAutoresizingMaskIntoConstraints = NO;
    strip.showsHorizontalScrollIndicator = NO;
    strip.showsVerticalScrollIndicator = NO;
    strip.alwaysBounceVertical = NO;
    strip.delaysContentTouches = NO;
    [strip addSubview:keys];
    [spacer addSubview:strip];
    [NSLayoutConstraint activateConstraints:@[
        [strip.leadingAnchor constraintEqualToAnchor:spacer.leadingAnchor],
        [strip.trailingAnchor constraintEqualToAnchor:spacer.trailingAnchor],
        [strip.topAnchor constraintEqualToAnchor:spacer.topAnchor],
        [strip.bottomAnchor constraintEqualToAnchor:spacer.bottomAnchor],
        [keys.leadingAnchor constraintEqualToAnchor:strip.contentLayoutGuide.leadingAnchor],
        [keys.trailingAnchor constraintEqualToAnchor:strip.contentLayoutGuide.trailingAnchor],
        [keys.topAnchor constraintEqualToAnchor:strip.contentLayoutGuide.topAnchor],
        [keys.bottomAnchor constraintEqualToAnchor:strip.contentLayoutGuide.bottomAnchor],
        // One point short so the keys' shadow is not clipped.
        [keys.heightAnchor constraintEqualToAnchor:strip.frameLayoutGuide.heightAnchor constant:-1],
    ]];
    UILongPressGestureRecognizer *edit = [[UILongPressGestureRecognizer alloc] initWithTarget:self action:@selector(editExtraKeys:)];
    edit.minimumPressDuration = 0.8;
    [strip addGestureRecognizer:edit];
    self.extraKeyStack = keys;
    [self reloadExtraKeys];

    // The guest can change the keys through /proc/ish/defaults/key_bar.
    [NSNotificationCenter.defaultCenter addObserver:self
                                           selector:@selector(defaultsDidChange:)
                                               name:NSUserDefaultsDidChangeNotification
                                             object:nil];
}

- (void)defaultsDidChange:(NSNotification *)notification {
    dispatch_async(dispatch_get_main_queue(), ^{
        if (![TerminalKeyBar.keys isEqualToArray:self.extraKeys])
            [self reloadExtraKeys];
        [self askAboutGuestKeys];
    });
}

// A key bar written by a Linux program takes effect only once the user has
// seen what its keys send. Asked once per different layout.
- (void)askAboutGuestKeys {
    NSArray<NSDictionary<NSString *, NSString *> *> *pending = TerminalKeyBar.pendingGuestKeys;
    if (pending == nil || [pending isEqual:self.askedGuestKeys] || self.presentedViewController != nil ||
        self.view.window == nil)
        return;
    self.askedGuestKeys = pending;
    NSMutableArray<NSString *> *lines = [NSMutableArray new];
    for (NSDictionary *entry in pending) {
        if (lines.count == 12) {
            [lines addObject:[NSString stringWithFormat:@"and %lu more", (unsigned long) (pending.count - 12)]];
            break;
        }
        [lines addObject:[NSString stringWithFormat:@"%@  →  %@", entry[@"label"], entry[@"sends"]]];
    }
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Key Bar Changed by a Linux Program"
                                                                   message:[NSString stringWithFormat:@"Use these keys? Each shows its label and what it sends.\n\n%@",
                                                                            [lines componentsJoinedByString:@"\n"]]
                                                            preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"Keep Current Keys" style:UIAlertActionStyleCancel handler:^(UIAlertAction *action) {
        [TerminalKeyBar acceptGuestKeys:NO];
    }]];
    [alert addAction:[UIAlertAction actionWithTitle:@"Use New Keys" style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
        [TerminalKeyBar acceptGuestKeys:YES];
        [self reloadExtraKeys];
    }]];
    [self presentViewController:alert animated:YES completion:nil];
}

- (void)reloadExtraKeys {
    UIStackView *stack = self.extraKeyStack;
    if (stack == nil)
        return;
    for (UIView *view in stack.arrangedSubviews) {
        [stack removeArrangedSubview:view];
        [view removeFromSuperview];
    }
    self.termView.altKey = nil;
    self.extraKeys = TerminalKeyBar.keys;
    NSMutableArray<BarButton *> *buttons = [NSMutableArray new];
    for (NSUInteger i = 0; i < self.extraKeys.count; i++) {
        NSString *title = self.extraKeys[i][@"label"];
        TerminalKeySpec spec;
        terminal_key_spec_parse(self.extraKeys[i][@"sends"].UTF8String, &spec);
        BarButton *button = [BarButton buttonWithType:UIButtonTypeCustom];
        button.translatesAutoresizingMaskIntoConstraints = NO;
        button.toggleable = spec.kind == TerminalKeySpecModifier && spec.modifiers == TerminalModAlt;
        button.tag = (NSInteger) i;
        UIFont *font = [UIFont systemFontOfSize:title.length > 2 ? 14 : 18];
        button.titleLabel.font = font;
        [button setTitle:title forState:UIControlStateNormal];
        button.accessibilityLabel = [TerminalKeyBar accessibilityLabelForLabel:title sends:self.extraKeys[i][@"sends"]];
        if (spec.kind == TerminalKeySpecModifier)
            button.accessibilityHint = @"Applies to the next key";
        [button setUpKeyAppearance];
        button.keyAppearance = UserPreferences.shared.keyboardAppearance;
        BOOL darkKeys = button.keyAppearance != UIKeyboardAppearanceLight;
        button.accentColor = [UserPreferences.shared accentColorOnDarkBackground:darkKeys];
        button.accentInkColor = [UserPreferences.shared inkOnAccentOnDarkBackground:darkKeys];
        [button addTarget:self action:@selector(pressExtraKey:) forControlEvents:UIControlEventPrimaryActionTriggered];
        CGFloat titleWidth = ceil([title sizeWithAttributes:@{NSFontAttributeName: font}].width) + 12;
        if (button.toggleable && self.termView.altKey == nil)
            self.termView.altKey = button;
        // In the hierarchy first: a constraint to the info button needs a
        // common ancestor when it is activated, or UIKit throws.
        [stack addArrangedSubview:button];
        [button.widthAnchor constraintGreaterThanOrEqualToAnchor:self.infoButton.widthAnchor].active = YES;
        [button.widthAnchor constraintGreaterThanOrEqualToConstant:titleWidth].active = YES;
        [buttons addObject:button];
    }
    self.barButtons = [self.fixedBarButtons arrayByAddingObjectsFromArray:buttons];
}

- (void)pressExtraKey:(UIButton *)sender {
    if (sender.tag < 0 || (NSUInteger) sender.tag >= self.extraKeys.count)
        return;
    TerminalKeySpec spec;
    if (!terminal_key_spec_parse(self.extraKeys[(NSUInteger) sender.tag][@"sends"].UTF8String, &spec))
        return;
    switch (spec.kind) {
        case TerminalKeySpecText: {
            NSString *text = [[NSString alloc] initWithBytes:spec.text length:spec.textLength encoding:NSUTF8StringEncoding];
            if (text != nil)
                [self.termView insertConfirmedText:text];
            break;
        }
        case TerminalKeySpecKey:
            [self.termView sendKey:spec.key modifiers:spec.modifiers | [self.termView consumeStickyModifiers]];
            break;
        case TerminalKeySpecCharacter: {
            char utf8[4];
            size_t length = terminal_utf8(spec.character, utf8);
            NSString *character = [[NSString alloc] initWithBytes:utf8 length:length encoding:NSUTF8StringEncoding];
            if (character != nil)
                [self.termView sendCharacter:character modifiers:spec.modifiers | [self.termView consumeStickyModifiers]];
            break;
        }
        case TerminalKeySpecModifier:
            if (spec.modifiers == TerminalModControl) {
                self.controlKey.selected = !self.controlKey.selected;
            } else {
                // Several Alt keys share one sticky state.
                BOOL selected = !sender.selected;
                self.termView.altKey.selected = NO;
                self.termView.altKey = sender;
                sender.selected = selected;
            }
            break;
        case TerminalKeySpecPaste:
            [self.termView paste:nil];
            break;
        case TerminalKeySpecCompose:
            [self toggleCompose:nil];
            break;
        case TerminalKeySpecSessions:
            [self showSessionList];
            break;
        case TerminalKeySpecPreviousPrompt:
            [self.terminal jumpToPrompt:-1];
            break;
        case TerminalKeySpecNextPrompt:
            [self.terminal jumpToPrompt:1];
            break;
        case TerminalKeySpecFind:
            [self.termView showFindBar];
            break;
        default:
            break;
    }
}

#pragma mark Compose

// The compose box sits between the terminal and the keyboard, so the
// terminal shrinks instead of being covered.
- (void)toggleCompose:(id)sender {
    if (self.composeView.superview != nil) {
        [self closeCompose];
        return;
    }
    if (self.terminalAboveKeyboard == nil)
        return;
    if (self.composeView == nil) {
        self.composeView = [TerminalComposeView new];
        self.composeView.delegate = self;
        self.composeView.translatesAutoresizingMaskIntoConstraints = NO;
    }
    TerminalComposeView *compose = self.composeView;
    // A drag that has only just ended still holds the terminal's bottom edge.
    if (self.frozenTerminalBottom != nil) {
        self.frozenTerminalBottom.active = NO;
        self.frozenTerminalBottom = nil;
        self.termView.extensionBelow = 0;
    }
    [self.view addSubview:compose];
    self.terminalAboveKeyboard.active = NO;
    [NSLayoutConstraint activateConstraints:@[
        [compose.leadingAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.leadingAnchor],
        [compose.trailingAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.trailingAnchor],
        self.composeAboveKeyboard = [compose.bottomAnchor constraintEqualToAnchor:self.view.keyboardLayoutGuide.topAnchor
                                                                         constant:-self.keyBarOverlap],
        [self.termView.bottomAnchor constraintEqualToAnchor:compose.topAnchor],
    ]];
    self.composeSessionEnded = NO;
    [compose beginEditing];
}

- (void)closeCompose {
    [self.composeView removeFromSuperview]; // drops its constraints
    self.terminalAboveKeyboard.active = YES;
    [self.termView becomeFirstResponder];
}

- (void)composeShouldClose:(TerminalComposeView *)compose {
    [self closeCompose];
}

// Sent as one paste, bracketed when the program asked for it, with Enter
// after it in the same write so the two cannot arrive out of order.
- (void)compose:(TerminalComposeView *)compose sendText:(NSString *)text pressEnter:(BOOL)pressEnter {
    if (self.composeSessionEnded) {
        // Not into a session the user may not have noticed; the text stays.
        self.composeSessionEnded = NO;
        compose.textView.text = text;
        [self showMessage:@"The session has ended"
                 subtitle:@"The text was not sent. Tap Send again to send it to the session now on screen."];
        return;
    }
    if (self.terminal.endedInput != nil) {
        compose.textView.text = text;
        [self showMessage:@"The session has ended" subtitle:@"The text was not sent."];
        return;
    }
    self.terminal.userTyped = YES;
    NSData *utf8 = [text dataUsingEncoding:NSUTF8StringEncoding];
    NSMutableData *data = [NSMutableData dataWithLength:utf8.length + 2 * TERMINAL_PASTE_MARKER_LENGTH + 1];
    size_t length = terminal_prepare_paste(utf8.bytes, utf8.length, self.terminal.bracketedPaste, data.mutableBytes);
    data.length = length;
    if (pressEnter)
        [data appendBytes:"\r" length:1];
    [self.terminal sendInput:data];
    [self closeCompose];
}

- (void)editExtraKeys:(UILongPressGestureRecognizer *)gesture {
    if (gesture.state != UIGestureRecognizerStateBegan)
        return;
    TerminalKeyBarViewController *editor = [TerminalKeyBarViewController new];
    editor.navigationItem.leftBarButtonItem = [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemDone
                                                                                            target:self
                                                                                            action:@selector(dismissKeyEditor:)];
    UINavigationController *navigation = [[UINavigationController alloc] initWithRootViewController:editor];
    [self presentViewController:navigation animated:YES completion:nil];
    [self.termView resignFirstResponder];
}

- (void)dismissKeyEditor:(id)sender {
    [self dismissViewControllerAnimated:YES completion:^{
        [self.termView becomeFirstResponder];
    }];
}

- (void)switchTerminal:(UIKeyCommand *)sender {
    unsigned i = (unsigned) sender.input.integerValue;
    if (i == 7)
        self.terminal = self.sessionTerminal;
    else
        self.terminal = [Terminal terminalWithType:TTY_CONSOLE_MAJOR number:i];
}

- (void)increaseFontSize:(UIKeyCommand *)command {
    self.termView.overrideFontSize = self.termView.effectiveFontSize + 1;
}
- (void)decreaseFontSize:(UIKeyCommand *)command {
    self.termView.overrideFontSize = self.termView.effectiveFontSize - 1;
}
- (void)resetFontSize:(UIKeyCommand *)command {
    self.termView.overrideFontSize = 0;
}

- (NSArray<UIKeyCommand *> *)keyCommands {
    static NSMutableArray<UIKeyCommand *> *commands = nil;
    if (commands == nil) {
        commands = [NSMutableArray new];
        for (unsigned i = 1; i <= 7; i++) {
            [commands addObject:
             [UIKeyCommand keyCommandWithInput:[NSString stringWithFormat:@"%d", i]
                                 modifierFlags:UIKeyModifierCommand|UIKeyModifierAlternate|UIKeyModifierShift
                                        action:@selector(switchTerminal:)]];
        }
        [commands addObject:
         [UIKeyCommand commandWithTitle:@"Increase Font Size" image:nil action:@selector(increaseFontSize:) input:@"+" modifierFlags:UIKeyModifierCommand propertyList:nil]];
        [commands addObject:
         [UIKeyCommand keyCommandWithInput:@"="
                             modifierFlags:UIKeyModifierCommand
                                    action:@selector(increaseFontSize:)]];
        [commands addObject:
         [UIKeyCommand commandWithTitle:@"Decrease Font Size" image:nil action:@selector(decreaseFontSize:) input:@"-" modifierFlags:UIKeyModifierCommand propertyList:nil]];
        [commands addObject:
         [UIKeyCommand commandWithTitle:@"Reset Font Size" image:nil action:@selector(resetFontSize:) input:@"0" modifierFlags:UIKeyModifierCommand propertyList:nil]];
        [commands addObject:
         [UIKeyCommand commandWithTitle:@"Settings" image:nil action:@selector(showAbout:) input:@"," modifierFlags:UIKeyModifierCommand propertyList:nil]];
        [commands addObject:
         [UIKeyCommand commandWithTitle:@"Compose" image:nil action:@selector(toggleCompose:) input:@"e" modifierFlags:UIKeyModifierCommand propertyList:nil]];
        [commands addObject:
         [UIKeyCommand commandWithTitle:@"Find" image:nil action:@selector(findCommand:) input:@"f" modifierFlags:UIKeyModifierCommand propertyList:nil]];
        [commands addObject:
         [UIKeyCommand commandWithTitle:@"Find Next" image:nil action:@selector(findNextCommand:) input:@"g" modifierFlags:UIKeyModifierCommand propertyList:nil]];
        [commands addObject:
         [UIKeyCommand commandWithTitle:@"Find Previous" image:nil action:@selector(findPreviousCommand:) input:@"g" modifierFlags:UIKeyModifierCommand | UIKeyModifierShift propertyList:nil]];
        [commands addObject:
         [UIKeyCommand commandWithTitle:@"Previous Prompt" image:nil action:@selector(previousPromptCommand:) input:UIKeyInputUpArrow modifierFlags:UIKeyModifierCommand propertyList:nil]];
        [commands addObject:
         [UIKeyCommand commandWithTitle:@"Next Prompt" image:nil action:@selector(nextPromptCommand:) input:UIKeyInputDownArrow modifierFlags:UIKeyModifierCommand propertyList:nil]];
        [commands addObject:
         [UIKeyCommand commandWithTitle:@"Copy Last Output" image:nil action:@selector(copyLastOutputCommand:) input:@"c" modifierFlags:UIKeyModifierCommand | UIKeyModifierShift propertyList:nil]];
        [commands addObject:
         [UIKeyCommand commandWithTitle:@"New Session" image:nil action:@selector(newSessionCommand:) input:@"t" modifierFlags:UIKeyModifierCommand propertyList:nil]];
        [commands addObject:
         [UIKeyCommand commandWithTitle:@"New Session Here" image:nil action:@selector(newSessionHereCommand:) input:@"t" modifierFlags:UIKeyModifierCommand | UIKeyModifierShift propertyList:nil]];
        [commands addObject:
         [UIKeyCommand commandWithTitle:@"Close Session" image:nil action:@selector(closeSessionCommand:) input:@"w" modifierFlags:UIKeyModifierCommand propertyList:nil]];
        for (unsigned i = 1; i <= 9; i++) {
            [commands addObject:
             [UIKeyCommand commandWithTitle:[NSString stringWithFormat:@"Session %u", i] image:nil action:@selector(selectSessionCommand:)
                                      input:[NSString stringWithFormat:@"%u", i] modifierFlags:UIKeyModifierCommand propertyList:nil]];
        }
        // Shift+[ types {, so both spellings are registered.
        for (NSString *input in @[@"]", @"}"]) {
            [commands addObject:
             [UIKeyCommand commandWithTitle:@"Next Session" image:nil action:@selector(nextSessionCommand:) input:input
                              modifierFlags:UIKeyModifierCommand | UIKeyModifierShift propertyList:nil]];
        }
        for (NSString *input in @[@"[", @"{"]) {
            [commands addObject:
             [UIKeyCommand commandWithTitle:@"Previous Session" image:nil action:@selector(previousSessionCommand:) input:input
                              modifierFlags:UIKeyModifierCommand | UIKeyModifierShift propertyList:nil]];
        }
        // Windows where the system supports several (iPad).
        if (UIApplication.sharedApplication.supportsMultipleScenes) {
            [commands addObject:
             [UIKeyCommand commandWithTitle:@"New Window" image:nil action:@selector(newWindow:) input:@"n" modifierFlags:UIKeyModifierCommand propertyList:nil]];
            [commands addObject:
             [UIKeyCommand commandWithTitle:@"Close Window" image:nil action:@selector(closeWindow:) input:@"w" modifierFlags:UIKeyModifierCommand | UIKeyModifierShift propertyList:nil]];
        }
    }
    return commands;
}

- (void)newWindow:(UIKeyCommand *)command {
    [UIApplication.sharedApplication requestSceneSessionActivation:nil userActivity:nil options:nil errorHandler:^(NSError *error) {
        NSLog(@"could not open a new window: %@", error);
    }];
}

- (void)closeWindow:(UIKeyCommand *)command {
    UISceneSession *session = self.view.window.windowScene.session;
    if (session == nil || UIApplication.sharedApplication.openSessions.count < 2)
        return;
    [UIApplication.sharedApplication requestSceneSessionDestruction:session options:nil errorHandler:^(NSError *error) {
        NSLog(@"could not close the window: %@", error);
    }];
}

- (void)setTerminal:(Terminal *)terminal {
    _terminal = terminal;
    self.termView.terminal = self.terminal;
}


@end

@interface BarView : UIInputView
@property (weak) IBOutlet TerminalViewController *terminalViewController;
@property (nonatomic) IBInspectable BOOL allowsSelfSizing;
@end
@implementation BarView
@dynamic allowsSelfSizing;

- (void)layoutSubviews {
    [self.terminalViewController resizeBar];
}

@end
