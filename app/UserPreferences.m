//
//  UserPreferences.m
//  iSH
//
//  Created by Charlie Melbye on 11/12/18.
//

#import "UserPreferences.h"
#import "TerminalColors.h"
#import "fs/proc/ish.h"

// IMPORTANT: If you add a constant here and expose it via UserPreferences,
// consider if it also needs to be exposed as a friendly preference and included
// in the KVO list below. (In most circumstances, the answer is "yes".)
static NSString *const kPreferenceCapsLockMappingKey = @"Caps Lock Mapping";
static NSString *const kPreferenceOptionMappingKey = @"Option Mapping";
static NSString *const kPreferenceBacktickEscapeKey = @"Backtick Mapping Escape";
static NSString *const kPreferenceHideExtraKeysWithExternalKeyboardKey = @"Hide Extra Keys With External Keyboard";
static NSString *const kPreferenceOverrideControlSpaceKey = @"Override Control Space";
static NSString *const kPreferenceFontFamilyKey = @"Font Family";
static NSString *const kPreferenceFontSizeKey = @"Font Size";
static NSString *const kPreferenceThemeKey = @"ModernTheme";
// Set once a theme is picked in Settings or written by a guest program.
static NSString *const kPreferenceThemeChosenKey = @"Theme Chosen";
static NSString *const kPreferenceAccentKey = @"Accent";
static NSString *const kPreferenceDisableDimmingKey = @"Disable Dimming";
static NSString *const kPreferenceConvertSharedPhotosKey = @"Convert Shared Photos";
static NSString *const kPreferenceRemoveSharedPhotoLocationKey = @"Remove Shared Photo Location";
static NSString *const kPreferenceRunInboxHookKey = @"Run Inbox Hook";
NSString *const kPreferenceLaunchCommandKey = @"Init Command";
NSString *const kPreferenceBootCommandKey = @"Boot Command";
static NSString *const kPreferenceCursorStyleKey = @"Cursor Style";
static NSString *const kPreferenceBlinkCursorKey = @"Blink Cursor";
NSString *const kPreferenceHideStatusBarKey = @"Status Bar";
static NSString *const kPreferenceColorSchemeKey = @"Color Scheme";
// This key has a different naming scheme because it's used in UI tests as a
// CLI argument.
NSString *const kHostnameOverrideKey = @"hostnameOverride";

NSDictionary<NSString *, NSString *> *friendlyPreferenceMapping;
NSDictionary<NSString *, NSString *> *friendlyPreferenceReverseMapping;
NSDictionary<NSString *, NSString *> *kvoProperties;

static NSString *const kSystemMonospacedFontName = @"ui-monospace";
static NSString *const kFiraTerminalFontFamilyName = @"FiraCode Nerd Font Mono";
static NSString *const kJetBrainsTerminalFontFamilyName = @"JetBrainsMono Nerd Font Mono";
static NSString *const kLegacyGhosttyWebTerminalFontFamilyName = @"\"FiraCode Nerd Font Mono\", Menlo, Monaco, \"Courier New\", monospace";
static NSString *const kLegacyWebtermTerminalFontFamilyName = @"ui-monospace, \"SFMono-Regular\", \"FiraCode Nerd Font\", \"FiraMono Nerd Font\", \"FiraCode Nerd Font Mono\", \"Fira Code\", \"Roboto Mono\", Menlo, Monaco, Consolas, \"Liberation Mono\", \"DejaVu Sans Mono\", \"Courier New\", monospace";
static NSString *const kWebtermTerminalFontFamilyName = @"\"JetBrainsMono Nerd Font Mono\", \"FiraCode Nerd Font Mono\", ui-monospace, \"SFMono-Regular\", Menlo, Monaco, monospace";

@interface UserPreferences () {
    BOOL _hostnameIsOverridden;
}
- (void)updateTheme;
@end

char **get_all_defaults_keys_impl(void) {
    NSArray<NSString *> *preferenceKeys = NSUserDefaults.standardUserDefaults.dictionaryRepresentation.allKeys;
    char **entries = malloc((preferenceKeys.count + 1) * sizeof(*entries));
    for (NSUInteger i = 0; i < preferenceKeys.count; ++i)
        entries[i] = strdup(preferenceKeys[i].UTF8String);
    entries[preferenceKeys.count] = NULL;
    return entries;
}

char *get_friendly_name_impl(const char *name) {
    const char *friendly_name = friendlyPreferenceReverseMapping[[NSString stringWithUTF8String:name]].UTF8String;
    if (friendly_name == NULL)
        return NULL;
    return strdup(friendly_name);
}

char *get_underlying_name_impl(const char *name) {
    // The callers take NULL for a name that is no setting; strdup does not.
    NSString *key = [NSString stringWithUTF8String:name];
    const char *underlying = key != nil ? friendlyPreferenceMapping[key].UTF8String : NULL;
    return underlying != NULL ? strdup(underlying) : NULL;
}

bool get_user_default_impl(const char *name, char **buffer, size_t *size) {
    id value = [NSUserDefaults.standardUserDefaults objectForKey:[NSString stringWithUTF8String:name]];
    // Since we are writing with fragments, wrap the object in an array to have
    // a top-level object to check.
    if (!value || ![NSJSONSerialization isValidJSONObject:@[value]]) {
        return false;
    }
    NSError *error;
    NSJSONWritingOptions options = NSJSONWritingFragmentsAllowed | NSJSONWritingSortedKeys | NSJSONWritingPrettyPrinted;
    if (@available(iOS 13.0, *)) {
        options |= NSJSONWritingWithoutEscapingSlashes;
    }
    NSData *data = [NSJSONSerialization dataWithJSONObject:value options:options error:&error];
    if (error) {
        return false;
    }
    *buffer = malloc(data.length + 1);
    memcpy(*buffer, data.bytes, data.length);
    (*buffer)[data.length] = '\n';
    *size = data.length + 1;
    return true;
}

bool set_user_default_impl(const char *name, char *buffer, size_t size) {
    NSString *key = [NSString stringWithUTF8String:name];
    NSData *data = [NSData dataWithBytesNoCopy:buffer length:size freeWhenDone:NO];
    NSError *error;
    id value = [NSJSONSerialization JSONObjectWithData:data options:NSJSONReadingFragmentsAllowed error:&error];
    if (error) {
        return false;
    }
    NSString *property = kvoProperties[key];
    if (property) {
        if ([UserPreferences.shared validateValue:&value forKey:property error:nil]) {
            [UserPreferences.shared setValue:value forKey:property];
        } else {
            return false;
        }
    } else {
        // JSON null is not a property list; NSUserDefaults would raise.
        if (![NSPropertyListSerialization propertyList:value isValidForFormat:NSPropertyListBinaryFormat_v1_0])
            return false;
        [NSUserDefaults.standardUserDefaults setValue:value forKey:key];
    }
    return true;
}

bool remove_user_default_impl(const char *name) {
    NSString *key = [NSString stringWithUTF8String:name];
    NSString *property = kvoProperties[key];
    if (property) {
        [UserPreferences.shared willChangeValueForKey:property];
    }
    [NSUserDefaults.standardUserDefaults removeObjectForKey:key];
    if (property) {
        [UserPreferences.shared didChangeValueForKey:property];
    }
    
    // This particular property needs special handling to stay up-to-date
    if ([property isEqualToString:@"userTheme"]) {
        [UserPreferences.shared updateTheme];
    }
    return true;
}

// Guest programs may change appearance and the key bar layout (key_bar, which
// is validated when loaded) through /proc/ish/defaults. The boot
// and launch commands, the hostname, the status bar (which carries the
// location indicator) and every other key stay read-only for them.
static bool user_default_guest_writable_impl(const char *name) {
    NSString *key = [NSString stringWithUTF8String:name];
    return key != nil && [@[kPreferenceFontFamilyKey, kPreferenceFontSizeKey, kPreferenceThemeKey,
            kPreferenceColorSchemeKey, kPreferenceCursorStyleKey, kPreferenceBlinkCursorKey,
            kPreferenceAccentKey, @"Key Bar"] containsObject:key];
}

// TODO: Move these to Linux
#if ISH_LINUX
char **(*get_all_defaults_keys)(void);
char *(*get_friendly_name)(const char *name);
char *(*get_underlying_name)(const char *name);
bool (*get_user_default)(const char *name, char **buffer, size_t *size);
bool (*set_user_default)(const char *name, char *buffer, size_t size);
bool (*remove_user_default)(const char *name);
bool (*user_default_guest_writable)(const char *name);
#endif

@implementation UserPreferences {
    NSUserDefaults *_defaults;
}

+ (instancetype)shared {
    static UserPreferences *shared = nil;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        shared = [[self alloc] init];
    });
    return shared;
}

- (instancetype)init {
    self = [super init];
    self->_hostnameIsOverridden = !![NSUserDefaults.standardUserDefaults stringForKey:kHostnameOverrideKey];
    if (self) {
        _defaults = [NSUserDefaults standardUserDefaults];
        [_defaults registerDefaults:@{
            kPreferenceFontSizeKey: @(12),
            kPreferenceCapsLockMappingKey: @(CapsLockMapControl),
            kPreferenceOptionMappingKey: @(OptionMapNone),
            kPreferenceBacktickEscapeKey: @(NO),
            kPreferenceHideExtraKeysWithExternalKeyboardKey: @(NO),
            kPreferenceOverrideControlSpaceKey: @(NO),
            kPreferenceDisableDimmingKey: @(NO),
            kPreferenceConvertSharedPhotosKey: @(NO),
            kPreferenceRemoveSharedPhotoLocationKey: @(YES),
            kPreferenceRunInboxHookKey: @(NO),
            kPreferenceLaunchCommandKey: @[@"/bin/login", @"-f", @"root"],
            kPreferenceBootCommandKey: @[@"/sbin/init"],
            kPreferenceBlinkCursorKey: @(NO),
            kPreferenceCursorStyleKey: @(CursorStyleBlock),
            kPreferenceHideStatusBarKey: @(NO),
            kPreferenceColorSchemeKey: @(ColorSchemeMatchSystem),
            kPreferenceThemeKey: @TERMINAL_THEME_DEFAULT,
            kPreferenceAccentKey: @(terminal_accents[TERMINAL_ACCENT_DEFAULT].name),
            kHostnameOverrideKey: UIDevice.currentDevice.name,
        }];
        [_defaults registerDefaults:@{
            kPreferenceFontFamilyKey: kWebtermTerminalFontFamilyName,
        }];
        get_all_defaults_keys = get_all_defaults_keys_impl;
        get_friendly_name = get_friendly_name_impl;
        get_underlying_name = get_underlying_name_impl;
        get_user_default = get_user_default_impl;
        set_user_default = set_user_default_impl;
        remove_user_default = remove_user_default_impl;
        user_default_guest_writable = user_default_guest_writable_impl;
        friendlyPreferenceMapping = @{
            @"caps_lock_mapping": kPreferenceCapsLockMappingKey,
            @"option_mapping": kPreferenceOptionMappingKey,
            @"backtick_mapping_escape": kPreferenceBacktickEscapeKey,
            @"hide_extra_keys_with_external_keyboard": kPreferenceHideExtraKeysWithExternalKeyboardKey,
            @"override_control_space": kPreferenceOverrideControlSpaceKey,
            @"font_family": kPreferenceFontFamilyKey,
            @"font_size": kPreferenceFontSizeKey,
            @"disable_dimming": kPreferenceDisableDimmingKey,
            @"launch_command": kPreferenceLaunchCommandKey,
            @"boot_command": kPreferenceBootCommandKey,
            @"cursor_style": kPreferenceCursorStyleKey,
            @"blink_cursor": kPreferenceBlinkCursorKey,
            @"hide_status_bar": kPreferenceHideStatusBarKey,
            @"color_scheme": kPreferenceColorSchemeKey,
            @"theme": kPreferenceThemeKey,
            @"accent": kPreferenceAccentKey,
            @"hostname_override": kHostnameOverrideKey,
            @"key_bar": @"Key Bar",
        };
        NSMutableDictionary <NSString *, NSString *> *reverseMapping = [NSMutableDictionary new];
        for (NSString *key in friendlyPreferenceMapping) {
            reverseMapping[friendlyPreferenceMapping[key]] = key;
        }
        friendlyPreferenceReverseMapping = reverseMapping;
        // Helps a bit with compile-time safety and autocompletion
#define property(x) NSStringFromSelector(@selector(x))
        kvoProperties = @{
            kPreferenceCapsLockMappingKey: property(capsLockMapping),
            kPreferenceOptionMappingKey: property(optionMapping),
            kPreferenceBacktickEscapeKey: property(backtickMapEscape),
            kPreferenceHideExtraKeysWithExternalKeyboardKey: property(hideExtraKeysWithExternalKeyboard),
            kPreferenceOverrideControlSpaceKey: property(overrideControlSpace),
            kPreferenceFontFamilyKey: property(fontFamily),
            kPreferenceFontSizeKey: property(fontSize),
            kPreferenceDisableDimmingKey: property(shouldDisableDimming),
            kPreferenceLaunchCommandKey: property(launchCommand),
            kPreferenceBootCommandKey: property(bootCommand),
            kPreferenceCursorStyleKey: property(cursorStyle),
            kPreferenceBlinkCursorKey: property(blinkCursor),
            kPreferenceHideStatusBarKey: property(hideStatusBar),
            kPreferenceColorSchemeKey: property(colorScheme),
            kPreferenceAccentKey: property(accent),
            // This one is a little bit special, so it needs extra handling.
            // The backing property for this is intentionally underscored.
            kPreferenceThemeKey: @"userTheme",
        };
#undef property
        
        [self migrateTheme];
        [self updateTheme];
        
        [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(updateTheme:) name:ThemesUpdatedNotification object:nil];
        [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(updateTheme:) name:ThemeUpdatedNotification object:nil];
    }
    return self;
}

// MARK: - Preference properties

// MARK: capsLockMapping
- (CapsLockMapping)capsLockMapping {
    return [_defaults integerForKey:kPreferenceCapsLockMappingKey];
}

- (void)setCapsLockMapping:(CapsLockMapping)capsLockMapping {
    [_defaults setInteger:capsLockMapping forKey:kPreferenceCapsLockMappingKey];
}

- (BOOL)validateCapsLockMapping:(id *)value error:(NSError **)error {
    if (![*value isKindOfClass:NSNumber.class]) {
        return NO;
    }
    int _value = [(NSNumber *)(*value) intValue];
    return _value >= __CapsLockMapFirst && _value < __CapsLockMapLast;
}

// MARK: optionMapping
- (OptionMapping)optionMapping {
    return [_defaults integerForKey:kPreferenceOptionMappingKey];
}

- (void)setOptionMapping:(OptionMapping)optionMapping {
    [_defaults setInteger:optionMapping forKey:kPreferenceOptionMappingKey];
}

- (BOOL)validateOptionMapping:(id *)value error:(NSError **)error {
    if (![*value isKindOfClass:NSNumber.class]) {
        return NO;
    }
    int _value = [(NSNumber *)(*value) intValue];
    return _value >= __OptionMapFirst && _value < __OptionMapLast;
}

// MARK: backtickMapEscape
- (BOOL)backtickMapEscape {
    return [_defaults boolForKey:kPreferenceBacktickEscapeKey];
}

- (void)setBacktickMapEscape:(BOOL)backtickMapEscape {
    [_defaults setBool:backtickMapEscape forKey:kPreferenceBacktickEscapeKey];
}

- (BOOL)validateBacktickMapEscape:(id *)value error:(NSError **)error {
    return [*value isKindOfClass:NSNumber.class];
}

// MARK: hideExtraKeysWithExternalKeyboard
- (BOOL)hideExtraKeysWithExternalKeyboard {
    return [_defaults boolForKey:kPreferenceHideExtraKeysWithExternalKeyboardKey];
}

- (void)setHideExtraKeysWithExternalKeyboard:(BOOL)hideExtraKeysWithExternalKeyboard {
    [_defaults setBool:hideExtraKeysWithExternalKeyboard forKey:kPreferenceHideExtraKeysWithExternalKeyboardKey];
}

- (BOOL)validateHideExtraKeysWithExternalKeyboard:(id *)value error:(NSError **)error {
    return [*value isKindOfClass:NSNumber.class];
}

// MARK: overrideControlSpace
- (BOOL)overrideControlSpace {
    return [_defaults boolForKey:kPreferenceOverrideControlSpaceKey];
}

- (void)setOverrideControlSpace:(BOOL)overrideControlSpace {
    [_defaults setBool:overrideControlSpace forKey:kPreferenceOverrideControlSpaceKey];
}

- (BOOL)validateOverrideControlSpace:(id *)value error:(NSError **)error {
    return [*value isKindOfClass:NSNumber.class];
}

// MARK: fontSize
// Guest programs can write some preferences through /proc/ish/defaults, so
// values are range-checked when read: a bad one must not break the terminal.
- (NSNumber *)fontSize {
    id value = [_defaults objectForKey:kPreferenceFontSizeKey];
    double size = [value isKindOfClass:NSNumber.class] ? [value doubleValue] : 12;
    if (!isfinite(size))
        size = 12;
    return @(MIN(72, MAX(6, size)));
}

- (void)setFontSize:(NSNumber *)fontSize {
    [_defaults setObject:fontSize forKey:kPreferenceFontSizeKey];
}

// Validation runs for values written through /proc/ish/defaults; the
// settings screen sets the properties directly (its stepper runs 1 to 72).
- (BOOL)validateFontSize:(id *)value error:(NSError **)error {
    return [*value isKindOfClass:NSNumber.class] && [*value doubleValue] >= 6 && [*value doubleValue] <= 72;
}

// MARK: fontFamily
- (NSString *)fontFamily {
    NSString *fontFamily = [_defaults objectForKey:kPreferenceFontFamilyKey];
    if (![fontFamily isKindOfClass:NSString.class] || fontFamily.length == 0 || fontFamily.length > 300 ||
        [fontFamily rangeOfCharacterFromSet:NSCharacterSet.controlCharacterSet].location != NSNotFound)
        return kWebtermTerminalFontFamilyName;
    if ([fontFamily isEqualToString:kLegacyGhosttyWebTerminalFontFamilyName] ||
        [fontFamily isEqualToString:kLegacyWebtermTerminalFontFamilyName]) {
        fontFamily = kWebtermTerminalFontFamilyName;
        [_defaults setObject:fontFamily forKey:kPreferenceFontFamilyKey];
    } else if ([fontFamily isEqualToString:@"FiraCode Nerd Font"] ||
               [fontFamily isEqualToString:@"FiraMono Nerd Font"]) {
        fontFamily = kFiraTerminalFontFamilyName;
        [_defaults setObject:fontFamily forKey:kPreferenceFontFamilyKey];
    }
    return fontFamily;
}

- (void)setFontFamily:(NSString *)fontFamily {
    if (fontFamily) {
        [_defaults setObject:fontFamily forKey:kPreferenceFontFamilyKey];
    } else {
        [_defaults removeObjectForKey:kPreferenceFontFamilyKey];
    }
}

- (BOOL)validateFontFamily:(id *)value error:(NSError **)error {
    return [*value isKindOfClass:NSString.class] && [*value length] <= 512;
}

- (NSString *)fontFamilyUserFacingName {
    if ([self.fontFamily isEqualToString:kWebtermTerminalFontFamilyName]) {
        return @"Webterm Default";
    }
    if ([self.fontFamily isEqualToString:kJetBrainsTerminalFontFamilyName]) {
        return @"JetBrains Mono Nerd Font";
    }
    if ([self.fontFamily isEqualToString:kFiraTerminalFontFamilyName]) {
        return @"FiraCode Nerd Font Mono";
    }
    if ([self.fontFamily isEqualToString:kSystemMonospacedFontName]) {
        return @"System Monospace";
    }
    // A font imported in the font picker (ImportedFonts.h): its family.
    NSString *importedSuffix = @"\", ui-monospace, monospace";
    if ([self.fontFamily hasPrefix:@"\""] && [self.fontFamily hasSuffix:importedSuffix] &&
        self.fontFamily.length > importedSuffix.length + 1) {
        return [self.fontFamily substringWithRange:NSMakeRange(1, self.fontFamily.length - importedSuffix.length - 1)];
    }
    return self.fontFamily;
}

- (UIFont *)approximateFont {
    if ([self.fontFamily isEqualToString:kWebtermTerminalFontFamilyName] ||
        [self.fontFamily isEqualToString:kJetBrainsTerminalFontFamilyName]) {
        UIFont *font = [UIFont fontWithName:@"JetBrainsMonoNFM-Regular" size:self.fontSize.doubleValue];
        if (font) {
            return font;
        }
    }
    if ([self.fontFamily isEqualToString:kFiraTerminalFontFamilyName]) {
        UIFont *font = [UIFont fontWithName:kFiraTerminalFontFamilyName size:self.fontSize.doubleValue];
        if (font) {
            return font;
        }
    }
    if (@available(iOS 13.4, *)) {
        if ([self.fontFamily isEqualToString:kSystemMonospacedFontName]) {
            return [UIFont monospacedSystemFontOfSize:self.fontSize.doubleValue weight:UIFontWeightRegular];
        }
    }
    UIFont *font = [UIFont fontWithName:self.fontFamily size:self.fontSize.doubleValue];
    if (font) {
        return font;
    }
    UIFontDescriptor *descriptor = [UIFontDescriptor fontDescriptorWithFontAttributes:@{UIFontDescriptorFamilyAttribute: self.fontFamily}];
    font = [UIFont fontWithDescriptor:descriptor size:self.fontSize.doubleValue];
    return font ? font : [UIFont fontWithName:@"Menlo" size:self.fontSize.doubleValue];
}

// MARK: theme
// Setting the theme is a choice: from Settings, or from a guest program
// through _setUserTheme:.
- (void)setTheme:(Theme *)theme {
    _theme = theme;
    [_defaults setObject:theme.name forKey:kPreferenceThemeKey];
    [_defaults setBool:YES forKey:kPreferenceThemeChosenKey];
}

// Earlier versions stored the theme name at every launch, so an install that
// never picked a theme has "xterm", the old default, stored. That moves to
// the Termios theme; any other stored theme was picked and stays. (Someone
// who picked xterm itself picks it again once.)
- (void)migrateTheme {
    if ([_defaults boolForKey:kPreferenceThemeChosenKey])
        return;
    id stored = [_defaults objectForKey:kPreferenceThemeKey];
    if (![stored isKindOfClass:NSString.class] || [stored isEqualToString:@TERMINAL_THEME_DEFAULT])
        return;
    if (strcmp(terminal_theme_effective_name([stored UTF8String], false), TERMINAL_THEME_DEFAULT) == 0)
        [_defaults removeObjectForKey:kPreferenceThemeKey];
    else
        [_defaults setBool:YES forKey:kPreferenceThemeChosenKey];
}

// These are provided because user theme validation is done with strings
- (NSString *)_userTheme {
    return self.theme.name;
}

- (void)_setUserTheme:(NSString *)userTheme {
    Theme *theme;
    if ((theme = [Theme themeForName:userTheme includingDefaultThemes:YES])) {
        self.theme = theme;
    } else {
        self.theme = Theme.defaultThemes.firstObject;
    }
}

// A guest program may name only a theme that exists.
- (BOOL)validateUserTheme:(id *)value error:(NSError **)error {
    return [*value isKindOfClass:NSString.class] && [Theme themeForName:*value includingDefaultThemes:YES] != nil;
}

- (void)updateTheme:(NSNotification *)notification {
    if (notification.object) {
        [_defaults setValue:notification.object forKey:kPreferenceThemeKey];
    }
    [self updateTheme];
}

// Loads the stored theme without recording it as a choice.
- (void)updateTheme {
    id stored = [_defaults objectForKey:kPreferenceThemeKey];
    const char *name = terminal_theme_effective_name([stored isKindOfClass:NSString.class] ? [stored UTF8String] : NULL,
                                                     [_defaults boolForKey:kPreferenceThemeChosenKey]);
    Theme *theme = [Theme themeForName:@(name) includingDefaultThemes:YES] ?: Theme.defaultThemes.firstObject;
    [self willChangeValueForKey:@"theme"];
    _theme = theme;
    [self didChangeValueForKey:@"theme"];
}

// The palette that matches the interface: the theme's dark palette when the
// appearance is dark.
- (Palette *)palette {
    return self.requestingDarkAppearance ? self.theme.darkPalette : self.theme.lightPalette;
}

// MARK: accent
- (NSString *)accent {
    id value = [_defaults objectForKey:kPreferenceAccentKey];
    if ([value isKindOfClass:NSString.class] && terminal_accent_parse([value UTF8String]) >= 0)
        return value;
    return @(terminal_accents[TERMINAL_ACCENT_DEFAULT].name);
}

- (void)setAccent:(NSString *)accent {
    [_defaults setObject:accent forKey:kPreferenceAccentKey];
}

- (BOOL)validateAccent:(id *)value error:(NSError **)error {
    return [*value isKindOfClass:NSString.class] && terminal_accent_parse([*value UTF8String]) >= 0;
}

+ (NSArray<NSString *> *)accentNames {
    NSMutableArray<NSString *> *names = [NSMutableArray array];
    for (int i = 0; i < TERMINAL_ACCENT_COUNT; i++)
        [names addObject:@(terminal_accents[i].name)];
    return names;
}

+ (NSString *)labelForAccent:(NSString *)accent {
    int index = terminal_accent_parse(accent.UTF8String);
    return @(terminal_accents[index < 0 ? TERMINAL_ACCENT_DEFAULT : index].label);
}

+ (NSString *)accentColor:(NSString *)accent background:(NSString *)background foreground:(NSString *)foreground {
    return @(terminal_accent_color(terminal_accent_parse(accent.UTF8String), background.UTF8String, foreground.UTF8String));
}

// The accent for the app's controls, against the brand inks: dark ink and
// light paper in light mode, light ink on the dark ink in dark mode.
+ (UIColor *)tintColorForAccent:(NSString *)accent {
    return [UIColor colorWithDynamicProvider:^UIColor *(UITraitCollection *traits) {
        BOOL dark = traits.userInterfaceStyle == UIUserInterfaceStyleDark;
        NSString *hex = [self accentColor:accent
                               background:dark ? @TERMINAL_INK_DARK : @TERMINAL_PAPER_LIGHT
                               foreground:dark ? @TERMINAL_INK_LIGHT : @TERMINAL_INK_DARK];
        return [[UIColor alloc] ish_initWithHexString:hex];
    }];
}

- (UIColor *)tintColor {
    return [self.class tintColorForAccent:self.accent];
}

- (UIColor *)accentColorOnDarkBackground:(BOOL)dark {
    return [[self.class tintColorForAccent:self.accent] resolvedColorWithTraitCollection:
        [UITraitCollection traitCollectionWithUserInterfaceStyle:dark ? UIUserInterfaceStyleDark : UIUserInterfaceStyleLight]];
}

- (UIColor *)inkOnAccentOnDarkBackground:(BOOL)dark {
    NSString *fill = [self.class accentColor:self.accent
                                  background:dark ? @TERMINAL_INK_DARK : @TERMINAL_PAPER_LIGHT
                                  foreground:dark ? @TERMINAL_INK_LIGHT : @TERMINAL_INK_DARK];
    return [[UIColor alloc] ish_initWithHexString:@(terminal_ink_on(fill.UTF8String))];
}

- (CGFloat)accentFillAlpha {
    int index = terminal_accent_parse(self.accent.UTF8String);
    return terminal_accents[index < 0 ? TERMINAL_ACCENT_DEFAULT : index].fill_alpha;
}

// The accent's colours in the terminal: the cursor (unless the theme gives
// one that differs from its foreground) and the translucent selection fill.
// ANSI colours stay the theme's.
- (NSDictionary<NSString *, NSString *> *)terminalColorsForPalette:(Palette *)palette {
    int accent = terminal_accent_parse(self.accent.UTF8String);
    const char *background = palette.backgroundColor.UTF8String;
    const char *foreground = palette.foregroundColor.UTF8String;
    NSString *cursor = palette.cursorColor;
    if (cursor == nil || [cursor caseInsensitiveCompare:palette.foregroundColor] == NSOrderedSame)
        cursor = @(terminal_accent_color(accent, background, foreground));
    char selection[10];
    terminal_selection_color(accent, background, foreground, selection);
    return @{@"cursorColor": cursor, @"selectionColor": @(selection)};
}

// MARK: shouldDisableDimming
- (BOOL)shouldDisableDimming {
    return [_defaults boolForKey:kPreferenceDisableDimmingKey];
}

- (void)setShouldDisableDimming:(BOOL)dim {
    [_defaults setBool:dim forKey:kPreferenceDisableDimmingKey];
}

- (BOOL)validateShouldDisableDimming:(id *)value error:(NSError **)error {
    return [*value isKindOfClass:NSNumber.class];
}

// MARK: Shared photos
- (BOOL)convertSharedPhotosToJPEG {
    return [_defaults boolForKey:kPreferenceConvertSharedPhotosKey];
}

- (void)setConvertSharedPhotosToJPEG:(BOOL)convert {
    [_defaults setBool:convert forKey:kPreferenceConvertSharedPhotosKey];
}

- (BOOL)removeLocationFromSharedPhotos {
    return [_defaults boolForKey:kPreferenceRemoveSharedPhotoLocationKey];
}

- (void)setRemoveLocationFromSharedPhotos:(BOOL)remove {
    [_defaults setBool:remove forKey:kPreferenceRemoveSharedPhotoLocationKey];
}

// MARK: Inbox hook
- (BOOL)runInboxHook {
    return [_defaults boolForKey:kPreferenceRunInboxHookKey];
}

- (void)setRunInboxHook:(BOOL)run {
    [_defaults setBool:run forKey:kPreferenceRunInboxHookKey];
}

// MARK: launchCommand
- (NSArray<NSString *> *)launchCommand {
    return [_defaults stringArrayForKey:kPreferenceLaunchCommandKey];
}

- (void)setLaunchCommand:(NSArray<NSString *> *)launchCommand {
    [_defaults setObject:launchCommand forKey:kPreferenceLaunchCommandKey];
}

- (BOOL)validateLaunchCommand:(id *)value error:(NSError **)error {
    if (![*value isKindOfClass:NSArray.class]) {
        return NO;
    }
    for (id element in (NSArray *)(*value)) {
        if (![element isKindOfClass:NSString.class]) {
            return NO;
        }
    }
    return YES;
}

- (BOOL)hasChangedLaunchCommand {
    NSArray *defaultLaunchCommand = [[[NSUserDefaults alloc] initWithSuiteName:NSRegistrationDomain] stringArrayForKey:kPreferenceLaunchCommandKey];
    return ![self.launchCommand isEqual:defaultLaunchCommand];
}

// MARK: bootCommand
- (NSArray<NSString *> *)bootCommand {
    return [_defaults stringArrayForKey:kPreferenceBootCommandKey];
}

- (void)setBootCommand:(NSArray<NSString *> *)bootCommand {
    [_defaults setObject:bootCommand forKey:kPreferenceBootCommandKey];
}

- (BOOL)validateBootCommand:(id *)value error:(NSError **)error {
    if (![*value isKindOfClass:NSArray.class]) {
        return NO;
    }
    for (id element in (NSArray *)(*value)) {
        if (![element isKindOfClass:NSString.class]) {
            return NO;
        }
    }
    return YES;
}

// MARK: cursorStyle

- (CursorStyle)cursorStyle {
    NSInteger style = [_defaults integerForKey:kPreferenceCursorStyleKey];
    return style >= __CursorStyleFirst && style < __CursorStyleLast ? (CursorStyle) style : CursorStyleBlock;
}

- (void)setCursorStyle:(CursorStyle)cursorStyle {
    [_defaults setInteger:cursorStyle forKey:kPreferenceCursorStyleKey];
}

- (BOOL)validateCursorStyle:(id *)value error:(NSError **)error {
    if (![*value isKindOfClass:NSNumber.class]) {
        return NO;
    }
    int _value = [(NSNumber *)(*value) intValue];
    return _value >= __CursorStyleFirst && _value < __CursorStyleLast;
}

- (NSString *)htermCursorShape {
    switch (self.cursorStyle) {
        case CursorStyleBlock:
            return @"BLOCK";
        case CursorStyleBeam:
            return @"BEAM";
        case CursorStyleUnderline:
            return @"UNDERLINE";
        default:
            NSAssert(NO, @"Invalid cursor style");
            return nil;
    }
}

// MARK: blinkCursor

- (BOOL)blinkCursor {
    return [_defaults boolForKey:kPreferenceBlinkCursorKey];
}

- (void)setBlinkCursor:(BOOL)blinkCursor {
    [_defaults setBool:blinkCursor forKey:kPreferenceBlinkCursorKey];
}

- (BOOL)validateBlinkCursor:(id *)value error:(NSError **)error {
    return [*value isKindOfClass:NSNumber.class];
}

// MARK: hideStatusBar
- (BOOL)hideStatusBar {
    return [_defaults boolForKey:kPreferenceHideStatusBarKey];
}

- (void)setHideStatusBar:(BOOL)showStatusBar {
    [_defaults setBool:showStatusBar forKey:kPreferenceHideStatusBarKey];
}

- (BOOL)validateHideStatusBar:(id *)value error:(NSError **)error {
    return [*value isKindOfClass:NSNumber.class];
}

// MARK: colorScheme
- (ColorScheme)colorScheme {
    NSInteger scheme = [_defaults integerForKey:kPreferenceColorSchemeKey];
    return scheme >= __ColorSchemeFirst && scheme < __ColorSchemeLast ? (ColorScheme) scheme : ColorSchemeMatchSystem;
}

- (void)setColorScheme:(ColorScheme)colorScheme {
    [_defaults setInteger:colorScheme forKey:kPreferenceColorSchemeKey];
}

- (BOOL)validateColorScheme:(id *)value error:(NSError **)error {
    if (![*value isKindOfClass:NSNumber.class]) {
        return NO;
    }
    int _value = [(NSNumber *)(*value) intValue];
    return _value >= __ColorSchemeFirst && _value < __ColorSchemeLast;
}

// MARK: hostnameOverride
- (NSString *)hostnameOverride {
    return [_defaults stringForKey:kHostnameOverrideKey];
}

- (void)setHostnameOverride:(NSString *)hostnameOverride {
    [_defaults setValue:hostnameOverride forKey:kHostnameOverrideKey];
}

- (BOOL)validateHostnameOverride:(id *)value error:(NSError **)error {
    return [*value isKindOfClass:NSString.class];
}

- (NSString *)_hostnameOverride {
    return _hostnameIsOverridden ? self.hostnameOverride : nil;
}

+ (BOOL)systemThemeIsDark {
    if (@available(iOS 12.0, *)) {
        switch (UIScreen.mainScreen.traitCollection.userInterfaceStyle) {
            case UIUserInterfaceStyleLight:
                return NO;
            case UIUserInterfaceStyleDark:
                return YES;
            default:
                break;
        }
    }
    return NO;
}

// The Color Scheme setting picks light or dark (or follows the system), and
// a theme that is always light or always dark overrides it.
- (BOOL)requestingDarkAppearance {
    return terminal_colors_use_dark((int) self.colorScheme, self.class.systemThemeIsDark,
                                    self.theme.appearance.lightOverride, self.theme.appearance.darkOverride);
}

- (UIUserInterfaceStyle)userInterfaceStyle {
    return self.requestingDarkAppearance ? UIUserInterfaceStyleDark : UIUserInterfaceStyleLight;
}

- (UIKeyboardAppearance)keyboardAppearance {
    return self.requestingDarkAppearance ? UIKeyboardAppearanceDark : UIKeyboardAppearanceLight;
}

- (UIStatusBarStyle)statusBarStyle {
    return self.requestingDarkAppearance ? UIStatusBarStyleLightContent : UIStatusBarStyleDefault;
}

@end
