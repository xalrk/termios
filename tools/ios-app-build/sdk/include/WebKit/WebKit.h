/*
 * ios-app-build mini-SDK: hand-written declarations for the part of WebKit
 * (WKWebView) used by the web-app wrapper. Written from public API names and
 * signatures; no text from Apple's SDK. See minisdk/types.h.
 */
#ifndef MINISDK_WEBKIT_H
#define MINISDK_WEBKIT_H

#import <UIKit/UIKit.h>

typedef NSInteger WKNavigationActionPolicy;
enum { WKNavigationActionPolicyCancel = 0, WKNavigationActionPolicyAllow = 1 };

typedef NSInteger WKNavigationType;
enum { WKNavigationTypeLinkActivated = 0, WKNavigationTypeOther = -1 };

typedef NSInteger WKUserScriptInjectionTime;
enum { WKUserScriptInjectionTimeAtDocumentStart = 0, WKUserScriptInjectionTimeAtDocumentEnd = 1 };

@class WKWebView, WKWebViewConfiguration, WKUserContentController;

MINISDK_CLASS(WebKit, 8.0)
@interface WKFrameInfo : NSObject
- (BOOL)isMainFrame;
@end

MINISDK_CLASS(WebKit, 8.0)
@interface WKNavigationAction : NSObject
- (NSURLRequest *)request;
- (WKFrameInfo *)targetFrame;
- (WKNavigationType)navigationType;
@end

MINISDK_CLASS(WebKit, 8.0)
@interface WKNavigation : NSObject
@end

MINISDK_CLASS(WebKit, 8.0)
@interface WKWindowFeatures : NSObject
@end

MINISDK_CLASS(WebKit, 8.0)
@interface WKScriptMessage : NSObject
- (id)body;
- (NSString *)name;
@end

@protocol WKScriptMessageHandler
- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message;
@end

MINISDK_CLASS(WebKit, 8.0)
@interface WKUserScript : NSObject
- (instancetype)initWithSource:(NSString *)source
                 injectionTime:(WKUserScriptInjectionTime)time
              forMainFrameOnly:(BOOL)mainFrameOnly;
@end

MINISDK_CLASS(WebKit, 8.0)
@interface WKUserContentController : NSObject
- (void)addScriptMessageHandler:(id<WKScriptMessageHandler>)handler name:(NSString *)name;
- (void)addUserScript:(WKUserScript *)script;
@end

@protocol WKURLSchemeTask
- (NSURLRequest *)request;
- (void)didReceiveResponse:(NSURLResponse *)response;
- (void)didReceiveData:(NSData *)data;
- (void)didFinish;
- (void)didFailWithError:(NSError *)error;
@end

@protocol WKURLSchemeHandler
- (void)webView:(WKWebView *)webView startURLSchemeTask:(id<WKURLSchemeTask>)task;
- (void)webView:(WKWebView *)webView stopURLSchemeTask:(id<WKURLSchemeTask>)task;
@end

MINISDK_CLASS(WebKit, 8.0)
@interface WKWebViewConfiguration : NSObject
- (WKUserContentController *)userContentController;
- (void)setURLSchemeHandler:(id<WKURLSchemeHandler>)handler forURLScheme:(NSString *)scheme MINISDK_IOS(11.0);
- (void)setAllowsInlineMediaPlayback:(BOOL)allows;
@end

@protocol WKNavigationDelegate
@optional
- (void)webView:(WKWebView *)webView
    decidePolicyForNavigationAction:(WKNavigationAction *)action
                    decisionHandler:(void (^)(WKNavigationActionPolicy policy))decisionHandler;
- (void)webView:(WKWebView *)webView didFinishNavigation:(WKNavigation *)navigation;
@end

@protocol WKUIDelegate
@optional
- (WKWebView *)webView:(WKWebView *)webView
    createWebViewWithConfiguration:(WKWebViewConfiguration *)configuration
               forNavigationAction:(WKNavigationAction *)action
                    windowFeatures:(WKWindowFeatures *)features;
- (void)webView:(WKWebView *)webView
    runJavaScriptAlertPanelWithMessage:(NSString *)message
                      initiatedByFrame:(WKFrameInfo *)frame
                     completionHandler:(void (^)(void))completion;
- (void)webView:(WKWebView *)webView
    runJavaScriptConfirmPanelWithMessage:(NSString *)message
                        initiatedByFrame:(WKFrameInfo *)frame
                       completionHandler:(void (^)(BOOL result))completion;
@end

MINISDK_CLASS(WebKit, 8.0)
@interface WKWebView : UIView
- (instancetype)initWithFrame:(CGRect)frame configuration:(WKWebViewConfiguration *)configuration;
- (WKNavigation *)loadRequest:(NSURLRequest *)request;
- (void)setNavigationDelegate:(id<WKNavigationDelegate>)delegate;
- (void)setUIDelegate:(id<WKUIDelegate>)delegate;
- (UIScrollView *)scrollView;
- (NSString *)title;
- (NSURL *)URL;
- (void)setAllowsBackForwardNavigationGestures:(BOOL)allows;
- (void)evaluateJavaScript:(NSString *)script completionHandler:(void (^)(id result, NSError *error))completion;
@end

#endif
