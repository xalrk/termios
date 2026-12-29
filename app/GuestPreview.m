// termios preview: shows a web page, typically one served from the guest, in a
// sheet with a WKWebView, and optionally reports its console output, evaluates
// a script and saves a snapshot so a program can check what the page shows.
//
// The page is untrusted. It gets a fresh non-persistent data store per run
// unless -p is given, may only navigate to http, https and about:blank (data:
// and blob: in subframes), cannot navigate the main frame to loopback or
// private addresses unless the command's own URL is one, and its console
// output reaches the guest through a bounded queue drained by the guest thread,
// never by a write from the main thread.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#import "GuestCommandsSupport.h"
#import "GuestConsent.h"
#import "GuestPolicy.h"
#import "GuestWebNavigation.h"
#include "PageLimits.h"
#import "TerminalColors.h"
#import "Theme.h"
#import "UserPreferences.h"

#define PREVIEW_LOAD_TIMEOUT 30
#define PREVIEW_READY_MARGIN 60
#define PREVIEW_LINE_LIMIT 8192
#define PREVIEW_CONSOLE_LIMIT ((size_t) 1 << 20)
#define PREVIEW_QUEUE_LIMIT 1000
#define PREVIEW_RESULT_LIMIT ((size_t) 1 << 20)

static NSString *const console_handler_name = @"termiosConsole";

// Forwards console calls and uncaught errors to the native handler.
static NSString *const console_script =
    @"(function () {"
     "  function post(level, args) {"
     "    try {"
     "      var text = Array.prototype.map.call(args, function (a) {"
     "        if (typeof a === 'string') return a;"
     "        try { return JSON.stringify(a); } catch (e) { return String(a); }"
     "      }).join(' ');"
     "      if (text.length > 8192) text = text.slice(0, 8192);"
     "      window.webkit.messageHandlers.termiosConsole.postMessage({level: level, message: text});"
     "    } catch (e) {}"
     "  }"
     "  ['log', 'info', 'warn', 'error', 'debug'].forEach(function (level) {"
     "    var original = console[level];"
     "    console[level] = function () { post(level, arguments); return original.apply(console, arguments); };"
     "  });"
     "  window.addEventListener('error', function (e) {"
     "    post('uncaught', [e.message + (e.filename ? ' at ' + e.filename + ':' + e.lineno + ':' + e.colno : '')]);"
     "  });"
     "  window.addEventListener('unhandledrejection', function (e) {"
     "    post('unhandledrejection', [e.reason && e.reason.stack ? e.reason.stack : String(e.reason)]);"
     "  });"
     "})();";

// --- Run state ---

@interface TermiosPreviewRun : NSObject
// Set before presenting.
@property NSURL *url;
@property double wait;
@property double loadTimeout;
@property NSString *script;
@property BOOL snapshot;
@property BOOL console;
@property BOOL persistent;
@property BOOL closeWhenDone;
@property BOOL localTarget;     // the command's own URL is local: allow local navigation
// Written on the main thread before ready is signalled.
@property BOOL timedOut;
@property BOOL closedEarly;
@property NSString *finalURL;
@property NSString *title;
@property NSString *error;
@property NSInteger httpStatus;
@property double loadSeconds;
@property BOOL evaluated;
@property id result;
@property NSString *resultError;
@property NSData *png;
@property NSString *snapshotError;
@property NSMutableArray<NSString *> *blocked;
@property dispatch_semaphore_t ready;
@property (weak) id controller;
// Console queue, guarded by @synchronized (run).
@property NSMutableArray<NSDictionary *> *lines;
@property size_t queuedBytes;
@property NSUInteger dropped;
@end

@implementation TermiosPreviewRun
@end

@interface TermiosConsoleHandler : NSObject <WKScriptMessageHandler>
@property (weak) TermiosPreviewRun *run;
@end

// A page that posts more than PageLimits.h allows loses its logging for the
// rest of the run, so it cannot keep the main thread busy.
@implementation TermiosConsoleHandler {
    struct page_messages _messages;
}

- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message {
    TermiosPreviewRun *run = self.run;
    if (run == nil || _messages.stopped)
        return;
    NSDictionary *body = [message.body isKindOfClass:NSDictionary.class] ? message.body : nil;
    size_t posted = 0;
    for (id value in body.allValues)
        posted += [value isKindOfClass:NSString.class] ? [value length] : 16;
    if (!page_message_allowed(&_messages, CACurrentMediaTime(), posted)) {
        [controller removeScriptMessageHandlerForName:console_handler_name];
        // Past the queue's limit too: one line, once.
        @synchronized (run) {
            [run.lines addObject:@{@"console": @"termios", @"message": @"console logging stopped: the page sent too "
                    "many messages", @"origin": @"termios", @"frame": @"main"}];
        }
        return;
    }
    if (body == nil)
        return;
    NSString *text = [body[@"message"] isKindOfClass:NSString.class] ? body[@"message"] : @"";
    if (text.length > PREVIEW_LINE_LIMIT)
        text = [[text substringToIndex:PREVIEW_LINE_LIMIT] stringByAppendingString:@"..."];
    WKSecurityOrigin *origin = message.frameInfo.securityOrigin;
    NSString *originText = origin.host.length > 0 ? (origin.port > 0 ?
            [NSString stringWithFormat:@"%@://%@:%ld", origin.protocol, origin.host, (long) origin.port] :
            [NSString stringWithFormat:@"%@://%@", origin.protocol, origin.host]) : @"null";
    NSDictionary *line = @{
        @"console": [body[@"level"] isKindOfClass:NSString.class] ? body[@"level"] : @"log",
        @"message": text,
        @"origin": originText,
        @"frame": message.frameInfo.isMainFrame ? @"main" : @"sub",
    };
    size_t size = [text lengthOfBytesUsingEncoding:NSUTF8StringEncoding] + 64;
    @synchronized (run) {
        if (run.lines.count >= PREVIEW_QUEUE_LIMIT || run.queuedBytes + size > PREVIEW_CONSOLE_LIMIT) {
            run.dropped++;
            return;
        }
        [run.lines addObject:line];
        run.queuedBytes += size;
    }
}

@end

// --- Questions of the page ---

// The answer to one confirm(). WebKit needs its handler called exactly once:
// by a button, when the sheet closes, or, when the alert went away in any
// other manner, as this object goes with it.
@interface TermiosPageAnswer : NSObject
- (instancetype)initWithHandler:(void (^)(BOOL))handler;
- (void)answer:(BOOL)yes;
@end

@implementation TermiosPageAnswer {
    void (^_handler)(BOOL);
}

- (instancetype)initWithHandler:(void (^)(BOOL))handler {
    if (self = [super init])
        _handler = [handler copy];
    return self;
}

- (void)answer:(BOOL)yes {
    void (^handler)(BOOL) = _handler;
    _handler = nil;
    if (handler != nil)
        handler(yes);
}

- (void)dealloc {
    [self answer:NO];
}

@end

#define PREVIEW_QUESTION_LIMIT 1000
#define PREVIEW_QUESTION_HOST_LIMIT 80

// --- Sheet ---

@interface TermiosPreviewController : UIViewController <WKNavigationDelegate, WKUIDelegate>
@property TermiosPreviewRun *run;
@property WKWebView *webView;
@property UILabel *hostLabel;
@property CFTimeInterval started;
@property BOOL loadDone;
@property BOOL readySignalled;
@property BOOL titleAsked;
@property NSString *titleFallback;
@property BOOL closing;
@property (copy) void (^finish)(int);
@property (weak) TermiosPageAnswer *answer; // of the question on screen; its alert holds it
- (void)close;
@end

@implementation TermiosPreviewController {
    struct page_questions _questions;
}

- (void)viewDidLoad {
    [super viewDidLoad];
    WKWebViewConfiguration *configuration = [WKWebViewConfiguration new];
    // A fresh store per run: no cookies or storage from earlier pages.
    configuration.websiteDataStore = self.run.persistent ? WKWebsiteDataStore.defaultDataStore :
            WKWebsiteDataStore.nonPersistentDataStore;
    if (self.run.console) {
        TermiosConsoleHandler *handler = [TermiosConsoleHandler new];
        handler.run = self.run;
        [configuration.userContentController addScriptMessageHandler:handler name:console_handler_name];
        [configuration.userContentController addUserScript:[[WKUserScript alloc] initWithSource:console_script
                injectionTime:WKUserScriptInjectionTimeAtDocumentStart forMainFrameOnly:NO]];
    }
    guest_web_limit_geolocation(configuration.userContentController);
    self.webView = [[WKWebView alloc] initWithFrame:self.view.bounds configuration:configuration];
    self.webView.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    self.webView.navigationDelegate = self;
    self.webView.UIDelegate = self;
    [self.view addSubview:self.webView];

    // A fixed title; the host on its own line, truncated at the head so the
    // registrable end of the name stays visible.
    UILabel *title = [UILabel new];
    title.text = @"Web preview";
    title.font = [UIFont boldSystemFontOfSize:14];
    title.textAlignment = NSTextAlignmentCenter;
    self.hostLabel = [UILabel new];
    self.hostLabel.font = [UIFont systemFontOfSize:12];
    self.hostLabel.textAlignment = NSTextAlignmentCenter;
    self.hostLabel.lineBreakMode = NSLineBreakByTruncatingHead;
    UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[title, self.hostLabel]];
    stack.axis = UILayoutConstraintAxisVertical;
    stack.alignment = UIStackViewAlignmentFill;
    stack.frame = CGRectMake(0, 0, 240, 36);
    self.navigationItem.titleView = stack;
    self.navigationItem.leftBarButtonItem = [[UIBarButtonItem alloc] initWithTitle:@"Close"
            style:UIBarButtonItemStyleDone target:self action:@selector(close)];
    [self updateLabel];

    self.started = CACurrentMediaTime();
    [self.webView loadRequest:[NSURLRequest requestWithURL:self.run.url]];
    __weak TermiosPreviewController *weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (self.run.loadTimeout * NSEC_PER_SEC)),
            dispatch_get_main_queue(), ^{
        TermiosPreviewController *controller = weakSelf;
        if (controller == nil || controller.loadDone)
            return;
        [controller.webView stopLoading];
        controller.run.timedOut = YES;
        [controller loadEnded:[NSString stringWithFormat:@"page did not load within %g s", controller.run.loadTimeout]];
    });
}

- (BOOL)onApprovedHost:(NSURL *)url {
    NSString *host = url.host.lowercaseString;
    return host.length > 0 && [host isEqualToString:self.run.url.host.lowercaseString];
}

// Whether the page now shown may run the guest's script: on the approved
// host, an about: page, or a site the preview permission allows now.
- (BOOL)pageApproved {
    NSURL *url = self.webView.URL;
    if (url == nil)
        return NO;
    NSString *scheme = url.scheme.lowercaseString;
    if ([scheme isEqualToString:@"about"])
        return YES;
    if (![scheme isEqualToString:@"http"] && ![scheme isEqualToString:@"https"])
        return NO;
    return [self onApprovedHost:url] || guest_policy_preview_navigation_allowed(url.absoluteString.UTF8String, self.run.persistent);
}

- (void)updateLabel {
    NSURL *url = self.webView.URL ?: self.run.url;
    NSString *host = url.host.length > 0 ? url.host : url.absoluteString;
    if (url.port != nil)
        host = [NSString stringWithFormat:@"%@:%@", host, url.port];
    bool secure = [url.scheme.lowercaseString isEqualToString:@"https"];
    self.hostLabel.text = secure ? host : [@"Not secure · " stringByAppendingString:host];
}

- (void)webView:(WKWebView *)webView decidePolicyForNavigationAction:(WKNavigationAction *)action
        decisionHandler:(void (^)(WKNavigationActionPolicy))decisionHandler {
    NSURL *url = action.request.URL;
    NSString *scheme = url.scheme.lowercaseString;
    bool main_frame = action.targetFrame == nil || action.targetFrame.isMainFrame;
    bool allowed = [scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"] ||
            [url.absoluteString isEqualToString:@"about:blank"] || [url.absoluteString isEqualToString:@"about:srcdoc"] ||
            (!main_frame && ([scheme isEqualToString:@"data"] || [scheme isEqualToString:@"blob"]));
    bool web = [scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"];
    if (allowed && main_frame && !self.run.localTarget && web && guest_local_host(url.host))
        allowed = false;
    // Links, redirects and scripts move the page by themselves: away from the
    // host the command was approved for, the destination needs the consent a
    // preview of it would (preview.local or preview.remote) already given, as
    // termios web requires. Nothing is asked here.
    if (allowed && main_frame && web && ![self onApprovedHost:url] &&
            !guest_policy_preview_navigation_allowed(url.absoluteString.UTF8String, self.run.persistent))
        allowed = false;
    if (!allowed && self.run.blocked.count < 20)
        [self.run.blocked addObject:url.absoluteString.length > 200 ?
                [url.absoluteString substringToIndex:200] : url.absoluteString ?: @""];
    decisionHandler(allowed ? GuestNavigationActionPolicyAllowHere : WKNavigationActionPolicyCancel);
}

// window.open and target=_blank load in the same view (subject to the
// navigation policy above); no second window is created.
- (WKWebView *)webView:(WKWebView *)webView createWebViewWithConfiguration:(WKWebViewConfiguration *)configuration
        forNavigationAction:(WKNavigationAction *)action windowFeatures:(WKWindowFeatures *)features {
    if (action.request.URL != nil)
        [webView loadRequest:action.request];
    return nil;
}

// The camera, the microphone and motion: denied unless the app's capability
// allows them now; then WebKit's own prompt, naming the origin, still asks.
- (void)webView:(WKWebView *)webView requestMediaCapturePermissionForOrigin:(WKSecurityOrigin *)origin
        initiatedByFrame:(WKFrameInfo *)frame type:(WKMediaCaptureType)type
        decisionHandler:(void (^)(WKPermissionDecision))decisionHandler {
    decisionHandler(guest_web_capture_decision(YES, type, origin));
}

- (void)webView:(WKWebView *)webView requestDeviceOrientationAndMotionPermissionForOrigin:(WKSecurityOrigin *)origin
        initiatedByFrame:(WKFrameInfo *)frame decisionHandler:(void (^)(WKPermissionDecision))decisionHandler {
    decisionHandler(guest_web_device_decision(YES, false, false, true, origin));
}

// confirm(): asked in an alert with the host of the page or frame that asks
// as its title, one at a time (PageLimits.h). A run that closes the sheet by
// itself is not kept waiting: the answer is no there, and wherever the sheet
// is not in front.
- (void)webView:(WKWebView *)webView runJavaScriptConfirmPanelWithMessage:(NSString *)message
        initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(BOOL))completionHandler {
    bool can_show = !self.closing && !self.run.closeWhenDone && self.view.window != nil &&
            !guest_consent_showing() && self.presentedViewController == nil &&
            self.navigationController.presentedViewController == nil &&
            !self.navigationController.isBeingPresented && !self.navigationController.isBeingDismissed;
    // An alert that went away without a button has answered no already.
    if (_questions.showing && self.answer == nil)
        [self questionAnswered:false];
    enum page_question question = page_question_next(&_questions, CACurrentMediaTime(), can_show);
    if (question == PAGE_QUESTION_NO) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (PAGE_QUESTION_UNSEEN_DELAY * NSEC_PER_SEC)),
                dispatch_get_main_queue(), ^{
            completionHandler(NO);
        });
        return;
    }
    NSString *host = frame.securityOrigin.host.length > 0 ? frame.securityOrigin.host : webView.URL.host;
    // The end of a host decides whose it is.
    if (host.length > PREVIEW_QUESTION_HOST_LIMIT)
        host = [@"…" stringByAppendingString:[host substringFromIndex:host.length - PREVIEW_QUESTION_HOST_LIMIT]];
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:host.length > 0 ? host : @"Web preview"
            message:guest_clean_text(message ?: @"", true, PREVIEW_QUESTION_LIMIT)
            preferredStyle:UIAlertControllerStyleAlert];
    TermiosPageAnswer *answer = [[TermiosPageAnswer alloc] initWithHandler:completionHandler];
    self.answer = answer;
    __weak TermiosPreviewController *weakSelf = self;
    void (^add)(NSString *, UIAlertActionStyle, BOOL, bool) = ^(NSString *title, UIAlertActionStyle style, BOOL yes,
            bool stop) {
        [alert addAction:[UIAlertAction actionWithTitle:title style:style handler:^(UIAlertAction *action) {
            [weakSelf questionAnswered:stop];
            [answer answer:yes];
        }]];
    };
    add(@"Cancel", UIAlertActionStyleCancel, NO, false);
    add(@"OK", UIAlertActionStyleDefault, YES, false);
    if (question == PAGE_QUESTION_ASK_OR_STOP)
        add(@"Stop Questions from This Page", UIAlertActionStyleDestructive, NO, true);
    UIAlertAction *ok = alert.actions[1];
    ok.enabled = NO;
    [self presentViewController:alert animated:YES completion:^{
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (PAGE_QUESTION_OK_DELAY * NSEC_PER_SEC)),
                dispatch_get_main_queue(), ^{
            ok.enabled = YES;
        });
    }];
}

- (void)questionAnswered:(bool)stop {
    page_question_answered(&_questions, CACurrentMediaTime(), stop);
}

- (void)webView:(WKWebView *)webView decidePolicyForNavigationResponse:(WKNavigationResponse *)response
        decisionHandler:(void (^)(WKNavigationResponsePolicy))decisionHandler {
    if (response.isForMainFrame && [response.response isKindOfClass:NSHTTPURLResponse.class])
        self.run.httpStatus = ((NSHTTPURLResponse *) response.response).statusCode;
    decisionHandler(WKNavigationResponsePolicyAllow);
}

- (void)webView:(WKWebView *)webView didCommitNavigation:(WKNavigation *)navigation {
    [self updateLabel];
}

- (void)webView:(WKWebView *)webView didFinishNavigation:(WKNavigation *)navigation {
    [self updateLabel];
    [self loadEnded:nil];
}

- (void)failed:(NSError *)error {
    // A cancelled navigation is replaced by another one, such as a redirect.
    if ([error.domain isEqualToString:NSURLErrorDomain] && error.code == NSURLErrorCancelled)
        return;
    [self updateLabel];
    [self loadEnded:[NSString stringWithFormat:@"%@ (%@ %ld)", error.localizedDescription, error.domain, (long) error.code]];
}

- (void)webView:(WKWebView *)webView didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    [self failed:error];
}

- (void)webView:(WKWebView *)webView didFailNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    [self failed:error];
}

- (void)webViewWebContentProcessDidTerminate:(WKWebView *)webView {
    [self loadEnded:@"web content process terminated"];
}

- (void)loadEnded:(NSString *)error {
    if (self.loadDone)
        return;
    self.loadDone = YES;
    self.run.loadSeconds = CACurrentMediaTime() - self.started;
    self.run.error = error;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (self.run.wait * NSEC_PER_SEC)),
            dispatch_get_main_queue(), ^{
        [self evaluate];
    });
}

- (void)scriptFinished:(id)result error:(NSError *)error {
    self.run.evaluated = YES;
    if (error != nil) {
        self.run.resultError = error.userInfo[@"WKJavaScriptExceptionMessage"] ?: error.localizedDescription;
    } else if (result == nil) {
        self.run.result = [NSNull null];
    } else if ([NSJSONSerialization isValidJSONObject:@[result]]) {
        NSData *encoded = [NSJSONSerialization dataWithJSONObject:@[result] options:0 error:nil];
        if (encoded.length > PREVIEW_RESULT_LIMIT)
            self.run.resultError = @"result larger than 1 MiB";
        else
            self.run.result = result;
    } else {
        self.run.result = [result description];
    }
    [self takeSnapshot];
}

- (void)evaluate {
    if (self.closing)
        return;
    if (self.run.script == nil || self.run.error != nil) {
        [self takeSnapshot];
        return;
    }
    // Never in a page from a site the preview was not allowed to show.
    if (![self pageApproved]) {
        self.run.evaluated = YES;
        self.run.resultError = @"the page is not on an approved site; the script did not run";
        [self takeSnapshot];
        return;
    }
    // Awaits a returned Promise when the script is an expression; it runs
    // exactly once either way.
    guest_web_evaluate(self.webView, self.run.script, ^(id result, NSError *error) {
        [self scriptFinished:result error:error];
    });
}

- (void)takeSnapshot {
    if (!self.run.snapshot || self.closing) {
        [self signalReady];
        return;
    }
    [self.webView takeSnapshotWithConfiguration:nil completionHandler:^(UIImage *image, NSError *error) {
        self.run.png = image != nil ? UIImagePNGRepresentation(image) : nil;
        if (self.run.png == nil)
            self.run.snapshotError = error.localizedDescription ?: @"snapshot failed";
        [self signalReady];
    }];
}

- (void)signalReady {
    if (self.readySignalled)
        return;
    // WKWebView's title property can still be empty right after the load
    // (seen in the simulator); then the document is asked directly, for at
    // most a second.
    if (self.webView.title.length == 0 && !self.titleAsked && self.run.error == nil) {
        self.titleAsked = YES;
        __block BOOL answered = NO;
        void (^finish)(id) = ^(id title) {
            if (answered)
                return;
            answered = YES;
            self.titleFallback = [title isKindOfClass:NSString.class] ? title : nil;
            [self signalReady];
        };
        [self.webView evaluateJavaScript:@"document.title" completionHandler:^(id title, NSError *error) {
            finish(title);
        }];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            finish(nil);
        });
        return;
    }
    self.readySignalled = YES;
    self.run.finalURL = self.webView.URL.absoluteString;
    self.run.title = self.webView.title.length > 0 ? self.webView.title : self.titleFallback ?: self.webView.title;
    dispatch_semaphore_signal(self.run.ready);
    if (self.run.closeWhenDone)
        [self close];
}

// Dismisses the sheet; the command finishes once the dismissal is complete.
- (void)close {
    if (self.closing)
        return;
    self.closing = YES;
    [self questionAnswered:true];
    [self.answer answer:NO];
    if (!self.readySignalled) {
        self.run.closedEarly = YES;
        [self.webView stopLoading];
        [self signalReady];
    }
    [self.webView.configuration.userContentController removeScriptMessageHandlerForName:console_handler_name];
    void (^finish)(int) = self.finish;
    UIViewController *presenting = self.navigationController.presentingViewController;
    if (presenting == nil) {
        if (finish != nil)
            finish(0);
        return;
    }
    [presenting dismissViewControllerAnimated:YES completion:^{
        if (finish != nil)
            finish(0);
    }];
}

@end

// --- Command ---

static void preview_usage(int fd, const char *name) {
    guest_printf(fd, "usage: %s [-s FILE.png] [-e JAVASCRIPT] [-w SECONDS] [-T SECONDS] [-c] [-k] [-p] URL\n", name);
}

// Console lines wait in output and are written only as far as the reader
// takes them without waiting, so a program that stops reading never holds
// the guest thread (and with it the sheet) in write. run.lines, bounded
// with its drops counted, moves there only when output is empty, or in full
// before the summary (all): at most two batches and the summary wait.
#define PREVIEW_OUTPUT_LIMIT (2 * PREVIEW_QUEUE_LIMIT + 1)

static void drain_console(TermiosPreviewRun *run, GuestPendingOutput *output, bool all, int fd) {
    if (all || output.count == 0) {
        NSArray<NSDictionary *> *lines;
        @synchronized (run) {
            lines = [run.lines copy];
            [run.lines removeAllObjects];
            run.queuedBytes = 0;
        }
        for (NSDictionary *line in lines)
            [output add:guest_json_line(line)];
    }
    [output flushNow:fd];
}

int guest_preview_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        preview_usage(stdout_fd, name);
        guest_printf(stdout_fd, "Shows an http or https page in a sheet and prints a JSON summary.\n"
                "  -s FILE   save a PNG snapshot of the visible page\n"
                "  -e JS     evaluate JavaScript after the load and report the result\n"
                "  -w SEC    wait this long after the load before -e and -s\n"
                "  -T SEC    load timeout (default %d)\n"
                "  -c        print console messages and uncaught errors as JSON lines\n"
                "  -k        keep the sheet open after -s, -e or -c until it is closed\n"
                "  -p        use the persistent web data store instead of a fresh one\n", PREVIEW_LOAD_TIMEOUT);
        return 0;
    }
    __block const char *snapshot = NULL, *script = NULL;
    __block double wait = 0, timeout = PREVIEW_LOAD_TIMEOUT;
    __block bool console = false, keep = false, persistent = false;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "s:e:w:T:ckp", ^bool(char option, const char *value) {
        switch (option) {
            case 's': snapshot = value; return true;
            case 'e': script = value; return true;
            case 'w': return guest_parse_seconds(value, &wait);
            case 'T': return guest_parse_timeout(value, &timeout);
            case 'c': console = true; return true;
            case 'k': keep = true; return true;
            case 'p': persistent = true; return true;
        }
        return false;
    }, positional);
    if (count != 1) {
        preview_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    const char *address = positional[0];
    @autoreleasepool {
        NSURL *url = [NSURL URLWithString:guest_string(address)];
        NSString *scheme = url.scheme.lowercaseString;
        if (url == nil || url.host.length == 0 ||
                !([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"])) {
            guest_printf(stderr_fd, "%s: an http or https URL is required\n", name);
            preview_usage(stderr_fd, name);
            return GUEST_EXIT_USAGE;
        }
        int denied = guest_policy_check_preview_url(stderr_fd, name, address, persistent, &url);
        if (denied)
            return denied;
        TermiosPreviewRun *run = [TermiosPreviewRun new];
        run.url = url;
        run.wait = wait;
        run.loadTimeout = timeout;
        run.script = script != NULL ? guest_string(script) : nil;
        run.snapshot = snapshot != NULL;
        run.console = console;
        run.persistent = persistent;
        run.localTarget = guest_local_host(url.host);
        run.closeWhenDone = (snapshot != NULL || script != NULL || console) && !keep;
        run.ready = dispatch_semaphore_create(0);
        run.lines = [NSMutableArray array];
        run.blocked = [NSMutableArray array];

        // The guest thread writes everything: console lines as they are
        // queued, then the summary once the page is ready.
        GuestPendingOutput *output = [[GuestPendingOutput alloc] initWithLimit:PREVIEW_OUTPUT_LIMIT];
        __block bool reported = false;
        __block int outcome = 0;
        void (^report)(void) = ^{
            bool ready = !reported && dispatch_semaphore_wait(run.ready, DISPATCH_TIME_NOW) == 0;
            drain_console(run, output, ready, stdout_fd);
            if (!ready)
                return;
            reported = true;
            NSMutableDictionary *summary = [NSMutableDictionary dictionary];
            summary[@"url"] = url.absoluteString;
            summary[@"final_url"] = run.finalURL ?: [NSNull null];
            summary[@"title"] = run.title ?: [NSNull null];
            summary[@"status"] = run.httpStatus > 0 ? @(run.httpStatus) : [NSNull null];
            summary[@"load_ms"] = @((long long) (run.loadSeconds * 1000));
            summary[@"error"] = run.closedEarly ? @"closed before the page loaded" : (run.error ?: [NSNull null]);
            if (run.blocked.count > 0)
                summary[@"blocked_navigations"] = [run.blocked copy];
            if (console)
                summary[@"console_dropped"] = @(run.dropped + output.dropped);
            if (script != NULL) {
                summary[@"result"] = run.evaluated && run.result != nil ? run.result : [NSNull null];
                if (run.resultError != nil)
                    summary[@"result_error"] = run.resultError;
            }
            bool snapshot_ok = true;
            if (snapshot != NULL) {
                NSString *error = run.snapshotError;
                if (run.png != nil && !guest_write_file(snapshot, run.png, &error))
                    run.png = nil;
                snapshot_ok = run.png != nil;
                summary[@"snapshot"] = snapshot_ok ? guest_string(snapshot) : [NSNull null];
                if (!snapshot_ok)
                    summary[@"snapshot_error"] = error ?: @"no snapshot";
            }
            [output add:guest_json_line(summary)];
            [output flushNow:stdout_fd];
            if (run.timedOut)
                outcome = GUEST_EXIT_TIMEOUT;
            else if (run.closedEarly || run.error != nil || run.httpStatus >= 400 || !snapshot_ok ||
                    run.resultError != nil)
                outcome = 1;
        };
        // Automated runs are bounded; an interactive preview waits for Close
        // or Ctrl-C.
        double limit = run.closeWhenDone ? timeout + wait + PREVIEW_READY_MARGIN : 0;
        int status = guest_run_ui(limit, stderr_fd, name,
                ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
            TermiosPreviewController *controller = [TermiosPreviewController new];
            controller.run = run;
            controller.finish = finish;
            run.controller = controller;
            UINavigationController *navigation = [[UINavigationController alloc] initWithRootViewController:controller];
            // Close only with the button, so the command always learns of it.
            if (@available(iOS 13.0, *))
                navigation.modalInPresentation = YES;
            [presenter presentViewController:navigation animated:YES completion:nil];
            return navigation;
        }, report);
        report();
        // What still waits, in order, as a reply: for the reader until the
        // command is cancelled.
        bool (^cancelled)(void) = guest_reply_cancelled(stdout_fd, ^bool { return guest_cancelled(); });
        if ([output flushAll:stdout_fd cancelled:cancelled]) {
            drain_console(run, output, true, stdout_fd);
            [output flushAll:stdout_fd cancelled:cancelled];
        }
        if (status != 0)
            return status;
        return reported ? outcome : 1;
    }
}

// --- termios diff ---
//
// Shows a unified diff read from stdin in a sheet made for a phone
// (app/GuestDiffView.js). "termios diff [GIT-DIFF-ARGUMENTS]" runs git in the
// guest first: the guest script /usr/local/bin/termios does that, as the
// user's own program, and pipes the output here (termios-diff). The page is
// built from the diff text alone, allows no network, navigation or script
// other than its own, and every part of the diff is shown as text.

// A diff of 4 MiB is about 80,000 lines, more than the view draws without a
// tap; the cap bounds the page (JSON escaping can make it six times the
// input) and the memory one view holds.
#define DIFF_INPUT_LIMIT ((size_t) 4 << 20)

@interface TermiosDiffController : UIViewController <WKNavigationDelegate, WKUIDelegate>
@property NSData *page;
@property UIColor *background;
@property WKWebView *webView;
@property BOOL loaded;
@property (copy) void (^finish)(int);
@end

@implementation TermiosDiffController

- (void)viewDidLoad {
    [super viewDidLoad];
    WKWebViewConfiguration *configuration = [WKWebViewConfiguration new];
    configuration.websiteDataStore = WKWebsiteDataStore.nonPersistentDataStore;
    self.webView = [[WKWebView alloc] initWithFrame:self.view.bounds configuration:configuration];
    self.webView.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    self.webView.navigationDelegate = self;
    self.webView.UIDelegate = self;
    self.webView.opaque = NO;
    self.webView.backgroundColor = self.background;
    self.view.backgroundColor = self.background;
    [self.view addSubview:self.webView];
    self.title = @"Diff";
    self.navigationItem.leftBarButtonItem = [[UIBarButtonItem alloc] initWithTitle:@"Close"
            style:UIBarButtonItemStyleDone target:self action:@selector(close)];
    [self.webView loadData:self.page MIMEType:@"text/html" characterEncodingName:@"utf-8"
                   baseURL:[NSURL URLWithString:@"about:blank"]];
    // The web view has its own copy now.
    self.page = nil;
}

// The page's own load and nothing else: no link, form, redirect or script
// can take it anywhere.
- (void)webView:(WKWebView *)webView decidePolicyForNavigationAction:(WKNavigationAction *)action
        decisionHandler:(void (^)(WKNavigationActionPolicy))decisionHandler {
    bool first = !self.loaded;
    self.loaded = YES;
    decisionHandler(first ? GuestNavigationActionPolicyAllowHere : WKNavigationActionPolicyCancel);
}

- (WKWebView *)webView:(WKWebView *)webView createWebViewWithConfiguration:(WKWebViewConfiguration *)configuration
        forNavigationAction:(WKNavigationAction *)action windowFeatures:(WKWindowFeatures *)features {
    return nil;
}

// The diff page is the app's own and needs no devices.
- (void)webView:(WKWebView *)webView requestMediaCapturePermissionForOrigin:(WKSecurityOrigin *)origin
        initiatedByFrame:(WKFrameInfo *)frame type:(WKMediaCaptureType)type
        decisionHandler:(void (^)(WKPermissionDecision))decisionHandler {
    decisionHandler(WKPermissionDecisionDeny);
}

- (void)webView:(WKWebView *)webView requestDeviceOrientationAndMotionPermissionForOrigin:(WKSecurityOrigin *)origin
        initiatedByFrame:(WKFrameInfo *)frame decisionHandler:(void (^)(WKPermissionDecision))decisionHandler {
    decisionHandler(WKPermissionDecisionDeny);
}

// iOS ended the page's process, usually for memory: say so instead of a
// blank sheet. Close still works.
- (void)webViewWebContentProcessDidTerminate:(WKWebView *)webView {
    UILabel *label = [UILabel new];
    label.text = @"The diff was too large to show. Close this and narrow it, for example with "
            "termios diff -- PATH.";
    label.numberOfLines = 0;
    label.textAlignment = NSTextAlignmentCenter;
    label.textColor = UIColor.labelColor;
    label.frame = CGRectInset(self.view.bounds, 24, 24);
    label.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    [webView removeFromSuperview];
    [self.view addSubview:label];
}

- (void)close {
    void (^finish)(int) = self.finish;
    self.finish = nil;
    UIViewController *presenting = self.navigationController.presentingViewController;
    if (presenting == nil) {
        if (finish != nil)
            finish(0);
        return;
    }
    [presenting dismissViewControllerAnimated:YES completion:^{
        if (finish != nil)
            finish(0);
    }];
}

@end

// Main thread: the colours of the terminal's current theme and accent.
static NSDictionary *diff_theme(void) {
    UserPreferences *preferences = UserPreferences.shared;
    Palette *palette = preferences.palette;
    NSString *background = palette.backgroundColor ?: @TERMINAL_DARK_BACKGROUND;
    NSString *foreground = palette.foregroundColor ?: @TERMINAL_DARK_FOREGROUND;
    NSArray<NSString *> *colors = palette.colorPaletteOverrides;
    bool light = terminal_background_is_light(background.UTF8String);
    const char *const *fallback = light ? terminal_light_palette : terminal_dark_palette;
    NSString *(^slot)(int) = ^NSString *(int index) {
        return colors.count == 16 && [colors[index] isKindOfClass:NSString.class] ? colors[index] : @(fallback[index]);
    };
    int accent = terminal_accent_parse(preferences.accent.UTF8String);
    const char *accent_color = terminal_accent_color(accent >= 0 ? accent : TERMINAL_ACCENT_DEFAULT,
            background.UTF8String, foreground.UTF8String);
    return @{@"dark": @(!light), @"background": background, @"foreground": foreground, @"red": slot(1),
            @"green": slot(2), @"muted": slot(8), @"accent": @(accent_color)};
}

static void diff_usage(int fd, const char *name) {
    guest_printf(fd, "usage: termios diff [GIT-DIFF-ARGUMENTS...]\n"
            "       termios diff - < FILE.diff\n"
            "       %s < FILE.diff\n", name);
}

// One termios diff at a time, from reading its input to closing its sheet.
static atomic_flag diff_running = ATOMIC_FLAG_INIT;
// A diff whose input stops arriving for this long gives up, so a program
// that never writes cannot keep termios diff to itself.
#define DIFF_STALL_SECONDS 30

static int diff_show(int stdin_fd, int stderr_fd, const char *name);

int guest_diff_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        diff_usage(stdout_fd, name);
        guest_printf(stdout_fd, "Shows a diff in a view made for the phone: a file list, word highlights,\n"
                "unchanged lines folded, side by side on a wide screen. With git arguments it shows\n"
                "git diff with them; with - (or as termios-diff) it reads a unified diff from stdin\n"
                "(at most 4 MiB are shown).\n");
        return 0;
    }
    if (argc > 2 || (argc == 2 && strcmp(argv[1], "-") != 0) || stdin_fd < 0) {
        diff_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    // Refused before anything is read or built.
    if (guest_ui_busy()) {
        guest_printf(stderr_fd, "%s: another sheet is open; close it first\n", name);
        return GUEST_EXIT_BUSY;
    }
    if (atomic_flag_test_and_set(&diff_running)) {
        guest_printf(stderr_fd, "%s: another termios diff is reading its input or showing its view\n", name);
        return GUEST_EXIT_BUSY;
    }
    int status = diff_show(stdin_fd, stderr_fd, name);
    atomic_flag_clear(&diff_running);
    return status;
}

static int diff_show(int stdin_fd, int stderr_fd, const char *name) {
    __block NSData *page = nil;
    @autoreleasepool {
        // Up to the limit; a longer diff is cut at a line end and says so.
        enum guest_read_end end;
        NSMutableData *input = guest_read_stream(stdin_fd, DIFF_INPUT_LIMIT, DIFF_STALL_SECONDS, ^bool {
            return guest_cancelled();
        }, &end);
        if (end == GUEST_READ_CANCELLED)
            return 1;
        if (end == GUEST_READ_STALLED) {
            guest_printf(stderr_fd, "%s: no input for %d seconds; nothing was shown\n", name, DIFF_STALL_SECONDS);
            return GUEST_EXIT_TIMEOUT;
        }
        bool truncated = end == GUEST_READ_TRUNCATED;
        if (truncated) {
            const char *bytes = input.bytes;
            size_t end = input.length;
            while (end > 0 && bytes[end - 1] != '\n')
                end--;
            if (end == 0) {
                guest_printf(stderr_fd, "%s: more than 4 MiB without a line break; not a diff that can be shown\n", name);
                return 1;
            }
            input.length = end;
        }
        NSString *diff = guest_utf8_lossy(input);
        input = nil;
        if ([diff stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet].length == 0) {
            guest_printf(stderr_fd, "%s: no changes\n", name);
            return 0;
        }
        NSString *path = [NSBundle.mainBundle pathForResource:@"GuestDiffView" ofType:@"js"];
        NSString *script = path != nil ? [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil]
                : nil;
        uint8_t random[18];
        arc4random_buf(random, sizeof(random));
        NSString *nonce = [[NSData dataWithBytes:random length:sizeof(random)] base64EncodedStringWithOptions:0];
        // Only the theme is read on the main thread; the page is built here.
        __block NSDictionary *theme = nil;
        if (!guest_on_main(5, ^{
            theme = diff_theme();
        }) || theme == nil) {
            guest_printf(stderr_fd, "%s: the diff view is not available\n", name);
            return 1;
        }
        page = guest_diff_page(script, diff, truncated, theme, nonce);
        if (page == nil) {
            guest_printf(stderr_fd, "%s: the diff view is not available\n", name);
            return 1;
        }
    }
    __block UIColor *background = nil;
    int status = guest_run_ui(0, stderr_fd, name, ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
        TermiosDiffController *controller = [TermiosDiffController new];
        controller.page = page;
        page = nil;
        NSString *color = UserPreferences.shared.palette.backgroundColor;
        background = color != nil ? [[UIColor alloc] ish_initWithHexString:color] : nil;
        controller.background = background ?: UIColor.systemBackgroundColor;
        controller.finish = finish;
        UINavigationController *navigation = [[UINavigationController alloc] initWithRootViewController:controller];
        // Close only with the button, so the command always learns of it.
        if (@available(iOS 13.0, *))
            navigation.modalInPresentation = YES;
        [presenter presentViewController:navigation animated:YES completion:nil];
        return navigation;
    }, NULL);
    page = nil;
    return status;
}

#endif
