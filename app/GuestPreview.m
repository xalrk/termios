// termios-preview: shows a web page, typically one served from the guest, in a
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
#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>
#import "GuestCommandsSupport.h"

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

// --- Addresses ---

static bool private_ipv4(struct in_addr address) {
    uint32_t a = ntohl(address.s_addr);
    return (a >> 24) == 127 || (a >> 24) == 10 || (a >> 20) == 0xac1 || (a >> 16) == 0xc0a8 ||
            (a >> 16) == 0xa9fe || a == 0;
}

// Loopback, private, link-local and local-only names. A public name that
// resolves to such an address is not detected here.
static bool local_host(NSString *host) {
    NSString *name = host.lowercaseString;
    if ([name hasPrefix:@"["] && [name hasSuffix:@"]"])
        name = [name substringWithRange:NSMakeRange(1, name.length - 2)];
    struct in_addr v4;
    if (inet_pton(AF_INET, name.UTF8String, &v4) == 1)
        return private_ipv4(v4);
    struct in6_addr v6;
    if (inet_pton(AF_INET6, name.UTF8String, &v6) == 1) {
        const uint8_t *b = v6.s6_addr;
        if (IN6_IS_ADDR_V4MAPPED(&v6)) {
            struct in_addr mapped;
            memcpy(&mapped, b + 12, 4);
            return private_ipv4(mapped);
        }
        return IN6_IS_ADDR_LOOPBACK(&v6) || (b[0] & 0xfe) == 0xfc || (b[0] == 0xfe && (b[1] & 0xc0) == 0x80);
    }
    return [name isEqualToString:@"localhost"] || [name hasSuffix:@".localhost"] || [name hasSuffix:@".local"] ||
            ![name containsString:@"."];
}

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

@implementation TermiosConsoleHandler

- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message {
    TermiosPreviewRun *run = self.run;
    if (run == nil || ![message.body isKindOfClass:NSDictionary.class])
        return;
    NSDictionary *body = message.body;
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

// --- Sheet ---

@interface TermiosPreviewController : UIViewController <WKNavigationDelegate, WKUIDelegate>
@property TermiosPreviewRun *run;
@property WKWebView *webView;
@property UILabel *hostLabel;
@property CFTimeInterval started;
@property BOOL loadDone;
@property BOOL readySignalled;
@property BOOL closing;
@property (copy) void (^finish)(int);
- (void)close;
@end

@implementation TermiosPreviewController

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
    if (allowed && main_frame && !self.run.localTarget && ([scheme isEqualToString:@"http"] ||
            [scheme isEqualToString:@"https"]) && local_host(url.host))
        allowed = false;
    if (!allowed && self.run.blocked.count < 20)
        [self.run.blocked addObject:url.absoluteString.length > 200 ?
                [url.absoluteString substringToIndex:200] : url.absoluteString ?: @""];
    decisionHandler(allowed ? WKNavigationActionPolicyAllow : WKNavigationActionPolicyCancel);
}

// window.open and target=_blank load in the same view (subject to the
// navigation policy above); no second window is created.
- (WKWebView *)webView:(WKWebView *)webView createWebViewWithConfiguration:(WKWebViewConfiguration *)configuration
        forNavigationAction:(WKNavigationAction *)action windowFeatures:(WKWindowFeatures *)features {
    if (action.request.URL != nil)
        [webView loadRequest:action.request];
    return nil;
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
    if (@available(iOS 14.0, *)) {
        // Awaits a returned Promise; a script that is not an expression falls
        // back to plain evaluation.
        NSString *body = [NSString stringWithFormat:@"return await (\n%@\n);", self.run.script];
        [self.webView callAsyncJavaScript:body arguments:@{} inFrame:nil inContentWorld:WKContentWorld.pageWorld
                completionHandler:^(id result, NSError *error) {
            NSString *message = error.userInfo[@"WKJavaScriptExceptionMessage"];
            if (error != nil && [message containsString:@"SyntaxError"]) {
                [self.webView evaluateJavaScript:self.run.script completionHandler:^(id plain, NSError *plainError) {
                    [self scriptFinished:plain error:plainError];
                }];
                return;
            }
            [self scriptFinished:result error:error];
        }];
        return;
    }
    [self.webView evaluateJavaScript:self.run.script completionHandler:^(id result, NSError *error) {
        [self scriptFinished:result error:error];
    }];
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
    self.readySignalled = YES;
    self.run.finalURL = self.webView.URL.absoluteString;
    self.run.title = self.webView.title;
    dispatch_semaphore_signal(self.run.ready);
    if (self.run.closeWhenDone)
        [self close];
}

// Dismisses the sheet; the command finishes once the dismissal is complete.
- (void)close {
    if (self.closing)
        return;
    self.closing = YES;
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
    dprintf(fd, "usage: %s [-s FILE.png] [-e JAVASCRIPT] [-w SECONDS] [-T SECONDS] [-c] [-k] [-p] URL\n", name);
}

static void drain_console(TermiosPreviewRun *run, int fd) {
    NSArray<NSDictionary *> *lines;
    @synchronized (run) {
        lines = [run.lines copy];
        [run.lines removeAllObjects];
        run.queuedBytes = 0;
    }
    for (NSDictionary *line in lines)
        guest_print_json(fd, line);
}

int guest_preview_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        preview_usage(stdout_fd, name);
        dprintf(stdout_fd, "Shows an http or https page in a sheet and prints a JSON summary.\n"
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
            dprintf(stderr_fd, "%s: an http or https URL is required\n", name);
            preview_usage(stderr_fd, name);
            return GUEST_EXIT_USAGE;
        }
        // Permission check point: capability "preview", target the URL's host
        // (url.host), after parsing and before anything is shown.
        TermiosPreviewRun *run = [TermiosPreviewRun new];
        run.url = url;
        run.wait = wait;
        run.loadTimeout = timeout;
        run.script = script != NULL ? guest_string(script) : nil;
        run.snapshot = snapshot != NULL;
        run.console = console;
        run.persistent = persistent;
        run.localTarget = local_host(url.host);
        run.closeWhenDone = (snapshot != NULL || script != NULL || console) && !keep;
        run.ready = dispatch_semaphore_create(0);
        run.lines = [NSMutableArray array];
        run.blocked = [NSMutableArray array];

        // The guest thread writes everything: console lines as they are
        // queued, then the summary once the page is ready.
        __block bool reported = false;
        __block int outcome = 0;
        void (^report)(void) = ^{
            drain_console(run, stdout_fd);
            if (reported || dispatch_semaphore_wait(run.ready, DISPATCH_TIME_NOW) != 0)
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
                summary[@"console_dropped"] = @(run.dropped);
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
            guest_print_json(stdout_fd, summary);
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
        if (status != 0)
            return status;
        return reported ? outcome : 1;
    }
}

#endif
