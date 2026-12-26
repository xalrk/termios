//
//  TerminalKeyBar.h
//
//  The user-editable keys in the scrolling part of the terminal's key bar.
//  Each key is {"label": "...", "sends": "<spec>"} (see TerminalKeySpec.h).
//  The list is stored in the app's preferences under "Key Bar", which the
//  guest can read and write as JSON at /proc/ish/defaults/key_bar.
//

#import <UIKit/UIKit.h>

NS_ASSUME_NONNULL_BEGIN

extern NSString *const TerminalKeyBarDefaultsKey;

@interface TerminalKeyBar : NSObject

// The stored keys with invalid entries left out, or the default preset.
+ (NSArray<NSDictionary<NSString *, NSString *> *> *)keys;
+ (void)setKeys:(NSArray<NSDictionary<NSString *, NSString *> *> *)keys;
// A layout a guest program wrote that the user has not accepted yet, or nil.
+ (nullable NSArray<NSDictionary<NSString *, NSString *> *> *)pendingGuestKeys;
+ (void)acceptGuestKeys:(BOOL)accept;

+ (NSArray<NSString *> *)presetNames;
+ (NSArray<NSDictionary<NSString *, NSString *> *> *)presetNamed:(NSString *)name;

// What VoiceOver says for a key: its meaning from the spec ("Shift Tab",
// "Control C", "Previous Prompt") rather than a symbol on its label.
+ (NSString *)accessibilityLabelForLabel:(NSString *)label sends:(NSString *)sends;

// Whether a label and spec make a valid key.
+ (BOOL)isValidLabel:(nullable NSString *)label sends:(nullable NSString *)sends;

@end

// Settings screen that edits the key list.
@interface TerminalKeyBarViewController : UITableViewController
@end

// Preference keys of the terminal settings screen.
extern NSString *const TerminalKeepProgramsKey;        // BOOL, default YES
extern NSString *const TerminalRestoreScreensKey;      // BOOL, default NO
extern NSString *const TerminalAllowClipboardReadsKey; // BOOL, default NO
extern NSString *const TerminalWebGLRendererKey;       // BOOL, default NO
extern NSString *const TerminalInlineImagesKey;        // BOOL, default NO
extern NSString *const TerminalWrapAtWordsKey;         // BOOL, default YES
extern NSString *const TerminalBellNotificationsKey;   // BOOL, default NO
extern NSString *const TerminalBellHapticKey;          // BOOL, default NO
extern NSString *const TerminalConfirmPasteKey;        // BOOL, default YES
extern NSString *const TerminalPreloadPageKey;         // BOOL, default NO
extern NSString *const TerminalFullScreenKey;          // BOOL, default NO
// The widget build only (docs/WIDGETS.md).
extern NSString *const TerminalWidgetTextKey;          // BOOL, default NO
extern NSString *const TerminalLiveActivityKey;        // BOOL, default NO

// Settings > Terminal: the key bar and the terminal's own switches.
@interface TerminalSettingsViewController : UITableViewController
@end

NS_ASSUME_NONNULL_END
