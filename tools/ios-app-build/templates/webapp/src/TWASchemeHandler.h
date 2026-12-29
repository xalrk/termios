// Serves the bundled web app (the app's www directory) under app://localhost/.
#import <WebKit/WebKit.h>

@interface TWASchemeHandler : NSObject <WKURLSchemeHandler>
- (instancetype)initWithRoot:(NSString *)root allowedHosts:(NSArray *)hosts;
@end
