// The native consent prompt (see GuestConsent.h).
//
// Grants come only from the button handlers below. The prompt has its own
// window above the app's windows, shows only text the app renders itself
// (guest-supplied parts are escaped and labelled), makes Deny the default for
// Return and Escape, keeps the Allow buttons inert for 600 ms after it appears
// or the app becomes active, and is withdrawn when the app leaves the
// foreground.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <UIKit/UIKit.h>
#import <LocalAuthentication/LocalAuthentication.h>
#include <stdlib.h>
#import "GuestConsent.h"
#import "GuestPolicy.h"
#import "GuestActivity.h"
#import "GuestCommandsSupport.h"

#define CONSENT_TIMEOUT 60.0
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
@property (nonatomic) BOOL offerSession, needsAuth, idn, insecure, test;
@end

@implementation GuestConsentRequest
@end

// --- Prompt ---

@interface GuestConsentViewController : UIViewController
- (instancetype)initWithRequest:(GuestConsentRequest *)request completion:(void (^)(enum guest_answer))completion;
- (void)finish:(enum guest_answer)answer;
@end

@implementation GuestConsentViewController {
    GuestConsentRequest *_request;
    void (^_completion)(enum guest_answer);
    NSArray<UIButton *> *_allowButtons;
    UIButton *_denyButton;
    NSUInteger _armGeneration;
    BOOL _authenticating;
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

- (void)viewDidLoad {
    [super viewDidLoad];
    const struct guest_capability_info *info = guest_capability_get(_request.capability);
    self.view.backgroundColor = [UIColor colorWithWhite:0 alpha:0.45];
    self.view.accessibilityViewIsModal = YES;

    UIView *card = [UIView new];
    card.translatesAutoresizingMaskIntoConstraints = NO;
    card.backgroundColor = UIColor.systemBackgroundColor;
    card.layer.cornerRadius = 14;
    card.clipsToBounds = YES;
    [self.view addSubview:card];

    UIStackView *content = [UIStackView new];
    content.axis = UILayoutConstraintAxisVertical;
    content.spacing = 8;
    content.translatesAutoresizingMaskIntoConstraints = NO;
    [content addArrangedSubview:make_label(@"TermiOS permission",
            [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote], UIColor.secondaryLabelColor)];
    [content addArrangedSubview:make_label([@"A Linux program asks to use: " stringByAppendingString:@(info->title)],
            bold_font(UIFontTextStyleTitle3), UIColor.labelColor)];
    [content addArrangedSubview:make_label(@(info->summary),
            [UIFont preferredFontForTextStyle:UIFontTextStyleSubheadline], UIColor.secondaryLabelColor)];
    if (_request.target.length > 0) {
        [content setCustomSpacing:14 afterView:content.arrangedSubviews.lastObject];
        [content addArrangedSubview:make_label(target_kind(_request.capability),
                [UIFont preferredFontForTextStyle:UIFontTextStyleCaption1], UIColor.secondaryLabelColor)];
        UILabel *target = make_label(_request.target, bold_font(UIFontTextStyleTitle2), UIColor.labelColor);
        target.numberOfLines = 2;
        target.lineBreakMode = NSLineBreakByTruncatingMiddle;
        [content addArrangedSubview:target];
    }
    if (_request.detail.length > 0) {
        UILabel *detail = make_label(_request.detail, [UIFont monospacedSystemFontOfSize:13 weight:UIFontWeightRegular],
                UIColor.labelColor);
        detail.lineBreakMode = NSLineBreakByCharWrapping;
        [content addArrangedSubview:detail];
    }
    NSMutableArray<NSString *> *notes = [NSMutableArray array];
    if (_request.idn)
        [notes addObject:@"International domain name, shown in its ASCII form."];
    if (_request.insecure)
        [notes addObject:@"Not encrypted (http)."];
    if (_request.needsAuth)
        [notes addObject:@"Allowing asks for Face ID, Touch ID or the device passcode."];
    if (_request.test)
        [notes addObject:@"Test request from termios-permissions: allowing grants nothing."];
    for (NSString *note in notes)
        [content addArrangedSubview:make_label(note, bold_font(UIFontTextStyleFootnote), UIColor.systemOrangeColor)];
    [content addArrangedSubview:make_label([@"Requested by, as the program names itself: " stringByAppendingString:
            _request.process], [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote], UIColor.secondaryLabelColor)];
    [content addArrangedSubview:make_label(@"TermiOS asks only in this form, never in the terminal or in an alert "
            "from a Linux program.", [UIFont preferredFontForTextStyle:UIFontTextStyleCaption2],
            UIColor.tertiaryLabelColor)];

    UIScrollView *scroll = [UIScrollView new];
    scroll.translatesAutoresizingMaskIntoConstraints = NO;
    scroll.alwaysBounceVertical = NO;
    [scroll addSubview:content];
    [card addSubview:scroll];

    _denyButton = [self buttonWithTitle:@"Deny" action:@selector(denyTapped) bold:YES];
    NSMutableArray<UIButton *> *allow = [NSMutableArray array];
    [allow addObject:[self buttonWithTitle:@"Allow Once" action:@selector(allowOnceTapped) bold:NO]];
    if (_request.offerSession)
        [allow addObject:[self buttonWithTitle:@"Allow for This Session" action:@selector(allowSessionTapped) bold:NO]];
    _allowButtons = allow;
    UIStackView *buttons = [[UIStackView alloc] initWithArrangedSubviews:[@[_denyButton] arrayByAddingObjectsFromArray:allow]];
    buttons.axis = UILayoutConstraintAxisVertical;
    buttons.spacing = 4;
    buttons.translatesAutoresizingMaskIntoConstraints = NO;
    [card addSubview:buttons];

    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    NSLayoutConstraint *preferredWidth = [card.widthAnchor constraintEqualToConstant:400];
    preferredWidth.priority = UILayoutPriorityDefaultHigh;
    // Centred when there is room; always above the keyboard and anything
    // attached to it, should a keyboard still be on screen.
    NSLayoutConstraint *centered = [card.centerYAnchor constraintEqualToAnchor:safe.centerYAnchor];
    centered.priority = UILayoutPriorityDefaultHigh - 50;
    NSLayoutConstraint *contentHeight = [scroll.heightAnchor constraintEqualToAnchor:content.heightAnchor];
    contentHeight.priority = UILayoutPriorityDefaultLow;
    [NSLayoutConstraint activateConstraints:@[
        [card.centerXAnchor constraintEqualToAnchor:safe.centerXAnchor],
        centered,
        preferredWidth,
        [card.leadingAnchor constraintGreaterThanOrEqualToAnchor:safe.leadingAnchor constant:16],
        [card.trailingAnchor constraintLessThanOrEqualToAnchor:safe.trailingAnchor constant:-16],
        [card.topAnchor constraintGreaterThanOrEqualToAnchor:safe.topAnchor constant:16],
        [card.bottomAnchor constraintLessThanOrEqualToAnchor:safe.bottomAnchor constant:-16],
        [card.bottomAnchor constraintLessThanOrEqualToAnchor:self.view.keyboardLayoutGuide.topAnchor constant:-16],
        [scroll.topAnchor constraintEqualToAnchor:card.topAnchor constant:20],
        [scroll.leadingAnchor constraintEqualToAnchor:card.leadingAnchor constant:20],
        [scroll.trailingAnchor constraintEqualToAnchor:card.trailingAnchor constant:-20],
        contentHeight,
        [content.topAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.topAnchor],
        [content.bottomAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.bottomAnchor],
        [content.leadingAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.leadingAnchor],
        [content.trailingAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.trailingAnchor],
        [content.widthAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.widthAnchor],
        [buttons.topAnchor constraintEqualToAnchor:scroll.bottomAnchor constant:12],
        [buttons.leadingAnchor constraintEqualToAnchor:card.leadingAnchor constant:20],
        [buttons.trailingAnchor constraintEqualToAnchor:card.trailingAnchor constant:-20],
        [buttons.bottomAnchor constraintEqualToAnchor:card.bottomAnchor constant:-12],
    ]];

    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    [center addObserver:self selector:@selector(willResignActive) name:UIApplicationWillResignActiveNotification object:nil];
    [center addObserver:self selector:@selector(didBecomeActive) name:UIApplicationDidBecomeActiveNotification object:nil];
    [center addObserver:self selector:@selector(didEnterBackground) name:UIApplicationDidEnterBackgroundNotification object:nil];
    [self setAllowEnabled:NO];
}

- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    [self becomeFirstResponder];
    UIAccessibilityPostNotification(UIAccessibilityScreenChangedNotification, _denyButton);
    [self arm];
}

- (BOOL)canBecomeFirstResponder {
    return YES;
}

// Return and Escape mean Deny; Return never means Allow.
- (NSArray<UIKeyCommand *> *)keyCommands {
    UIKeyCommand *enter = [UIKeyCommand keyCommandWithInput:@"\r" modifierFlags:0 action:@selector(denyTapped)];
    UIKeyCommand *escape = [UIKeyCommand keyCommandWithInput:UIKeyInputEscape modifierFlags:0 action:@selector(denyTapped)];
    enter.wantsPriorityOverSystemBehavior = YES;
    escape.wantsPriorityOverSystemBehavior = YES;
    return @[enter, escape];
}

- (void)setAllowEnabled:(BOOL)enabled {
    for (UIButton *button in _allowButtons)
        button.enabled = enabled;
}

// The Allow buttons take taps only after the prompt has been visible, with
// the app active, for CONSENT_INERT seconds.
- (void)arm {
    NSUInteger generation = ++_armGeneration;
    [self setAllowEnabled:NO];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (CONSENT_INERT * NSEC_PER_SEC)),
            dispatch_get_main_queue(), ^{
        if (generation == self->_armGeneration && !self->_authenticating && !self->_done &&
                UIApplication.sharedApplication.applicationState == UIApplicationStateActive)
            [self setAllowEnabled:YES];
    });
}

- (void)willResignActive {
    _armGeneration++;
    [self setAllowEnabled:NO];
}

- (void)didBecomeActive {
    if (!_authenticating)
        [self arm];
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
    void (^completion)(enum guest_answer) = _completion;
    _completion = nil;
    if (completion != nil)
        completion(answer);
}

- (void)denyTapped {
    if (!_authenticating)
        [self finish:GUEST_ANSWER_DENY];
}

- (void)allow:(enum guest_answer)answer {
    if (_done || _authenticating)
        return;
    if (!_request.needsAuth) {
        [self finish:answer];
        return;
    }
    _authenticating = YES;
    [self setAllowEnabled:NO];
    _denyButton.enabled = NO;
    // Face ID shows no text, so the tap on Allow above is the informed step;
    // the reason still names the capability and target for Touch ID and the
    // passcode screen.
    NSString *reason = [@"Allow a Linux program to use " stringByAppendingString:@(guest_capability_get(_request.capability)->title)];
    if (_request.target.length > 0)
        reason = [reason stringByAppendingFormat:@": %@", _request.target];
    guest_consent_authenticate(reason, ^(BOOL success, NSString *error) {
        self->_authenticating = NO;
        [self finish:success ? answer : GUEST_ANSWER_AUTH_FAILED];
    });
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
    consent_window = [[UIWindow alloc] initWithWindowScene:scene];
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

static enum guest_answer consent_prompt(const struct guest_prompt *prompt) {
    GuestConsentRequest *request = [GuestConsentRequest new];
    request.capability = prompt->capability;
    request.target = escaped(prompt->target, CONSENT_TARGET_CHARS);
    request.detail = escaped(prompt->detail, CONSENT_DETAIL_CHARS);
    request.process = escaped(prompt->process, CONSENT_PROCESS_CHARS);
    request.offerSession = prompt->offer_session;
    request.needsAuth = prompt->needs_auth;
    request.idn = prompt->idn;
    request.insecure = prompt->insecure;
    request.test = prompt->test;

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
    dispatch_async(dispatch_get_main_queue(), ^{
        UIWindowScene *scene = active_scene();
        if (scene == nil || consent_window != nil) {
            finish(GUEST_ANSWER_UNAVAILABLE);
            return;
        }
        GuestConsentViewController *controller = [[GuestConsentViewController alloc] initWithRequest:request
                completion:finish];
        show_window(controller, scene);
        showing = YES;
    });
    double waited = 0;
    while (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t) (CONSENT_POLL * NSEC_PER_SEC))) != 0) {
        waited += CONSENT_POLL;
        bool cancelled = guest_cancelled();
        if (!cancelled && waited < CONSENT_TIMEOUT)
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
    guest_policy_set_prompt_handler(consent_prompt, guest_cancelled);
}

#endif
