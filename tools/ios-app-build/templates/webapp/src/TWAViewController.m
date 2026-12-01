// Full-screen WKWebView showing the bundled web app. Navigation stays on the
// app's own content (app://) and on hosts allowed at build time; other links
// open in the system browser.
#import "TWAViewController.h"
#import "TWABridge.h"
#import "TWASchemeHandler.h"

@implementation TWAViewController {
    WKWebView *_webView;
    NSArray *_allowedHosts;
    TWABridge *_bridge;
}

- (void)loadView {
    NSBundle *bundle = [NSBundle mainBundle];
    NSArray *hosts = [bundle objectForInfoDictionaryKey:@"TermiOSWebAppAllowedHosts"];
    _allowedHosts = [hosts isKindOfClass:[NSArray class]] ? hosts : @[];
    BOOL edgeToEdge = [[bundle objectForInfoDictionaryKey:@"TermiOSWebAppEdgeToEdge"] boolValue];
    NSString *root = [[bundle resourcePath] stringByAppendingPathComponent:@"www"];

    _bridge = [[TWABridge alloc] init];
    _bridge.presenter = self;
    _bridge.testMode = [[[NSProcessInfo processInfo] arguments] containsObject:@"-webapp-test"];

    WKWebViewConfiguration *configuration = [[WKWebViewConfiguration alloc] init];
    [configuration setURLSchemeHandler:[[TWASchemeHandler alloc] initWithRoot:root allowedHosts:_allowedHosts]
                          forURLScheme:@"app"];
    [configuration setAllowsInlineMediaPlayback:YES];
    WKUserContentController *content = [configuration userContentController];
    [content addUserScript:[[WKUserScript alloc] initWithSource:[TWABridge pageScript]
                                                  injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                               forMainFrameOnly:YES]];
    [content addScriptMessageHandler:_bridge name:@"termios"];
    if (_bridge.testMode)
        [content addScriptMessageHandler:_bridge name:@"test"];

    UIView *root_view = [[UIView alloc] initWithFrame:[[UIScreen mainScreen] bounds]];
    [root_view setBackgroundColor:[UIColor systemBackgroundColor]];
    _webView = [[WKWebView alloc] initWithFrame:[root_view bounds] configuration:configuration];
    [_webView setNavigationDelegate:self];
    [_webView setUIDelegate:self];
    [_webView setOpaque:NO];
    [_webView setBackgroundColor:[UIColor clearColor]];
    [_webView setTranslatesAutoresizingMaskIntoConstraints:NO];
    [root_view addSubview:_webView];

    // By default the page stays inside the safe area. With EDGE_TO_EDGE=1 it
    // fills the screen and handles the insets with CSS env(safe-area-inset-*).
    UILayoutGuide *safe = [root_view safeAreaLayoutGuide];
    if (edgeToEdge) {
        [[_webView scrollView] setContentInsetAdjustmentBehavior:UIScrollViewContentInsetAdjustmentNever];
        [NSLayoutConstraint activateConstraints:@[
            [[_webView topAnchor] constraintEqualToAnchor:[root_view topAnchor]],
            [[_webView bottomAnchor] constraintEqualToAnchor:[root_view bottomAnchor]],
            [[_webView leadingAnchor] constraintEqualToAnchor:[root_view leadingAnchor]],
            [[_webView trailingAnchor] constraintEqualToAnchor:[root_view trailingAnchor]],
        ]];
    } else {
        [NSLayoutConstraint activateConstraints:@[
            [[_webView topAnchor] constraintEqualToAnchor:[safe topAnchor]],
            [[_webView bottomAnchor] constraintEqualToAnchor:[safe bottomAnchor]],
            [[_webView leadingAnchor] constraintEqualToAnchor:[safe leadingAnchor]],
            [[_webView trailingAnchor] constraintEqualToAnchor:[safe trailingAnchor]],
        ]];
    }
    [self setView:root_view];
    [_webView loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:@"app://localhost/"]]];
}

- (BOOL)isOwnContent:(NSURL *)url {
    NSString *scheme = [[url scheme] lowercaseString];
    if ([scheme isEqualToString:@"app"] || [scheme isEqualToString:@"about"] || [scheme isEqualToString:@"data"] ||
        [scheme isEqualToString:@"blob"])
        return YES;
    return [scheme isEqualToString:@"https"] && [_allowedHosts containsObject:[[url host] lowercaseString]];
}

- (void)openOutside:(NSURL *)url {
    NSString *scheme = [[url scheme] lowercaseString];
    if ([scheme isEqualToString:@"https"] || [scheme isEqualToString:@"http"] || [scheme isEqualToString:@"mailto"] ||
        [scheme isEqualToString:@"tel"])
        [[UIApplication sharedApplication] openURL:url options:@{} completionHandler:nil];
}

- (void)webView:(WKWebView *)webView
    decidePolicyForNavigationAction:(WKNavigationAction *)action
                    decisionHandler:(void (^)(WKNavigationActionPolicy))decisionHandler {
    NSURL *url = [[action request] URL];
    if ([self isOwnContent:url]) {
        decisionHandler(WKNavigationActionPolicyAllow);
        return;
    }
    WKFrameInfo *frame = [action targetFrame];
    if (!frame || [frame isMainFrame])
        [self openOutside:url];
    decisionHandler(WKNavigationActionPolicyCancel);
}

- (WKWebView *)webView:(WKWebView *)webView
    createWebViewWithConfiguration:(WKWebViewConfiguration *)configuration
               forNavigationAction:(WKNavigationAction *)action
                    windowFeatures:(WKWindowFeatures *)features {
    // window.open and target="_blank": own content loads in place, the rest
    // opens in the system browser.
    NSURL *url = [[action request] URL];
    if ([self isOwnContent:url])
        [webView loadRequest:[action request]];
    else
        [self openOutside:url];
    return nil;
}

- (void)webView:(WKWebView *)webView
    runJavaScriptAlertPanelWithMessage:(NSString *)message
                      initiatedByFrame:(WKFrameInfo *)frame
                     completionHandler:(void (^)(void))completion {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:nil
                                                                   message:message
                                                            preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"OK"
                                              style:UIAlertActionStyleDefault
                                            handler:^(UIAlertAction *action) {
                                                completion();
                                            }]];
    [self presentViewController:alert animated:YES completion:nil];
}

- (void)webView:(WKWebView *)webView
    runJavaScriptConfirmPanelWithMessage:(NSString *)message
                        initiatedByFrame:(WKFrameInfo *)frame
                       completionHandler:(void (^)(BOOL))completion {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:nil
                                                                   message:message
                                                            preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"Cancel"
                                              style:UIAlertActionStyleCancel
                                            handler:^(UIAlertAction *action) {
                                                completion(NO);
                                            }]];
    [alert addAction:[UIAlertAction actionWithTitle:@"OK"
                                              style:UIAlertActionStyleDefault
                                            handler:^(UIAlertAction *action) {
                                                completion(YES);
                                            }]];
    [self presentViewController:alert animated:YES completion:nil];
}

@end
