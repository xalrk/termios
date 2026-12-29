//
//  UserPreferences.h
//  iSH
//
//  Created by Charlie Melbye on 11/12/18.
//

#import <UIKit/UIKit.h>
#import "Theme.h"

typedef NS_ENUM(NSInteger, CapsLockMapping) {
    __CapsLockMapFirst = 0,
    CapsLockMapNone = 0,
    CapsLockMapControl,
    CapsLockMapEscape,
    __CapsLockMapLast,
};

typedef enum : NSUInteger {
    __OptionMapFirst = 0,
    OptionMapNone = 0,
    OptionMapEsc,
    __OptionMapLast,
} OptionMapping;

typedef NS_ENUM(NSInteger, CursorStyle) {
    __CursorStyleFirst = 0,
    CursorStyleBlock = 0,
    CursorStyleBeam,
    CursorStyleUnderline,
    __CursorStyleLast,
};

typedef NS_ENUM(NSInteger, ColorScheme) {
    __ColorSchemeFirst = 0,
    ColorSchemeMatchSystem = 0,
    ColorSchemeAlwaysLight,
    ColorSchemeAlwaysDark,
    __ColorSchemeLast,
};

NS_ASSUME_NONNULL_BEGIN

extern NSString *const kThemeForegroundColor;
extern NSString *const kThemeBackgroundColor;

@interface UserPreferences : NSObject

@property CapsLockMapping capsLockMapping;
@property OptionMapping optionMapping;
@property BOOL backtickMapEscape;
@property BOOL hideExtraKeysWithExternalKeyboard;
@property BOOL overrideControlSpace;
@property BOOL hideStatusBar;
@property (nonatomic) Theme *theme;
@property (nonatomic) Palette *palette;
@property BOOL shouldDisableDimming;
// Photos that arrive through the share sheet or drag and drop into ~/Inbox:
// converted to JPEG (off by default), and without their location (on by
// default). Not settable from Linux.
@property BOOL convertSharedPhotosToJPEG;
@property BOOL removeLocationFromSharedPhotos;
// Run the Inbox hook (app/InboxHook.h) for each file that arrives in
// ~/Inbox. Off by default; not settable from Linux.
@property BOOL runInboxHook;
@property (null_resettable) NSString *fontFamily;
@property (readonly) NSString *fontFamilyUserFacingName;
@property (readonly) UIFont *approximateFont;
@property NSNumber *fontSize;
@property ColorScheme colorScheme;
// The accent: "monochrome" (the default), "verdigris", "sodium", "cyanotype"
// or "plum". It colours the cursor, the selection, the app's controls, the
// key bar's latched keys and the active session tab; ANSI colours stay the
// theme's. See TerminalColors.h.
@property (nonatomic) NSString *accent;
@property (readonly) UIColor *tintColor;
@property (readonly) CGFloat accentFillAlpha;
@property (readonly) BOOL requestingDarkAppearance;
@property (readonly) UIUserInterfaceStyle userInterfaceStyle API_AVAILABLE(ios(12.0));
@property (readonly) UIKeyboardAppearance keyboardAppearance;
@property CursorStyle cursorStyle;
@property (readonly) NSString *htermCursorShape;
@property BOOL blinkCursor;
@property (readonly) UIStatusBarStyle statusBarStyle;
@property NSArray<NSString *> *launchCommand;
@property NSArray<NSString *> *bootCommand;
@property NSString *hostnameOverride;
// Same as above but returns nil if the user has never set the hostname
@property (readonly) NSString *_hostnameOverride;

+ (instancetype)shared;

- (BOOL)hasChangedLaunchCommand;

+ (NSArray<NSString *> *)accentNames;
+ (NSString *)labelForAccent:(NSString *)accent;
// A dynamic colour: the accent against the light paper or the dark ink.
+ (UIColor *)tintColorForAccent:(NSString *)accent;
- (UIColor *)accentColorOnDarkBackground:(BOOL)dark;
// The brand ink to draw on a fill of the accent colour.
- (UIColor *)inkOnAccentOnDarkBackground:(BOOL)dark;
// cursorColor and selectionColor (with alpha) for the terminal.
- (NSDictionary<NSString *, NSString *> *)terminalColorsForPalette:(Palette *)palette;

@end

extern NSString *const kPreferenceLaunchCommandKey;
extern NSString *const kPreferenceBootCommandKey;
extern NSString *const kHostnameOverrideKey;

NS_ASSUME_NONNULL_END
