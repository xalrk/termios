//
//  Terminal.h
//  iSH
//
//  Created by Theodore Dubois on 10/18/17.
//

#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>

struct tty;

@interface Terminal : NSObject

+ (Terminal *)terminalWithType:(int)type number:(int)number;
#if !ISH_LINUX
// Returns a strong struct tty and a Terminal that has a weak reference to the same tty
+ (Terminal *)createPseudoTerminal:(struct tty **)tty;
#endif

+ (Terminal *)terminalWithUUID:(NSUUID *)uuid;
@property (readonly) NSUUID *uuid;

+ (void)convertCommand:(NSArray<NSString *> *)command toArgs:(char *)argv limitSize:(size_t)maxSize;

- (int)sendOutput:(const void *)buf length:(int)len;
- (void)sendInput:(NSData *)input;
// Gives the guest a window size before the web view can report one, so the
// first program does not start with a 0x0 window. Ignored once a size is set.
- (void)setInitialWindowSizeColumns:(int)columns rows:(int)rows;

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

// Make this terminal no longer be the singleton terminal with its type and number. Will happen eventually if all references go away, but sometimes you want it to happen now.
- (void)destroy;

@property (readonly) WKWebView *webView;
@property (nonatomic, copy) NSString *bootstrapStyleJSON;
@property (nonatomic) BOOL enableVoiceOverAnnounce;
// Use KVO on this
@property (readonly) BOOL loaded;

@end

extern struct tty_driver ios_console_driver;
