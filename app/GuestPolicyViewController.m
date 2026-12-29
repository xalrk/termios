// Settings for guest permissions (see GuestPolicyViewController.h). Every
// change goes through apply_change, which asks for device owner
// authentication when the change grants something permanent or turns safe
// mode off.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <UIKit/UIKit.h>
#import "GuestPolicyViewController.h"
#import "GuestPolicy.h"
#import "GuestConsent.h"
#import "GuestActivity.h"
#import "KeepAlive.h"
#import "DevMode.h"

#define SETTINGS_INERT 0.6

// --- Policy changes ---

static NSMutableData *policy_snapshot(void) {
    NSMutableData *data = [NSMutableData dataWithLength:sizeof(struct guest_policy)];
    guest_policy_copy(data.mutableBytes);
    return data;
}

static void show_message(UIViewController *controller, NSString *title, NSString *message) {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:title message:message
            preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
    [controller presentViewController:alert animated:YES completion:nil];
}

// Face ID is passive, so a second deliberate tap, in another place, comes
// before it: a confirmation alert, then device owner authentication.
static void confirm_and_authenticate(UIViewController *controller, NSString *reason, void (^done)(BOOL success)) {
    UIAlertController *confirm = [UIAlertController alertControllerWithTitle:@"Confirm Change" message:reason
            preferredStyle:UIAlertControllerStyleAlert];
    [confirm addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel
            handler:^(UIAlertAction *action) {
        done(NO);
    }]];
    [confirm addAction:[UIAlertAction actionWithTitle:@"Confirm" style:UIAlertActionStyleDefault
            handler:^(UIAlertAction *action) {
        guest_consent_authenticate(reason, ^(BOOL success, NSString *error) {
            if (!success)
                show_message(controller, @"Not Changed", error ?: @"Authentication failed.");
            done(success);
        });
    }]];
    [controller presentViewController:confirm animated:YES completion:nil];
}

// Applies change to a copy of the policy. done gets YES when it was applied.
static void apply_change(UIViewController *controller, NSString *reason, BOOL (^change)(struct guest_policy *policy),
        void (^done)(BOOL applied)) {
    NSMutableData *before = policy_snapshot();
    NSMutableData *after = [before mutableCopy];
    if (!change(after.mutableBytes)) {
        show_message(controller, @"Not Changed", @"That value is not valid here.");
        if (done != nil)
            done(NO);
        return;
    }
    void (^commit)(void) = ^{
        if (!guest_policy_apply(after.bytes))
            show_message(controller, @"Not Saved", @(guest_policy_storage_description()));
        if (done != nil)
            done(YES);
    };
    if (!guest_policy_change_needs_auth(before.bytes, after.bytes)) {
        commit();
        return;
    }
    confirm_and_authenticate(controller, reason, ^(BOOL success) {
        if (success)
            commit();
        else if (done != nil)
            done(NO);
    });
}

static NSString *level_text(const struct guest_policy *policy, enum guest_capability capability) {
    const struct guest_capability_info *info = guest_capability_get(capability);
    if (info->list_only)
        return @"Listed only";
    return @(guest_level_title(policy->levels[capability]));
}

static NSString *list_title(enum guest_capability capability) {
    switch (capability) {
        case GUEST_CAP_OPEN_WEB: return @"Web Hosts";
        case GUEST_CAP_OPEN_SCHEME: return @"Other Apps' Link Types";
        case GUEST_CAP_SHORTCUT: return @"Shortcuts";
        case GUEST_CAP_PREVIEW_REMOTE: return @"Preview Hosts";
        case GUEST_CAP_WEB_REMOTE: return @"Web Automation Hosts";
        case GUEST_CAP_DOWNLOAD: return @"Download Hosts";
        default: return @"";
    }
}

static NSString *key_prompt(enum guest_capability capability) {
    switch (guest_capability_get(capability)->key_kind) {
        case GUEST_KEY_HOST: return @"Host name, such as github.com";
        case GUEST_KEY_SCHEME: return @"URL scheme, such as mailto";
        case GUEST_KEY_NAME: return @"Shortcut name, exactly as in Shortcuts";
        case GUEST_KEY_NONE: break;
    }
    return @"";
}

// --- Level picker ---

@interface GuestLevelViewController : UITableViewController
- (instancetype)initWithCapability:(enum guest_capability)capability;
@end

@implementation GuestLevelViewController {
    enum guest_capability _capability;
    NSArray<NSNumber *> *_levels;
}

- (instancetype)initWithCapability:(enum guest_capability)capability {
    if (self = [super initWithStyle:UITableViewStyleInsetGrouped]) {
        _capability = capability;
        const struct guest_capability_info *info = guest_capability_get(capability);
        NSMutableArray *levels = [NSMutableArray array];
        for (int level = 0; level < GUEST_LEVEL_COUNT; level++) {
            if (info->levels & GUEST_LEVEL_BIT(level))
                [levels addObject:@(level)];
        }
        _levels = levels;
        self.title = @(info->title);
    }
    return self;
}

// "Always Allow" on a permission prompt changes the level while this shows.
- (void)viewDidLoad {
    [super viewDidLoad];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(policyChanged)
            name:GuestPolicyChangedNotification object:nil];
}

- (void)policyChanged {
    [self.tableView reloadData];
}

- (void)dealloc {
    [NSNotificationCenter.defaultCenter removeObserver:self];
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    return (NSInteger) _levels.count;
}

- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section {
    const struct guest_capability_info *info = guest_capability_get(_capability);
    NSMutableString *text = [NSMutableString stringWithString:@(info->summary)];
    if (info->list_only)
        [text appendString:@" Add link types to the allow-list to allow them."];
    if (info->auth_always)
        [text appendString:@" Choosing Always needs Face ID, Touch ID or the passcode."];
    if (info->auth_every_use)
        [text appendString:@" Every grant needs Face ID, Touch ID or the passcode."];
    if (_capability == GUEST_CAP_NET_LISTEN)
        [text appendString:@" Turning it off stops termios serve -a at once. Servers that Linux programs started "
                "themselves and that already listen on the network keep running until they are restarted."];
    if (_capability == GUEST_CAP_CONTACTS_LIST)
        [text appendString:@" With Always, every Linux program can read the names and phone numbers of all your "
                "contacts whenever Termios is in front, without asking. Session asks once and lasts until Termios goes "
                "to the background."];
    if (_capability == GUEST_CAP_CAMERA_CAPTURE)
        [text appendString:@" With Always, every Linux program can take photos whenever Termios is in front, "
                "without asking. A banner names the program while the camera is on, the phone gives a short tap for "
                "each photo, and iOS plays the shutter sound unless the phone is silenced."];
    return text;
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath {
    UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
    NSMutableData *policy = policy_snapshot();
    const struct guest_policy *value = policy.bytes;
    int level = _levels[(NSUInteger) indexPath.row].intValue;
    cell.textLabel.text = @(guest_level_title(level));
    cell.accessoryType = value->levels[_capability] == level ? UITableViewCellAccessoryCheckmark :
            UITableViewCellAccessoryNone;
    return cell;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath {
    [tableView deselectRowAtIndexPath:indexPath animated:YES];
    int level = _levels[(NSUInteger) indexPath.row].intValue;
    enum guest_capability capability = _capability;
    apply_change(self, [@"Change what Linux programs may do: " stringByAppendingString:self.title],
            ^BOOL(struct guest_policy *policy) {
        return guest_policy_set_level(policy, capability, level);
    }, ^(BOOL applied) {
        [tableView reloadData];
    });
}

@end

// --- Allow-list ---

@interface GuestListViewController : UITableViewController
- (instancetype)initWithCapability:(enum guest_capability)capability;
@end

@implementation GuestListViewController {
    enum guest_capability _capability;
    NSArray<NSString *> *_keys;
    NSArray<NSNumber *> *_entryLevels;
}

- (instancetype)initWithCapability:(enum guest_capability)capability {
    if (self = [super initWithStyle:UITableViewStyleInsetGrouped]) {
        _capability = capability;
        self.title = list_title(capability);
    }
    return self;
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc]
            initWithBarButtonSystemItem:UIBarButtonSystemItemAdd target:self action:@selector(addEntry)];
    // "Always Allow" on a permission prompt adds entries while this shows.
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(reload)
            name:GuestPolicyChangedNotification object:nil];
    [self reload];
}

- (void)dealloc {
    [NSNotificationCenter.defaultCenter removeObserver:self];
}

- (void)reload {
    NSMutableData *policy = policy_snapshot();
    const struct guest_policy *value = policy.bytes;
    const struct guest_policy_list *list = &value->lists[guest_policy_list_index(_capability)];
    NSMutableArray *keys = [NSMutableArray array], *levels = [NSMutableArray array];
    for (unsigned i = 0; i < list->count; i++) {
        NSString *key = [NSString stringWithUTF8String:list->entries[i].key];
        if (key == nil)
            continue;
        [keys addObject:key];
        [levels addObject:@(list->entries[i].level)];
    }
    _keys = keys;
    _entryLevels = levels;
    [self.tableView reloadData];
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    return (NSInteger) _keys.count;
}

- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section {
    NSMutableString *text = [NSMutableString stringWithString:
            @"Always opens without asking and needs Face ID, Touch ID or the passcode to add; Off refuses."];
    if (_capability == GUEST_CAP_OPEN_SCHEME) {
        NSMutableArray *denied = [NSMutableArray array];
        for (const char *const *scheme = guest_hard_denied_schemes(); *scheme != NULL; scheme++)
            [denied addObject:@(*scheme)];
        [text appendFormat:@" http and https are under Web Hosts. Never allowed: %@.",
                [denied componentsJoinedByString:@", "]];
    }
    return text;
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath {
    UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleValue1 reuseIdentifier:nil];
    cell.textLabel.text = _keys[(NSUInteger) indexPath.row];
    cell.textLabel.lineBreakMode = NSLineBreakByTruncatingMiddle;
    cell.detailTextLabel.text = @(guest_level_title(_entryLevels[(NSUInteger) indexPath.row].intValue));
    return cell;
}

- (void)chooseLevelForKey:(NSString *)key sourceView:(UIView *)source existing:(BOOL)existing {
    const struct guest_capability_info *info = guest_capability_get(_capability);
    UIAlertController *sheet = [UIAlertController alertControllerWithTitle:key message:nil
            preferredStyle:UIAlertControllerStyleActionSheet];
    enum guest_capability capability = _capability;
    for (int level = 0; level < GUEST_LEVEL_COUNT; level++) {
        if (!(info->key_levels & GUEST_LEVEL_BIT(level)))
            continue;
        [sheet addAction:[UIAlertAction actionWithTitle:@(guest_level_title(level)) style:UIAlertActionStyleDefault
                handler:^(UIAlertAction *action) {
            apply_change(self, [@"Allow Linux programs to use " stringByAppendingString:key],
                    ^BOOL(struct guest_policy *policy) {
                return guest_policy_set_entry(policy, capability, key.UTF8String, level);
            }, ^(BOOL applied) {
                [self reload];
            });
        }]];
    }
    if (existing) {
        [sheet addAction:[UIAlertAction actionWithTitle:@"Remove" style:UIAlertActionStyleDestructive
                handler:^(UIAlertAction *action) {
            apply_change(self, @"", ^BOOL(struct guest_policy *policy) {
                return guest_policy_remove_entry(policy, capability, key.UTF8String);
            }, ^(BOOL applied) {
                [self reload];
            });
        }]];
    }
    [sheet addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    sheet.popoverPresentationController.sourceView = source;
    sheet.popoverPresentationController.sourceRect = source.bounds;
    [self presentViewController:sheet animated:YES completion:nil];
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath {
    [tableView deselectRowAtIndexPath:indexPath animated:YES];
    [self chooseLevelForKey:_keys[(NSUInteger) indexPath.row] sourceView:[tableView cellForRowAtIndexPath:indexPath]
            existing:YES];
}

- (void)tableView:(UITableView *)tableView commitEditingStyle:(UITableViewCellEditingStyle)style
        forRowAtIndexPath:(NSIndexPath *)indexPath {
    if (style != UITableViewCellEditingStyleDelete)
        return;
    NSString *key = _keys[(NSUInteger) indexPath.row];
    enum guest_capability capability = _capability;
    apply_change(self, @"", ^BOOL(struct guest_policy *policy) {
        return guest_policy_remove_entry(policy, capability, key.UTF8String);
    }, ^(BOOL applied) {
        [self reload];
    });
}

- (void)addEntry {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Add" message:key_prompt(_capability)
            preferredStyle:UIAlertControllerStyleAlert];
    [alert addTextFieldWithConfigurationHandler:^(UITextField *field) {
        field.autocapitalizationType = UITextAutocapitalizationTypeNone;
        field.autocorrectionType = UITextAutocorrectionTypeNo;
    }];
    [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    __weak UIAlertController *weakAlert = alert;
    [alert addAction:[UIAlertAction actionWithTitle:@"Next" style:UIAlertActionStyleDefault
            handler:^(UIAlertAction *action) {
        NSString *text = [weakAlert.textFields.firstObject.text
                stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        char key[GUEST_POLICY_KEY_MAX];
        if (!guest_policy_canonical_key(self->_capability, text.UTF8String ?: "", key, sizeof(key))) {
            show_message(self, @"Not Added", @"That is not a valid entry for this list.");
            return;
        }
        [self chooseLevelForKey:@(key) sourceView:self.view existing:NO];
    }]];
    [self presentViewController:alert animated:YES completion:nil];
}

@end

// --- Activity ---

@interface GuestActivityViewController : UITableViewController
@end

@implementation GuestActivityViewController {
    NSArray<GuestActivityEntry *> *_entries;
    NSDateFormatter *_formatter;
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"Activity";
    _formatter = [NSDateFormatter new];
    _formatter.dateStyle = NSDateFormatterNoStyle;
    _formatter.timeStyle = NSDateFormatterMediumStyle;
    self.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc] initWithTitle:@"Clear"
            style:UIBarButtonItemStylePlain target:self action:@selector(clear)];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(reload)
            name:GuestActivityChangedNotification object:nil];
    [self reload];
}

- (void)dealloc {
    [NSNotificationCenter.defaultCenter removeObserver:self];
}

- (void)reload {
    _entries = guest_activity_entries();
    [self.tableView reloadData];
}

- (void)clear {
    guest_activity_clear();
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    return (NSInteger) _entries.count;
}

- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section {
    return [NSString stringWithFormat:@"Since Termios started, newest first: up to %d of your answers, %d refusals "
            "made without asking and %d allowed requests, each kept apart. Process names are given by the programs "
            "themselves.", GUEST_ACTIVITY_LIMIT, GUEST_ACTIVITY_LIMIT, GUEST_ACTIVITY_LIMIT];
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath {
    GuestActivityEntry *entry = _entries[(NSUInteger) indexPath.row];
    UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:nil];
    cell.selectionStyle = UITableViewCellSelectionStyleNone;
    cell.textLabel.numberOfLines = 0;
    cell.textLabel.text = [NSString stringWithFormat:@"%@  %@: %@", [_formatter stringFromDate:entry.date],
            entry.capability, entry.decision];
    cell.textLabel.textColor = entry.allowed ? UIColor.labelColor : UIColor.systemRedColor;
    cell.detailTextLabel.numberOfLines = 0;
    cell.detailTextLabel.text = entry.target.length > 0 ?
            [NSString stringWithFormat:@"%@\n%@", entry.target, entry.process] : entry.process;
    return cell;
}

@end

// --- Main screen ---

enum {
    SECTION_SAFE,
    SECTION_CAPABILITIES,
    SECTION_LISTS,
    SECTION_ACTIVITY,
    SECTION_SESSION,
    SECTION_DEVELOPER,
    SECTION_COUNT,
};

static const enum guest_capability listed_capabilities[] = {
    GUEST_CAP_OPEN_WEB, GUEST_CAP_OPEN_SCHEME, GUEST_CAP_SHORTCUT, GUEST_CAP_PREVIEW_REMOTE, GUEST_CAP_WEB_REMOTE,
    GUEST_CAP_DOWNLOAD,
};
#define LISTED_COUNT (sizeof(listed_capabilities) / sizeof(listed_capabilities[0]))

@interface GuestPolicyViewController () <UIAdaptivePresentationControllerDelegate, UINavigationControllerDelegate>
@property (nonatomic) BOOL inertOnAppear;
@property (nonatomic, copy) void (^closed)(void);
@end

@implementation GuestPolicyViewController {
    NSMutableData *_policy;
    UISwitch *_safeSwitch;
    UISwitch *_testSwitch;
    UISwitch *_devSwitch;
    UISwitch *_pageSwitch;
}

- (instancetype)init {
    return [super initWithStyle:UITableViewStyleInsetGrouped];
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"Permissions";
    _safeSwitch = [UISwitch new];
    [_safeSwitch addTarget:self action:@selector(safeModeChanged) forControlEvents:UIControlEventValueChanged];
    _testSwitch = [UISwitch new];
    [_testSwitch addTarget:self action:@selector(testChanged) forControlEvents:UIControlEventValueChanged];
    _devSwitch = [UISwitch new];
    [_devSwitch addTarget:self action:@selector(developerModeChanged) forControlEvents:UIControlEventValueChanged];
    _pageSwitch = [UISwitch new];
    [_pageSwitch addTarget:self action:@selector(terminalPageChanged) forControlEvents:UIControlEventValueChanged];
    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    [center addObserver:self selector:@selector(reload) name:DevModeChangedNotification object:nil];
    [center addObserver:self selector:@selector(reload) name:GuestPolicyChangedNotification object:nil];
    [center addObserver:self selector:@selector(reload) name:GuestActivityChangedNotification object:nil];
    [self reload];
}

- (void)dealloc {
    [NSNotificationCenter.defaultCenter removeObserver:self];
}

- (void)viewWillAppear:(BOOL)animated {
    [super viewWillAppear:animated];
    [self reload];
}

- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    if (!self.inertOnAppear)
        return;
    self.inertOnAppear = NO;
    UIView *view = self.navigationController.view ?: self.view;
    view.userInteractionEnabled = NO;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (SETTINGS_INERT * NSEC_PER_SEC)),
            dispatch_get_main_queue(), ^{
        view.userInteractionEnabled = YES;
    });
}

- (void)reload {
    _policy = policy_snapshot();
    const struct guest_policy *value = _policy.bytes;
    _safeSwitch.on = value->safe_mode;
    _testSwitch.on = guest_policy_test_requests_enabled();
    _devSwitch.on = dev_mode_setting();
    _pageSwitch.on = dev_mode_frontend_setting();
    _pageSwitch.enabled = dev_mode_is_active() || _pageSwitch.on;
    [self.tableView reloadData];
}

// A sheet a program opened ignores taps for a moment on every screen shown.
- (void)navigationController:(UINavigationController *)navigation didShowViewController:(UIViewController *)shown
        animated:(BOOL)animated {
    UIView *view = navigation.view;
    view.userInteractionEnabled = NO;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (SETTINGS_INERT * NSEC_PER_SEC)),
            dispatch_get_main_queue(), ^{
        view.userInteractionEnabled = YES;
    });
}

- (void)done {
    void (^closed)(void) = self.closed;
    self.closed = nil;
    [self dismissViewControllerAnimated:YES completion:closed];
}

- (void)presentationControllerDidDismiss:(UIPresentationController *)presentationController {
    void (^closed)(void) = self.closed;
    self.closed = nil;
    if (closed != nil)
        closed();
}

- (void)safeModeChanged {
    BOOL on = _safeSwitch.on;
    apply_change(self, @"Turn off safe mode for Linux programs", ^BOOL(struct guest_policy *policy) {
        policy->safe_mode = on;
        return YES;
    }, ^(BOOL applied) {
        if (applied && on)
            guest_policy_clear_session();
        // Safe mode releases every keep-alive hold; leaving it restores the
        // user's keep-alive settings.
        if (applied)
            keepalive_set_disabled(on);
        [self reload];
    });
}

- (void)testChanged {
    if (!_testSwitch.on) {
        guest_policy_set_test_requests_enabled(false);
        return;
    }
    confirm_and_authenticate(self, @"Let termios permissions test show permission prompts", ^(BOOL success) {
        guest_policy_set_test_requests_enabled(success);
        [self reload];
    });
}

// Developer mode (app/DevMode.m): each switch asks for a confirmation and
// device owner authentication to turn on; off needs nothing.
- (void)developerModeChanged {
    if (!_devSwitch.on) {
        dev_mode_set(NO);
        return;
    }
    confirm_and_authenticate(self, @"Turn on developer mode: Termios keeps changes to its own Linux scripts",
            ^(BOOL success) {
        if (success)
            dev_mode_set(YES);
        [self reload];
    });
}

- (void)terminalPageChanged {
    if (!_pageSwitch.on) {
        dev_mode_set_frontend(NO);
        return;
    }
    confirm_and_authenticate(self, @"Load the terminal page from a folder that Linux programs can change",
            ^(BOOL success) {
        if (success)
            dev_mode_set_frontend(YES);
        [self reload];
    });
}

- (NSInteger)numberOfSectionsInTableView:(UITableView *)tableView {
    return SECTION_COUNT;
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    switch (section) {
        case SECTION_SAFE: return 2;
        case SECTION_CAPABILITIES: return GUEST_CAP_COUNT;
        case SECTION_LISTS: return (NSInteger) LISTED_COUNT;
        case SECTION_ACTIVITY: return 1;
        case SECTION_SESSION: return 2;
        case SECTION_DEVELOPER: return 3;
    }
    return 0;
}

- (NSString *)tableView:(UITableView *)tableView titleForHeaderInSection:(NSInteger)section {
    switch (section) {
        case SECTION_CAPABILITIES: return @"What Linux programs may do";
        case SECTION_LISTS: return @"Allow-lists";
        case SECTION_SESSION: return @"This session";
        case SECTION_DEVELOPER: return @"Developer Mode";
    }
    return nil;
}

- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section {
    switch (section) {
        case SECTION_SAFE:
            return @"In safe mode Linux programs can only read device information and play haptics. Turning it "
                    "off needs Face ID, Touch ID or the passcode. Settings are kept in the Keychain on this device.";
        case SECTION_CAPABILITIES:
            return @"Always needs Face ID, Touch ID or the passcode for features that reach outside Termios. "
                    "Shortcuts, installer, settings, file, script and data links are never opened by link, "
                    "whatever the settings.";
        case SECTION_SESSION:
            return @"Session permissions (\u201CAllow All Programs for Now\u201D) cover every Linux program and end "
                    "when Termios goes to the background or after 15 minutes without use. Test requests let "
                    "termios permissions test "
                    "show a real prompt that grants nothing; they turn off when Termios quits.";
        case SECTION_DEVELOPER:
            return [@"For working on Termios itself. Developer mode keeps changes to the app's own Linux scripts "
                    "instead of replacing them; turning it off restores them at the next launch. Terminal Page from "
                    "the Guest loads the terminal from /usr/local/share/termios/terminal, which any Linux program "
                    "can change: a page there sees everything the terminal shows and can type into it. Safe mode "
                    "turns both off. See docs/DEVELOPER_MODE.md." stringByAppendingString:
                    guest_policy_safe_mode() && dev_mode_setting() ? @" Safe mode is on now." : @""];
    }
    return nil;
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath {
    const struct guest_policy *value = _policy.bytes;
    UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleValue1 reuseIdentifier:nil];
    NSInteger row = indexPath.row;
    switch (indexPath.section) {
        case SECTION_SAFE:
            if (row == 0) {
                cell.textLabel.text = @"Safe Mode";
                cell.accessoryView = _safeSwitch;
                cell.selectionStyle = UITableViewCellSelectionStyleNone;
            } else {
                cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
                cell.textLabel.text = @(guest_policy_storage_description());
                cell.textLabel.numberOfLines = 0;
                cell.textLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
                cell.textLabel.textColor = guest_policy_storage_state() == GUEST_POLICY_STORED ||
                        guest_policy_storage_state() == GUEST_POLICY_DEFAULTS ? UIColor.secondaryLabelColor :
                        UIColor.systemRedColor;
                cell.selectionStyle = UITableViewCellSelectionStyleNone;
            }
            break;
        case SECTION_CAPABILITIES: {
            const struct guest_capability_info *info = guest_capability_get((enum guest_capability) row);
            cell.textLabel.text = @(info->title);
            cell.detailTextLabel.text = value->safe_mode && !info->safe_mode ? @"Safe mode" :
                    level_text(value, (enum guest_capability) row);
            cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
            break;
        }
        case SECTION_LISTS: {
            enum guest_capability capability = listed_capabilities[row];
            cell.textLabel.text = list_title(capability);
            cell.detailTextLabel.text = [NSString stringWithFormat:@"%u",
                    value->lists[guest_policy_list_index(capability)].count];
            cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
            break;
        }
        case SECTION_ACTIVITY:
            cell.textLabel.text = @"Activity";
            cell.detailTextLabel.text = [NSString stringWithFormat:@"%lu", (unsigned long) guest_activity_entries().count];
            cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
            break;
        case SECTION_SESSION:
            if (row == 0) {
                cell.textLabel.text = @"Forget Session Permissions";
                cell.textLabel.textColor = cell.tintColor;
            } else {
                cell.textLabel.text = @"Test Requests";
                cell.accessoryView = _testSwitch;
                cell.selectionStyle = UITableViewCellSelectionStyleNone;
            }
            break;
        case SECTION_DEVELOPER:
            if (row == 0) {
                cell.textLabel.text = @"Developer Mode";
                cell.accessoryView = _devSwitch;
                cell.selectionStyle = UITableViewCellSelectionStyleNone;
            } else if (row == 1) {
                cell.textLabel.text = @"Terminal Page from the Guest";
                cell.accessoryView = _pageSwitch;
                cell.selectionStyle = UITableViewCellSelectionStyleNone;
            } else {
                cell.textLabel.text = @"Use the Bundled Terminal Page";
                cell.textLabel.textColor = cell.tintColor;
            }
            break;
    }
    return cell;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath {
    [tableView deselectRowAtIndexPath:indexPath animated:YES];
    UIViewController *next = nil;
    switch (indexPath.section) {
        case SECTION_CAPABILITIES:
            next = [[GuestLevelViewController alloc] initWithCapability:(enum guest_capability) indexPath.row];
            break;
        case SECTION_LISTS:
            next = [[GuestListViewController alloc] initWithCapability:listed_capabilities[indexPath.row]];
            break;
        case SECTION_ACTIVITY:
            next = [[GuestActivityViewController alloc] initWithStyle:UITableViewStyleInsetGrouped];
            break;
        case SECTION_SESSION:
            if (indexPath.row == 0) {
                guest_policy_clear_session();
                show_message(self, @"Session Permissions Forgotten",
                        @"Linux programs will be asked again where the settings say so.");
            }
            break;
        case SECTION_DEVELOPER:
            if (indexPath.row == 2) {
                dev_mode_use_bundled_page();
                show_message(self, @"Bundled Terminal Page", @"Every terminal now uses the page built into Termios.");
            }
            break;
    }
    if (next != nil)
        [self.navigationController pushViewController:next animated:YES];
}

@end

// --- Presentation ---

static UIViewController *settings_presenter(void) {
    if (UIApplication.sharedApplication.applicationState != UIApplicationStateActive)
        return nil;
    for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
        if (scene.activationState != UISceneActivationStateForegroundActive ||
                ![scene isKindOfClass:UIWindowScene.class])
            continue;
        UIWindow *window = nil;
        for (UIWindow *candidate in ((UIWindowScene *) scene).windows) {
            if (guest_policy_owns_window(candidate))
                continue;
            if (candidate.isKeyWindow || window == nil)
                window = candidate;
        }
        UIViewController *controller = window.rootViewController;
        while (controller.presentedViewController != nil)
            controller = controller.presentedViewController;
        return controller;
    }
    return nil;
}

UIViewController *guest_policy_settings_controller(BOOL from_guest, BOOL activity, void (^closed)(void)) {
    GuestPolicyViewController *settings = [GuestPolicyViewController new];
    settings.inertOnAppear = from_guest;
    settings.closed = closed;
    UINavigationController *navigation = [[UINavigationController alloc] initWithRootViewController:settings];
    if (from_guest)
        navigation.delegate = settings;
    navigation.presentationController.delegate = settings;
    settings.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc]
            initWithBarButtonSystemItem:UIBarButtonSystemItemDone target:settings action:@selector(done)];
    if (activity)
        [navigation pushViewController:[[GuestActivityViewController alloc] initWithStyle:UITableViewStyleInsetGrouped]
                animated:NO];
    return navigation;
}

BOOL guest_policy_settings_present(BOOL from_guest, BOOL activity) {
    if (guest_consent_showing())
        return NO;
    UIViewController *presenter = settings_presenter();
    if (presenter == nil || presenter.isBeingPresented || presenter.isBeingDismissed)
        return NO;
    [presenter presentViewController:guest_policy_settings_controller(from_guest, activity, nil) animated:YES
            completion:nil];
    return YES;
}

#endif
