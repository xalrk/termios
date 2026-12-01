// termios-preview: shows a web page, typically one served from the guest, in a
// sheet with a WKWebView, and optionally reports its console output, evaluates
// a script and saves a snapshot so a program can check what the page shows.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>
#include <stdio.h>
#include <string.h>
#import "GuestCommandsSupport.h"

#define PREVIEW_LOAD_TIMEOUT 30
#define PREVIEW_READY_MARGIN 60
#define PREVIEW_CLOSE_WAIT 10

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

@interface TermiosPreviewRun : NSObject
// Set before presenting.
@property NSURL *url;
@property double wait;
@property double loadTimeout;
@property NSString *script;
@property BOOL snapshot;
@property BOOL console;
@property BOOL closeWhenDone;
// Main thread only; -1 once the command has returned.
@property int consoleFd;
// Written on the main thread before ready is signalled.
@property BOOL background;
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
@property dispatch_semaphore_t ready;
@property dispatch_semaphore_t closed;
@property (weak) id controller;
@end

@implementation TermiosPreviewRun
@end

@interface TermiosConsoleHandler : NSObject <WKScriptMessageHandler>
@property (weak) TermiosPreviewRun *run;
@end

@implementation TermiosConsoleHandler

- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message {
    TermiosPreviewRun *run = self.run;
    if (run == nil || run.consoleFd < 0 || ![message.body isKindOfClass:NSDictionary.class])
        return;
    NSDictionary *body = message.body;
    guest_print_json(run.consoleFd, @{
        @"console": [body[@"level"] isKindOfClass:NSString.class] ? body[@"level"] : @"log",
        @"message": [body[@"message"] isKindOfClass:NSString.class] ? body[@"message"] : @"",
    });
}

@end

@interface TermiosPreviewController : UIViewController <WKNavigationDelegate>
@property TermiosPreviewRun *run;
@property WKWebView *webView;
@property UILabel *label;
@property CFTimeInterval started;
@property BOOL loadDone;
@property BOOL readySignalled;
@property BOOL closedSignalled;
@end

@implementation TermiosPreviewController

- (void)viewDidLoad {
    [super viewDidLoad];
    WKWebViewConfiguration *configuration = [WKWebViewConfiguration new];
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
    [self.view addSubview:self.webView];

    self.label = [UILabel new];
    self.label.numberOfLines = 2;
    self.label.textAlignment = NSTextAlignmentCenter;
    self.label.font = [UIFont systemFontOfSize:12];
    self.label.adjustsFontSizeToFitWidth = YES;
    self.navigationItem.titleView = self.label;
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
    NSString *title = self.webView.title.length > 0 ? self.webView.title : @"Loading";
    NSString *address = (self.webView.URL ?: self.run.url).absoluteString;
    self.label.text = [NSString stringWithFormat:@"%@\n%@", title, address];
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

- (void)evaluate {
    if (self.run.script == nil || self.run.error != nil) {
        [self takeSnapshot];
        return;
    }
    [self.webView evaluateJavaScript:self.run.script completionHandler:^(id result, NSError *error) {
        self.run.evaluated = YES;
        if (error != nil) {
            self.run.resultError = error.userInfo[@"WKJavaScriptExceptionMessage"] ?: error.localizedDescription;
        } else if (result == nil) {
            self.run.result = [NSNull null];
        } else if ([NSJSONSerialization isValidJSONObject:@[result]]) {
            self.run.result = result;
        } else {
            self.run.result = [result description];
        }
        [self takeSnapshot];
    }];
}

- (void)takeSnapshot {
    if (!self.run.snapshot) {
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

- (void)close {
    if (self.closedSignalled)
        return;
    self.closedSignalled = YES;
    if (!self.readySignalled) {
        self.run.closedEarly = YES;
        [self.webView stopLoading];
        [self signalReady];
    }
    [self.webView.configuration.userContentController removeScriptMessageHandlerForName:console_handler_name];
    [self.navigationController.presentingViewController dismissViewControllerAnimated:YES completion:nil];
    dispatch_semaphore_signal(self.run.closed);
}

@end

static void preview_usage(int fd, const char *name) {
    dprintf(fd, "usage: %s URL [-s FILE.png] [-e JAVASCRIPT] [-w SECONDS] [-T SECONDS] [-c] [-k]\n", name);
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
                "  -k        keep the sheet open after -s, -e or -c until it is closed\n", PREVIEW_LOAD_TIMEOUT);
        return 0;
    }
    const char *address = NULL, *snapshot = NULL, *script = NULL;
    double wait = 0, timeout = PREVIEW_LOAD_TIMEOUT;
    bool console = false, keep = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            snapshot = argv[++i];
        } else if (strcmp(argv[i], "-e") == 0 && i + 1 < argc) {
            script = argv[++i];
        } else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc && guest_parse_seconds(argv[i + 1], &wait)) {
            i++;
        } else if (strcmp(argv[i], "-T") == 0 && i + 1 < argc && guest_parse_seconds(argv[i + 1], &timeout) &&
                timeout > 0) {
            i++;
        } else if (strcmp(argv[i], "-c") == 0) {
            console = true;
        } else if (strcmp(argv[i], "-k") == 0) {
            keep = true;
        } else if (argv[i][0] != '-' && address == NULL) {
            address = argv[i];
        } else {
            preview_usage(stderr_fd, name);
            return GUEST_EXIT_USAGE;
        }
    }
    @autoreleasepool {
        NSURL *url = address != NULL ? [NSURL URLWithString:guest_string(address)] : nil;
        NSString *scheme = url.scheme.lowercaseString;
        if (url == nil || !([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"])) {
            dprintf(stderr_fd, "%s: an http or https URL is required\n", name);
            preview_usage(stderr_fd, name);
            return GUEST_EXIT_USAGE;
        }
        TermiosPreviewRun *run = [TermiosPreviewRun new];
        run.url = url;
        run.wait = wait;
        run.loadTimeout = timeout;
        run.script = script != NULL ? guest_string(script) : nil;
        run.snapshot = snapshot != NULL;
        run.console = console;
        run.closeWhenDone = (snapshot != NULL || script != NULL || console) && !keep;
        run.consoleFd = stdout_fd;
        run.ready = dispatch_semaphore_create(0);
        run.closed = dispatch_semaphore_create(0);

        dispatch_async(dispatch_get_main_queue(), ^{
            UIViewController *presenter = guest_presenter();
            if (presenter == nil) {
                run.background = YES;
                dispatch_semaphore_signal(run.ready);
                dispatch_semaphore_signal(run.closed);
                return;
            }
            TermiosPreviewController *controller = [TermiosPreviewController new];
            controller.run = run;
            run.controller = controller;
            UINavigationController *navigation = [[UINavigationController alloc] initWithRootViewController:controller];
            // Close only with the button, so the command always learns of it.
            if (@available(iOS 13.0, *))
                navigation.modalInPresentation = YES;
            [presenter presentViewController:navigation animated:YES completion:nil];
        });
        if (!guest_wait(run.ready, timeout + wait + PREVIEW_READY_MARGIN)) {
            dispatch_sync(dispatch_get_main_queue(), ^{
                run.consoleFd = -1;
                [(TermiosPreviewController *) run.controller close];
            });
            if (guest_cancelled())
                return 1;
            dprintf(stderr_fd, "%s: the preview did not respond\n", name);
            return GUEST_EXIT_TIMEOUT;
        }
        if (run.background) {
            dprintf(stderr_fd, "%s: TermiOS is not in the foreground\n", name);
            return GUEST_EXIT_BACKGROUND;
        }

        NSMutableDictionary *summary = [NSMutableDictionary dictionary];
        summary[@"url"] = url.absoluteString;
        summary[@"final_url"] = run.finalURL ?: [NSNull null];
        summary[@"title"] = run.title ?: [NSNull null];
        summary[@"status"] = run.httpStatus > 0 ? @(run.httpStatus) : [NSNull null];
        summary[@"load_ms"] = @((long long) (run.loadSeconds * 1000));
        summary[@"error"] = run.closedEarly ? @"closed before the page loaded" : (run.error ?: [NSNull null]);
        if (script != NULL) {
            summary[@"result"] = run.evaluated && run.result != nil ? run.result : [NSNull null];
            if (run.resultError != nil)
                summary[@"result_error"] = run.resultError;
        }
        if (snapshot != NULL) {
            NSString *error = run.snapshotError;
            if (run.png != nil && !guest_write_file(snapshot, run.png, &error))
                run.png = nil;
            summary[@"snapshot"] = run.png != nil ? guest_string(snapshot) : [NSNull null];
            if (run.png == nil)
                summary[@"snapshot_error"] = error ?: @"no snapshot";
        }
        guest_print_json(stdout_fd, summary);

        // Automated runs close the sheet themselves; otherwise wait for Close.
        bool closed = guest_wait(run.closed, run.closeWhenDone ? PREVIEW_CLOSE_WAIT : 0);
        dispatch_sync(dispatch_get_main_queue(), ^{
            run.consoleFd = -1;
            if (!closed)
                [(TermiosPreviewController *) run.controller close];
        });
        if (run.timedOut)
            return GUEST_EXIT_TIMEOUT;
        if (run.closedEarly || run.error != nil || run.httpStatus >= 400 ||
                (snapshot != NULL && run.png == nil) || run.resultError != nil)
            return 1;
        return 0;
    }
}

#endif
