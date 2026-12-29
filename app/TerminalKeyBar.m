//
//  TerminalKeyBar.m
//

#import "TerminalKeyBar.h"
#import "TerminalKeySpec.h"
#import "KeptWidgets.h"

NSString *const TerminalKeyBarDefaultsKey = @"Key Bar";
NSString *const TerminalKeepProgramsKey = @"Keep Programs Running";
NSString *const TerminalRestoreScreensKey = @"Restore Terminal Screens";
NSString *const TerminalAllowClipboardReadsKey = @"Allow Clipboard Reads";
NSString *const TerminalWebGLRendererKey = @"Use WebGL Renderer";
NSString *const TerminalInlineImagesKey = @"Show Inline Images";
NSString *const TerminalWrapAtWordsKey = @"Wrap at Words";
NSString *const TerminalBellNotificationsKey = @"Notify on Bell in Hidden Sessions";
NSString *const TerminalBellHapticKey = @"Haptic on Bell";
NSString *const TerminalConfirmPasteKey = @"Confirm Multi-line Paste";
NSString *const TerminalPreloadPageKey = @"Pre-load Terminal Page";
// Also a switch in the iOS Settings app (Settings.bundle), the way out
// that needs neither the key bar nor a gesture.
NSString *const TerminalFullScreenKey = @"Full Screen";
NSString *const TerminalWidgetTextKey = @"Show Session Text in Widgets";
NSString *const TerminalLiveActivityKey = @"Live Activity for Kept Sessions";

static const NSUInteger kMaximumKeys = 48;
static const NSUInteger kMaximumLabelLength = 8;

static NSDictionary *key(NSString *label, NSString *sends) {
    return @{@"label": label, @"sends": sends};
}

@implementation TerminalKeyBar

+ (NSArray<NSString *> *)presetNames {
    return @[@"Agents", @"Shell", @"Editors"];
}

+ (NSArray<NSDictionary<NSString *, NSString *> *> *)presetNamed:(NSString *)name {
    NSArray *navigation = @[key(@"Home", @"home"), key(@"End", @"end"), key(@"PgUp", @"pgup"), key(@"PgDn", @"pgdn")];
    if ([name isEqualToString:@"Shell"]) {
        return [@[
            key(@"^C", @"ctrl+c"), key(@"^D", @"ctrl+d"), key(@"^Z", @"ctrl+z"), key(@"^R", @"ctrl+r"),
            key(@"^A", @"ctrl+a"), key(@"^E", @"ctrl+e"), key(@"⌥", @"modifier:alt"), key(@"⇤", @"shift+tab"),
            key(@"~", @"~"), key(@"|", @"|"), key(@"/", @"/"), key(@"-", @"-"), key(@"*", @"*"),
            key(@"$", @"$"), key(@"&", @"&"), key(@">", @">"),
        ] arrayByAddingObjectsFromArray:navigation];
    }
    if ([name isEqualToString:@"Editors"]) {
        return [@[
            key(@"⌥", @"modifier:alt"), key(@":", @":"), key(@"/", @"/"), key(@"^W", @"ctrl+w"), key(@"^O", @"ctrl+o"),
            key(@"^V", @"ctrl+v"), key(@"^X", @"ctrl+x"), key(@"^G", @"ctrl+g"), key(@"~", @"~"), key(@"|", @"|"),
            key(@"⇤", @"shift+tab"),
        ] arrayByAddingObjectsFromArray:navigation];
    }
    // Agents: full-screen chat and coding programs.
    return [@[
        key(@"✎", @"compose"), key(@"⧉", @"sessions"), key(@"⇤", @"shift+tab"), key(@"⌥", @"modifier:alt"), key(@"⇧↵", @"shift+enter"),
        key(@"^C", @"ctrl+c"),
        key(@"~", @"~"), key(@"|", @"|"), key(@"/", @"/"), key(@"\\", @"\\"), key(@"`", @"`"), key(@"-", @"-"),
    ] arrayByAddingObjectsFromArray:navigation];
}

+ (NSString *)accessibilityLabelForLabel:(NSString *)label sends:(NSString *)sends {
    TerminalKeySpec spec;
    if (!terminal_key_spec_parse(sends.UTF8String, &spec))
        return label;
    NSMutableArray<NSString *> *words = [NSMutableArray new];
    if (spec.modifiers & TerminalModControl)
        [words addObject:@"Control"];
    if (spec.modifiers & TerminalModAlt)
        [words addObject:@"Option"];
    if (spec.modifiers & TerminalModShift)
        [words addObject:@"Shift"];
    switch (spec.kind) {
        case TerminalKeySpecKey: {
            static NSDictionary<NSNumber *, NSString *> *names;
            static dispatch_once_t once;
            dispatch_once(&once, ^{
                names = @{@(TerminalKeyUp): @"Up Arrow", @(TerminalKeyDown): @"Down Arrow", @(TerminalKeyLeft): @"Left Arrow",
                          @(TerminalKeyRight): @"Right Arrow", @(TerminalKeyHome): @"Home", @(TerminalKeyEnd): @"End",
                          @(TerminalKeyPageUp): @"Page Up", @(TerminalKeyPageDown): @"Page Down", @(TerminalKeyInsert): @"Insert",
                          @(TerminalKeyDelete): @"Delete", @(TerminalKeyTab): @"Tab", @(TerminalKeyEnter): @"Return",
                          @(TerminalKeyEscape): @"Escape", @(TerminalKeyBackspace): @"Backspace"};
            });
            NSString *name = names[@(spec.key)];
            if (name == nil && spec.key >= TerminalKeyF1 && spec.key <= TerminalKeyF12)
                name = [NSString stringWithFormat:@"F%d", (int) (spec.key - TerminalKeyF1) + 1];
            if (spec.key == TerminalKeyEnter && spec.modifiers == TerminalModShift)
                return @"Newline";
            [words addObject:name ?: label];
            return [words componentsJoinedByString:@" "];
        }
        case TerminalKeySpecCharacter: {
            uint32_t character = spec.character;
            NSString *text = [[NSString alloc] initWithBytes:&character length:4 encoding:NSUTF32LittleEndianStringEncoding];
            [words addObject:text.uppercaseString ?: label];
            return [words componentsJoinedByString:@" "];
        }
        case TerminalKeySpecModifier:
            return spec.modifiers == TerminalModControl ? @"Control" : @"Option";
        case TerminalKeySpecPaste: return @"Paste";
        case TerminalKeySpecCompose: return @"Compose";
        case TerminalKeySpecSessions: return @"Sessions";
        case TerminalKeySpecFind: return @"Find";
        case TerminalKeySpecPreviousPrompt: return @"Previous Prompt";
        case TerminalKeySpecNextPrompt: return @"Next Prompt";
        case TerminalKeySpecText:
        default:
            return label;
    }
}

+ (BOOL)isValidLabel:(NSString *)label sends:(NSString *)sends {
    if (![label isKindOfClass:NSString.class] || ![sends isKindOfClass:NSString.class])
        return NO;
    NSString *trimmed = [label stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    __block NSUInteger characters = 0;
    [trimmed enumerateSubstringsInRange:NSMakeRange(0, trimmed.length)
                                options:NSStringEnumerationByComposedCharacterSequences
                             usingBlock:^(NSString *substring, NSRange range, NSRange enclosing, BOOL *stop) {
        characters++;
    }];
    if (characters == 0 || characters > kMaximumLabelLength)
        return NO;
    TerminalKeySpec spec;
    return terminal_key_spec_parse(sends.UTF8String, &spec);
}

// "Key Bar" can be written by guest programs; "Key Bar Approved" only by the
// app. The bar shows the approved layout, and a different "Key Bar" waits
// for the user to accept it, since a key's label and what it sends are
// independent (a key labelled ^C could type a command and Enter).
static NSString *const kApprovedKeysKey = @"Key Bar Approved";

+ (NSArray<NSDictionary<NSString *, NSString *> *> *)keys {
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    id approved = [defaults objectForKey:kApprovedKeysKey];
    if (approved == nil && [defaults objectForKey:TerminalKeyBarDefaultsKey] != nil) {
        // Before approval existed the app was the only writer in practice.
        approved = [defaults objectForKey:TerminalKeyBarDefaultsKey];
        [defaults setObject:approved forKey:kApprovedKeysKey];
    }
    return [self validKeys:approved];
}

+ (NSArray<NSDictionary<NSString *, NSString *> *> *)pendingGuestKeys {
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    id stored = [defaults objectForKey:TerminalKeyBarDefaultsKey];
    id approved = [defaults objectForKey:kApprovedKeysKey];
    if (stored == nil || [stored isEqual:approved])
        return nil;
    return [self validKeys:stored];
}

+ (void)acceptGuestKeys:(BOOL)accept {
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    if (accept)
        [defaults setObject:[defaults objectForKey:TerminalKeyBarDefaultsKey] forKey:kApprovedKeysKey];
    else
        [defaults setObject:[defaults objectForKey:kApprovedKeysKey] ?: [self presetNamed:@"Agents"] forKey:TerminalKeyBarDefaultsKey];
}

+ (NSArray<NSDictionary<NSString *, NSString *> *> *)validKeys:(id)stored {
    if (![stored isKindOfClass:NSArray.class])
        return [self presetNamed:@"Agents"];
    // The guest can write this preference, so take only well-formed keys.
    NSMutableArray *keys = [NSMutableArray new];
    for (id entry in stored) {
        if (keys.count >= kMaximumKeys)
            break;
        if (![entry isKindOfClass:NSDictionary.class])
            continue;
        NSString *label = entry[@"label"], *sends = entry[@"sends"];
        if ([self isValidLabel:label sends:sends])
            [keys addObject:key([label stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet], sends)];
    }
    return keys;
}

+ (void)setKeys:(NSArray<NSDictionary<NSString *, NSString *> *> *)keys {
    [NSUserDefaults.standardUserDefaults setObject:keys forKey:kApprovedKeysKey];
    [NSUserDefaults.standardUserDefaults setObject:keys forKey:TerminalKeyBarDefaultsKey];
}

@end

#pragma mark Terminal settings

@interface TerminalSettingsViewController ()
@property NSArray<NSDictionary *> *switches;
@end

@implementation TerminalSettingsViewController

- (instancetype)init {
    return [super initWithStyle:UITableViewStyleInsetGrouped];
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"Terminal";
    // key, title, footer, default
    self.switches = @[
        @{@"key": TerminalFullScreenKey, @"title": @"Full Screen",
          @"footer": @"Hides the key bar and the status bar so that the terminal fills the screen. A two-finger double tap on the terminal turns it on and off; so does Full Screen for Termios in the iOS Settings app.",
          @"default": @NO},
        @{@"key": TerminalKeepProgramsKey, @"title": @"Keep Programs Running",
          @"footer": @"While a session runs a program, Termios stays awake after you leave it, by playing silence, so that iOS does not pause or end the program. Uses some battery; stops at 20 percent unless charging, and when the phone is hot.",
          @"default": @YES},
        @{@"key": TerminalRestoreScreensKey, @"title": @"Restore Screens",
          @"footer": @"Keeps each session's screen in the app's storage and shows it again after the app is closed; programs do not keep running.",
          @"default": @NO},
        @{@"key": TerminalConfirmPasteKey, @"title": @"Confirm Multi-line Paste",
          @"footer": @"Asks before pasting line breaks or control characters into a program that has not turned on bracketed paste, where they would act as typed keys such as Enter.",
          @"default": @YES},
        @{@"key": TerminalAllowClipboardReadsKey, @"title": @"Programs Can Read Clipboard",
          @"footer": @"Lets programs read the clipboard with OSC 52, as tmux and some editors do for paste. Only while the app is in front. Copying to the clipboard always works.",
          @"default": @NO},
        @{@"key": TerminalWrapAtWordsKey, @"title": @"Wrap at Words",
          @"footer": @"Moves a word that does not fit on a row to the next row, in the output of commands run from the shell. Programs that place text themselves, such as editors, pagers and the line you type at the prompt, wrap where the row ends.",
          @"default": @YES},
        @{@"key": TerminalWebGLRendererKey, @"title": @"WebGL Renderer",
          @"footer": @"Draws the terminal with WebGL instead of Canvas. It can be faster with a lot of output; it falls back to Canvas where WebGL fails.",
          @"default": @NO},
        @{@"key": TerminalInlineImagesKey, @"title": @"Inline Images",
          @"footer": @"Shows images that programs print with sixel or the iTerm2 image protocol, up to 4 megapixels each and 32 MB in all per session.",
          @"default": @NO},
        @{@"key": TerminalPreloadPageKey, @"title": @"Pre-load Terminal",
          @"footer": @"Starts loading the terminal page while Linux boots, for a quicker first prompt. Takes effect at the next launch.",
          @"default": @NO},
        @{@"key": TerminalBellNotificationsKey, @"title": @"Notify on Bell",
          @"footer": @"Posts a notification when a session that is not on screen rings the bell, at most one per session every 30 seconds.",
          @"default": @NO},
        @{@"key": TerminalBellHapticKey, @"title": @"Haptic on Bell",
          @"footer": @"Plays a light haptic tap when the session on screen rings the bell, at most two a second.",
          @"default": @NO},
    ];
    if (kept_widgets_available()) {
        self.switches = [self.switches arrayByAddingObjectsFromArray:@[
            @{@"key": TerminalWidgetTextKey, @"title": @"Show Session Text in Widgets",
              @"footer": @"Shows the last lines of kept programs (termios keep) in the Session widget. Anyone who picks up the phone can read a Home Screen; on a locked screen the text is hidden.",
              @"default": @NO},
            @{@"key": TerminalLiveActivityKey, @"title": @"Live Activity for Kept Sessions",
              @"footer": @"While a kept program runs, the Lock Screen and the Dynamic Island show how many run and the name and state of the most recent one; never their text.",
              @"default": @NO},
        ]];
    }
}

- (NSInteger)numberOfSectionsInTableView:(UITableView *)tableView {
    return 1 + (NSInteger) self.switches.count;
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    return 1;
}

- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section {
    if (section == 0)
        return @"The scrolling keys in the bar above the keyboard.";
    return self.switches[(NSUInteger) section - 1][@"footer"];
}

- (BOOL)switchValue:(NSDictionary *)item {
    id value = [NSUserDefaults.standardUserDefaults objectForKey:item[@"key"]];
    return value == nil ? [item[@"default"] boolValue] : [value boolValue];
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath {
    UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
    if (indexPath.section == 0) {
        cell.textLabel.text = @"Key Bar";
        cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
        return cell;
    }
    NSDictionary *item = self.switches[(NSUInteger) indexPath.section - 1];
    cell.textLabel.text = item[@"title"];
    // Whole at the largest text sizes, too.
    cell.textLabel.numberOfLines = 0;
    cell.selectionStyle = UITableViewCellSelectionStyleNone;
    UISwitch *toggle = [UISwitch new];
    toggle.on = [self switchValue:item];
    toggle.tag = indexPath.section - 1;
    [toggle addTarget:self action:@selector(toggle:) forControlEvents:UIControlEventValueChanged];
    cell.accessoryView = toggle;
    return cell;
}

- (void)toggle:(UISwitch *)toggle {
    if (toggle.tag < 0 || (NSUInteger) toggle.tag >= self.switches.count)
        return;
    [NSUserDefaults.standardUserDefaults setBool:toggle.on forKey:self.switches[(NSUInteger) toggle.tag][@"key"]];
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath {
    [tableView deselectRowAtIndexPath:indexPath animated:YES];
    if (indexPath.section == 0)
        [self.navigationController pushViewController:[TerminalKeyBarViewController new] animated:YES];
}

@end

#pragma mark Key bar editor

@interface TerminalKeyBarViewController ()
@property NSMutableArray<NSDictionary<NSString *, NSString *> *> *keys;
@end

@implementation TerminalKeyBarViewController

enum { SectionKeys, SectionPresets, SectionCount };

- (instancetype)init {
    return [super initWithStyle:UITableViewStyleInsetGrouped];
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"Key Bar";
    self.navigationItem.rightBarButtonItem = self.editButtonItem;
    self.keys = [TerminalKeyBar.keys mutableCopy];
}

- (void)save {
    [TerminalKeyBar setKeys:self.keys];
}

- (NSInteger)numberOfSectionsInTableView:(UITableView *)tableView {
    return SectionCount;
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section {
    if (section == SectionKeys)
        return (NSInteger) self.keys.count + 1;
    return (NSInteger) TerminalKeyBar.presetNames.count;
}

- (NSString *)tableView:(UITableView *)tableView titleForHeaderInSection:(NSInteger)section {
    return section == SectionKeys ? @"Keys" : @"Presets";
}

- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section {
    if (section == SectionKeys)
        return @"A key sends text (text:ls\\n, with \\e \\n \\t \\xHH escapes), a key with modifiers (shift+tab, ctrl+c, alt+enter, f5, pgup), "
               @"a single character (~), a sticky modifier (modifier:alt), paste, compose, sessions, find, prompt-prev or prompt-next. "
               @"From the terminal the list is JSON in /proc/ish/defaults/key_bar: copy it out to save it, write it back to load it.";
    return @"A preset replaces the keys above.";
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath {
    UITableViewCell *cell = [tableView dequeueReusableCellWithIdentifier:@"Key"] ?:
        [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleValue1 reuseIdentifier:@"Key"];
    cell.textLabel.textColor = UIColor.labelColor;
    cell.detailTextLabel.text = nil;
    cell.accessibilityLabel = nil;
    if (indexPath.section == SectionPresets) {
        cell.textLabel.text = TerminalKeyBar.presetNames[(NSUInteger) indexPath.row];
        cell.accessoryType = UITableViewCellAccessoryNone;
    } else if ((NSUInteger) indexPath.row < self.keys.count) {
        NSDictionary *entry = self.keys[(NSUInteger) indexPath.row];
        cell.textLabel.text = entry[@"label"];
        cell.detailTextLabel.text = entry[@"sends"];
        // Labels are symbols, which VoiceOver reads poorly or not at all.
        cell.accessibilityLabel = [NSString stringWithFormat:@"%@, %@",
                [TerminalKeyBar accessibilityLabelForLabel:entry[@"label"] sends:entry[@"sends"]], entry[@"sends"]];
        cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
    } else {
        cell.textLabel.text = @"Add Key";
        cell.textLabel.textColor = self.view.tintColor;
        cell.accessoryType = UITableViewCellAccessoryNone;
    }
    return cell;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath {
    [tableView deselectRowAtIndexPath:indexPath animated:YES];
    if (indexPath.section == SectionPresets) {
        NSString *name = TerminalKeyBar.presetNames[(NSUInteger) indexPath.row];
        UIAlertController *alert = [UIAlertController alertControllerWithTitle:[NSString stringWithFormat:@"Use the %@ keys?", name]
                                                                       message:@"This replaces the keys in the bar."
                                                                preferredStyle:UIAlertControllerStyleAlert];
        [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
        [alert addAction:[UIAlertAction actionWithTitle:@"Replace" style:UIAlertActionStyleDestructive handler:^(UIAlertAction *action) {
            self.keys = [[TerminalKeyBar presetNamed:name] mutableCopy];
            [self save];
            [self.tableView reloadData];
        }]];
        [self presentViewController:alert animated:YES completion:nil];
        return;
    }
    NSUInteger row = (NSUInteger) indexPath.row;
    NSDictionary *entry = row < self.keys.count ? self.keys[row] : nil;
    [self editKeyAtIndex:entry ? row : NSNotFound label:entry[@"label"] sends:entry[@"sends"] message:nil];
}

// index is NSNotFound for a new key. After a validation error the form
// comes back with what was typed.
- (void)editKeyAtIndex:(NSUInteger)index label:(NSString *)label sends:(NSString *)sends message:(NSString *)message {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:index == NSNotFound ? @"Add Key" : @"Edit Key"
                                                                   message:message
                                                            preferredStyle:UIAlertControllerStyleAlert];
    [alert addTextFieldWithConfigurationHandler:^(UITextField *field) {
        field.placeholder = @"Label, e.g. ^C";
        field.text = label;
    }];
    [alert addTextFieldWithConfigurationHandler:^(UITextField *field) {
        field.placeholder = @"Sends, e.g. ctrl+c";
        field.text = sends;
        field.autocapitalizationType = UITextAutocapitalizationTypeNone;
        field.autocorrectionType = UITextAutocorrectionTypeNo;
        field.spellCheckingType = UITextSpellCheckingTypeNo;
        field.smartQuotesType = UITextSmartQuotesTypeNo;
        field.smartDashesType = UITextSmartDashesTypeNo;
    }];
    [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
    __weak UIAlertController *weakAlert = alert;
    [alert addAction:[UIAlertAction actionWithTitle:@"Save" style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
        NSString *newLabel = [weakAlert.textFields[0].text ?: @"" stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
        NSString *newSends = weakAlert.textFields[1].text ?: @"";
        if (![TerminalKeyBar isValidLabel:newLabel sends:newSends]) {
            [self editKeyAtIndex:index label:newLabel sends:newSends
                         message:@"Use a label of up to 8 characters and a valid key, such as shift+tab, ctrl+c, text:ls\\n or modifier:alt."];
            return;
        }
        NSDictionary *updated = key(newLabel, newSends);
        if (index == NSNotFound) {
            if (self.keys.count >= kMaximumKeys) {
                [self editKeyAtIndex:index label:newLabel sends:newSends
                             message:[NSString stringWithFormat:@"The bar holds up to %lu keys. Delete one first.",
                                      (unsigned long) kMaximumKeys]];
                return;
            }
            [self.keys addObject:updated];
        } else if (index < self.keys.count) {
            self.keys[index] = updated;
        }
        [self save];
        [self.tableView reloadData];
    }]];
    [self presentViewController:alert animated:YES completion:nil];
}

- (BOOL)tableView:(UITableView *)tableView canEditRowAtIndexPath:(NSIndexPath *)indexPath {
    return indexPath.section == SectionKeys && (NSUInteger) indexPath.row < self.keys.count;
}

- (BOOL)tableView:(UITableView *)tableView canMoveRowAtIndexPath:(NSIndexPath *)indexPath {
    return [self tableView:tableView canEditRowAtIndexPath:indexPath];
}

- (NSIndexPath *)tableView:(UITableView *)tableView targetIndexPathForMoveFromRowAtIndexPath:(NSIndexPath *)source toProposedIndexPath:(NSIndexPath *)proposed {
    if (proposed.section != SectionKeys)
        return [NSIndexPath indexPathForRow:(NSInteger) self.keys.count - 1 inSection:SectionKeys];
    if ((NSUInteger) proposed.row >= self.keys.count)
        return [NSIndexPath indexPathForRow:(NSInteger) self.keys.count - 1 inSection:SectionKeys];
    return proposed;
}

- (void)tableView:(UITableView *)tableView moveRowAtIndexPath:(NSIndexPath *)source toIndexPath:(NSIndexPath *)destination {
    NSDictionary *entry = self.keys[(NSUInteger) source.row];
    [self.keys removeObjectAtIndex:(NSUInteger) source.row];
    [self.keys insertObject:entry atIndex:(NSUInteger) destination.row];
    [self save];
}

- (void)tableView:(UITableView *)tableView commitEditingStyle:(UITableViewCellEditingStyle)editingStyle forRowAtIndexPath:(NSIndexPath *)indexPath {
    if (editingStyle != UITableViewCellEditingStyleDelete)
        return;
    [self.keys removeObjectAtIndex:(NSUInteger) indexPath.row];
    [self save];
    [tableView deleteRowsAtIndexPaths:@[indexPath] withRowAnimation:UITableViewRowAnimationAutomatic];
}

@end
