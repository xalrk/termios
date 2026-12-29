//
//  TerminalView.h
//  iSH
//
//  Created by Theodore Dubois on 11/3/17.
//

#import <UIKit/UIKit.h>
#import "Terminal.h"
#import "TerminalKeys.h"

enum OverrideAppearance {
    OverrideAppearanceNone,
    OverrideAppearanceLight,
    OverrideAppearanceDark,
};

// A view controller holding a terminal view adds its own lines to the
// layout report of termios doctor terminal.
@protocol TerminalLayoutReporting
- (NSArray<NSString *> *)terminalLayoutReportLines;
@end

@interface TerminalView : UIView <UITextInput, WKScriptMessageHandler, UIScrollViewDelegate>

@property IBInspectable (nonatomic) BOOL canBecomeFirstResponder;

@property (nonatomic) CGFloat overrideFontSize;
@property (readonly) CGFloat effectiveFontSize;
@property (nonatomic) enum OverrideAppearance overrideAppearance;

@property (nonatomic) UIKeyboardAppearance keyboardAppearance;

@property (weak) IBOutlet UIInputView *inputAccessoryView;
@property (weak) IBOutlet UIButton *controlKey;
@property (weak) UIButton *altKey;

// Takes the sticky Control and Alt keys of the bar as TerminalMod* flags,
// releasing them unless they are being held down.
- (unsigned)consumeStickyModifiers;
// The grid the web view's terminal will fit into a view of this size, from
// the current font preferences; NO if it cannot be worked out.
+ (BOOL)estimateGridForSize:(CGSize)size scale:(CGFloat)scale fontSize:(CGFloat)fontSize
                    columns:(int *)columns rows:(int *)rows;
// Pastes text as if it came from the clipboard, with the same safeguards
// (bracketed paste, confirmation), without touching the clipboard.
// Text of the key bar, whose keys the user confirmed: inserted as typed,
// without the question insertText: puts before several lines.
- (void)insertConfirmedText:(NSString *)text;
- (void)pasteText:(NSString *)text;
// The find bar for searching the scrollback.
- (void)showFindBar;
- (void)hideFindBar;
- (void)findNext:(BOOL)forward;
// Sends one character with modifiers in the program's keyboard protocol;
// NO if text is not a single character.
- (BOOL)sendCharacter:(NSString *)text modifiers:(unsigned)modifiers;
// Sends the sequence for a key, without applying the sticky keys.
- (void)sendKey:(TerminalKey)key modifiers:(unsigned)modifiers;

@property (nonatomic) Terminal *terminal;
// The terminal moved to another window, which left this view without one.
@property (copy, nullable) void (^terminalTaken)(void);

// Called with YES when a finger starts dragging the terminal and with NO
// when it lifts (or the drag is cancelled).
@property (nonatomic, copy) void (^dragChanged)(BOOL dragging);

// Called as that finger moves, with its place in the window.
@property (nonatomic, copy) void (^dragMoved)(CGPoint location);
// Draws the terminal this much further down than the view ends, so that its
// text is there as the keyboard is dragged off it; 0 ends that. The view
// keeps its size, since the drag scrolls it.
@property (nonatomic) CGFloat extensionBelow;

// Whether a touch began on the terminal itself, not on the find bar or on a
// handle of the selection.
- (BOOL)touchIsOnTerminal:(UITouch *)touch;

@end

// Lets a terminal web view load the fonts imported in the font picker from
// the termios-font scheme (nothing in builds without imported fonts).
void terminal_fonts_configure(WKWebViewConfiguration *configuration);
