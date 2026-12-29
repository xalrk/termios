// The native consent prompt (see GuestConsent.h).
//
// Grants come only from the button handlers below. The prompt has its own
// opaque window above the app's windows, shows only text the app renders
// itself (guest-supplied parts are escaped and labelled), makes Deny the
// default for Return and Escape, keeps every button inert for 600 ms after it
// appears (2 s when it comes within 3 s of the last prompt, which it says)
// and the Allow buttons also after any touch, move, focus change or
// activation (Always Allow for 1.5 s), ignores touches that began before it
// appeared, keeps every button in a fixed slot whatever the text, and is
// withdrawn when the app leaves the foreground. An Allow button that needs device owner
// authentication goes straight to it: the inert period, not a second alert,
// keeps a tap meant for the terminal from reaching it.
//
// sudo (a capability marked confirm_only) gets its own layout: "Run as
// administrator", the command's rows, and only Deny and Confirm.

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
// A prompt shown within CONSENT_BACK_TO_BACK seconds of the last one closing
// (for any reason) keeps every button inert for CONSENT_INERT_AFTER seconds
// and says so: a program cannot slip a request under a tap meant for the last.
#define CONSENT_BACK_TO_BACK 3.0
#define CONSENT_INERT_AFTER 2.0
// Always Allow makes a lasting change: it waits longer than the other buttons.
#define CONSENT_INERT_ALWAYS 1.5
// Button slots: a fixed height each, the same in every prompt.
#define CONSENT_SLOT_HEIGHT 48.0
#define CONSENT_SLOT_SPACING 8.0
// How far the card's bottom edge sits above the safe area's, as a share of its
// height: near the middle for a usual prompt, and the same for every prompt.
#define CONSENT_LIFT 0.2
// Below this window height the card stays at the bottom: the text needs the room.
#define CONSENT_LIFT_MIN_HEIGHT 750.0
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
@property (nonatomic) BOOL offerSession, offerHold, offerAlways, alwaysNeedsAuth, needsAuth, idn, insecure, test,
        savedSignins, confirmOnly, backToBack;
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
// A touch that began before the prompt appeared: it never counts.
- (void)noteTouchBegan:(UITouch *)touch;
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
            [controller noteTouchBegan:touch];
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
    UIButton *_alwaysButton; // "Always Allow", or nil
    NSArray<UIView *> *_slots; // Deny, Allow Once, Allow All, Always: a button or a blank
    NSTimeInterval _liveAt; // no button takes a tap before this (systemUptime)
    NSHashTable<UITouch *> *_staleTouches;
    BOOL _appeared;
    UIView *_card;
    UIScrollView *_scroll;
    UIStackView *_buttons;
    CGRect _cardFrame;
    NSUInteger _armGeneration;
    NSTimeInterval _keysLiveAt;
    NSLayoutConstraint *_buttonsHeight, *_lifted, *_lowered;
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

// Text in a rounded, tinted block: what the program supplied, set apart from
// what the app says.
static UIView *make_block(UILabel *label) {
    UIView *block = [UIView new];
    block.backgroundColor = UIColor.tertiarySystemFillColor;
    block.layer.cornerRadius = 10;
    label.translatesAutoresizingMaskIntoConstraints = NO;
    [block addSubview:label];
    [NSLayoutConstraint activateConstraints:@[
        [label.topAnchor constraintEqualToAnchor:block.topAnchor constant:10],
        [label.bottomAnchor constraintEqualToAnchor:block.bottomAnchor constant:-10],
        [label.leadingAnchor constraintEqualToAnchor:block.leadingAnchor constant:12],
        [label.trailingAnchor constraintEqualToAnchor:block.trailingAnchor constant:-12],
    ]];
    return block;
}

static UIFont *mono_font(CGFloat size, UIFontTextStyle style) {
    return [[UIFontMetrics metricsForTextStyle:style]
            scaledFontForFont:[UIFont monospacedSystemFontOfSize:size weight:UIFontWeightRegular]];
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

// action takes the button and the event, so touches that began before the
// prompt appeared can be told apart. The identifier is for UI tests.
- (UIButton *)buttonWithTitle:(NSString *)title action:(SEL)action bold:(BOOL)bold identifier:(NSString *)identifier {
    UIButton *button = [UIButton buttonWithType:UIButtonTypeSystem];
    [button setTitle:title forState:UIControlStateNormal];
    button.accessibilityIdentifier = [@"consent." stringByAppendingString:identifier];
    button.titleLabel.font = bold ? bold_font(UIFontTextStyleBody) : [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
    button.titleLabel.adjustsFontForContentSizeCategory = YES;
    // A fixed height whatever the title: the slot decides the position.
    button.titleLabel.numberOfLines = 2;
    button.titleLabel.adjustsFontSizeToFitWidth = YES;
    button.titleLabel.minimumScaleFactor = 0.6;
    button.titleLabel.textAlignment = NSTextAlignmentCenter;
    button.backgroundColor = UIColor.tertiarySystemFillColor;
    button.layer.cornerRadius = 12;
    [button addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
    return button;
}

- (BOOL)isAllowButton:(UIView *)view {
    return view != nil && [_allowButtons containsObject:(UIButton *) view];
}

- (void)noteTouchBegan:(UITouch *)touch {
    if (!_appeared)
        [_staleTouches addObject:touch];
}

// Whether the tap that sent an action is one to act on: none of its touches
// began before the prompt appeared.
- (BOOL)freshEvent:(UIEvent *)event {
    for (UITouch *touch in event.allTouches) {
        if ([_staleTouches containsObject:touch])
            return NO;
    }
    return YES;
}

// sudo's rows, in the order GuestSudo.m gives them: the command, folder, user,
// terminal, whether its tab is on screen, who asked, and what the user can
// change, if anything. What needs a second look comes first, above the
// command, so no text a program supplies can push it out of view; a row is
// known by its place, never by its text, which a program can shape.
#define SUDO_ROW_ON_SCREEN 4
#define SUDO_ROW_CHANGEABLE 6

- (void)addCommandRows:(UIStackView *)content {
    NSArray<NSString *> *rows = [_request.detail componentsSeparatedByString:@"\n"];
    NSMutableArray<UIView *> *plain = [NSMutableArray array];
    for (NSUInteger i = 1; i < rows.count; i++) {
        BOOL warning = i >= SUDO_ROW_CHANGEABLE ||
                (i == SUDO_ROW_ON_SCREEN && ![rows[i] hasPrefix:@"Its tab on screen: yes"]);
        if (warning)
            [content addArrangedSubview:make_label([@"\u26A0\uFE0E " stringByAppendingString:rows[i]],
                    bold_font(UIFontTextStyleFootnote), UIColor.labelColor)];
        else
            [plain addObject:make_label(rows[i], [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote],
                    UIColor.secondaryLabelColor)];
    }
    NSString *command = rows.firstObject, *prefix = @"Run as administrator: ";
    if ([command hasPrefix:prefix])
        command = [command substringFromIndex:prefix.length];
    UILabel *label = make_label(command, mono_font(16, UIFontTextStyleBody), UIColor.labelColor);
    label.lineBreakMode = NSLineBreakByCharWrapping;
    [content addArrangedSubview:make_block(label)];
    UIStackView *list = [[UIStackView alloc] initWithArrangedSubviews:plain];
    list.axis = UILayoutConstraintAxisVertical;
    list.spacing = 3;
    [content addArrangedSubview:list];
}

- (void)viewDidLoad {
    [super viewDidLoad];
    const struct guest_capability_info *info = guest_capability_get(_request.capability);
    // Opaque: nothing a program draws in the terminal shows around the card,
    // so nothing can be read as part of it.
    self.view.backgroundColor = UIColor.systemGroupedBackgroundColor;
    self.view.accessibilityViewIsModal = YES;
    _staleTouches = [NSHashTable weakObjectsHashTable];

    UIView *card = [UIView new];
    card.translatesAutoresizingMaskIntoConstraints = NO;
    card.backgroundColor = UIColor.secondarySystemGroupedBackgroundColor;
    card.layer.cornerRadius = 20;
    card.clipsToBounds = YES;
    [self.view addSubview:card];
    _card = card;

    UIStackView *content = [UIStackView new];
    content.axis = UILayoutConstraintAxisVertical;
    content.spacing = 10;
    content.translatesAutoresizingMaskIntoConstraints = NO;
    if (_request.backToBack)
        [content addArrangedSubview:make_label(@"A new request, right after the last one: read it again.",
                bold_font(UIFontTextStyleHeadline), UIColor.systemOrangeColor)];
    if (_request.test)
        [content addArrangedSubview:make_label(@"TEST REQUEST: allowing grants nothing",
                bold_font(UIFontTextStyleHeadline), UIColor.systemRedColor)];
    NSString *title = _request.confirmOnly ? @"Run as administrator" :
            [@"A Linux program asks to use: " stringByAppendingString:@(info->title)];
    [content addArrangedSubview:make_label(title, bold_font(UIFontTextStyleTitle3), UIColor.labelColor)];
    // The target first, whole: the end of a host decides who it is.
    if (_request.target.length > 0) {
        [content addArrangedSubview:make_label(target_kind(_request.capability),
                [UIFont preferredFontForTextStyle:UIFontTextStyleCaption1], UIColor.secondaryLabelColor)];
        UILabel *target = make_label(_request.target, bold_font(UIFontTextStyleTitle2), UIColor.labelColor);
        target.lineBreakMode = NSLineBreakByCharWrapping;
        [content addArrangedSubview:target];
    }
    if (_request.confirmOnly && _request.detail.length > 0)
        [self addCommandRows:content];
    // Warnings about this request stand out; notes on what the buttons do
    // are plain.
    NSMutableArray<NSString *> *warnings = [NSMutableArray array], *notes = [NSMutableArray array];
    if (_request.savedSignins)
        [warnings addObject:@"Uses your saved sign-ins: this page has the cookies and storage Termios keeps between "
                "sessions. Scripts the program runs here act as whoever is signed in to this host in Termios, and "
                "can read that account's cookies."];
    if (_request.idn)
        [warnings addObject:@"International domain name, shown in its ASCII form."];
    if (_request.insecure)
        [warnings addObject:@"Not encrypted (http)."];
    if (_request.needsAuth)
        [notes addObject:_request.confirmOnly ? @"Confirm runs this one command as root after Face ID, Touch ID or "
                "the device passcode. Deny refuses it; the next sudo asks again." :
                @"Allowing asks for Face ID, Touch ID or the device passcode."];
    // The question is about one device, these two answers are not.
    NSString *covers = _request.capability == GUEST_CAP_BLUETOOTH ? @"every Linux program and every Bluetooth device" :
            @"every Linux program";
    if (_request.offerAlways)
        [notes addObject:[NSString stringWithFormat:@"\u201CAlways Allow\u201D: %@, %@from now on%@. "
                "Undo it in Settings > Permissions.", covers,
                _request.target.length > 0 ? [NSString stringWithFormat:@"for this %@, ",
                        target_kind(_request.capability).lowercaseString] : @"",
                _request.alwaysNeedsAuth ? @", after Face ID, Touch ID or the passcode" : @""]];
    if (_request.offerSession)
        [notes addObject:[NSString stringWithFormat:@"\u201CAllow All Programs for Now\u201D: %@, until "
                "Termios goes to the background or %d minutes pass without it being used.", covers, (int) (GUEST_SESSION_IDLE_SECONDS / 60)]];
    for (NSString *warning in warnings)
        [content addArrangedSubview:make_label([@"\u26A0\uFE0E " stringByAppendingString:warning],
                bold_font(UIFontTextStyleFootnote), UIColor.labelColor)];
    for (NSString *note in notes)
        [content addArrangedSubview:make_label(note, [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote],
                UIColor.labelColor)];
    if (!_request.confirmOnly && _request.detail.length > 0) {
        [content addArrangedSubview:make_label(@"Details, as the program gives them:",
                [UIFont preferredFontForTextStyle:UIFontTextStyleCaption1], UIColor.secondaryLabelColor)];
        UILabel *detail = make_label(_request.detail, mono_font(13, UIFontTextStyleFootnote), UIColor.labelColor);
        detail.lineBreakMode = NSLineBreakByCharWrapping;
        [content addArrangedSubview:make_block(detail)];
    }
    // sudo's rows already say what runs and who asked.
    if (!_request.confirmOnly) {
        [content addArrangedSubview:make_label(@(info->summary),
                [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote], UIColor.secondaryLabelColor)];
        [content addArrangedSubview:make_label([@"Program (name it gives itself): " stringByAppendingString:
                _request.process], [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote],
                UIColor.secondaryLabelColor)];
    }
    [content addArrangedSubview:make_label(@"Termios asks only on this screen, never in the terminal or in an "
            "alert from a Linux program.", [UIFont preferredFontForTextStyle:UIFontTextStyleCaption2],
            UIColor.secondaryLabelColor)];

    UIScrollView *scroll = [UIScrollView new];
    scroll.translatesAutoresizingMaskIntoConstraints = NO;
    scroll.alwaysBounceVertical = NO;
    [scroll addSubview:content];
    [card addSubview:scroll];
    _scroll = scroll;

    _denyButton = [self buttonWithTitle:@"Deny" action:@selector(denyTapped:event:) bold:YES identifier:@"deny"];
    NSMutableArray<UIButton *> *allow = [NSMutableArray array];
    if (_request.confirmOnly) {
        [allow addObject:[self buttonWithTitle:@"Confirm" action:@selector(allowOnceTapped:event:) bold:NO
                identifier:@"confirm"]];
    } else {
        [allow addObject:[self buttonWithTitle:@"Allow Once" action:@selector(allowOnceTapped:event:) bold:NO
                identifier:@"allow-once"]];
        if (_request.offerSession)
            [allow addObject:[self buttonWithTitle:@"Allow All Programs for Now"
                    action:@selector(allowSessionTapped:event:) bold:NO identifier:@"allow-session"]];
        if (_request.offerAlways) {
            _alwaysButton = [self buttonWithTitle:@"Always Allow" action:@selector(allowAlwaysTapped:event:) bold:NO
                    identifier:@"always-allow"];
            [allow addObject:_alwaysButton];
        }
    }
    _allowButtons = allow;
    // Fixed slots, the same in every prompt whatever its text: Deny, Allow
    // Once (Confirm for sudo), Allow All Programs for Now, Always Allow. A
    // button that is not offered leaves its slot blank, so no Allow button
    // ever takes the place of Deny, and Always Allow never takes the place of
    // Deny or Allow Once. There is one refusal, Deny: a program that keeps
    // asking is held back by the prompt rate limit.
    NSArray *offered = @[_denyButton, allow[0],
            _request.offerSession ? allow[1] : NSNull.null, _alwaysButton ?: NSNull.null];
    NSMutableArray<UIView *> *slots = [NSMutableArray array];
    for (id item in offered)
        [slots addObject:item != NSNull.null ? item : [UIView new]];
    _slots = slots;
    UIStackView *buttons = [UIStackView new];
    buttons.spacing = CONSENT_SLOT_SPACING;
    buttons.distribution = UIStackViewDistributionFillEqually;
    buttons.translatesAutoresizingMaskIntoConstraints = NO;
    [card addSubview:buttons];
    _buttons = buttons;

    // The card's bottom edge has a fixed place, a share of the safe area up
    // from its bottom (see placeCard), with the buttons at the bottom of the
    // card: their places do not depend on the text above them, which grows
    // upwards and then scrolls. The keyboard, which programs can raise and lower, never moves
    // the card (the prompt takes the keyboard away).
    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    _lifted = [card.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor];
    _lowered = [card.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-12];
    [self layoutButtons];
    NSLayoutConstraint *preferredWidth = [card.widthAnchor constraintEqualToConstant:420];
    preferredWidth.priority = UILayoutPriorityDefaultHigh;
    NSLayoutConstraint *contentHeight = [scroll.heightAnchor constraintEqualToAnchor:content.heightAnchor];
    contentHeight.priority = UILayoutPriorityDefaultLow;
    [NSLayoutConstraint activateConstraints:@[
        [card.centerXAnchor constraintEqualToAnchor:safe.centerXAnchor],
        preferredWidth,
        [card.leadingAnchor constraintGreaterThanOrEqualToAnchor:safe.leadingAnchor constant:12],
        [card.trailingAnchor constraintLessThanOrEqualToAnchor:safe.trailingAnchor constant:-12],
        [card.topAnchor constraintGreaterThanOrEqualToAnchor:safe.topAnchor constant:12],
        [scroll.topAnchor constraintEqualToAnchor:card.topAnchor constant:16],
        [scroll.leadingAnchor constraintEqualToAnchor:card.leadingAnchor constant:16],
        [scroll.trailingAnchor constraintEqualToAnchor:card.trailingAnchor constant:-16],
        contentHeight,
        [content.topAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.topAnchor],
        [content.bottomAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.bottomAnchor],
        [content.leadingAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.leadingAnchor],
        [content.trailingAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.trailingAnchor],
        [content.widthAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.widthAnchor],
        [buttons.topAnchor constraintEqualToAnchor:scroll.bottomAnchor constant:16],
        [buttons.leadingAnchor constraintEqualToAnchor:card.leadingAnchor constant:16],
        [buttons.trailingAnchor constraintEqualToAnchor:card.trailingAnchor constant:-16],
        [buttons.bottomAnchor constraintEqualToAnchor:card.bottomAnchor constant:-16],
    ]];

    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    [center addObserver:self selector:@selector(willResignActive) name:UIApplicationWillResignActiveNotification object:nil];
    [center addObserver:self selector:@selector(arm) name:UIApplicationDidBecomeActiveNotification object:nil];
    [center addObserver:self selector:@selector(didEnterBackground) name:UIApplicationDidEnterBackgroundNotification object:nil];
    [center addObserver:self selector:@selector(arm) name:UIKeyboardWillChangeFrameNotification object:nil];
    [center addObserver:self selector:@selector(windowResignedKey:) name:UIWindowDidResignKeyNotification object:nil];
    [self setAllowEnabled:NO];
    _denyButton.enabled = NO;
}

// Side by side when the screen is short (landscape phones), Deny at the left
// and all four slots always there; stacked otherwise, Deny at the bottom and
// the slots above the highest button left out (the stack grows upwards from
// the bottom, so that moves nothing).
- (void)layoutButtons {
    BOOL across = self.traitCollection.verticalSizeClass == UIUserInterfaceSizeClassCompact;
    for (UIView *view in _buttons.arrangedSubviews)
        [view removeFromSuperview];
    NSUInteger count = _slots.count;
    if (!across) {
        while (count > 1 && ![_slots[count - 1] isKindOfClass:UIButton.class])
            count--;
    }
    for (NSUInteger i = 0; i < count; i++)
        [_buttons addArrangedSubview:_slots[across ? i : count - 1 - i]];
    _buttons.axis = across ? UILayoutConstraintAxisHorizontal : UILayoutConstraintAxisVertical;
    CGFloat slot = [[UIFontMetrics metricsForTextStyle:UIFontTextStyleBody] scaledValueForValue:CONSENT_SLOT_HEIGHT];
    NSUInteger rows = across ? 1 : count;
    [_buttonsHeight setActive:NO];
    _buttonsHeight = [_buttons.heightAnchor constraintEqualToConstant:rows * slot +
            (rows - 1) * CONSENT_SLOT_SPACING];
    _buttonsHeight.active = YES;
    [self placeCard];
}

// Raised, or at the bottom where the text needs the room: decided by the
// window's height and the text size, never by what the prompt says.
- (void)placeCard {
    BOOL low = self.view.bounds.size.height < CONSENT_LIFT_MIN_HEIGHT ||
            UIContentSizeCategoryCompareToCategory(self.traitCollection.preferredContentSizeCategory,
                    UIContentSizeCategoryExtraLarge) == NSOrderedDescending;
    // Whole points, so the buttons land on the same pixels in every prompt.
    UIEdgeInsets insets = self.view.safeAreaInsets;
    CGFloat lift = round((self.view.bounds.size.height - insets.top - insets.bottom) * CONSENT_LIFT);
    if (_lifted.constant != -lift)
        _lifted.constant = -lift;
    if ((low ? _lowered : _lifted).active)
        return;
    (low ? _lifted : _lowered).active = NO;
    (low ? _lowered : _lifted).active = YES;
}

- (void)viewSafeAreaInsetsDidChange {
    [super viewSafeAreaInsetsDidChange];
    [self placeCard];
}

- (void)viewWillLayoutSubviews {
    [super viewWillLayoutSubviews];
    [self placeCard];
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
    // Someone typing or tapping when the prompt appears must not deny by
    // accident: keys and the Deny buttons wait as the Allow buttons do, and
    // longer for a prompt right after another.
    _appeared = YES;
    double inert = _request.backToBack ? CONSENT_INERT_AFTER : CONSENT_INERT;
    _liveAt = NSProcessInfo.processInfo.systemUptime + inert;
    _keysLiveAt = _liveAt;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (inert * NSEC_PER_SEC)),
            dispatch_get_main_queue(), ^{
        if (!self->_done && !self->_request.authenticating) {
            self->_denyButton.enabled = YES;
        }
    });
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

// The Allow buttons take taps only after CONSENT_INERT seconds (Always Allow
// CONSENT_INERT_ALWAYS) in which the prompt was visible, the app active, the
// card still and no other touch began, and never before _liveAt.
- (void)arm {
    NSUInteger generation = ++_armGeneration;
    [self setAllowEnabled:NO];
    NSTimeInterval now = NSProcessInfo.processInfo.systemUptime;
    for (UIButton *button in _allowButtons) {
        double wait = MAX(button == _alwaysButton ? CONSENT_INERT_ALWAYS : CONSENT_INERT, _liveAt - now);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (wait * NSEC_PER_SEC)),
                dispatch_get_main_queue(), ^{
            if (generation == self->_armGeneration && !self->_request.authenticating && !self->_done &&
                    UIApplication.sharedApplication.applicationState == UIApplicationStateActive)
                button.enabled = YES;
        });
    }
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

- (void)denyTapped:(UIButton *)sender event:(UIEvent *)event {
    if ([self freshEvent:event])
        [self denyTapped];
}

// The reason Touch ID and the passcode screen show: what is allowed.
- (NSString *)authReason:(enum guest_answer)answer {
    if (_request.confirmOnly) {
        // The first row names the command ("Run as administrator: ...").
        NSString *row = [_request.detail componentsSeparatedByString:@"\n"].firstObject;
        if (row.length > 160)
            row = [[row substringWithRange:[row rangeOfComposedCharacterSequencesForRange:NSMakeRange(0, 159)]]
                    stringByAppendingString:@"\u2026"];
        return row.length > 0 ? row : @"Run a command as administrator";
    }
    NSString *what = @(guest_capability_get(_request.capability)->title);
    if (_request.target.length > 0)
        what = [what stringByAppendingFormat:@": %@", _request.target];
    NSString *reason = [(answer == GUEST_ANSWER_ALWAYS ? @"Always allow Linux programs to use " :
            @"Allow a Linux program to use ") stringByAppendingString:what];
    if (_request.savedSignins)
        reason = [reason stringByAppendingString:@", with your saved sign-ins"];
    return reason;
}

// Allow buttons go straight to device owner authentication where it is
// needed: Face ID, falling back to the passcode. A cancelled or failed
// authentication refuses the request. The timeout waits while it goes on.
- (void)allow:(enum guest_answer)answer event:(UIEvent *)event {
    if (_done || _request.authenticating || ![self freshEvent:event])
        return;
    BOOL needsAuth = answer == GUEST_ANSWER_ALWAYS ? (_request.needsAuth || _request.alwaysNeedsAuth) :
            _request.needsAuth;
    if (!needsAuth) {
        [self finish:answer];
        return;
    }
    _request.authenticating = YES;
    [self setAllowEnabled:NO];
    _denyButton.enabled = NO;
    guest_consent_authenticate([self authReason:answer], ^(BOOL success, NSString *error) {
        self->_request.authenticating = NO;
        [self finish:success ? answer : GUEST_ANSWER_AUTH_FAILED];
    });
}

- (void)allowOnceTapped:(UIButton *)sender event:(UIEvent *)event {
    [self allow:GUEST_ANSWER_ONCE event:event];
}

- (void)allowSessionTapped:(UIButton *)sender event:(UIEvent *)event {
    [self allow:GUEST_ANSWER_SESSION event:event];
}

- (void)allowAlwaysTapped:(UIButton *)sender event:(UIEvent *)event {
    if (_request.offerAlways)
        [self allow:GUEST_ANSWER_ALWAYS event:event];
}

@end

// --- Window ---

static UIWindow *consent_window;
static __weak UIWindow *previous_key_window;
// When the last prompt closed (systemUptime), for CONSENT_BACK_TO_BACK.
static NSTimeInterval consent_closed_at;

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
    consent_closed_at = NSProcessInfo.processInfo.systemUptime;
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
    request.offerAlways = prompt->offer_always;
    request.alwaysNeedsAuth = prompt->always_needs_auth;
    request.confirmOnly = guest_capability_get(prompt->capability)->confirm_only;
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
            request.backToBack = consent_closed_at > 0 &&
                    NSProcessInfo.processInfo.systemUptime - consent_closed_at < CONSENT_BACK_TO_BACK;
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
        // Authenticating after Allow does not count against the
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
