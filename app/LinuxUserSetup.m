// First-launch setup of a new Linux system (see LinuxUserSetup.h).

#import <LocalAuthentication/LocalAuthentication.h>
#import <Security/Security.h>
#import "LinuxUserSetup.h"
#import "Roots.h"
#import "UserPreferences.h"
#include "LinuxUserCore.h"
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
#import "GuestPolicy.h"
#include "kernel/calls.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/path.h"
#include "fs/stat.h"
#define LINUX_SETUP_GUEST 1
#endif

static NSString *const kSetupStateKey = @"Linux Setup State";
static NSString *const kLoginProgram = @"/usr/local/libexec/termios/login-as";
static NSString *const kRequestDirectory = @"/run/termios-setup";
static NSString *const kRequestPath = @"/run/termios-setup/request";

// --- State per Linux system ---

static NSDictionary *setup_states(void) {
    NSDictionary *states = [NSUserDefaults.standardUserDefaults dictionaryForKey:kSetupStateKey];
    return [states isKindOfClass:NSDictionary.class] ? states : @{};
}

static NSDictionary *setup_state(NSString *root) {
    id state = root != nil ? setup_states()[root] : nil;
    return [state isKindOfClass:NSDictionary.class] ? state : nil;
}

static void set_setup_state(NSString *root, NSDictionary *state) {
    if (root == nil)
        return;
    NSMutableDictionary *states = [setup_states() mutableCopy];
    states[root] = state;
    [NSUserDefaults.standardUserDefaults setObject:states forKey:kSetupStateKey];
}

void linux_setup_mark_new(NSString *root) {
    set_setup_state(root, @{@"state": @"pending"});
}

void linux_setup_forget(NSString *root) {
    set_setup_state(root, nil);
}

void linux_setup_rename(NSString *from, NSString *to) {
    NSDictionary *state = setup_state(from);
    if (state == nil)
        return;
    set_setup_state(from, nil);
    set_setup_state(to, state);
}

// Whether the launch command is the default one. Compared with the value
// itself: a launch command given for one launch (the argument domain, as the
// simulator checks pass it) is a changed one too.
static BOOL default_launch_command(void) {
    return [UserPreferences.shared.launchCommand isEqualToArray:@[@"/bin/login", @"-f", @"root"]];
}

// The request Set Up made, until a session has written it into the guest.
static NSString *pending_user, *pending_hash, *pending_profiles;
static NSString *pending_root;

#if LINUX_SETUP_GUEST
// A file of the Linux system, read from the app's side, or nil.
static NSString *system_file(NSString *root, NSString *path) {
    NSURL *data = [[Roots.instance rootUrl:root] URLByAppendingPathComponent:@"data"];
    return [NSString stringWithContentsOfURL:[data URLByAppendingPathComponent:path] encoding:NSUTF8StringEncoding
            error:nil];
}

// After a session took the request: whether login-as made the user. It
// writes /var/lib/login-as/user once the user exists, and
// /var/lib/login-as/failed with the reason when it could not. Setup counts
// as done only with the user in /etc/passwd; otherwise the screen comes back,
// with the reason when there is one.
static void check_setup_result(NSString *root) {
    NSDictionary *state = setup_state(root);
    if (![state[@"state"] isEqualToString:@"requested"] || ![state[@"user"] isKindOfClass:NSString.class])
        return;
    NSString *user = state[@"user"];
    NSCharacterSet *space = NSCharacterSet.whitespaceAndNewlineCharacterSet;
    NSString *made = [system_file(root, @"var/lib/login-as/user") stringByTrimmingCharactersInSet:space];
    BOOL listed = NO;
    for (NSString *line in [system_file(root, @"etc/passwd") componentsSeparatedByString:@"\n"])
        listed = listed || [line hasPrefix:[user stringByAppendingString:@":"]];
    if ([made isEqualToString:user] && listed) {
        set_setup_state(root, @{@"state": @"done", @"user": user});
        return;
    }
    NSString *reason = [system_file(root, @"var/lib/login-as/failed") stringByTrimmingCharactersInSet:space];
    NSString *problem = reason.length > 0 ?
            [NSString stringWithFormat:@"The user was not made (%@). Set it up again.",
                    reason.length > 200 ? [reason substringToIndex:200] : reason] :
            @"The user was not made. Set it up again.";
    NSLog(@"linux setup: user %@ was not made", user);
    set_setup_state(root, @{@"state": @"pending", @"problem": problem});
}
#endif

BOOL linux_setup_needed(void) {
#if LINUX_SETUP_GUEST
    if (pending_user == nil)
        check_setup_result(Roots.instance.defaultRoot);
    // A launch command changed in Settings (or for one launch, as the
    // simulator checks do) is the user's choice of session: no screen.
    return pending_user == nil && default_launch_command() &&
            [setup_state(Roots.instance.defaultRoot)[@"state"] isEqualToString:@"pending"];
#else
    return NO;
#endif
}

NSArray<NSString *> *linux_setup_launch_command(void) {
    NSArray<NSString *> *command = UserPreferences.shared.launchCommand;
#if LINUX_SETUP_GUEST
    if (!default_launch_command())
        return command;
    NSString *root = Roots.instance.defaultRoot;
    NSString *user = [pending_root isEqualToString:root] ? pending_user : nil;
    NSDictionary *state = setup_state(root);
    // "requested": the session that took the request makes the user;
    // later sessions until the next check log in as that user too.
    if (user == nil && ([state[@"state"] isEqualToString:@"done"] || [state[@"state"] isEqualToString:@"requested"]) &&
            [state[@"user"] isKindOfClass:NSString.class])
        user = state[@"user"];
    if (user != nil && linux_user_name_problem(user.UTF8String, NULL) == NULL)
        return @[kLoginProgram, user];
#endif
    return command;
}

int linux_setup_write_request(void) {
#if LINUX_SETUP_GUEST
    __block NSString *user, *hash, *profiles, *root;
    void (^take)(void) = ^{
        user = pending_user;
        hash = pending_hash;
        profiles = pending_profiles;
        root = pending_root;
    };
    if (NSThread.isMainThread)
        take();
    else
        dispatch_sync(dispatch_get_main_queue(), take);
    if (user == nil)
        return 0;
    NSString *text = [NSString stringWithFormat:@"user=%@\nhash=%@\nprofiles=%@\n", user, hash, profiles];
    NSData *data = [text dataUsingEncoding:NSUTF8StringEncoding];
    generic_mkdirat(AT_PWD, "/run", 0755);
    generic_mkdirat(AT_PWD, kRequestDirectory.fileSystemRepresentation, 0700);
    struct statbuf info;
    int err = generic_statat(AT_PWD, kRequestDirectory.fileSystemRepresentation, &info, false);
    if (err == 0 && ((info.mode & S_IFMT) != S_IFDIR || info.uid != 0))
        err = _EPERM;
    if (err == 0) {
        generic_setattrat(AT_PWD, kRequestDirectory.fileSystemRepresentation, make_attr(mode, (mode_t_) 0700), false);
        generic_unlinkat(AT_PWD, kRequestPath.fileSystemRepresentation);
        struct fd *fd = generic_open(kRequestPath.fileSystemRepresentation,
                O_WRONLY_ | O_CREAT_ | O_EXCL_ | O_NOFOLLOW_, 0600);
        if (IS_ERR(fd)) {
            err = (int) PTR_ERR(fd);
        } else {
            ssize_t written = fd->ops->write(fd, data.bytes, data.length);
            fd_close(fd);
            if (written != (ssize_t) data.length)
                err = written < 0 ? (int) written : _EIO;
        }
    }
    void (^finish)(void) = ^{
        pending_user = pending_hash = pending_profiles = pending_root = nil;
        // Done only once login-as has made the user: check_setup_result.
        set_setup_state(root, err == 0 ? @{@"state": @"requested", @"user": user} : @{@"state": @"pending"});
    };
    if (NSThread.isMainThread)
        finish();
    else
        dispatch_sync(dispatch_get_main_queue(), finish);
    if (err != 0)
        NSLog(@"linux setup: cannot write the setup request: %d", err);
    return err;
#else
    return 0;
#endif
}

// --- Profiles offered on the screen ---

// Names and one-line summaries of the profiles the app ships
// (tools/setup/profiles, copied into the overlay bundle).
static NSArray<NSArray<NSString *> *> *bundled_profiles(void) {
    NSString *bundle = [NSBundle.mainBundle pathForResource:@"RootfsPatch" ofType:@"bundle"];
    NSString *dir = [bundle stringByAppendingPathComponent:@"files/usr/local/share/termios/setup/profiles"];
    NSMutableArray *profiles = [NSMutableArray array];
    for (NSString *file in [[NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:nil]
            sortedArrayUsingSelector:@selector(compare:)]) {
        if (![file hasSuffix:@".sh"])
            continue;
        NSString *text = [NSString stringWithContentsOfFile:[dir stringByAppendingPathComponent:file]
                encoding:NSUTF8StringEncoding error:nil];
        NSString *summary = @"";
        for (NSString *line in [text componentsSeparatedByString:@"\n"]) {
            if ([line hasPrefix:@"# summary: "]) {
                summary = [line substringFromIndex:11];
                break;
            }
        }
        [profiles addObject:@[file.stringByDeletingPathExtension, summary]];
    }
    return profiles;
}

// Users and groups of the default Linux system, read from its files.
static NSArray<NSString *> *existing_names(void) {
    NSURL *data = [[Roots.instance rootUrl:Roots.instance.defaultRoot] URLByAppendingPathComponent:@"data"];
    NSMutableArray *names = [NSMutableArray array];
    for (NSString *file in @[@"etc/passwd", @"etc/group"]) {
        NSString *text = [NSString stringWithContentsOfURL:[data URLByAppendingPathComponent:file]
                encoding:NSUTF8StringEncoding error:nil];
        for (NSString *line in [text componentsSeparatedByString:@"\n"]) {
            NSRange colon = [line rangeOfString:@":"];
            if (colon.location != NSNotFound && colon.location > 0)
                [names addObject:[line substringToIndex:colon.location]];
        }
    }
    return names;
}

static NSString *name_problem(NSString *name) {
    NSArray<NSString *> *names = existing_names();
    const char *list[names.count + 1];
    for (NSUInteger i = 0; i < names.count; i++)
        list[i] = names[i].UTF8String;
    list[names.count] = NULL;
    const char *problem = linux_user_name_problem(name.UTF8String, list);
    return problem != NULL ? @(problem) : nil;
}

// --- The screen ---

@interface LinuxUserSetupViewController : UIViewController <UITextFieldDelegate>
@property (nonatomic, copy) void (^done)(void);
@property (nonatomic) UIScrollView *scroll;
@property (nonatomic) UIStackView *stack;
@property (nonatomic) UITextField *userField, *passwordField, *confirmField;
@property (nonatomic) UILabel *problemLabel;
@property (nonatomic) UISwitch *biometricSwitch;
@property (nonatomic) NSMutableDictionary<NSString *, UIButton *> *checks;
@property (nonatomic) UIStackView *moreStack;
@property (nonatomic) UIButton *moreButton;
@end

@implementation LinuxUserSetupViewController

static UILabel *make_label(NSString *text, UIFontTextStyle style) {
    UILabel *label = [UILabel new];
    label.text = text;
    label.font = [UIFont preferredFontForTextStyle:style];
    label.adjustsFontForContentSizeCategory = YES;
    label.numberOfLines = 0;
    return label;
}

- (UITextField *)fieldWithPlaceholder:(NSString *)placeholder label:(NSString *)label identifier:(NSString *)identifier {
    UITextField *field = [UITextField new];
    field.placeholder = placeholder;
    field.accessibilityLabel = label;
    field.accessibilityIdentifier = identifier;
    field.borderStyle = UITextBorderStyleRoundedRect;
    field.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
    field.adjustsFontForContentSizeCategory = YES;
    field.autocapitalizationType = UITextAutocapitalizationTypeNone;
    field.autocorrectionType = UITextAutocorrectionTypeNo;
    field.spellCheckingType = UITextSpellCheckingTypeNo;
    field.delegate = self;
    [field.heightAnchor constraintGreaterThanOrEqualToConstant:44].active = YES;
    return field;
}

- (UIButton *)checkForProfile:(NSString *)name title:(NSString *)title on:(BOOL)on enabled:(BOOL)enabled {
    UIButtonConfiguration *configuration = [UIButtonConfiguration plainButtonConfiguration];
    configuration.title = title;
    configuration.imagePadding = 8;
    configuration.contentInsets = NSDirectionalEdgeInsetsMake(8, 0, 8, 0);
    configuration.titleTextAttributesTransformer = ^NSDictionary *(NSDictionary *attributes) {
        NSMutableDictionary *changed = [attributes mutableCopy];
        changed[NSFontAttributeName] = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
        return changed;
    };
    UIButton *button = [UIButton buttonWithConfiguration:configuration primaryAction:nil];
    button.contentHorizontalAlignment = UIControlContentHorizontalAlignmentLeading;
    button.titleLabel.numberOfLines = 0;
    button.accessibilityIdentifier = [@"setup.profile." stringByAppendingString:name];
    button.enabled = enabled;
    button.selected = on;
    button.configurationUpdateHandler = ^(UIButton *b) {
        UIButtonConfiguration *c = b.configuration;
        c.image = [UIImage systemImageNamed:b.selected ? @"checkmark.square.fill" : @"square"];
        b.configuration = c;
        b.accessibilityValue = b.selected ? @"selected" : @"not selected";
        b.accessibilityTraits = UIAccessibilityTraitButton | (b.selected ? UIAccessibilityTraitSelected : 0) |
                (b.enabled ? 0 : UIAccessibilityTraitNotEnabled);
    };
    __weak UIButton *weakButton = button;
    [button addAction:[UIAction actionWithHandler:^(UIAction *action) {
        weakButton.selected = !weakButton.selected;
        [weakButton setNeedsUpdateConfiguration];
    }] forControlEvents:UIControlEventTouchUpInside];
    self.checks[name] = button;
    return button;
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = UIColor.systemBackgroundColor;
    self.checks = [NSMutableDictionary dictionary];
    self.scroll = [UIScrollView new];
    self.scroll.translatesAutoresizingMaskIntoConstraints = NO;
    self.scroll.keyboardDismissMode = UIScrollViewKeyboardDismissModeInteractive;
    [self.view addSubview:self.scroll];
    self.stack = [UIStackView new];
    self.stack.axis = UILayoutConstraintAxisVertical;
    self.stack.spacing = 12;
    self.stack.translatesAutoresizingMaskIntoConstraints = NO;
    [self.scroll addSubview:self.stack];
    UILayoutGuide *readable = self.view.readableContentGuide;
    [NSLayoutConstraint activateConstraints:@[
        [self.scroll.topAnchor constraintEqualToAnchor:self.view.topAnchor],
        [self.scroll.bottomAnchor constraintEqualToAnchor:self.view.bottomAnchor],
        [self.scroll.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor],
        [self.scroll.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor],
        [self.stack.topAnchor constraintEqualToAnchor:self.scroll.contentLayoutGuide.topAnchor constant:24],
        [self.stack.bottomAnchor constraintEqualToAnchor:self.scroll.contentLayoutGuide.bottomAnchor constant:-24],
        [self.stack.leadingAnchor constraintEqualToAnchor:readable.leadingAnchor],
        [self.stack.trailingAnchor constraintEqualToAnchor:readable.trailingAnchor],
    ]];

    UILabel *title = make_label(@"Set Up Linux", UIFontTextStyleLargeTitle);
    title.accessibilityTraits = UIAccessibilityTraitHeader;
    [self.stack addArrangedSubview:title];
    [self.stack addArrangedSubview:make_label(@"Termios makes a user for everyday work. Commands that change the "
            "system run as administrator with sudo, which asks you first.", UIFontTextStyleBody)];

    self.userField = [self fieldWithPlaceholder:@"User name" label:@"User name" identifier:@"setup.user"];
    self.userField.text = @"mobile";
    self.userField.textContentType = UITextContentTypeUsername;
    self.userField.returnKeyType = UIReturnKeyNext;
    self.passwordField = [self fieldWithPlaceholder:@"Password, at least 8 characters" label:@"Password"
            identifier:@"setup.password"];
    self.confirmField = [self fieldWithPlaceholder:@"Password again" label:@"Password again"
            identifier:@"setup.confirm"];
    for (UITextField *field in @[self.passwordField, self.confirmField]) {
        field.secureTextEntry = YES;
        // A password for this Linux system only: no suggestion to save it.
        field.textContentType = UITextContentTypeOneTimeCode;
        field.returnKeyType = UIReturnKeyNext;
    }
    self.confirmField.returnKeyType = UIReturnKeyDone;
    [self.stack addArrangedSubview:self.userField];
    [self.stack addArrangedSubview:self.passwordField];
    [self.stack addArrangedSubview:self.confirmField];
    self.problemLabel = make_label(@"", UIFontTextStyleFootnote);
    self.problemLabel.textColor = UIColor.systemRedColor;
    self.problemLabel.hidden = YES;
    self.problemLabel.accessibilityIdentifier = @"setup.problem";
    [self.stack addArrangedSubview:self.problemLabel];
    // Why the screen is back: an earlier setup did not make its user.
    NSString *earlier = setup_state(Roots.instance.defaultRoot)[@"problem"];
    if ([earlier isKindOfClass:NSString.class] && earlier.length > 0) {
        self.problemLabel.text = earlier;
        self.problemLabel.hidden = NO;
    }

    LAContext *context = [LAContext new];
    if ([context canEvaluatePolicy:LAPolicyDeviceOwnerAuthenticationWithBiometrics error:nil]) {
        NSString *kind = context.biometryType == LABiometryTypeTouchID ? @"Touch ID" : @"Face ID";
        if (@available(iOS 17.0, *))
            if (context.biometryType == LABiometryTypeOpticID)
                kind = @"Optic ID";
        UIStackView *row = [UIStackView new];
        row.spacing = 12;
        row.alignment = UIStackViewAlignmentCenter;
        UILabel *label = make_label([NSString stringWithFormat:@"Use %@ for sudo", kind], UIFontTextStyleBody);
        self.biometricSwitch = [UISwitch new];
        self.biometricSwitch.on = YES;
        NSString *note = @"Off: sudo asks for the password instead.";
#if LINUX_SETUP_GUEST
        // The permission outlives a Linux system that was reset, and Set Up
        // can only turn it off: raising it takes Settings, which authenticates.
        struct guest_policy policy;
        guest_policy_copy(&policy);
        if (policy.levels[GUEST_CAP_ADMIN] == GUEST_LEVEL_OFF) {
            self.biometricSwitch.on = NO;
            self.biometricSwitch.enabled = NO;
            note = @"Off: sudo asks for the password instead. Turn this on in Settings > Permissions.";
        }
#endif
        self.biometricSwitch.accessibilityLabel = label.text;
        self.biometricSwitch.accessibilityIdentifier = @"setup.biometric";
        [row addArrangedSubview:label];
        [row addArrangedSubview:self.biometricSwitch];
        [self.stack addArrangedSubview:row];
        [self.stack addArrangedSubview:make_label(note, UIFontTextStyleFootnote)];
    }

    UILabel *install = make_label(@"Install", UIFontTextStyleHeadline);
    install.accessibilityTraits = UIAccessibilityTraitHeader;
    [self.stack setCustomSpacing:24 afterView:self.stack.arrangedSubviews.lastObject];
    [self.stack addArrangedSubview:install];
    [self.stack addArrangedSubview:[self checkForProfile:@"base" title:@"Essentials (always)" on:YES enabled:NO]];
    [self.stack addArrangedSubview:[self checkForProfile:@"agent-cli"
            title:@"Coding agents: the tools agent programs expect, with Node.js" on:NO enabled:YES]];
    [self.stack addArrangedSubview:[self checkForProfile:@"python" title:@"Python" on:NO enabled:YES]];
    [self.stack addArrangedSubview:[self checkForProfile:@"node" title:@"Node.js" on:NO enabled:YES]];
    self.moreStack = [UIStackView new];
    self.moreStack.axis = UILayoutConstraintAxisVertical;
    self.moreStack.hidden = YES;
    for (NSArray<NSString *> *profile in bundled_profiles()) {
        if (self.checks[profile[0]] != nil)
            continue;
        NSString *title = profile[1].length > 0 ?
            [NSString stringWithFormat:@"%@: %@", profile[0], profile[1]] : profile[0];
        [self.moreStack addArrangedSubview:[self checkForProfile:profile[0] title:title on:NO enabled:YES]];
    }
    UIButtonConfiguration *more = [UIButtonConfiguration plainButtonConfiguration];
    more.title = @"More Tools";
    more.contentInsets = NSDirectionalEdgeInsetsMake(8, 0, 8, 0);
    self.moreButton = [UIButton buttonWithConfiguration:more primaryAction:nil];
    self.moreButton.contentHorizontalAlignment = UIControlContentHorizontalAlignmentLeading;
    self.moreButton.accessibilityIdentifier = @"setup.more";
    __weak typeof(self) weakSelf = self;
    [self.moreButton addAction:[UIAction actionWithHandler:^(UIAction *action) {
        weakSelf.moreStack.hidden = NO;
        weakSelf.moreButton.hidden = YES;
        UIAccessibilityPostNotification(UIAccessibilityLayoutChangedNotification, weakSelf.moreStack);
    }] forControlEvents:UIControlEventTouchUpInside];
    if (self.moreStack.arrangedSubviews.count > 0)
        [self.stack addArrangedSubview:self.moreButton];
    [self.stack addArrangedSubview:self.moreStack];
    [self.stack addArrangedSubview:make_label(@"Nothing here is final: install any of these later with "
            "sudo termios setup apply NAME (termios setup list shows them all), or remove one with sudo apk del. "
            "Without a network connection the user is made now and the tools install at the next session start "
            "with network.",
            UIFontTextStyleFootnote)];

    UIButtonConfiguration *setUp = [UIButtonConfiguration filledButtonConfiguration];
    setUp.title = @"Set Up";
    UIButton *setUpButton = [UIButton buttonWithConfiguration:setUp primaryAction:[UIAction
            actionWithHandler:^(UIAction *action) { [weakSelf setUp]; }]];
    setUpButton.accessibilityIdentifier = @"setup.setup";
    UIButtonConfiguration *skip = [UIButtonConfiguration plainButtonConfiguration];
    skip.title = @"Skip (Use root, Install Nothing)";
    UIButton *skipButton = [UIButton buttonWithConfiguration:skip primaryAction:[UIAction
            actionWithHandler:^(UIAction *action) { [weakSelf skip]; }]];
    skipButton.accessibilityIdentifier = @"setup.skip";
    skipButton.titleLabel.numberOfLines = 0;
    [self.stack setCustomSpacing:24 afterView:self.stack.arrangedSubviews.lastObject];
    [self.stack addArrangedSubview:setUpButton];
    [self.stack addArrangedSubview:skipButton];
    for (UIButton *button in @[setUpButton, skipButton])
        [button.heightAnchor constraintGreaterThanOrEqualToConstant:44].active = YES;

    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(keyboardChanged:)
            name:UIKeyboardWillChangeFrameNotification object:nil];
}

- (void)keyboardChanged:(NSNotification *)note {
    CGRect frame = [self.view convertRect:[note.userInfo[UIKeyboardFrameEndUserInfoKey] CGRectValue] fromView:nil];
    CGFloat overlap = MAX(0, CGRectGetMaxY(self.view.bounds) - CGRectGetMinY(frame));
    self.scroll.contentInset = UIEdgeInsetsMake(0, 0, overlap, 0);
    self.scroll.verticalScrollIndicatorInsets = self.scroll.contentInset;
}

- (BOOL)textFieldShouldReturn:(UITextField *)field {
    if (field == self.userField)
        [self.passwordField becomeFirstResponder];
    else if (field == self.passwordField)
        [self.confirmField becomeFirstResponder];
    else
        [field resignFirstResponder];
    return NO;
}

- (void)showProblem:(NSString *)problem field:(UITextField *)field {
    self.problemLabel.text = problem;
    self.problemLabel.hidden = NO;
    UIAccessibilityPostNotification(UIAccessibilityAnnouncementNotification, problem);
    [field becomeFirstResponder];
}

- (void)setUp {
    NSString *user = self.userField.text ?: @"";
    NSString *problem = name_problem(user);
    if (problem != nil) {
        [self showProblem:problem field:self.userField];
        return;
    }
    NSString *password = self.passwordField.text ?: @"";
    const char *password_problem = linux_user_password_problem(password.UTF8String);
    if (password_problem == NULL &&
            [password rangeOfCharacterFromSet:NSCharacterSet.newlineCharacterSet].location != NSNotFound)
        password_problem = "A password has at most 200 bytes and no line breaks.";
    if (password_problem != NULL) {
        [self showProblem:@(password_problem) field:self.passwordField];
        return;
    }
    if (![password isEqualToString:self.confirmField.text ?: @""]) {
        [self showProblem:@"The passwords differ." field:self.confirmField];
        return;
    }
    unsigned char random[12];
    if (SecRandomCopyBytes(kSecRandomDefault, sizeof(random), random) != errSecSuccess) {
        [self showProblem:@"No random salt could be made; try again." field:self.passwordField];
        return;
    }
    char salt[17], hash[LINUX_CRYPT_MAX];
    linux_crypt_salt(random, salt);
    if (linux_sha512_crypt(password.UTF8String, salt, 0, hash, sizeof(hash)) == NULL) {
        [self showProblem:@"The password could not be prepared; try another one." field:self.passwordField];
        return;
    }
    // Only the hash leaves this screen.
    self.passwordField.text = @"";
    self.confirmField.text = @"";
    password = nil;
    NSMutableArray<NSString *> *profiles = [NSMutableArray array];
    for (NSString *name in [self.checks.allKeys sortedArrayUsingSelector:@selector(compare:)])
        if (self.checks[name].selected && ![name isEqualToString:@"base"])
            [profiles addObject:name];
    [profiles insertObject:@"base" atIndex:0];
    if ([profiles containsObject:@"agent-cli"] && ![profiles containsObject:@"node"])
        [profiles addObject:@"node"];
    pending_root = Roots.instance.defaultRoot;
    pending_user = user;
    pending_hash = @(hash);
    pending_profiles = [profiles componentsJoinedByString:@" "];
    memset(hash, 0, sizeof(hash));
#if LINUX_SETUP_GUEST
    // The switch is the admin permission: on asks with Face ID, off sends
    // sudo to the password. Lowering needs no authentication.
    if (self.biometricSwitch != nil && !self.biometricSwitch.on) {
        struct guest_policy policy;
        guest_policy_copy(&policy);
        if (guest_policy_set_level(&policy, GUEST_CAP_ADMIN, GUEST_LEVEL_OFF))
            guest_policy_apply(&policy);
    }
#endif
    [self finish];
}

- (void)skip {
    set_setup_state(Roots.instance.defaultRoot, @{@"state": @"skipped"});
    [self finish];
}

- (void)finish {
    void (^done)(void) = self.done;
    self.done = nil;
    [self.view endEditing:YES];
    [self dismissViewControllerAnimated:YES completion:^{
        if (done)
            done();
    }];
}

@end

static NSMutableArray<void (^)(void)> *waiting;

void linux_setup_present(UIViewController *presenter, void (^done)(void)) {
    if (!linux_setup_needed()) {
        done();
        return;
    }
    if (waiting != nil) {
        [waiting addObject:[done copy]];
        return;
    }
    waiting = [NSMutableArray arrayWithObject:[done copy]];
    LinuxUserSetupViewController *setup = [LinuxUserSetupViewController new];
    setup.modalPresentationStyle = UIModalPresentationFullScreen;
    setup.modalInPresentation = YES;
    setup.done = ^{
        NSArray<void (^)(void)> *blocks = waiting;
        waiting = nil;
        for (void (^block)(void) in blocks)
            block();
    };
    __block int tries = 0;
    __block void (^show)(void);
    __weak UIViewController *weakPresenter = presenter;
    show = ^{
        UIViewController *top = weakPresenter;
        while (top.presentedViewController != nil)
            top = top.presentedViewController;
        if (top != nil && top.view.window != nil) {
            [top presentViewController:setup animated:NO completion:nil];
            show = nil;
            return;
        }
        if (++tries > 50 || top == nil) {
            // No window to show it in: today's start, as root; the screen
            // comes back at the next launch.
            setup.done();
            show = nil;
            return;
        }
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (0.1 * NSEC_PER_SEC)), dispatch_get_main_queue(), show);
    };
    dispatch_async(dispatch_get_main_queue(), show);
}
