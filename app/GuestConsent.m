// The native consent prompt (see GuestConsent.h).
//
// Grants come only from the button handlers below. The prompt has its own
// opaque window above the app's windows, shows only text the app renders
// itself (guest-supplied parts are escaped and labelled), makes Deny the
// default for Return and Escape, keeps the Allow buttons inert for 600 ms after
// any touch, move, focus change or activation, and is withdrawn when the app
// leaves the foreground.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <UIKit/UIKit.h>
#import <LocalAuthentication/LocalAuthentication.h>
#include <stdlib.h>
#import "GuestConsent.h"
#import "GuestPolicy.h"
#import "GuestActivity.h"
#import "GuestCommandsSupport.h"
#include "kernel/task.h"

#define CONSENT_TIMEOUT 60.0
#define CONSENT_HARD_LIMIT 180.0
#define CONSENT_SETTLE 5.0
#define CONSENT_POLL 0.1
#define CONSENT_DISMISS_LIMIT 5.0
#define CONSENT_INERT 0.6
#define CONSENT_TARGET_CHARS 120
#define CONSENT_DETAIL_CHARS 400
#define CONSENT_PROCESS_CHARS 160

static NSString *escaped(const char *text, size_t limit) {
    char *result = guest_display_escape(text != NULL ? text : "", limit);
    NSString *string = result != NULL ? [NSString stringWithUTF8String:result] : nil;
    free(result);
    return string ?: @"";
}

// --- Request ---

@interface GuestConsentRequest : NSObject
@property (nonatomic) enum guest_capability capability;
@property (nonatomic) NSString *target, *detail, *process;
@property (nonatomic) BOOL offerSession, offerHold, needsAuth, idn, insecure, test, savedSignins;
// Set while the user authenticates after Allow, so the timeout waits.
@property (atomic) BOOL authenticating;
@end

@implementation GuestConsentRequest
@end

// --- Prompt ---

@interface GuestConsentViewController : UIViewController
- (instancetype)initWithRequest:(GuestConsentRequest *)request completion:(void (^)(enum guest_answer))completion;
- (void)finish:(enum guest_answer)answer;
// Restarts the inert period of the Allow buttons.
- (void)arm;
- (BOOL)isAllowButton:(UIView *)view;
@end

// Every touch that begins anywhere but on an Allow button that is already
// live restarts the inert period, so taps already in progress (a game drawn
// by a program, typing) cannot land on Allow.
@interface GuestConsentWindow : UIWindow
@end

@implementation GuestConsentWindow

- (void)sendEvent:(UIEvent *)event {
    GuestConsentViewController *controller = (GuestConsentViewController *) self.rootViewController;
    if (event.type == UIEventTypeTouches && [controller isKindOfClass:GuestConsentViewController.class]) {
        for (UITouch *touch in [event touchesForWindow:self]) {
            if (touch.phase != UITouchPhaseBegan)
                continue;
            UIView *view = touch.view;
            while (view != nil && ![view isKindOfClass:UIButton.class])
                view = view.superview;
            if (!([controller isAllowButton:view] && ((UIButton *) view).enabled))
                [controller arm];
        }
    }
    [super sendEvent:event];
}

@end

@implementation GuestConsentViewController {
    GuestConsentRequest *_request;
    void (^_completion)(enum guest_answer);
    NSArray<UIButton *> *_allowButtons;
    UIButton *_denyButton;
    UIButton *_holdButton; // "Deny for Now", or nil
    UIView *_card;
    UIScrollView *_scroll;
    UIStackView *_buttons;
    CGRect _cardFrame;
    NSUInteger _armGeneration;
    NSTimeInterval _keysLiveAt;
    NSUInteger _keyRetakes;
    BOOL _done;
}

- (instancetype)initWithRequest:(GuestConsentRequest *)request completion:(void (^)(enum guest_answer))completion {
    if (self = [super initWithNibName:nil bundle:nil]) {
        _request = request;
        _completion = [completion copy];
    }
    return self;
}

- (void)dealloc {
    [NSNotificationCenter.defaultCenter removeObserver:self];
}

static UILabel *make_label(NSString *text, UIFont *font, UIColor *color) {
    UILabel *label = [UILabel new];
    label.text = text;
    label.font = font;
    label.textColor = color;
    label.numberOfLines = 0;
    label.lineBreakMode = NSLineBreakByWordWrapping;
    label.adjustsFontForContentSizeCategory = YES;
    return label;
}

static UIFont *bold_font(UIFontTextStyle style) {
    UIFontDescriptor *descriptor = [[UIFontDescriptor preferredFontDescriptorWithTextStyle:style]
            fontDescriptorWithSymbolicTraits:UIFontDescriptorTraitBold];
    return [UIFont fontWithDescriptor:descriptor size:0];
}

static NSString *target_kind(enum guest_capability capability) {
    switch (guest_capability_get(capability)->key_kind) {
        case GUEST_KEY_HOST: return @"Host";
        case GUEST_KEY_SCHEME: return @"Link type";
        case GUEST_KEY_NAME: return @"Shortcut";
        case GUEST_KEY_NONE: break;
    }
    return @"";
}

- (UIButton *)buttonWithTitle:(NSString *)title action:(SEL)action bold:(BOOL)bold {
    UIButton *button = [UIButton buttonWithType:UIButtonTypeSystem];
    [button setTitle:title forState:UIControlStateNormal];
    button.titleLabel.font = bold ? bold_font(UIFontTextStyleBody) : [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
    button.titleLabel.adjustsFontForContentSizeCategory = YES;
    button.titleLabel.numberOfLines = 0;
    button.titleLabel.textAlignment = NSTextAlignmentCenter;
    [button.heightAnchor constraintGreaterThanOrEqualToConstant:44].active = YES;
    [button addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
    return button;
}

- (BOOL)isAllowButton:(UIView *)view {
    return view != nil && [_allowButtons containsObject:(UIButton *) view];
}

- (void)viewDidLoad {
    [super viewDidLoad];
    const struct guest_capability_info *info = guest_capability_get(_request.capability);
    // Opaque: nothing a program draws in the terminal shows around the card,
    // so nothing can be read as part of it.
    self.view.backgroundColor = UIColor.systemGroupedBackgroundColor;
    self.view.accessibilityViewIsModal = YES;

    UIView *card = [UIView new];
    card.translatesAutoresizingMaskIntoConstraints = NO;
    card.backgroundColor = UIColor.secondarySystemGroupedBackgroundColor;
    card.layer.cornerRadius = 14;
    card.clipsToBounds = YES;
    [self.view addSubview:card];
    _card = card;

    UIStackView *content = [UIStackView new];
    content.axis = UILayoutConstraintAxisVertical;
    content.spacing = 8;
    content.translatesAutoresizingMaskIntoConstraints = NO;
    if (_request.test)
        [content addArrangedSubview:make_label(@"TEST REQUEST: allowing grants nothing",
                bold_font(UIFontTextStyleHeadline), UIColor.systemRedColor)];
    [content addArrangedSubview:make_label([@"A Linux program asks to use: " stringByAppendingString:@(info->title)],
            bold_font(UIFontTextStyleTitle3), UIColor.labelColor)];
    // The target first, whole: the end of a host decides who it is.
    if (_request.target.length > 0) {
        [content addArrangedSubview:make_label(target_kind(_request.capability),
                [UIFont preferredFontForTextStyle:UIFontTextStyleCaption1], UIColor.secondaryLabelColor)];
        UILabel *target = make_label(_request.target, bold_font(UIFontTextStyleTitle2), UIColor.labelColor);
        target.lineBreakMode = NSLineBreakByCharWrapping;
        [content addArrangedSubview:target];
    }
    NSMutableArray<NSString *> *notes = [NSMutableArray array];
    if (_request.savedSignins)
        [notes addObject:@"Uses your saved sign-ins: this page has the cookies and storage Termios keeps between "
                "sessions. Scripts the program runs here act as whoever is signed in to this host in Termios, and "
                "can read that account's cookies."];
    if (_request.idn)
        [notes addObject:@"International domain name, shown in its ASCII form."];
    if (_request.insecure)
        [notes addObject:@"Not encrypted (http)."];
    if (_request.needsAuth)
        [notes addObject:@"Allowing asks you to confirm, then for Face ID, Touch ID or the device passcode."];
    if (_request.offerSession)
        [notes addObject:[NSString stringWithFormat:@"\u201CAllow All Programs for Now\u201D lets every Linux "
                "program do this without asking, not only this one, until Termios goes to the background or "
                "%d minutes pass without it being used.", (int) (GUEST_SESSION_IDLE_SECONDS / 60)]];
    if (_request.offerHold)
        [notes addObject:[NSString stringWithFormat:@"\u201CDeny for Now\u201D refuses this for every Linux "
                "program without asking until Termios goes to the background or %d minutes pass without a "
                "request for it. Settings stay as they are.", (int) (GUEST_SESSION_IDLE_SECONDS / 60)]];
    for (NSString *note in notes)
        [content addArrangedSubview:make_label([@"\u26A0\uFE0E " stringByAppendingString:note],
                bold_font(UIFontTextStyleFootnote), UIColor.labelColor)];
    if (_request.detail.length > 0) {
        [content addArrangedSubview:make_label(@"Details, as the program gives them:",
                [UIFont preferredFontForTextStyle:UIFontTextStyleCaption1], UIColor.secondaryLabelColor)];
        UIFont *mono = [[UIFontMetrics metricsForTextStyle:UIFontTextStyleFootnote]
                scaledFontForFont:[UIFont monospacedSystemFontOfSize:13 weight:UIFontWeightRegular]];
        UILabel *detail = make_label(_request.detail, mono, UIColor.labelColor);
        detail.lineBreakMode = NSLineBreakByCharWrapping;
        detail.backgroundColor = UIColor.tertiarySystemFillColor;
        [content addArrangedSubview:detail];
    }
    [content addArrangedSubview:make_label(@(info->summary),
            [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote], UIColor.secondaryLabelColor)];
    [content addArrangedSubview:make_label([@"Program (name it gives itself): " stringByAppendingString:
            _request.process], [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote], UIColor.secondaryLabelColor)];
    [content addArrangedSubview:make_label(@"Termios asks only on this screen, never in the terminal or in an "
            "alert from a Linux program.", [UIFont preferredFontForTextStyle:UIFontTextStyleCaption2],
            UIColor.secondaryLabelColor)];

    UIScrollView *scroll = [UIScrollView new];
    scroll.translatesAutoresizingMaskIntoConstraints = NO;
    scroll.alwaysBounceVertical = NO;
    [scroll addSubview:content];
    [card addSubview:scroll];
    _scroll = scroll;

    _denyButton = [self buttonWithTitle:@"Deny" action:@selector(denyTapped) bold:YES];
    NSMutableArray<UIButton *> *allow = [NSMutableArray array];
    [allow addObject:[self buttonWithTitle:@"Allow Once" action:@selector(allowOnceTapped) bold:NO]];
    if (_request.offerSession)
        [allow addObject:[self buttonWithTitle:@"Allow All Programs for Now" action:@selector(allowSessionTapped) bold:NO]];
    _allowButtons = allow;
    NSMutableArray<UIButton *> *all = [NSMutableArray arrayWithObject:_denyButton];
    if (_request.offerHold) {
        _holdButton = [self buttonWithTitle:@"Deny for Now" action:@selector(holdTapped) bold:NO];
        [all addObject:_holdButton];
    }
    [all addObjectsFromArray:allow];
    UIStackView *buttons = [[UIStackView alloc] initWithArrangedSubviews:all];
    buttons.spacing = 4;
    buttons.distribution = UIStackViewDistributionFillEqually;
    buttons.translatesAutoresizingMaskIntoConstraints = NO;
    [card addSubview:buttons];
    _buttons = buttons;
    [self layoutButtons];

    // Pinned to the safe area only: the keyboard, which programs can raise
    // and lower, never moves the card (the prompt takes the keyboard away).
    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    NSLayoutConstraint *preferredWidth = [card.widthAnchor constraintEqualToConstant:420];
    preferredWidth.priority = UILayoutPriorityDefaultHigh;
    NSLayoutConstraint *contentHeight = [scroll.heightAnchor constraintEqualToAnchor:content.heightAnchor];
    contentHeight.priority = UILayoutPriorityDefaultLow;
    [NSLayoutConstraint activateConstraints:@[
        [card.centerXAnchor constraintEqualToAnchor:safe.centerXAnchor],
        [card.centerYAnchor constraintEqualToAnchor:safe.centerYAnchor],
        preferredWidth,
        [card.leadingAnchor constraintGreaterThanOrEqualToAnchor:safe.leadingAnchor constant:12],
        [card.trailingAnchor constraintLessThanOrEqualToAnchor:safe.trailingAnchor constant:-12],
        [card.topAnchor constraintGreaterThanOrEqualToAnchor:safe.topAnchor constant:12],
        [card.bottomAnchor constraintLessThanOrEqualToAnchor:safe.bottomAnchor constant:-12],
        [scroll.topAnchor constraintEqualToAnchor:card.topAnchor constant:16],
        [scroll.leadingAnchor constraintEqualToAnchor:card.leadingAnchor constant:16],
        [scroll.trailingAnchor constraintEqualToAnchor:card.trailingAnchor constant:-16],
        contentHeight,
        [content.topAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.topAnchor],
        [content.bottomAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.bottomAnchor],
        [content.leadingAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.leadingAnchor],
        [content.trailingAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.trailingAnchor],
        [content.widthAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.widthAnchor],
        [buttons.topAnchor constraintEqualToAnchor:scroll.bottomAnchor constant:10],
        [buttons.leadingAnchor constraintEqualToAnchor:card.leadingAnchor constant:16],
        [buttons.trailingAnchor constraintEqualToAnchor:card.trailingAnchor constant:-16],
        [buttons.bottomAnchor constraintEqualToAnchor:card.bottomAnchor constant:-10],
    ]];

    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    [center addObserver:self selector:@selector(willResignActive) name:UIApplicationWillResignActiveNotification object:nil];
    [center addObserver:self selector:@selector(arm) name:UIApplicationDidBecomeActiveNotification object:nil];
    [center addObserver:self selector:@selector(didEnterBackground) name:UIApplicationDidEnterBackgroundNotification object:nil];
    [center addObserver:self selector:@selector(arm) name:UIKeyboardWillChangeFrameNotification object:nil];
    [center addObserver:self selector:@selector(windowResignedKey:) name:UIWindowDidResignKeyNotification object:nil];
    [self setAllowEnabled:NO];
}

// Side by side when the screen is short (landscape phones), stacked otherwise.
- (void)layoutButtons {
    _buttons.axis = self.traitCollection.verticalSizeClass == UIUserInterfaceSizeClassCompact ?
            UILayoutConstraintAxisHorizontal : UILayoutConstraintAxisVertical;
}

- (void)traitCollectionDidChange:(UITraitCollection *)previous {
    [super traitCollectionDidChange:previous];
    [self layoutButtons];
    [self arm];
}

- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    [self becomeFirstResponder];
    UIAccessibilityPostNotification(UIAccessibilityScreenChangedNotification, _denyButton);
    [_scroll flashScrollIndicators];
    // Someone typing when the prompt appears must not deny by accident.
    _keysLiveAt = NSProcessInfo.processInfo.systemUptime + CONSENT_INERT;
    [self arm];
}

// Any move of the card moves the buttons: the inert period starts again.
- (void)viewDidLayoutSubviews {
    [super viewDidLayoutSubviews];
    if (!CGRectEqualToRect(_card.frame, _cardFrame)) {
        _cardFrame = _card.frame;
        [self arm];
    }
}

// The prompt keeps the keyboard focus: Return and Escape must reach it. A
// window that keeps taking focus back gets it after a few rounds; the buttons
// stay inert while that goes on.
- (void)windowResignedKey:(NSNotification *)notification {
    UIWindow *window = self.view.window;
    if (notification.object != window || _done || window == nil || window.hidden)
        return;
    [self arm];
    if (++_keyRetakes > 5)
        return;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (!self->_done && !window.hidden) {
            [window makeKeyWindow];
            [self becomeFirstResponder];
        }
    });
}

- (BOOL)canBecomeFirstResponder {
    return YES;
}

// Return and Escape mean Deny; Return never means Allow.
- (NSArray<UIKeyCommand *> *)keyCommands {
    UIKeyCommand *enter = [UIKeyCommand keyCommandWithInput:@"\r" modifierFlags:0 action:@selector(denyKey)];
    UIKeyCommand *escape = [UIKeyCommand keyCommandWithInput:UIKeyInputEscape modifierFlags:0 action:@selector(denyKey)];
    enter.wantsPriorityOverSystemBehavior = YES;
    escape.wantsPriorityOverSystemBehavior = YES;
    return @[enter, escape];
}

- (void)setAllowEnabled:(BOOL)enabled {
    for (UIButton *button in _allowButtons)
        button.enabled = enabled;
}

// The Allow buttons take taps only after CONSENT_INERT seconds in which the
// prompt was visible, the app active, the card still and no other touch began.
- (void)arm {
    NSUInteger generation = ++_armGeneration;
    [self setAllowEnabled:NO];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (CONSENT_INERT * NSEC_PER_SEC)),
            dispatch_get_main_queue(), ^{
        if (generation == self->_armGeneration && !self->_request.authenticating && !self->_done &&
                UIApplication.sharedApplication.applicationState == UIApplicationStateActive)
            [self setAllowEnabled:YES];
    });
}

- (void)willResignActive {
    _armGeneration++;
    [self setAllowEnabled:NO];
}

- (void)didEnterBackground {
    [self finish:GUEST_ANSWER_UNAVAILABLE];
}

- (void)finish:(enum guest_answer)answer {
    if (_done)
        return;
    // The completion closes the window that owns this controller.
    __attribute__((objc_precise_lifetime)) GuestConsentViewController *keep = self;
    (void) keep;
    _done = YES;
    [self setAllowEnabled:NO];
    _denyButton.enabled = NO;
    _holdButton.enabled = NO;
    void (^completion)(enum guest_answer) = _completion;
    _completion = nil;
    if (completion != nil)
        completion(answer);
}

// Keys pressed in the first moments after the prompt appears are ignored.
- (void)denyKey {
    if (_keysLiveAt > 0 && NSProcessInfo.processInfo.systemUptime >= _keysLiveAt)
        [self denyTapped];
}

- (void)denyTapped {
    if (!_request.authenticating)
        [self finish:GUEST_ANSWER_DENY];
}

- (void)holdTapped {
    if (!_request.authenticating)
        [self finish:GUEST_ANSWER_HOLD];
}

- (void)allow:(enum guest_answer)answer {
    if (_done || _request.authenticating)
        return;
    if (!_request.needsAuth) {
        [self finish:answer];
        return;
    }
    // Face ID is passive, so a second deliberate tap in another place comes
    // before it; the timeout waits while this goes on.
    _request.authenticating = YES;
    [self setAllowEnabled:NO];
    _denyButton.enabled = NO;
    _holdButton.enabled = NO;
    NSString *what = @(guest_capability_get(_request.capability)->title);
    if (_request.target.length > 0)
        what = [what stringByAppendingFormat:@": %@", _request.target];
    NSString *message = [@"Allow a Linux program to use " stringByAppendingString:what];
    if (_request.savedSignins)
        message = [message stringByAppendingString:@", with your saved sign-ins"];
    UIAlertController *confirm = [UIAlertController alertControllerWithTitle:@"Confirm"
            message:message
            preferredStyle:UIAlertControllerStyleAlert];
    [confirm addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel
            handler:^(UIAlertAction *action) {
        self->_request.authenticating = NO;
        [self finish:GUEST_ANSWER_DENY];
    }]];
    [confirm addAction:[UIAlertAction actionWithTitle:@"Confirm" style:UIAlertActionStyleDefault
            handler:^(UIAlertAction *action) {
        // The reason names the capability and target for Touch ID and the
        // passcode screen.
        guest_consent_authenticate([@"Allow a Linux program to use " stringByAppendingString:what],
                ^(BOOL success, NSString *error) {
            self->_request.authenticating = NO;
            [self finish:success ? answer : GUEST_ANSWER_AUTH_FAILED];
        });
    }]];
    [self presentViewController:confirm animated:YES completion:nil];
}

- (void)allowOnceTapped {
    [self allow:GUEST_ANSWER_ONCE];
}

- (void)allowSessionTapped {
    [self allow:GUEST_ANSWER_SESSION];
}

@end

// --- Window ---

static UIWindow *consent_window;
static __weak UIWindow *previous_key_window;

static UIWindowScene *active_scene(void) {
    if (UIApplication.sharedApplication.applicationState != UIApplicationStateActive)
        return nil;
    for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
        if (scene.activationState == UISceneActivationStateForegroundActive &&
                [scene isKindOfClass:UIWindowScene.class])
            return (UIWindowScene *) scene;
    }
    return nil;
}

static void show_window(UIViewController *controller, UIWindowScene *scene) {
    for (UIWindow *window in scene.windows) {
        if (window.isKeyWindow)
            previous_key_window = window;
    }
    consent_window = [[GuestConsentWindow alloc] initWithWindowScene:scene];
    consent_window.windowLevel = UIWindowLevelAlert + 100;
    consent_window.rootViewController = controller;
    [consent_window makeKeyAndVisible];
}

static void hide_window(void) {
    consent_window.hidden = YES;
    consent_window = nil;
    UIWindow *previous = previous_key_window;
    if (previous != nil && !previous.hidden)
        [previous makeKeyWindow];
    previous_key_window = nil;
}

bool guest_consent_showing(void) {
    return consent_window != nil;
}

bool guest_policy_owns_window(UIWindow *window) {
    return window != nil && (window == consent_window || guest_activity_is_indicator_window(window));
}

void guest_consent_authenticate(NSString *reason, void (^done)(BOOL success, NSString *error)) {
    LAContext *context = [LAContext new];
    NSError *error = nil;
    if (![context canEvaluatePolicy:LAPolicyDeviceOwnerAuthentication error:&error]) {
        done(NO, error.localizedDescription ?: @"Device owner authentication is not available.");
        return;
    }
    [context evaluatePolicy:LAPolicyDeviceOwnerAuthentication localizedReason:reason
            reply:^(BOOL success, NSError *failure) {
        NSString *message = failure.localizedDescription;
        (void) context;
        dispatch_async(dispatch_get_main_queue(), ^{
            done(success, message);
        });
    }];
}

// --- Prompt handler (guest thread) ---

// The detail as shown: escaped, and for labelled rows one escaped line per row.
static NSString *detail_text(const struct guest_prompt *prompt) {
    if (prompt->detail == NULL)
        return @"";
    NSString *rows = prompt->rows ? @(prompt->detail) : nil;
    if (rows == nil) // plain text, or rows that are not valid UTF-8
        return escaped(prompt->detail, CONSENT_DETAIL_CHARS);
    NSMutableArray<NSString *> *lines = [NSMutableArray array];
    for (NSString *row in [rows componentsSeparatedByString:@GUEST_POLICY_ROW])
        [lines addObject:escaped(row.UTF8String, CONSENT_DETAIL_CHARS)];
    return [lines componentsJoinedByString:@"\n"];
}

// Also cancelled by a fatal signal to a process whose request came from a
// device open (open(2) has no cancellation token).
static bool request_cancelled(void) {
    if (guest_cancelled() || guest_policy_requester_gone())
        return true;
    struct task *task = current;
    if (task == NULL)
        return false;
    sigset_t_ fatal = sig_mask(SIGINT_) | sig_mask(SIGTERM_) | sig_mask(SIGHUP_) | sig_mask(SIGQUIT_) |
            sig_mask(SIGKILL_);
    // The thread's own signals and the process's (kill, the terminal's
    // Ctrl-C and SIGHUP go to the process), blocked ones included.
    return (task_pending_signals(task) & fatal) != 0;
}

static enum guest_answer consent_prompt(const struct guest_prompt *prompt) {
    GuestConsentRequest *request = [GuestConsentRequest new];
    request.capability = prompt->capability;
    request.target = escaped(prompt->target, CONSENT_TARGET_CHARS);
    request.detail = detail_text(prompt);
    request.process = escaped(prompt->process, CONSENT_PROCESS_CHARS);
    request.offerSession = prompt->offer_session;
    request.offerHold = prompt->offer_hold;
    request.needsAuth = prompt->needs_auth;
    request.idn = prompt->idn;
    request.insecure = prompt->insecure;
    request.test = prompt->test;
    request.savedSignins = prompt->saved_signins;

    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    // Main-thread state: the first answer wins.
    __block enum guest_answer answer = GUEST_ANSWER_TIMEOUT;
    __block BOOL finished = NO;
    __block BOOL showing = NO;
    void (^finish)(enum guest_answer) = ^(enum guest_answer result) {
        if (finished)
            return;
        finished = YES;
        answer = result;
        if (showing)
            hide_window();
        showing = NO;
        dispatch_semaphore_signal(done);
    };
    // Under a system alert, Control Center or a call banner the app is only
    // briefly inactive: wait for it to come back before giving up.
    __block double settle = CONSENT_SETTLE;
    __block void (^present)(void);
    void (^attempt)(void) = ^{
        if (finished)
            return;
        UIWindowScene *scene = active_scene();
        if (scene != nil && consent_window == nil) {
            GuestConsentViewController *controller = [[GuestConsentViewController alloc] initWithRequest:request
                    completion:finish];
            show_window(controller, scene);
            showing = YES;
            return;
        }
        if (settle <= 0 || UIApplication.sharedApplication.applicationState == UIApplicationStateBackground) {
            finish(GUEST_ANSWER_UNAVAILABLE);
            return;
        }
        settle -= CONSENT_POLL;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (CONSENT_POLL * NSEC_PER_SEC)),
                dispatch_get_main_queue(), present);
    };
    present = attempt;
    dispatch_async(dispatch_get_main_queue(), attempt);
    double waited = 0, total = 0;
    while (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t) (CONSENT_POLL * NSEC_PER_SEC))) != 0) {
        // Confirming and authenticating after Allow do not count against the
        // timeout, up to a hard limit for the whole prompt.
        total += CONSENT_POLL;
        if (!request.authenticating)
            waited += CONSENT_POLL;
        bool cancelled = request_cancelled();
        if (!cancelled && waited < CONSENT_TIMEOUT && total < CONSENT_HARD_LIMIT)
            continue;
        enum guest_answer reason = cancelled ? GUEST_ANSWER_CANCELLED : GUEST_ANSWER_TIMEOUT;
        dispatch_async(dispatch_get_main_queue(), ^{
            finish(reason);
        });
        // Never wait on a main thread that is itself stuck.
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW,
                (int64_t) (CONSENT_DISMISS_LIMIT * NSEC_PER_SEC))) != 0)
            return reason;
        break;
    }
    present = nil;
    return answer;
}

void guest_policy_open_link(NSString *link) {
    NSString *text = [link copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSURL *url = nil;
        if (guest_policy_check_open_url(-1, "terminal link", text.UTF8String ?: "", false, &url) != 0 || url == nil)
            return;
        dispatch_async(dispatch_get_main_queue(), ^{
            [UIApplication.sharedApplication openURL:url options:@{} completionHandler:nil];
        });
    });
}

void guest_consent_install(void) {
    guest_policy_set_prompt_handler(consent_prompt, request_cancelled);
}

#endif
