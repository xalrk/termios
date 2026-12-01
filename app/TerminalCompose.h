//
//  TerminalCompose.h
//
//  The compose box: a native multi-line text field above the keyboard for
//  writing a long prompt with normal iOS editing (selection, dictation,
//  autocorrect), sent to the program in one go.
//

#import <UIKit/UIKit.h>

NS_ASSUME_NONNULL_BEGIN

@class TerminalComposeView;

@protocol TerminalComposeDelegate <NSObject>
- (void)compose:(TerminalComposeView *)compose sendText:(NSString *)text pressEnter:(BOOL)pressEnter;
- (void)composeShouldClose:(TerminalComposeView *)compose;
@end

@interface TerminalComposeView : UIView

@property (weak, nullable) id<TerminalComposeDelegate> delegate;
@property (readonly) UITextView *textView;

- (void)beginEditing;

// Recent entries, newest first. Kept in a file in the app's container, not
// in the preferences the guest can read.
+ (NSArray<NSString *> *)history;
+ (void)rememberText:(NSString *)text;

@end

NS_ASSUME_NONNULL_END
