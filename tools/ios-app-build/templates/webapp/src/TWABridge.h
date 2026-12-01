// The JavaScript bridge: window.TermiOS.haptic(style) and
// window.TermiOS.share({text, url}). With the launch argument -webapp-test
// it also accepts lines for Documents/launch.txt (used by CI).
#import <WebKit/WebKit.h>

@interface TWABridge : NSObject <WKScriptMessageHandler>
@property (nonatomic, weak) UIViewController *presenter;
@property (nonatomic, assign) BOOL testMode;
+ (NSString *)pageScript;
@end
