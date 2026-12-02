//
//  Theme.h
//  iSH
//
//  Created by Saagar Jha on 2/25/22.
//

#import <UIKit/UIKit.h>

NS_ASSUME_NONNULL_BEGIN

@interface Palette : NSObject
@property(readonly) NSString *foregroundColor;
@property(readonly) NSString *backgroundColor;
@property(readonly, nullable) NSString *cursorColor;
@property(readonly, nullable) NSArray<NSString *> *colorPaletteOverrides;

- (instancetype)initWithForegroundColor:(nonnull NSString *)foregroundColor backgroundColor:(nonnull NSString *)backgroundColor cursorColor:(nullable NSString *)cursorColor colorPaletteOverrides:(nullable NSArray<NSString *> *)colorPaletteOverrides;
@end

@interface ThemeAppearance : NSObject
@property(readonly) BOOL lightOverride;
@property(readonly) BOOL darkOverride;
@property(class, readonly) ThemeAppearance *alwaysLight;
@property(class, readonly) ThemeAppearance *alwaysDark;

- (instancetype)initWithLightOverride:(BOOL)lightOverride darkOverride:(BOOL)darkOverride;
@end

@interface Theme : NSObject
@property(class, readonly) NSArray<Theme *> *defaultThemes;
@property(class, readonly) NSArray<Theme *> *userThemes;
// Where user themes are kept: Application Support/themes. Themes that earlier
// versions kept in Documents move there on first use.
@property(class, readonly) NSURL *themesDirectory;

@property(readonly) NSString *name;
@property(readonly) Palette *lightPalette;
@property(readonly) Palette *darkPalette;
@property(readonly, nullable) ThemeAppearance *appearance;

+ (nullable Theme *)themeForName:(NSString *)name includingDefaultThemes:(BOOL)includingDefaultThemes;
- (instancetype)initWithName:(nonnull NSString *)name palette:(nonnull Palette *)palette appearance:(nullable ThemeAppearance *)appearance;
- (instancetype)initWithName:(nonnull NSString *)name lightPalette:(nonnull Palette *)lightPalette darkPalette:(nonnull Palette *)darkPalette appearance:(nullable ThemeAppearance *)appearance;
- (nullable instancetype)initWithName:(NSString *)name data:(NSData *)data;
- (void)duplicateAsUserTheme;
- (BOOL)addUserTheme;
- (void)deleteUserTheme;
- (void)replaceWithUserTheme:(Theme *)theme;
@end

@interface UIColor (iSH)
- (nullable instancetype)ish_initWithHexString:(NSString *)string;
@end

extern NSString *const ThemesUpdatedNotification;
extern NSString *const ThemeUpdatedNotification;

NS_ASSUME_NONNULL_END
