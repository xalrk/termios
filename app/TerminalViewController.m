//
//  ViewController.m
//  iSH
//
//  Created by Theodore Dubois on 10/17/17.
//

#import "TerminalViewController.h"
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
#include "kernel/init.h"
#include "kernel/task.h"
#include "kernel/calls.h"
#include "fs/devices.h"

// Lets a drag that starts on a key scroll the extra keys.
@interface BarKeyScrollView : UIScrollView
@end
@implementation BarKeyScrollView
- (BOOL)touchesShouldCancelInContentView:(UIView *)view {
    return YES;
}
@end

@interface TerminalViewController () <UIGestureRecognizerDelegate, TerminalComposeDelegate>
@property NSLayoutConstraint *terminalAboveKeyboard;
@property TerminalComposeView *composeView;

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

@property int sessionPid;
@property (nonatomic) Terminal *sessionTerminal;

@property NSArray<NSDictionary<NSString *, NSString *> *> *extraKeys;
@property (weak) UIStackView *extraKeyStack;
@property NSArray *fixedBarButtons;
@property unsigned arrowModifiers;
@property BOOL arrowModifiersHeld;

@property BOOL ignoreKeyboardMotion;
@property (nonatomic) BOOL hasExternalKeyboard;

@end

@implementation TerminalViewController

- (void)viewDidLoad {
    [super viewDidLoad];

    if (@available(iOS 15.0, *)) {
        self.bottomConstraint.active = NO;
        self.terminalAboveKeyboard = [self.termView.bottomAnchor constraintEqualToAnchor:self.view.keyboardLayoutGuide.topAnchor];
        self.terminalAboveKeyboard.active = YES;
    }

#if !ISH_LINUX
    int bootError = [AppDelegate bootError];
    if (bootError < 0) {
        NSString *message = [NSString stringWithFormat:@"could not boot"];
        NSString *subtitle = [NSString stringWithFormat:@"error code %d", bootError];
        if (bootError == _EINVAL)
            subtitle = [subtitle stringByAppendingString:@"\n(try reinstalling the app, see release notes for details)"];
        [self showMessage:message subtitle:subtitle];
        NSLog(@"boot failed with code %d", bootError);
    }
#endif

    self.terminal = self.terminal;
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
    [self installExtraKeys];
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
    [UserPreferences.shared observe:@[@"colorScheme", @"theme", @"hideExtraKeysWithExternalKeyboard"]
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
}

- (void)startNewSession {
    int err = [self startSession];
    if (err < 0) {
        NSLog(@"could not start session: %d", err);
        [self showMessage:@"could not start session"
                 subtitle:[NSString stringWithFormat:@"error code %d", err]];
    }
}

- (void)reconnectSessionFromTerminalUUID:(NSUUID *)uuid {
    self.sessionTerminal = [Terminal terminalWithUUID:uuid];
    if (self.sessionTerminal == nil)
        [self startNewSession];
}

- (NSUUID *)sessionTerminalUUID {
    return self.terminal.uuid;
}

- (int)startSession {
    NSArray<NSString *> *command = UserPreferences.shared.launchCommand;
    if (command.count == 0) {
        NSLog(@"terminal session launch command is empty");
        return _EINVAL;
    }
    NSLog(@"starting terminal session with command: %@", [command componentsJoinedByString:@" "]);

#if !ISH_LINUX
    int err = become_new_init_child();
    if (err < 0)
        return err;
    struct tty *tty;
    self.sessionTerminal = nil;
    Terminal *terminal = [Terminal createPseudoTerminal:&tty];
    if (terminal == nil) {
        NSAssert(IS_ERR(tty), @"tty should be error");
        return (int) PTR_ERR(tty);
    }
    self.sessionTerminal = terminal;
    [self setInitialWindowSizeForTerminal:terminal];
    [self restorePreviousScreenIntoTerminal:terminal];
    NSString *stdioFile = [NSString stringWithFormat:@"/dev/pts/%d", tty->num];
    err = create_stdio(stdioFile.fileSystemRepresentation, TTY_PSEUDO_SLAVE_MAJOR, tty->num);
    if (err < 0)
        return err;
    tty_release(tty);

    char argv[4096];
    [Terminal convertCommand:command toArgs:argv limitSize:sizeof(argv)];
    const char *envp = "TERM=xterm-256color\0"
        "COLORTERM=truecolor\0"
        "TERM_PROGRAM=TermiOS\0"
        "LANG=C.UTF-8\0"
#if defined(GUEST_ARM64)
        "PYTHONMALLOC=malloc\0"
#endif
        ;
    err = do_execve(command[0].UTF8String, command.count, argv, envp);
    if (err < 0)
        return err;
    self.sessionPid = current->pid;
    NSLog(@"started terminal session pid %d on %@", self.sessionPid, stdioFile);
    err = task_start(current);
    if (err < 0) {
        task_discard_unstarted(current);
        current = NULL;
        self.sessionPid = 0;
        return err;
    }
#else
    const char *argv_arr[command.count + 1];
    for (NSUInteger i = 0; i < command.count; i++)
        argv_arr[i] = command[i].UTF8String;
    argv_arr[command.count] = NULL;
    const char *envp_arr[] = {
        "TERM=xterm-256color",
        "COLORTERM=truecolor",
        "TERM_PROGRAM=TermiOS",
        "LANG=C.UTF-8",
        NULL,
    };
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
    self.sessionTerminal = terminal;
    [self restorePreviousScreenIntoTerminal:terminal];
    self.sessionPid = sessionPid;
    NSLog(@"started terminal session pid %d", self.sessionPid);
#endif
    return 0;
}

#pragma mark Screen restore

// Guest programs cannot outlive the app, but what was on screen can: the
// screen and recent scrollback are saved when the window goes to the
// background and shown again, under a note, in the first session of the
// next launch.
static const int kSnapshotScrollback = 2000;
static const NSUInteger kSnapshotLimit = 4 * 1024 * 1024;

- (NSURL *)snapshotURL {
    NSString *identifier = self.sceneSession.persistentIdentifier ?: @"default";
    NSCharacterSet *allowed = [NSCharacterSet characterSetWithCharactersInString:
                               @"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"];
    identifier = [[identifier componentsSeparatedByCharactersInSet:allowed.invertedSet] componentsJoinedByString:@""];
    NSURL *support = [NSFileManager.defaultManager URLForDirectory:NSApplicationSupportDirectory inDomain:NSUserDomainMask
                                                 appropriateForURL:nil create:YES error:nil];
    NSURL *directory = [support URLByAppendingPathComponent:@"terminal-snapshots" isDirectory:YES];
    [NSFileManager.defaultManager createDirectoryAtURL:directory withIntermediateDirectories:YES attributes:nil error:nil];
    return [directory URLByAppendingPathComponent:[identifier stringByAppendingPathExtension:@"txt"]];
}

- (void)sceneDidEnterBackground:(NSNotification *)notification {
    if (notification.object != self.view.window.windowScene || self.sessionTerminal == nil)
        return;
    NSURL *url = self.snapshotURL;
    UIApplication *application = UIApplication.sharedApplication;
    __block UIBackgroundTaskIdentifier task = [application beginBackgroundTaskWithName:@"Save terminal screen" expirationHandler:^{
        [application endBackgroundTask:task];
        task = UIBackgroundTaskInvalid;
    }];
    [self.sessionTerminal serializeWithScrollback:kSnapshotScrollback completion:^(NSString *snapshot) {
        NSData *data = [snapshot dataUsingEncoding:NSUTF8StringEncoding];
        if (data.length > 0 && data.length <= kSnapshotLimit)
            [data writeToURL:url options:NSDataWritingAtomic | NSDataWritingFileProtectionCompleteUntilFirstUserAuthentication error:nil];
        if (task != UIBackgroundTaskInvalid) {
            [application endBackgroundTask:task];
            task = UIBackgroundTaskInvalid;
        }
    }];
}

- (void)restorePreviousScreenIntoTerminal:(Terminal *)terminal {
    // Only the first session of a launch: a shell that exits starts clean.
    static NSMutableSet<NSString *> *restored;
    if (restored == nil)
        restored = [NSMutableSet new];
    NSURL *url = self.snapshotURL;
    if (url == nil || [restored containsObject:url.path])
        return;
    [restored addObject:url.path];
    NSDictionary *attributes = [NSFileManager.defaultManager attributesOfItemAtPath:url.path error:nil];
    NSData *data = attributes.fileSize <= kSnapshotLimit ? [NSData dataWithContentsOfURL:url] : nil;
    [NSFileManager.defaultManager removeItemAtURL:url error:nil];
    NSString *snapshot = data ? [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] : nil;
    if (snapshot.length == 0)
        return;
    NSString *saved = [NSDateFormatter localizedStringFromDate:attributes.fileModificationDate ?: NSDate.date
                                                     dateStyle:NSDateFormatterShortStyle
                                                     timeStyle:NSDateFormatterShortStyle];
    NSString *ending = TerminalPreviousRunEndDescription ? TerminalPreviousRunEndDescription() : nil;
    NSString *note = ending.length > 0 ?
        [NSString stringWithFormat:@"Previous session ended: %@. Screen saved %@; its programs are no longer running", ending, saved] :
        [NSString stringWithFormat:@"Previous session ended. Screen saved %@; its programs are no longer running", saved];
    [terminal restoreSnapshot:snapshot note:note];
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
    if (pid != self.sessionPid)
        return;

    int code = [notif.userInfo[@"code"] intValue];
    NSLog(@"terminal session pid %d exited with code %d", pid, code);
    [self.sessionTerminal destroy];
    self.sessionTerminal = nil;
    current = NULL; // it's been freed
    [self startNewSession];
}
#endif

#if ISH_LINUX
- (void)kernelPanicked:(NSNotification *)notif {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"panik" message:notif.userInfo[@"message"] preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"k" style:UIAlertActionStyleDefault handler:nil]];
    [self presentViewController:alert animated:YES completion:nil];
}
#endif

- (void)showMessage:(NSString *)message subtitle:(NSString *)subtitle {
    dispatch_async(dispatch_get_main_queue(), ^{
        UIAlertController *alert = [UIAlertController alertControllerWithTitle:message message:subtitle preferredStyle:UIAlertControllerStyleAlert];
        [alert addAction:[UIAlertAction actionWithTitle:@"k"
                                                  style:UIAlertActionStyleDefault
                                                handler:nil]];
        [self presentViewController:alert animated:YES completion:nil];
    });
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
        for (BarButton *button in self.barButtons) {
            button.keyAppearance = keyAppearance;
        }
        UIColor *tintColor = keyAppearance == UIKeyboardAppearanceLight ? UIColor.blackColor : UIColor.whiteColor;
        for (UIControl *control in self.barControls) {
            control.tintColor = tintColor;
        }
    }];
    UIView *oldBarView = self.termView.inputAccessoryView;
    if (UserPreferences.shared.hideExtraKeysWithExternalKeyboard && self.hasExternalKeyboard) {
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
    return UserPreferences.shared.hideStatusBar;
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
    if (@available(iOS 15.0, *))
        return; // UIKit's layout guide handles keyboard movement and safe areas.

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

- (void)setHasExternalKeyboard:(BOOL)hasExternalKeyboard {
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
        [self setBarHorizontalPadding:6 verticalPadding:6 buttonWidth:32];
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
    });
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
        button.accessibilityLabel = title;
        [button setUpKeyAppearance];
        button.keyAppearance = UserPreferences.shared.keyboardAppearance;
        [button addTarget:self action:@selector(pressExtraKey:) forControlEvents:UIControlEventPrimaryActionTriggered];
        CGFloat titleWidth = ceil([title sizeWithAttributes:@{NSFontAttributeName: font}].width) + 12;
        [button.widthAnchor constraintGreaterThanOrEqualToAnchor:self.infoButton.widthAnchor].active = YES;
        [button.widthAnchor constraintGreaterThanOrEqualToConstant:titleWidth].active = YES;
        if (button.toggleable && self.termView.altKey == nil)
            self.termView.altKey = button;
        [stack addArrangedSubview:button];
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
                [self.termView insertText:text];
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
    [self.view addSubview:compose];
    self.terminalAboveKeyboard.active = NO;
    [NSLayoutConstraint activateConstraints:@[
        [compose.leadingAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.leadingAnchor],
        [compose.trailingAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.trailingAnchor],
        [compose.bottomAnchor constraintEqualToAnchor:self.view.keyboardLayoutGuide.topAnchor],
        [self.termView.bottomAnchor constraintEqualToAnchor:compose.topAnchor],
    ]];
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
        // Each window has its own session, so new and close window stand in
        // for tabs where the system supports several windows (iPad).
        if (UIApplication.sharedApplication.supportsMultipleScenes) {
            [commands addObject:
             [UIKeyCommand commandWithTitle:@"New Window" image:nil action:@selector(newWindow:) input:@"t" modifierFlags:UIKeyModifierCommand propertyList:nil]];
            [commands addObject:
             [UIKeyCommand commandWithTitle:@"Close Window" image:nil action:@selector(closeWindow:) input:@"w" modifierFlags:UIKeyModifierCommand propertyList:nil]];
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

- (void)setSessionTerminal:(Terminal *)sessionTerminal {
    if (_terminal == _sessionTerminal)
        self.terminal = sessionTerminal;
    _sessionTerminal = sessionTerminal;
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
