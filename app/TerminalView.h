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
// Sends the sequence for a key, without applying the sticky keys.
- (void)sendKey:(TerminalKey)key modifiers:(unsigned)modifiers;

@property (nonatomic) Terminal *terminal;

@end
