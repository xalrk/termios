//
//  Terminal.h
//  iSH
//
//  Created by Theodore Dubois on 10/18/17.
//

#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>

struct tty;

// How the previous run of the app ended, for the line under a restored
// screen, e.g. "iOS closed the app". Whatever records that can set this at
// launch; nil, or a nil result, means unknown.
extern NSString *(^TerminalPreviousRunEndDescription)(void);
#define TERMINAL_PREVIOUS_RUN_END_HOOK 1

// Posted (object: the Terminal) when its title, directory or progress change.
extern NSString *const TerminalDidChangeNotification;
// Posted (object: the Terminal, userInfo: title, body) when a program asks
// for a desktop notification with OSC 9 or OSC 777.
extern NSString *const TerminalNotificationRequestNotification;
// Posted (object: the Terminal) when a program rings the bell.
extern NSString *const TerminalBellNotification;

// Shows a notification from a guest program through the app's notification
// path ("From a Linux program"), if notifications are allowed. Stands in for
// the shared function behind termios notify; connect them at merge.
void TerminalPostGuestNotification(NSString *title, NSString *body);

// Phone features terminal output can reach.
typedef enum {
    TerminalCapabilityClipboardWrite,
    TerminalCapabilityClipboardRead,
    TerminalCapabilityNotify,
} TerminalCapability;
// Whether the app's permission policy lets terminal output use a feature
// now, without ever asking: off, ask-level and safe mode all mean no, and
// rate limits apply. Always YES in builds without the policy broker.
BOOL TerminalOutputMayUse(TerminalCapability capability, NSString *detail);

@interface Terminal : NSObject

+ (Terminal *)terminalWithType:(int)type number:(int)number;
#if !ISH_LINUX
// Returns a strong struct tty and a Terminal that has a weak reference to the same tty
+ (Terminal *)createPseudoTerminal:(struct tty **)tty;
#endif

+ (Terminal *)terminalWithUUID:(NSUUID *)uuid;
// Starts loading a terminal page before any session exists; the first
// Terminal that needs a web view takes it.
+ (void)prewarmWebView;
// Loads every terminal's page again, replaying recent output (developer
// mode switching between the bundled page and one from the guest).
+ (void)reloadTerminalPages;
@property (readonly) NSUUID *uuid;

// Packs the command into argv for do_execve (app/TerminalArgs.h). Returns NO,
// and runs nothing, when it needs more than maxSize bytes.
+ (BOOL)convertCommand:(NSArray<NSString *> *)command toArgs:(char *)argv limitSize:(size_t)maxSize;

// Whether the user typed or pasted anything here. The page's own answers to a
// program do not count.
@property BOOL userTyped;
// Takes what the user types in place of the terminal, once its program is
// gone and only the screen is left.
@property (copy) void (^endedInput)(NSData *input);
- (int)sendOutput:(const void *)buf length:(int)len;
- (void)sendInput:(NSData *)input;
// Gives the guest a window size before the web view can report one, so the
// first program does not start with a 0x0 window. Ignored once a size is set.
- (void)setInitialWindowSizeColumns:(int)columns rows:(int)rows;

// The screen and up to maxLines of scrollback as escape sequences, or nil.
- (void)serializeWithScrollback:(int)maxLines completion:(void (^)(NSString *snapshot))completion;
// The last line of text on screen, for a preview; nil if not loaded.
- (void)lastLineWithCompletion:(void (^)(NSString *line))completion;
// Shows a snapshot from serializeWithScrollback: and a note line under it,
// before any output from the guest.
- (void)restoreSnapshot:(NSString *)snapshot note:(NSString *)note;

- (NSString *)arrow:(char)direction;
// Whether the program turned on application cursor keys (DECCKM)
@property (readonly) BOOL applicationCursor;
// Whether the program handles scrolling itself, because it turned on mouse
// reporting or is on the alternate screen. Use KVO on this
@property (readonly) BOOL applicationScroll;
// Keyboard protocols the program asked for: kitty keyboard flags of the
// active screen and xterm's modifyOtherKeys level
@property (readonly) unsigned kittyKeyboardFlags;
@property (readonly) int modifyOtherKeys;
// Whether the program turned on bracketed paste (DECSET 2004)
@property (readonly) BOOL bracketedPaste;
// From the program: window title (OSC 0/2), current directory (OSC 7),
// progress (OSC 9;4: state 0 none, 1 normal, 2 error, 3 indeterminate,
// 4 paused; value 0-100), and whether the shell marks prompts (OSC 133).
@property (readonly, copy) NSString *title;
@property (readonly, copy) NSString *workingDirectory;
@property (readonly) int progressState;
@property (readonly) int progressValue;
@property (readonly) BOOL hasPromptMarks;
// The last OSC 133 mark: "A" or "B" while the shell waits for a command,
// "C" while one runs, "D" when it finished; nil without marks.
@property (readonly, copy) NSString *shellState;
// When the program last wrote output; nil before any.
@property (readonly) NSDate *lastOutputDate;
// Counts writes to the screen, to tell whether a saved screen is stale.
@property (readonly) NSUInteger outputCount;

// Scrolls to the previous (-1) or next (1) shell prompt.
- (void)jumpToPrompt:(int)direction;
// The last command's output, found with the shell's OSC 133 marks; nil
// without them. Selecting also highlights it.
- (void)lastCommandOutputSelecting:(BOOL)select completion:(void (^)(NSString *output))completion;

// Make this terminal no longer be the singleton terminal with its type and number. Will happen eventually if all references go away, but sometimes you want it to happen now.
- (void)destroy;
// The terminal's foreground process group, or 0 when it has none or is
// gone. Any thread.
- (int)foregroundProcessGroup;

@property (readonly) WKWebView *webView;
// Whether a view shows this terminal. While not, the web view may be
// throttled or frozen by the system, so output never makes the program wait:
// it is kept up to a limit and then dropped from the middle with a note.
@property BOOL onScreen;
@property (nonatomic, copy) NSString *bootstrapStyleJSON;
@property (nonatomic) BOOL enableVoiceOverAnnounce;
// Use KVO on this
@property (readonly) BOOL loaded;

@end

extern struct tty_driver ios_console_driver;
