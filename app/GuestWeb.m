// termios web: a scriptable web view for testing web apps built in the guest.
//
// A named session keeps one WKWebView between commands. It is shown in a sheet,
// or kept in a window behind the terminal with --headless (a web view only
// renders while it is in a window). Commands run on the guest thread and hop
// to the main thread for WebKit work; nothing is written to the guest from
// the main thread. Pages get a fresh non-persistent data store per session
// unless --persistent is given, the navigation rules of termios preview, and
// bounded console and network logs. Driver helpers run in an isolated content
// world (GuestWebDriver.js); console and network reports come from the page's
// own world (GuestWebPage.js) and are best-effort.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#import "GuestCommandsSupport.h"
#import "GuestConsent.h"
#import "GuestPolicy.h"
#import "GuestWebAccess.h"
#import "GuestWebNavigation.h"

#define WEB_LOAD_TIMEOUT 30
#define WEB_WAIT_TIMEOUT 10
#define WEB_CALL_MARGIN 5
#define WEB_QUEUE_LIMIT 1000
#define WEB_SESSION_LIMIT 4
#define WEB_RESULT_LIMIT ((NSUInteger) 1 << 20)
#define WEB_HTML_LIMIT ((NSUInteger) 4 << 20)
#define WEB_PAGE_MAX_HEIGHT 16384
#define WEB_IDLE_QUIET 0.5
#define WEB_MESSAGE_RATE 500
#define WEB_MESSAGE_BYTES ((NSUInteger) 2 << 20)
#define WEB_SNAPSHOT_MAX_PIXELS 16384.0
#define WEB_SNAPSHOT_MAX_AREA (48.0 * 1024 * 1024)
// A full-page PDF larger than this, or with more pages, is refused before it
// is parsed.
#define WEB_PDF_MAX_BYTES ((NSUInteger) 64 << 20)
#define WEB_PDF_MAX_PAGES 64
#define WEB_SLEEP_LIMIT_MS 60000
// A page that changes while the permission question for it is open is asked
// for again, this many times in all.
#define WEB_ASK_LIMIT 3
// An action's status when the page is not the one that was approved: nothing
// was done or printed.
#define WEB_ASK_AGAIN (-1)
#define WEB_CONFIRM_LIMIT 1000
#define WEB_CONFIRM_CHECK 1.0
#define WEB_PROMPT_LIMIT 4000

static NSString *const web_handler_name = @"termiosWeb";
static NSString *const desktop_user_agent =
    @"Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/18.0 Safari/605.1.15";

API_AVAILABLE(ios(14.0))
static WKContentWorld *driver_world(void) {
    return [WKContentWorld worldWithName:@"termios"];
}

// Runs a guest script once in the page's world: as an expression whose
// Promise is awaited when it parses as one, otherwise as plain statements.
// Deciding by parsing first (in a separate world) means a script is never
// run twice, even when it fails with an error that mentions a SyntaxError.
// Main thread.
//
// allowed, when given, is asked again after the parsing, right before the
// script runs; when it says no, the script does not run and done gets
// web_changed. guard is a statement put before the script, or "".
static id web_changed;

static void evaluate_guarded(WKWebView *view, NSString *script, NSString *guard, BOOL (^allowed)(void),
        void (^done)(id value, NSError *error)) {
    if (@available(iOS 14.0, *)) {
        [view callAsyncJavaScript:@"try { new (async function () {}).constructor('return (' + source + '\\n)'); "
                "return true; } catch (e) { return false; }" arguments:@{@"source": script} inFrame:nil
                inContentWorld:[WKContentWorld worldWithName:@"termios-parse"] completionHandler:^(id parses, NSError *error) {
            if (allowed != nil && !allowed()) {
                done(web_changed, nil);
                return;
            }
            if ([parses isKindOfClass:NSNumber.class] && [parses boolValue]) {
                [view callAsyncJavaScript:[NSString stringWithFormat:@"%@return await (\n%@\n);", guard, script] arguments:@{}
                        inFrame:nil inContentWorld:WKContentWorld.pageWorld completionHandler:done];
            } else {
                // A directive counts only as the first statement.
                NSString *start = [script stringByTrimmingCharactersInSet:
                        NSCharacterSet.whitespaceAndNewlineCharacterSet];
                BOOL strict = guard.length > 0 && ([start hasPrefix:@"'use strict'"] ||
                        [start hasPrefix:@"\"use strict\""]);
                [view evaluateJavaScript:[NSString stringWithFormat:@"%@%@%@", strict ? @"'use strict'; " : @"", guard,
                        script] completionHandler:done];
            }
        }];
        return;
    }
    [view evaluateJavaScript:script completionHandler:done];
}

void guest_web_evaluate(WKWebView *view, NSString *script, void (^done)(id value, NSError *error)) {
    evaluate_guarded(view, script, @"", nil, done);
}

static NSString *resource_script(NSString *name) {
    NSString *path = [NSBundle.mainBundle pathForResource:name ofType:@"js"];
    return path != nil ? [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil] : nil;
}

// --- Session ---

// The window behind the terminal that keeps a headless page rendering. It
// never becomes key, so typing stays with the terminal, and assistive
// technologies skip it.
@interface TermiosHiddenWindow : UIWindow
@end

@implementation TermiosHiddenWindow

- (BOOL)canBecomeKeyWindow {
    return NO;
}

@end

// Blocks loads of literal local addresses (frames, fetch, XHR, WebSocket,
// images) from pages whose top-level URL is not local. Names that resolve to
// local addresses are not covered. Compiled once at startup; main thread.
static WKContentRuleList *local_rules;

void guest_web_prepare(void) {
    NSArray<NSString *> *hosts = @[@"127\\.", @"10\\.", @"0\\.", @"192\\.168\\.", @"169\\.254\\.",
            @"172\\.1[6-9]\\.", @"172\\.2[0-9]\\.", @"172\\.3[01]\\.", @"100\\.6[4-9]\\.",
            @"100\\.[7-9][0-9]\\.", @"100\\.1[01][0-9]\\.", @"100\\.12[0-7]\\.", @"localhost[.]?[:/]",
            @"[^/:]*\\.localhost[.]?[:/]", @"[^/:]*\\.local[.]?[:/]", @"\\[::1?\\]", @"\\[f[cd]",
            @"\\[fe[89ab]"];
    NSMutableArray *patterns = [NSMutableArray array];
    for (NSString *host in hosts)
        [patterns addObject:[@"^[a-z]+://" stringByAppendingString:host]];
    NSMutableArray *rules = [NSMutableArray array];
    for (NSString *pattern in patterns)
        [rules addObject:@{@"trigger": @{@"url-filter": pattern, @"unless-top-url": patterns},
                @"action": @{@"type": @"block"}}];
    NSData *json = [NSJSONSerialization dataWithJSONObject:rules options:0 error:nil];
    NSString *encoded = [[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding];
    dispatch_async(dispatch_get_main_queue(), ^{
        [WKContentRuleListStore.defaultStore compileContentRuleListForIdentifier:@"termios-local-addresses"
                encodedContentRuleList:encoded completionHandler:^(WKContentRuleList *list, NSError *error) {
            if (list == nil)
                NSLog(@"termios web: local address rules not compiled: %@", error);
            local_rules = list;
        }];
    });
}

@class TermiosWebSession;

// The user's permission for one action on one document. The host is the one
// scripts see in location.hostname, "" for a page without one.
@interface TermiosWebApproval : NSObject
@property unsigned long document;
@property BOOL runsInPage;
@property (copy) NSString *host;
@end

@implementation TermiosWebApproval
@end

// Page-world messages are untrusted: a page posting more than
// WEB_MESSAGE_RATE messages or WEB_MESSAGE_BYTES in one second loses its
// logging for the rest of the session, so it cannot load the main thread.
@interface TermiosWebHandler : NSObject <WKScriptMessageHandler>
@property (weak) TermiosWebSession *session;
@property CFTimeInterval windowStart;
@property NSUInteger messages;
@property NSUInteger bytes;
@property BOOL stopped;
@end

API_AVAILABLE(ios(14.0))
@interface TermiosWebSession : NSObject <WKNavigationDelegate, WKUIDelegate>
@property NSString *name;
@property WKWebView *webView;
@property UIWindow *window;
@property UINavigationController *sheet;
@property UILabel *hostLabel;
@property BOOL persistent;
@property BOOL localTarget;
// The host of the latest navigation the permission broker approved.
@property (copy) NSString *approvedHost;
// The address of the document that is shown. Read when WebKit shows it, and
// again only while nothing else loads: during a load webView.URL is the
// address to come.
@property NSURL *pageURL;
@property BOOL pageURLKnown;
// Keeps the navigation that page.navigation names, so that the address is
// not used again for another one.
@property WKNavigation *pendingNavigation;
@property BOOL fixedViewport;
@property CGSize viewport;
@property NSInteger httpStatus;
@property NSString *loadError;
@property (copy) void (^navigationDone)(NSString *error);
@property NSMutableArray<NSString *> *blocked;
@property NSMutableArray<NSDictionary *> *console;
@property NSMutableArray<NSDictionary *> *network;
@property NSUInteger consoleSeq;
@property NSUInteger networkSeq;
@property NSUInteger consoleDropped;
@property NSUInteger networkDropped;
@property NSMutableDictionary<NSString *, NSMutableDictionary *> *inflight;
// The document each page that sent a message was shown as, by the name the
// page's script gave itself.
@property NSMutableDictionary<NSString *, NSNumber *> *pages;
// The response of a main page that is not shown yet: its entry is logged with
// the document it becomes.
@property NSMutableDictionary *arriving;
@property CFTimeInterval lastActivity;
@property CFTimeInterval navigationStarted;
@property (readonly) BOOL shown;
@property (readonly) NSString *mode;
- (instancetype)initWithName:(NSString *)name persistent:(BOOL)persistent viewport:(CGSize)viewport
                   userAgent:(NSString *)userAgent;
- (void)applyUserAgent:(NSString *)agent;
- (void)layout;
- (BOOL)hostHeadless;
- (UINavigationController *)makeSheet;
- (void)close;
- (void)received:(NSDictionary *)body frame:(WKFrameInfo *)frame document:(unsigned long)document;
- (unsigned long)documentOfMessage:(NSDictionary *)body;
- (void)navigateWith:(WKNavigation *(^)(void))start done:(void (^)(NSString *error))done;
- (void)loggingStopped;
- (enum web_step)stepFor:(TermiosWebApproval *)approval;
- (BOOL)permits:(TermiosWebApproval *)approval;
- (TermiosWebApproval *)approvalForPage:(BOOL)runsInPage;
- (void)loadingStopped;
@property NSUInteger navigationSerial;
@property WKContentMode contentMode;
@property id disconnectObserver;
@end

static NSString *string_value(id value, NSUInteger limit);

// Sessions by name; main thread only.
API_AVAILABLE(ios(14.0))
static NSMutableDictionary<NSString *, TermiosWebSession *> *web_sessions;

@implementation TermiosWebHandler

- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message {
    if (@available(iOS 14.0, *)) {
        if (self.stopped)
            return;
        CFTimeInterval now = CACurrentMediaTime();
        if (now - self.windowStart >= 1) {
            self.windowStart = now;
            self.messages = 0;
            self.bytes = 0;
        }
        self.messages++;
        if ([message.body isKindOfClass:NSDictionary.class]) {
            for (id value in [message.body allValues])
                self.bytes += [value isKindOfClass:NSString.class] ? [value length] : 16;
        }
        TermiosWebSession *session = self.session;
        if (self.messages > WEB_MESSAGE_RATE || self.bytes > WEB_MESSAGE_BYTES) {
            self.stopped = YES;
            [controller removeScriptMessageHandlerForName:message.name contentWorld:WKContentWorld.pageWorld];
            [session loggingStopped];
            return;
        }
        if (session != nil && [message.body isKindOfClass:NSDictionary.class])
            [session received:message.body frame:message.frameInfo document:[session documentOfMessage:message.body]];
    }
}

@end

@implementation TermiosWebSession {
    struct web_page _page;
    struct web_questions _questions;
    void (^_questionHandler)(NSString *);
    UIAlertController *_questionAlert;
}

// --- The shown document (main thread) ---

// The host as scripts of the page read it.
static NSString *script_host(NSURL *url) {
    NSString *host = url.host.lowercaseString ?: @"";
    if ([host containsString:@":"] && ![host hasPrefix:@"["])
        host = [NSString stringWithFormat:@"[%@]", host];
    return host;
}

- (enum web_step)stepFor:(TermiosWebApproval *)approval {
    if (!_page.pending && _page.document > 0) {
        NSURL *url = self.webView.URL;
        if (!self.pageURLKnown) {
            self.pageURL = url;
            self.pageURLKnown = YES;
        } else if ([script_host(url) isEqualToString:script_host(self.pageURL)] &&
                web_address_kind(url.absoluteString.UTF8String) ==
                        web_address_kind(self.pageURL.absoluteString.UTF8String)) {
            // The page changed its own address (a fragment, pushState).
            self.pageURL = url;
        } else if (!_page.ended) {
            // WebKit already speaks of another page.
            return WEB_STEP_WAIT;
        }
    }
    return web_page_step(&_page, approval.document, approval.runsInPage);
}

// Asked right before every action, in the same turn of the main thread.
- (BOOL)permits:(TermiosWebApproval *)approval {
    return [self stepFor:approval] == WEB_STEP_GO;
}

// What to ask the user for: the document shown now.
- (TermiosWebApproval *)approvalForPage:(BOOL)runsInPage {
    TermiosWebApproval *approval = [TermiosWebApproval new];
    approval.document = _page.document;
    approval.runsInPage = runsInPage;
    approval.host = script_host(self.pageURL);
    return approval;
}

- (void)loadingStarted:(WKNavigation *)navigation {
    self.pendingNavigation = navigation;
    web_page_started(&_page, (__bridge const void *) navigation);
}

- (void)loadingStopped:(WKNavigation *)navigation {
    web_page_stopped(&_page, (__bridge const void *) navigation);
    if (!_page.pending)
        self.pendingNavigation = nil;
}

- (void)loadingStopped {
    [self loadingStopped:nil];
}

// The process or the session is gone: approvals for its page end too.
- (void)pageEnded {
    web_page_ended(&_page);
    self.pendingNavigation = nil;
    [self endQuestion];
}

// --- alert(), confirm(), and prompt() of a shown page (main thread) ---

// answer is nil for no, else what was typed ("" where nothing can be).
- (void)answerQuestion:(NSString *)answer serial:(unsigned long)serial {
    if (!web_question_answer(&_questions, serial))
        return;
    void (^handler)(NSString *) = _questionHandler;
    _questionHandler = nil;
    _questionAlert = nil;
    handler(answer);
}

// The page or its sheet goes away: the open question is answered no.
- (void)endQuestion {
    [self answerQuestion:nil serial:_questions.serial];
}

// The page goes away under its sheet, which stays.
- (void)dropQuestion {
    UIAlertController *alert = _questionAlert;
    [self endQuestion];
    [alert.presentingViewController dismissViewControllerAnimated:YES completion:nil];
}

// An alert that UIKit did not present, or that was torn down with what it
// was presented on, never calls its buttons; the page still gets an answer.
// It has to be gone twice in a row: a button is called just after its alert
// has left the screen.
- (void)watchQuestion:(unsigned long)serial gone:(BOOL)gone {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (WEB_CONFIRM_CHECK * NSEC_PER_SEC)),
            dispatch_get_main_queue(), ^{
        if (!self->_questions.open || self->_questions.serial != serial)
            return;
        BOOL missing = self->_questionAlert.presentingViewController == nil;
        if (gone && missing)
            [self answerQuestion:nil serial:serial];
        else
            [self watchQuestion:serial gone:missing];
    });
}

- (BOOL)canAsk {
    return self.shown && self.sheet.presentedViewController == nil && !self.sheet.isBeingDismissed &&
            !self.sheet.isBeingPresented && self.sheet.view.window != nil && !guest_consent_showing() &&
            UIApplication.sharedApplication.applicationState == UIApplicationStateActive;
}

// Settles a dialog of a page: handler is called once, with nil for no. In a
// session behind the terminal the answer is automatic. defaultText is for
// prompt() only.
- (void)ask:(enum web_dialog)kind message:(NSString *)message defaultText:(NSString *)defaultText
        frame:(WKFrameInfo *)frame handler:(void (^)(NSString *))handler {
    enum web_confirm decision = web_confirm_decide(&_questions, self.shown, [self canAsk]);
    if (decision == WEB_CONFIRM_YES) {
        handler(defaultText ?: @"");
        return;
    }
    if (decision == WEB_CONFIRM_NO) {
        // A page that asks in a loop waits a little for each answer, so that
        // it does not keep the main thread busy.
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (0.25 * NSEC_PER_SEC)),
                dispatch_get_main_queue(), ^{
            handler(nil);
        });
        return;
    }
    // The frame's own origin, so never the address of a page still loading.
    NSString *origin = frame.securityOrigin.host;
    NSString *host = frame.isMainFrame ? origin : self.pageURL.host;
    NSInteger port = frame.isMainFrame ? frame.securityOrigin.port : self.pageURL.port.integerValue;
    if (host.length == 0)
        host = @"Web page";
    else if (port > 0)
        host = [NSString stringWithFormat:@"%@:%ld", host, (long) port];
    NSString *text = string_value(message, WEB_CONFIRM_LIMIT);
    if (!frame.isMainFrame) {
        text = [NSString stringWithFormat:@"From %@, inside this page:\n%@", origin.length > 0 ? origin :
                @"a frame", text];
    }
    unsigned long serial = web_question_open(&_questions);
    _questionHandler = [handler copy];
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:host message:text
            preferredStyle:UIAlertControllerStyleAlert];
    if (kind == WEB_DIALOG_PROMPT)
        [alert addTextFieldWithConfigurationHandler:^(UITextField *field) {
            field.text = string_value(defaultText, WEB_PROMPT_LIMIT);
        }];
    if (kind != WEB_DIALOG_ALERT)
        [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel
                handler:^(UIAlertAction *action) {
            [self answerQuestion:nil serial:serial];
        }]];
    __weak UIAlertController *asked = alert;
    [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault
            handler:^(UIAlertAction *action) {
        [self answerQuestion:asked.textFields.firstObject.text ?: @"" serial:serial];
    }]];
    if (decision == WEB_CONFIRM_ASK_OR_STOP)
        [alert addAction:[UIAlertAction actionWithTitle:kind == WEB_DIALOG_ALERT ? @"Stop Showing These" :
                @"Cancel and Stop Asking" style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
            self->_questions.stopped = true;
            [self answerQuestion:nil serial:serial];
        }]];
    _questionAlert = alert;
    [self.sheet presentViewController:alert animated:YES completion:nil];
    [self watchQuestion:serial gone:NO];
}

- (instancetype)initWithName:(NSString *)name persistent:(BOOL)persistent viewport:(CGSize)viewport
                   userAgent:(NSString *)userAgent {
    if (self = [super init]) {
        self.name = name;
        self.persistent = persistent;
        self.viewport = viewport;
        self.blocked = [NSMutableArray array];
        self.console = [NSMutableArray array];
        self.network = [NSMutableArray array];
        self.inflight = [NSMutableDictionary dictionary];
        self.pages = [NSMutableDictionary dictionary];
        WKWebViewConfiguration *configuration = [WKWebViewConfiguration new];
        configuration.websiteDataStore = persistent ? WKWebsiteDataStore.defaultDataStore :
                WKWebsiteDataStore.nonPersistentDataStore;
        WKUserContentController *content = configuration.userContentController;
        TermiosWebHandler *handler = [TermiosWebHandler new];
        handler.session = self;
        [content addScriptMessageHandler:handler contentWorld:WKContentWorld.pageWorld name:web_handler_name];
        NSString *page = resource_script(@"GuestWebPage"), *driver = resource_script(@"GuestWebDriver");
        if (page != nil)
            [content addUserScript:[[WKUserScript alloc] initWithSource:page
                    injectionTime:WKUserScriptInjectionTimeAtDocumentStart forMainFrameOnly:NO
                   inContentWorld:WKContentWorld.pageWorld]];
        if (driver != nil)
            [content addUserScript:[[WKUserScript alloc] initWithSource:driver
                    injectionTime:WKUserScriptInjectionTimeAtDocumentStart forMainFrameOnly:YES
                   inContentWorld:driver_world()]];
        if (local_rules != nil)
            [content addContentRuleList:local_rules];
        guest_web_limit_geolocation(content);
        self.contentMode = WKContentModeRecommended;
        self.webView = [[WKWebView alloc] initWithFrame:CGRectMake(0, 0, viewport.width, viewport.height)
                                          configuration:configuration];
        self.webView.navigationDelegate = self;
        self.webView.UIDelegate = self;
        [self applyUserAgent:userAgent];
        // A session whose scene goes away (an iPad window closed, or iOS
        // discarding a background scene) would render nothing; close it.
        __weak TermiosWebSession *weak = self;
        self.disconnectObserver = [NSNotificationCenter.defaultCenter
                addObserverForName:UISceneDidDisconnectNotification object:nil queue:NSOperationQueue.mainQueue
                        usingBlock:^(NSNotification *note) {
            TermiosWebSession *session = weak;
            UIScene *scene = note.object;
            if (session == nil || !(session.window.windowScene == scene ||
                    session.sheet.view.window.windowScene == scene))
                return;
            [session close];
            if (web_sessions[session.name] == session)
                [web_sessions removeObjectForKey:session.name];
        }];
    }
    return self;
}

- (void)applyUserAgent:(NSString *)agent {
    if (agent == nil)
        return;
    // webView.configuration is a copy, so the content mode is applied per
    // navigation in decidePolicyForNavigationAction:preferences:.
    if ([agent isEqualToString:@"phone"]) {
        self.webView.customUserAgent = nil;
        self.contentMode = WKContentModeMobile;
    } else if ([agent isEqualToString:@"desktop"]) {
        self.webView.customUserAgent = desktop_user_agent;
        self.contentMode = WKContentModeDesktop;
    } else {
        self.webView.customUserAgent = agent;
    }
}

- (BOOL)shown {
    return self.sheet.presentingViewController != nil;
}

- (NSString *)mode {
    return self.shown ? @"shown" : @"headless";
}

- (UIWindowScene *)scene {
    for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
        if ([scene isKindOfClass:UIWindowScene.class] && scene.activationState == UISceneActivationStateForegroundActive)
            return (UIWindowScene *) scene;
    }
    return nil;
}

- (void)layout {
    UIView *host = self.webView.superview;
    if (host == nil)
        return;
    if (self.fixedViewport || self.sheet == nil)
        self.webView.frame = CGRectMake(0, 0, self.viewport.width, self.viewport.height);
    else
        self.webView.frame = host.bounds;
    self.webView.autoresizingMask = self.fixedViewport || self.sheet == nil ? UIViewAutoresizingNone :
            UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
}

// Behind the terminal, in a window of its own: it keeps rendering while the
// app is in the foreground, without covering anything or taking touches.
- (BOOL)hostHeadless {
    UIWindowScene *scene = [self scene];
    if (scene == nil)
        return NO;
    [self endQuestion];
    [self.sheet.presentingViewController dismissViewControllerAnimated:YES completion:nil];
    self.sheet = nil;
    if (self.window != nil && self.window.windowScene != scene) {
        self.window.hidden = YES;
        self.window = nil;
    }
    if (self.window == nil) {
        self.window = [[TermiosHiddenWindow alloc] initWithWindowScene:scene];
        self.window.windowLevel = UIWindowLevelNormal - 1;
        self.window.userInteractionEnabled = NO;
        self.window.accessibilityElementsHidden = YES;
        self.window.rootViewController = [UIViewController new];
    }
    self.window.frame = CGRectMake(0, 0, self.viewport.width, self.viewport.height);
    [self.window.rootViewController.view addSubview:self.webView];
    self.window.hidden = NO;
    [self layout];
    return YES;
}

// The sheet for a shown session; the caller presents it through
// guest_run_ui, so it takes its turn with other commands' sheets and alerts.
- (UINavigationController *)makeSheet {
    UIViewController *controller = [UIViewController new];
    controller.view.backgroundColor = UIColor.systemBackgroundColor;
    UILabel *title = [UILabel new];
    title.text = [NSString stringWithFormat:@"Web session %@", self.name];
    title.font = [UIFont boldSystemFontOfSize:14];
    title.textAlignment = NSTextAlignmentCenter;
    self.hostLabel = [UILabel new];
    self.hostLabel.font = [UIFont systemFontOfSize:12];
    self.hostLabel.textAlignment = NSTextAlignmentCenter;
    self.hostLabel.lineBreakMode = NSLineBreakByTruncatingHead;
    UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[title, self.hostLabel]];
    stack.axis = UILayoutConstraintAxisVertical;
    stack.frame = CGRectMake(0, 0, 240, 36);
    controller.navigationItem.titleView = stack;
    controller.navigationItem.leftBarButtonItem = [[UIBarButtonItem alloc] initWithTitle:@"Close"
            style:UIBarButtonItemStyleDone target:self action:@selector(closeTapped)];
    controller.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc] initWithTitle:@"Hide"
            style:UIBarButtonItemStylePlain target:self action:@selector(hostHeadless)];
    [controller.view addSubview:self.webView];
    UINavigationController *navigation = [[UINavigationController alloc] initWithRootViewController:controller];
    navigation.modalInPresentation = YES;
    self.window.hidden = YES;
    self.sheet = navigation;
    _questions.asked = 0;
    _questions.stopped = false;
    [self layout];
    [self updateLabel];
    return navigation;
}

- (void)closeTapped {
    [self close];
    [web_sessions removeObjectForKey:self.name];
}

- (void)close {
    [self pageEnded];
    [self.webView stopLoading];
    [self.webView.configuration.userContentController removeAllScriptMessageHandlers];
    [self.webView removeFromSuperview];
    [self.sheet.presentingViewController dismissViewControllerAnimated:YES completion:nil];
    self.sheet = nil;
    self.window.hidden = YES;
    self.window = nil;
    // The guest thread may hold the last reference; UIKit objects are let go
    // here, on the main thread.
    self.hostLabel = nil;
    if (self.disconnectObserver != nil) {
        [NSNotificationCenter.defaultCenter removeObserver:self.disconnectObserver];
        self.disconnectObserver = nil;
    }
    if (self.navigationDone != nil) {
        void (^done)(NSString *) = self.navigationDone;
        self.navigationDone = nil;
        done(@"the session was closed");
    }
}

- (void)updateLabel {
    NSURL *url = self.webView.URL;
    NSString *host = url.host.length > 0 ? url.host : (url.absoluteString ?: @"");
    if (url.port != nil)
        host = [NSString stringWithFormat:@"%@:%@", host, url.port];
    self.hostLabel.text = [url.scheme.lowercaseString isEqualToString:@"https"] || url == nil ? host :
            [@"Not secure · " stringByAppendingString:host];
}

// --- Logs (main thread) ---

// Every entry keeps the document it came from: only those of the page an
// action was approved for are given back (web_log).
- (void)append:(NSMutableDictionary *)entry to:(NSMutableArray *)queue console:(BOOL)console
      document:(unsigned long)document {
    if (document == WEB_DOCUMENT_NONE)
        return;
    entry[@"document"] = @(document);
    NSUInteger seq = console ? ++self.consoleSeq : ++self.networkSeq;
    entry[@"seq"] = @(seq);
    entry[@"time"] = @((long long) (NSDate.date.timeIntervalSince1970 * 1000));
    [queue addObject:entry];
    // The oldest entries go first, so --since polling sees the newest.
    while (queue.count > WEB_QUEUE_LIMIT) {
        [queue removeObjectAtIndex:0];
        if (console)
            self.consoleDropped++;
        else
            self.networkDropped++;
    }
}

// Page-supplied values: only strings and numbers are read, and never
// described in full before shortening.
static NSString *string_value(id value, NSUInteger limit) {
    NSString *text = [value isKindOfClass:NSString.class] ? value :
            [value isKindOfClass:NSNumber.class] ? [value stringValue] : @"";
    return text.length > limit ? [text substringToIndex:limit] : text;
}

static NSNumber *number_value(id value) {
    return [value isKindOfClass:NSNumber.class] && isfinite([value doubleValue]) ? value : @0;
}

- (void)loggingStopped {
    [self append:[@{@"level": @"termios", @"message": @"console and network logging stopped: the page sent too many "
            "messages", @"origin": @"termios", @"frame": @"main"} mutableCopy] to:self.console console:YES
          document:_page.document];
    [self.inflight removeAllObjects];
}

// A host as pages and scripts give it, against that of the shown page.
- (BOOL)showsHost:(NSString *)host {
    if (_page.document == 0)
        return host.length == 0;
    NSURL *named = host.length > 0 ? [NSURL URLWithString:[NSString stringWithFormat:@"http://%@/",
            [host containsString:@":"] && ![host hasPrefix:@"["] ? [NSString stringWithFormat:@"[%@]", host] : host]] : nil;
    return self.pageURLKnown && (host.length == 0 || named != nil) &&
            [script_host(named) isEqualToString:script_host(self.pageURL)];
}

- (unsigned long)documentOfMessage:(NSDictionary *)body {
    NSString *name = string_value(body[@"page"], 64);
    NSNumber *seen = self.pages[name];
    unsigned long document = web_message_document(&_page, seen != nil ? seen.unsignedLongValue : WEB_DOCUMENT_NONE,
            [self showsHost:string_value(body[@"host"], 255)]);
    if (seen == nil && name.length > 0 && self.pages.count < WEB_QUEUE_LIMIT)
        self.pages[name] = @(document);
    return document;
}

// Dialogs come from WebKit, with the frame that asks.
- (void)receivedDialog:(NSString *)level message:(NSString *)message frame:(WKFrameInfo *)frame {
    BOOL here = !frame.isMainFrame || [self showsHost:frame.securityOrigin.host];
    [self received:@{@"kind": @"console", @"level": level, @"message": message ?: @""} frame:frame
          document:web_message_document(&_page, WEB_DOCUMENT_NONE, here)];
}

- (void)received:(NSDictionary *)body frame:(WKFrameInfo *)frame document:(unsigned long)document {
    NSString *kind = string_value(body[@"kind"], 20);
    self.lastActivity = CACurrentMediaTime();
    if ([kind isEqualToString:@"console"]) {
        WKSecurityOrigin *origin = frame.securityOrigin;
        NSString *originText = origin.host.length > 0 ? (origin.port > 0 ?
                [NSString stringWithFormat:@"%@://%@:%ld", origin.protocol, origin.host, (long) origin.port] :
                [NSString stringWithFormat:@"%@://%@", origin.protocol, origin.host]) : @"null";
        [self append:[@{@"level": string_value(body[@"level"], 32), @"message": string_value(body[@"message"], 8192),
                @"origin": originText, @"frame": frame.isMainFrame ? @"main" : @"sub"} mutableCopy]
                  to:self.console console:YES document:document];
    } else if ([kind isEqualToString:@"request"]) {
        if (document != _page.document)
            return;
        // At the limit the oldest request is forgotten, so a page cannot
        // stop request logging or wait --idle for good.
        if (self.inflight.count >= WEB_QUEUE_LIMIT) {
            NSString *oldest = nil;
            double started = INFINITY;
            for (NSString *key in self.inflight) {
                double value = [self.inflight[key][@"started"] doubleValue];
                if (value < started) {
                    started = value;
                    oldest = key;
                }
            }
            if (oldest != nil)
                [self.inflight removeObjectForKey:oldest];
        }
        NSString *identifier = string_value(body[@"id"], 64);
        self.inflight[identifier] = [@{@"type": string_value(body[@"type"], 20),
                @"method": string_value(body[@"method"], 16), @"url": string_value(body[@"url"], 2048),
                @"started": @(CACurrentMediaTime())} mutableCopy];
    } else if ([kind isEqualToString:@"response"]) {
        NSString *identifier = string_value(body[@"id"], 64);
        NSMutableDictionary *entry = self.inflight[identifier];
        if (entry == nil)
            return;
        [self.inflight removeObjectForKey:identifier];
        entry[@"duration_ms"] = @((long long) ((CACurrentMediaTime() - [entry[@"started"] doubleValue]) * 1000));
        [entry removeObjectForKey:@"started"];
        entry[@"status"] = number_value(body[@"status"]);
        entry[@"error"] = body[@"error"] != nil && body[@"error"] != [NSNull null] ? string_value(body[@"error"], 500) :
                [NSNull null];
        [self append:entry to:self.network console:NO document:document];
    } else if ([kind isEqualToString:@"resource"]) {
        [self append:[@{@"type": string_value(body[@"type"], 20), @"method": @"GET",
                @"url": string_value(body[@"url"], 2048),
                @"status": number_value(body[@"status"]), @"duration_ms": number_value(body[@"duration_ms"]),
                @"size": number_value(body[@"size"])} mutableCopy]
                  to:self.network console:NO document:document];
    }
}

// --- Navigation (main thread) ---

- (void)navigateWith:(WKNavigation *(^)(void))start done:(void (^)(NSString *error))done {
    if (self.navigationDone != nil) {
        void (^previous)(NSString *) = self.navigationDone;
        self.navigationDone = nil;
        previous(@"replaced by a newer navigation");
    }
    self.httpStatus = 0;
    self.loadError = nil;
    [self.blocked removeAllObjects];
    self.navigationStarted = CACurrentMediaTime();
    self.navigationDone = done;
    NSUInteger serial = ++self.navigationSerial;
    [self loadingStarted:start()];
    [self watchNavigation:serial idle:0];
}

// Same-document navigations (fragments, pushState history) and navigations
// the policy cancels before they start get no finish or fail callback. The
// navigation counts as finished once the view has not been loading for two
// checks in a row.
- (void)watchNavigation:(NSUInteger)serial idle:(int)idle {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (0.25 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        if (self.navigationDone == nil || self.navigationSerial != serial)
            return;
        int quiet = self.webView.isLoading ? 0 : idle + 1;
        if (quiet >= 2) {
            [self loadingStopped];
            [self finishNavigation:self.blocked.count > 0 ? @"navigation blocked by policy" : nil];
            return;
        }
        [self watchNavigation:serial idle:quiet];
    });
}

- (void)finishNavigation:(NSString *)error {
    self.loadError = error;
    self.lastActivity = CACurrentMediaTime();
    [self updateLabel];
    void (^done)(NSString *) = self.navigationDone;
    self.navigationDone = nil;
    if (done != nil)
        done(error);
}

- (void)webView:(WKWebView *)webView decidePolicyForNavigationAction:(WKNavigationAction *)action
        preferences:(WKWebpagePreferences *)preferences
        decisionHandler:(void (^)(WKNavigationActionPolicy, WKWebpagePreferences *))decisionHandler {
    preferences.preferredContentMode = self.contentMode;
    NSURL *url = action.request.URL;
    NSString *scheme = url.scheme.lowercaseString;
    bool main_frame = action.targetFrame == nil || action.targetFrame.isMainFrame;
    bool web = [scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"];
    bool allowed = web || [url.absoluteString isEqualToString:@"about:blank"] ||
            [url.absoluteString isEqualToString:@"about:srcdoc"] ||
            (!main_frame && ([scheme isEqualToString:@"data"] || [scheme isEqualToString:@"blob"]));
    if (allowed && main_frame && web && !self.localTarget && guest_local_host(url.host))
        allowed = false;
    // Links, redirects and scripts move the page by themselves: away from the
    // host the guest's command was approved for, the broker must already
    // allow the destination (it never prompts here).
    if (allowed && main_frame && web && ![url.host.lowercaseString isEqualToString:self.approvedHost] &&
            !guest_policy_web_navigation_allowed(url.absoluteString.UTF8String, self.persistent))
        allowed = false;
    if (!allowed && self.blocked.count < 20)
        [self.blocked addObject:string_value(url.absoluteString, 200)];
    decisionHandler(allowed ? GuestNavigationActionPolicyAllowHere : WKNavigationActionPolicyCancel, preferences);
}

// Camera, microphone and motion requests from the page: denied unless the
// app's own capability allows them now, and then WebKit's prompt still asks
// in a shown session; a headless page has nobody to answer, so it is denied
// (guest_web_device_decision).
- (void)webView:(WKWebView *)webView requestMediaCapturePermissionForOrigin:(WKSecurityOrigin *)origin
        initiatedByFrame:(WKFrameInfo *)frame type:(WKMediaCaptureType)type
        decisionHandler:(void (^)(WKPermissionDecision))decisionHandler API_AVAILABLE(ios(15.0)) {
    decisionHandler(guest_web_capture_decision(self.shown, type, origin));
}

- (void)webView:(WKWebView *)webView requestDeviceOrientationAndMotionPermissionForOrigin:(WKSecurityOrigin *)origin
        initiatedByFrame:(WKFrameInfo *)frame
        decisionHandler:(void (^)(WKPermissionDecision))decisionHandler API_AVAILABLE(ios(15.0)) {
    decisionHandler(guest_web_device_decision(self.shown, false, false, true, origin));
}

- (WKWebView *)webView:(WKWebView *)webView createWebViewWithConfiguration:(WKWebViewConfiguration *)configuration
        forNavigationAction:(WKNavigationAction *)action windowFeatures:(WKWindowFeatures *)features {
    if (action.request.URL != nil)
        [webView loadRequest:action.request];
    return nil;
}

// Page dialogs of a session behind the terminal are answered automatically so
// a script never blocks: alerts are dismissed, confirm() returns true and
// prompt() its default text. In a shown session the user answers them; one
// that cannot be shown is dismissed, and returns false or null. Each one is
// logged as a console entry.
- (void)webView:(WKWebView *)webView runJavaScriptAlertPanelWithMessage:(NSString *)message
        initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(void))completionHandler {
    [self receivedDialog:@"alert" message:message frame:frame];
    [self ask:WEB_DIALOG_ALERT message:message defaultText:nil frame:frame handler:^(NSString *answer) {
        completionHandler();
    }];
}

- (void)webView:(WKWebView *)webView runJavaScriptConfirmPanelWithMessage:(NSString *)message
        initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(BOOL))completionHandler {
    [self receivedDialog:@"confirm" message:message frame:frame];
    [self ask:WEB_DIALOG_CONFIRM message:message defaultText:nil frame:frame handler:^(NSString *answer) {
        completionHandler(answer != nil);
    }];
}

- (void)webView:(WKWebView *)webView runJavaScriptTextInputPanelWithPrompt:(NSString *)prompt
        defaultText:(NSString *)defaultText initiatedByFrame:(WKFrameInfo *)frame
        completionHandler:(void (^)(NSString *))completionHandler {
    [self receivedDialog:@"prompt" message:prompt frame:frame];
    [self ask:WEB_DIALOG_PROMPT message:prompt defaultText:defaultText frame:frame handler:completionHandler];
}

- (void)webView:(WKWebView *)webView decidePolicyForNavigationResponse:(WKNavigationResponse *)response
        decisionHandler:(void (^)(WKNavigationResponsePolicy))decisionHandler {
    if (response.isForMainFrame && [response.response isKindOfClass:NSHTTPURLResponse.class]) {
        NSInteger status = ((NSHTTPURLResponse *) response.response).statusCode;
        self.httpStatus = status;
        self.arriving = [@{@"type": @"document", @"method": @"GET",
                @"url": string_value(response.response.URL.absoluteString, 2048), @"status": @(status),
                @"duration_ms": @((long long) ((CACurrentMediaTime() - self.navigationStarted) * 1000))} mutableCopy];
    }
    decisionHandler(WKNavigationResponsePolicyAllow);
}

- (void)webView:(WKWebView *)webView didStartProvisionalNavigation:(WKNavigation *)navigation {
    [self loadingStarted:navigation];
}

- (void)webView:(WKWebView *)webView didCommitNavigation:(WKNavigation *)navigation {
    [self dropQuestion];
    web_page_committed(&_page, (__bridge const void *) navigation);
    if (!_page.pending)
        self.pendingNavigation = nil;
    // With another load already asked for, the view gives that one's address;
    // this document's is read once the load is over (stepFor:).
    self.pageURLKnown = !_page.pending;
    self.pageURL = _page.pending ? nil : webView.URL;
    // The page just left may still send a message; older ones do not.
    for (NSString *name in self.pages.allKeys) {
        if (self.pages[name].unsignedLongValue + 1 < _page.document)
            [self.pages removeObjectForKey:name];
    }
    if (self.arriving != nil)
        [self append:self.arriving to:self.network console:NO document:_page.document];
    self.arriving = nil;
    // Requests of the previous document never answer.
    [self.inflight removeAllObjects];
    [self updateLabel];
}

- (void)webView:(WKWebView *)webView didFinishNavigation:(WKNavigation *)navigation {
    [self loadingStopped:navigation];
    [self finishNavigation:nil];
}

- (void)failed:(NSError *)error {
    if ([error.domain isEqualToString:NSURLErrorDomain] && error.code == NSURLErrorCancelled && self.blocked.count == 0)
        return;
    NSString *text = self.blocked.count > 0 && error.code == NSURLErrorCancelled ? @"navigation blocked by policy" :
            [NSString stringWithFormat:@"%@ (%@ %ld)", error.localizedDescription, error.domain, (long) error.code];
    self.arriving = nil;
    // Logged for the page that stays, if the address is on its host.
    NSString *address = string_value(error.userInfo[NSURLErrorFailingURLStringErrorKey], 2048);
    BOOL here = [self showsHost:[NSURL URLWithString:address].host];
    [self append:[@{@"type": @"document", @"method": @"GET",
            @"url": address, @"status": @0,
            @"error": text} mutableCopy] to:self.network console:NO
          document:web_message_document(&_page, WEB_DOCUMENT_NONE, here)];
    [self finishNavigation:text];
}

- (void)webView:(WKWebView *)webView didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    [self loadingStopped:navigation];
    [self failed:error];
}

- (void)webView:(WKWebView *)webView didFailNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    [self loadingStopped:navigation];
    [self failed:error];
}

- (void)webViewWebContentProcessDidTerminate:(WKWebView *)webView {
    [self dropQuestion];
    [self pageEnded];
    [self finishNavigation:@"web content process terminated"];
}

@end

// --- Guest side ---

// Runs start on the main thread and waits for it to call done with a result;
// nil on timeout or cancellation.
static id on_main_async(double seconds, void (^start)(void (^done)(id result))) {
    dispatch_semaphore_t finished = dispatch_semaphore_create(0);
    __block id result = nil;
    __block BOOL called = NO;
    dispatch_async(dispatch_get_main_queue(), ^{
        start(^(id value) {
            if (called)
                return;
            called = YES;
            result = value;
            dispatch_semaphore_signal(finished);
        });
    });
    if (!guest_wait(finished, seconds))
        return nil;
    return result;
}

static int web_fail(int fd, NSString *code, NSString *message, int status);

// Presents a session's sheet with the same serialisation as other commands:
// exit 6 while another sheet or alert is up, 3 in the background. On failure
// the session goes back behind the terminal.
API_AVAILABLE(ios(14.0))
static int web_present(TermiosWebSession *session, int stderr_fd, const char *name) {
    int status = guest_run_ui(15, stderr_fd, name, ^UIViewController *(UIViewController *presenter,
            void (^finish)(int)) {
        UINavigationController *sheet = [session makeSheet];
        [presenter presentViewController:sheet animated:YES completion:^{
            finish(0);
        }];
        return sheet;
    }, NULL);
    if (status != 0) {
        guest_on_main(5, ^{
            if (!session.shown)
                [session hostHeadless];
        });
    }
    return status;
}

static int web_ui_failure(int fd, int status) {
    switch (status) {
        case GUEST_EXIT_BUSY:
            return web_fail(fd, @"busy", @"another command is showing a sheet or alert", GUEST_EXIT_BUSY);
        case GUEST_EXIT_BACKGROUND:
            return web_fail(fd, @"not-foreground", @"Termios is not in the foreground", GUEST_EXIT_BACKGROUND);
        case GUEST_EXIT_TIMEOUT:
            return web_fail(fd, @"timeout", @"the sheet could not be shown in time", GUEST_EXIT_TIMEOUT);
    }
    return web_fail(fd, @"not-shown", @"the system did not show the sheet", status == 0 ? 1 : status);
}

@interface TermiosWebArguments : NSObject
@property NSMutableDictionary<NSString *, NSString *> *values;
@property NSMutableArray<NSString *> *positional;
@end

@implementation TermiosWebArguments
@end

// Long options anywhere; "--" ends them. Options in valued take a value.
static TermiosWebArguments *parse_web_arguments(int argc, char **argv, int first, NSSet<NSString *> *flags,
        NSSet<NSString *> *valued) {
    TermiosWebArguments *out = [TermiosWebArguments new];
    out.values = [NSMutableDictionary dictionary];
    out.positional = [NSMutableArray array];
    bool options = true;
    for (int i = first; i < argc; i++) {
        NSString *arg = guest_string(argv[i]);
        if (options && [arg isEqualToString:@"--"]) {
            options = false;
        } else if (options && [arg hasPrefix:@"-"] && arg.length > 1 &&
                !isdigit((unsigned char) [arg characterAtIndex:1]) && [arg characterAtIndex:1] != '.') {
            if ([valued containsObject:arg]) {
                if (i + 1 >= argc)
                    return nil;
                out.values[arg] = guest_string(argv[++i]);
            } else if ([flags containsObject:arg]) {
                out.values[arg] = @"";
            } else {
                return nil;
            }
        } else {
            [out.positional addObject:arg];
        }
    }
    return out;
}

// Whole numbers and decimals with nothing after them.
static bool web_integer(NSString *text, long low, long high, long *value) {
    const char *bytes = text.UTF8String;
    char *end = NULL;
    long parsed = strtol(bytes, &end, 10);
    if (end == bytes || *end != '\0' || parsed < low || parsed > high)
        return false;
    *value = parsed;
    return true;
}

static bool web_decimal(NSString *text, double low, double high, double *value) {
    const char *bytes = text.UTF8String;
    char *end = NULL;
    double parsed = strtod(bytes, &end);
    if (end == bytes || *end != '\0' || !(parsed >= low && parsed <= high))
        return false;
    *value = parsed;
    return true;
}

// Session names appear in the sheet title and in permission targets.
static bool web_session_name(NSString *name) {
    NSCharacterSet *allowed = [NSCharacterSet characterSetWithCharactersInString:
            @"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-"];
    return name.length >= 1 && name.length <= 32 &&
            [name rangeOfCharacterFromSet:allowed.invertedSet].location == NSNotFound;
}

static int web_fail(int fd, NSString *code, NSString *message, int status) {
    guest_print_json(fd, @{@"ok": @NO, @"error": code, @"message": message ?: code});
    return status;
}

static void web_usage(int fd, const char *name) {
    guest_printf(fd,
        "usage: %s open [--session NAME] [--headless] [--persistent] [--viewport WxH]\n"
        "                  [--user-agent phone|desktop|STRING] [-T SECONDS] URL\n"
        "       %s goto URL | back | forward | reload [-T SECONDS]\n"
        "       %s wait --selector CSS | --text STRING | --idle | --ms N [-T SECONDS]\n"
        "       %s click TARGET | --text STRING | --at X,Y\n"
        "       %s type TARGET TEXT [--submit]    fill TARGET VALUE    select TARGET VALUE...\n"
        "       %s scroll [TARGET] [--by DX,DY]   press KEY            eval SCRIPT\n"
        "       %s text [TARGET]   html [TARGET]  query TARGET [--limit N]\n"
        "       %s snapshot FILE.png [--full-page] [--selector CSS]\n"
        "       %s console [--since N]   network [--since N]\n"
        "       %s viewport WxH [--scale S] [--user-agent UA]   cookies [--clear]   storage [--clear]\n"
        "       %s show | hide | close [--all] | sessions\n"
        "TARGET is a CSS selector, or @N for an element reference from query.\n"
        "Every subcommand accepts --session NAME (default \"default\") and prints one JSON object.\n",
        name, name, name, name, name, name, name, name, name, name, name);
}

// A target object for the driver: {ref}, {selector} or {text}.
static NSDictionary *web_target(NSString *text) {
    if ([text hasPrefix:@"@"] && text.length > 1) {
        NSInteger ref = [[text substringFromIndex:1] integerValue];
        if (ref > 0)
            return @{@"ref": @(ref)};
    }
    return @{@"selector": text};
}

// Runs a driver function in the approved document. The page may be replaced
// between the check here and the script's start in the page's process, so the
// script looks at the host once more, from the driver's own world.
API_AVAILABLE(ios(14.0))
static NSDictionary *web_driver_call(TermiosWebSession *session, TermiosWebApproval *approval, NSString *body,
        NSDictionary *arguments, double seconds) {
    NSString *guarded = [@"if (location.hostname !== approvedHost) return {error: 'page-changed'};\n"
            stringByAppendingString:body];
    NSMutableDictionary *values = [arguments mutableCopy];
    values[@"approvedHost"] = approval.host;
    NSDictionary *result = on_main_async(seconds, ^(void (^done)(id)) {
        if (![session permits:approval]) {
            done(@{@"error": @"page-changed"});
            return;
        }
        [session.webView callAsyncJavaScript:guarded arguments:values inFrame:nil inContentWorld:driver_world()
                           completionHandler:^(id value, NSError *error) {
            if (error != nil)
                done(@{@"error": @"script-error", @"message":
                        error.userInfo[@"WKJavaScriptExceptionMessage"] ?: error.localizedDescription});
            else if ([value isKindOfClass:NSDictionary.class])
                done(value);
            else
                done(@{@"error": @"driver-unavailable", @"message": @"the driver did not answer; is a page loaded?"});
        }];
    });
    return result ?: @{@"error": @"timeout", @"message": @"no answer from the page"};
}

static bool web_result_changed(NSDictionary *result) {
    return [result[@"error"] isEqual:@"page-changed"];
}

// Prints a driver result: errors as {ok:false,...} with status 1. One for a
// page that changed prints nothing and returns WEB_ASK_AGAIN.
static int web_print(int fd, NSDictionary *result, NSDictionary *extra) {
    if (web_result_changed(result))
        return WEB_ASK_AGAIN;
    if (result[@"error"] != nil) {
        NSString *code = string_value(result[@"error"], 64);
        return web_fail(fd, code, string_value(result[@"message"], 2000),
                [code isEqualToString:@"timeout"] ? GUEST_EXIT_TIMEOUT : 1);
    }
    NSMutableDictionary *output = [result mutableCopy];
    output[@"ok"] = @YES;
    [output addEntriesFromDictionary:extra ?: @{}];
    guest_print_json(fd, output);
    return 0;
}

API_AVAILABLE(ios(14.0))
static NSDictionary *navigation_summary(TermiosWebSession *session, NSString *error, double seconds) {
    NSMutableDictionary *summary = [NSMutableDictionary dictionary];
    summary[@"session"] = session.name;
    summary[@"url"] = session.webView.URL.absoluteString ?: [NSNull null];
    summary[@"title"] = session.webView.title ?: [NSNull null];
    summary[@"status"] = session.httpStatus > 0 ? @(session.httpStatus) : [NSNull null];
    summary[@"load_ms"] = @((long long) (seconds * 1000));
    summary[@"mode"] = session.mode;
    summary[@"persistent"] = @(session.persistent);
    if (session.blocked.count > 0)
        summary[@"blocked_navigations"] = [session.blocked copy];
    if (error != nil)
        summary[@"message"] = error;
    return summary;
}

// Starts a navigation on the main thread and waits for it to finish. approval
// is for the page that back, forward and reload act on; nil when the address
// to load was approved instead.
API_AVAILABLE(ios(14.0))
static int web_navigate(TermiosWebSession *session, TermiosWebApproval *approval, double timeout, int fd,
        WKNavigation *(^start)(TermiosWebSession *)) {
    CFTimeInterval began = CACurrentMediaTime();
    __block NSDictionary *summary = nil;
    __block TermiosWebApproval *loaded = nil;
    id error = on_main_async(timeout, ^(void (^done)(id)) {
        if (approval != nil && ![session permits:approval]) {
            done(@(WEB_ASK_AGAIN));
            return;
        }
        [session navigateWith:^{
            return start(session);
        } done:^(NSString *failure) {
            loaded = [session approvalForPage:YES];
            summary = navigation_summary(session, failure, CACurrentMediaTime() - began);
            done(failure ?: (id) [NSNull null]);
        }];
    });
    if ([error isKindOfClass:NSNumber.class])
        return WEB_ASK_AGAIN;
    if (error == nil) {
        __block NSArray *blocked = nil;
        guest_on_main(5, ^{
            [session.webView stopLoading];
            [session loadingStopped];
            blocked = [session.blocked copy];
        });
        if (guest_cancelled())
            return 1;
        NSMutableDictionary *output = [@{@"ok": @NO, @"error": @"timeout", @"session": session.name,
                @"message": [NSString stringWithFormat:@"the page did not load within %g s", timeout]} mutableCopy];
        if (blocked.count > 0)
            output[@"blocked_navigations"] = blocked;
        guest_print_json(fd, output);
        return GUEST_EXIT_TIMEOUT;
    }
    NSMutableDictionary *output = [summary mutableCopy];
    bool failed = [error isKindOfClass:NSString.class];
    // WKWebView's title property can still be empty right after the load
    // (seen in the simulator); then the document is asked through the
    // driver, for at most two seconds.
    NSString *title = [output[@"title"] isKindOfClass:NSString.class] ? output[@"title"] : nil;
    if (!failed && title.length == 0) {
        NSDictionary *state = web_driver_call(session, loaded, @"return __termios.state();", @{}, 2);
        if ([state[@"title"] isKindOfClass:NSString.class])
            output[@"title"] = state[@"title"];
    }
    NSInteger status = [output[@"status"] isKindOfClass:NSNumber.class] ? [output[@"status"] integerValue] : 0;
    output[@"ok"] = @(!failed && status < 400);
    if (failed)
        output[@"error"] = @"navigation-failed";
    else if (status >= 400)
        output[@"error"] = @"http-error";
    guest_print_json(fd, output);
    return [output[@"ok"] boolValue] ? 0 : 1;
}

// Draws the pages of a full-page PDF one below the other into one image.
// The PDF is parsed and drawn in the app's process (WebKit made it from the
// page in its own process), so its size and page count are checked first.
// at the view's own pixel density, cut at WEB_PAGE_MAX_HEIGHT view points of
// the page, and scaled down to WEB_SNAPSHOT_MAX_PIXELS a side and
// WEB_SNAPSHOT_MAX_AREA pixels. Any thread.
static UIImage *full_page_image(NSData *pdf, double view_width, double scale) {
    CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef) pdf);
    CGPDFDocumentRef document = provider != NULL ? CGPDFDocumentCreateWithProvider(provider) : NULL;
    CGDataProviderRelease(provider);
    size_t pages = document != NULL ? CGPDFDocumentGetNumberOfPages(document) : 0;
    if (pages > WEB_PDF_MAX_PAGES)
        pages = 0;
    double width = 0, height = 0;
    for (size_t i = 1; i <= pages; i++) {
        CGRect box = CGPDFPageGetBoxRect(CGPDFDocumentGetPage(document, i), kCGPDFMediaBox);
        width = MAX(width, box.size.width);
        height += box.size.height;
    }
    if (width < 1 || height < 1 || view_width < 1 || scale <= 0) {
        CGPDFDocumentRelease(document);
        return nil;
    }
    double kept = MIN(height, WEB_PAGE_MAX_HEIGHT * width / view_width);
    double factor = MIN(view_width * scale / width, MIN(WEB_SNAPSHOT_MAX_PIXELS / kept, WEB_SNAPSHOT_MAX_PIXELS / width));
    factor = MIN(factor, sqrt(WEB_SNAPSHOT_MAX_AREA / (width * kept)));
    size_t wide = (size_t) MAX(1.0, floor(width * factor)), high = (size_t) MAX(1.0, floor(kept * factor));
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGContextRef context = CGBitmapContextCreate(NULL, wide, high, 8, 0, space,
            (CGBitmapInfo) kCGImageAlphaNoneSkipLast);
    CGColorSpaceRelease(space);
    UIImage *image = nil;
    if (context != NULL) {
        CGContextSetRGBFillColor(context, 1, 1, 1, 1);
        CGContextFillRect(context, CGRectMake(0, 0, wide, high));
        CGContextScaleCTM(context, factor, factor);
        // Both spaces have y upwards: the first page's top edge goes to the
        // top of the image, at y = kept; what falls below y = 0 is cut.
        double top = 0;
        for (size_t i = 1; i <= pages && top < kept; i++) {
            CGPDFPageRef page = CGPDFDocumentGetPage(document, i);
            CGRect box = CGPDFPageGetBoxRect(page, kCGPDFMediaBox);
            CGContextSaveGState(context);
            CGContextTranslateCTM(context, -box.origin.x, kept - top - box.size.height - box.origin.y);
            CGContextDrawPDFPage(context, page);
            CGContextRestoreGState(context);
            top += box.size.height;
        }
        CGImageRef bitmap = CGBitmapContextCreateImage(context);
        CGContextRelease(context);
        if (bitmap != NULL)
            image = [UIImage imageWithCGImage:bitmap];
        CGImageRelease(bitmap);
    }
    CGPDFDocumentRelease(document);
    return image;
}

API_AVAILABLE(ios(14.0))
static int web_snapshot_one(TermiosWebSession *session, TermiosWebApproval *approval, NSString *path, bool full_page,
        NSString *selector, int stdout_fd);

// One full-page snapshot at a time in the whole app: each can hold a PDF of up
// to WEB_PDF_MAX_BYTES and a bitmap of up to WEB_SNAPSHOT_MAX_AREA pixels.
API_AVAILABLE(ios(14.0))
static int web_snapshot(TermiosWebSession *session, TermiosWebApproval *approval, NSString *path, bool full_page,
        NSString *selector, int stdout_fd) {
    static dispatch_semaphore_t full_page_slot;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        full_page_slot = dispatch_semaphore_create(1);
    });
    if (!full_page)
        return web_snapshot_one(session, approval, path, false, selector, stdout_fd);
    if (dispatch_semaphore_wait(full_page_slot, DISPATCH_TIME_NOW) != 0)
        return web_fail(stdout_fd, @"busy", @"another full-page snapshot is being taken", GUEST_EXIT_BUSY);
    int status = web_snapshot_one(session, approval, path, true, selector, stdout_fd);
    dispatch_semaphore_signal(full_page_slot);
    return status;
}

API_AVAILABLE(ios(14.0))
static int web_snapshot_one(TermiosWebSession *session, TermiosWebApproval *approval, NSString *path, bool full_page,
        NSString *selector, int stdout_fd) {
    __block NSDictionary *rect = nil;
    if (selector != nil) {
        rect = web_driver_call(session, approval, @"return __termios.rect(target);",
                @{@"target": web_target(selector)}, WEB_WAIT_TIMEOUT);
        if (rect[@"error"] != nil)
            return web_print(stdout_fd, rect, nil);
    }
    NSDictionary *state = full_page ? web_driver_call(session, approval, @"return __termios.state();", @{},
            WEB_WAIT_TIMEOUT) : nil;
    if (state[@"error"] != nil)
        return web_print(stdout_fd, state, nil);
    __block CGRect original = CGRectNull;
    __block CGFloat scale = 1;
    id captured = on_main_async(30, ^(void (^done)(id)) {
        if (![session permits:approval]) {
            done(NSNull.null);
            return;
        }
        // The picture is taken in the page's process: one of a page that
        // came meanwhile is dropped.
        void (^finish)(id) = ^(id value) {
            done([session approvalForPage:YES].document == approval.document ? value : NSNull.null);
        };
        WKWebView *view = session.webView;
        original = view.frame;
        scale = UIScreen.mainScreen.scale;
        void (^take)(CGRect) = ^(CGRect area) {
            WKSnapshotConfiguration *configuration = [WKSnapshotConfiguration new];
            CGSize size = CGRectIsNull(area) ? view.bounds.size : area.size;
            if (!CGRectIsNull(area))
                configuration.rect = area;
            // Keep the bitmap within the largest surface iOS draws and a
            // bounded number of pixels, scaling the image down if needed.
            double factor = MIN(1.0, MIN(WEB_SNAPSHOT_MAX_PIXELS / (size.height * scale),
                    WEB_SNAPSHOT_MAX_PIXELS / (size.width * scale)));
            factor = MIN(factor, sqrt(WEB_SNAPSHOT_MAX_AREA / (size.width * size.height * scale * scale)));
            if (factor < 1)
                configuration.snapshotWidth = @(floor(size.width * factor));
            [view takeSnapshotWithConfiguration:configuration completionHandler:^(UIImage *image, NSError *error) {
                if (!CGRectEqualToRect(view.frame, original))
                    view.frame = original;
                finish(image ?: (id) (error.localizedDescription ?: @"snapshot failed"));
            }];
        };
        if (rect != nil) {
            // The element's rectangle in view coordinates, limited to what
            // the view shows.
            CGRect area = CGRectIntersection(CGRectMake([rect[@"x"] doubleValue], [rect[@"y"] doubleValue],
                    [rect[@"width"] doubleValue], [rect[@"height"] doubleValue]), view.bounds);
            if (CGRectIsNull(area) || area.size.width < 1 || area.size.height < 1)
                done(@"the element is outside the view");
            else
                take(area);
        } else if (full_page) {
            // The page as WebKit lays it out in the view, drawn into a PDF:
            // the view keeps its size, so the page's viewport never changes.
            // A page taller than WEB_PAGE_MAX_HEIGHT view points (converted
            // to page units by the page's width) is drawn only that far.
            WKPDFConfiguration *configuration = [WKPDFConfiguration new];
            double width = [state[@"width"] doubleValue], height = [state[@"height"] doubleValue];
            double limit = WEB_PAGE_MAX_HEIGHT * MAX(1.0, width / MAX(1.0, original.size.width));
            if (width > 0 && height > limit)
                configuration.rect = CGRectMake(0, 0, width, limit);
            [view createPDFWithConfiguration:configuration completionHandler:^(NSData *data, NSError *error) {
                if (data.length > WEB_PDF_MAX_BYTES)
                    finish(@"the page is too large to draw (its PDF is over 64 MiB)");
                else
                    finish(data.length > 0 ? data : (id) (error.localizedDescription ?: @"snapshot failed"));
            }];
        } else {
            take(CGRectNull);
        }
    });
    if (captured == nil) {
        // Put the view back even if the snapshot never answered.
        guest_on_main(5, ^{
            if (!CGRectIsNull(original) && !CGRectEqualToRect(session.webView.frame, original))
                session.webView.frame = original;
        });
    }
    if (captured == NSNull.null)
        return WEB_ASK_AGAIN;
    // Drawn and encoded here, on the guest thread, so a large image does not
    // stall the interface.
    if ([captured isKindOfClass:NSData.class]) {
        captured = full_page_image(captured, original.size.width, scale) ?: @"the page could not be drawn";
    }
    NSData *png = [captured isKindOfClass:UIImage.class] ? UIImagePNGRepresentation(captured) : nil;
    if (png == nil)
        return web_fail(stdout_fd, captured == nil ? @"timeout" : @"snapshot-failed",
                captured == nil ? @"no snapshot within 30 s" :
                [captured isKindOfClass:NSString.class] ? captured : @"the image could not be encoded",
                captured == nil ? GUEST_EXIT_TIMEOUT : 1);
    NSString *error = nil;
    if (!guest_write_file(path.UTF8String, png, &error))
        return web_fail(stdout_fd, @"write-failed", error, 1);
    UIImage *image = captured;
    guest_print_json(stdout_fd, @{@"ok": @YES, @"session": session.name, @"snapshot": path,
            @"bytes": @([png length]), @"width": @((long) (image.size.width * image.scale)),
            @"height": @((long) (image.size.height * image.scale))});
    return 0;
}

// A host without the brackets of an IPv6 address.
static NSString *bare_host(NSString *host) {
    if ([host hasPrefix:@"["] && [host hasSuffix:@"]"])
        host = [host substringWithRange:NSMakeRange(1, host.length - 2)];
    return host ?: @"";
}

API_AVAILABLE(ios(14.0))
static int web_log(TermiosWebSession *session, TermiosWebApproval *approval, bool console, NSUInteger since, int fd) {
    __block NSArray *entries = nil;
    __block NSUInteger last = 0, dropped = 0, inflight = 0;
    __block BOOL permitted = NO;
    if (!guest_on_main(5, ^{
        permitted = [session permits:approval];
        NSArray *queue = console ? session.console : session.network;
        NSMutableArray *selected = [NSMutableArray array];
        for (NSDictionary *entry in queue) {
            if ([entry[@"seq"] unsignedIntegerValue] <= since ||
                    [entry[@"document"] unsignedLongValue] != approval.document)
                continue;
            NSMutableDictionary *given = [entry mutableCopy];
            [given removeObjectForKey:@"document"];
            [selected addObject:given];
        }
        entries = selected;
        last = console ? session.consoleSeq : session.networkSeq;
        dropped = console ? session.consoleDropped : session.networkDropped;
        inflight = session.inflight.count;
    }))
        return web_fail(fd, @"timeout", @"no answer from the main thread", GUEST_EXIT_TIMEOUT);
    if (!permitted)
        return WEB_ASK_AGAIN;
    NSMutableDictionary *output = [@{@"ok": @YES, @"session": session.name, @"entries": entries, @"last": @(last),
            @"dropped": @(dropped)} mutableCopy];
    if (!console)
        output[@"in_flight"] = @(inflight);
    guest_print_json(fd, output);
    return 0;
}

API_AVAILABLE(ios(14.0))
static int web_wait_idle(TermiosWebSession *session, TermiosWebApproval *approval, double timeout, int fd) {
    CFTimeInterval began = CACurrentMediaTime();
    CFTimeInterval quiet_since = 0;
    dispatch_semaphore_t never = dispatch_semaphore_create(0);
    while (CACurrentMediaTime() - began < timeout) {
        __block BOOL busy = YES;
        __block CFTimeInterval last = 0;
        guest_on_main(2, ^{
            busy = session.webView.isLoading || session.inflight.count > 0;
            last = session.lastActivity;
        });
        NSDictionary *state = busy ? nil : web_driver_call(session, approval, @"return __termios.state();", @{}, 2);
        if (web_result_changed(state))
            return WEB_ASK_AGAIN;
        bool ready = !busy && [state[@"readyState"] isEqual:@"complete"];
        CFTimeInterval now = CACurrentMediaTime();
        if (ready && now - last >= WEB_IDLE_QUIET) {
            if (quiet_since == 0)
                quiet_since = now;
            if (now - quiet_since >= WEB_IDLE_QUIET) {
                guest_print_json(fd, @{@"ok": @YES, @"session": session.name,
                        @"waited_ms": @((long long) ((now - began) * 1000))});
                return 0;
            }
        } else {
            quiet_since = 0;
        }
        if (guest_wait(never, 0.1) || guest_cancelled())
            break;
    }
    if (guest_cancelled())
        return 1;
    return web_fail(fd, @"timeout", [NSString stringWithFormat:@"the page was not idle within %g s", timeout],
            GUEST_EXIT_TIMEOUT);
}

// Waits until no other page is on its way to the session's view, then asks for
// the page that is shown. On 0, *approval is for its document; otherwise the
// reason was printed.
API_AVAILABLE(ios(14.0))
static int web_approve(TermiosWebSession *session, bool runs_in_page, double timeout, int fd,
        TermiosWebApproval **approval) {
    CFTimeInterval began = CACurrentMediaTime();
    dispatch_semaphore_t never = dispatch_semaphore_create(0);
    __block TermiosWebApproval *wanted = nil;
    __block NSString *page = nil;
    __block enum web_step step = WEB_STEP_WAIT;
    __block int quiet = 0;
    for (;;) {
        if (!guest_on_main(5, ^{
            wanted = [session approvalForPage:runs_in_page];
            step = [session stepFor:wanted];
            // The address may have been read only now.
            wanted = [session approvalForPage:runs_in_page];
            page = session.pageURL.absoluteString;
            // A load that ended without a word from WebKit.
            quiet = session.navigationDone == nil && !session.webView.isLoading ? quiet + 1 : 0;
            if (step == WEB_STEP_WAIT && quiet >= 5)
                [session loadingStopped];
        }))
            return web_fail(fd, @"timeout", @"no answer from the main thread", GUEST_EXIT_TIMEOUT);
        if (step != WEB_STEP_WAIT)
            break;
        if (CACurrentMediaTime() - began >= timeout)
            return web_fail(fd, @"loading", [NSString stringWithFormat:@"another page was still loading after %g s",
                    timeout], GUEST_EXIT_TIMEOUT);
        if (guest_wait(never, 0.1) || guest_cancelled())
            return 1;
    }
    if (step == WEB_STEP_ENDED)
        return web_fail(fd, @"page-ended", @"the page's process ended; load it again with reload or goto", 1);
    if (web_address_kind(page.UTF8String) == WEB_ADDRESS_OTHER)
        return web_fail(fd, @"denied", @"the page has no http or https address to ask permission for",
                GUEST_EXIT_DENIED);
    int status = guest_policy_request_web_page(page.UTF8String, session.persistent);
    if (status != 0)
        return web_fail(fd, status == GUEST_EXIT_DENIED ? @"denied" : @"not-now", @(guest_policy_last_denial()), status);
    *approval = wanted;
    return 0;
}

API_AVAILABLE(ios(14.0))
static int web_action(NSString *sub, TermiosWebArguments *args, TermiosWebSession *session,
        TermiosWebApproval *approval, double timeout, int stdout_fd, int stderr_fd, const char *name);

API_AVAILABLE(ios(14.0))
static int web_command(NSString *sub, TermiosWebArguments *args, int stdout_fd, int stderr_fd, const char *name) {
    NSString *session_name = args.values[@"--session"] ?: @"default";
    if (!web_session_name(session_name))
        return web_fail(stdout_fd, @"usage", @"--session takes 1 to 32 letters, digits, '.', '_' or '-'",
                GUEST_EXIT_USAGE);
    double timeout = 0;
    if (args.values[@"-T"] != nil && !guest_parse_timeout(args.values[@"-T"].UTF8String, &timeout))
        return web_fail(stdout_fd, @"usage", @"-T needs a positive number of seconds", GUEST_EXIT_USAGE);
    NSArray<NSString *> *positional = args.positional;

    if ([sub isEqualToString:@"sessions"]) {
        __block NSArray *list = @[];
        guest_on_main(5, ^{
            NSMutableArray *result = [NSMutableArray array];
            for (TermiosWebSession *session in web_sessions.allValues)
                [result addObject:@{@"session": session.name, @"url": session.webView.URL.absoluteString ?: [NSNull null],
                        @"title": session.webView.title ?: [NSNull null], @"mode": session.mode,
                        @"persistent": @(session.persistent)}];
            list = [result copy];
        });
        guest_print_json(stdout_fd, @{@"ok": @YES, @"sessions": list});
        return 0;
    }

    if ([sub isEqualToString:@"open"]) {
        if (positional.count != 1)
            return web_fail(stdout_fd, @"usage", @"open takes one URL", GUEST_EXIT_USAGE);
        // The canonical URL the consent showed is the one loaded.
        NSURL *url = nil;
        int denied = guest_policy_check_web_url(stderr_fd, name, positional[0].UTF8String,
                args.values[@"--persistent"] != nil, &url);
        if (denied)
            return web_fail(stdout_fd, denied == GUEST_EXIT_USAGE ? @"usage" : @"policy",
                    denied == GUEST_EXIT_USAGE ? @"an http or https URL is required" : @(guest_policy_last_denial()), denied);
        NSString *scheme = url.scheme.lowercaseString;
        if (url == nil || url.host.length == 0 || !([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"]))
            return web_fail(stdout_fd, @"usage", @"an http or https URL is required", GUEST_EXIT_USAGE);
        int width = 390, height = 844;
        NSString *agent = args.values[@"--user-agent"];
        if ([agent isEqualToString:@"desktop"]) {
            width = 1280;
            height = 800;
        }
        if (args.values[@"--viewport"] != nil && !guest_parse_viewport(args.values[@"--viewport"].UTF8String, &width, &height))
            return web_fail(stdout_fd, @"usage", @"--viewport takes WIDTHxHEIGHT", GUEST_EXIT_USAGE);
        if (!guest_foreground(3))
            return web_fail(stdout_fd, @"not-foreground", @"Termios is not in the foreground", GUEST_EXIT_BACKGROUND);
        bool headless = args.values[@"--headless"] != nil, persistent = args.values[@"--persistent"] != nil;
        bool fixed = args.values[@"--viewport"] != nil;
        __block TermiosWebSession *session = nil;
        __block NSString *problem = nil;
        __block BOOL created = NO;
        guest_on_main(10, ^{
            if (web_sessions == nil)
                web_sessions = [NSMutableDictionary dictionary];
            session = web_sessions[session_name];
            if (session != nil) {
                // Reusing a session with other options would, for example,
                // drive a persistent store the caller expected to be empty.
                if (session.persistent != persistent ||
                        (fixed && !CGSizeEqualToSize(session.viewport, CGSizeMake(width, height))) ||
                        (headless && session.shown) || (agent != nil)) {
                    problem = [NSString stringWithFormat:@"session %@ is already open with other options%@; close it "
                            "first or use another --session", session_name,
                            session.persistent ? @" (persistent)" : @""];
                    session = nil;
                }
                return;
            }
            if (web_sessions.count >= WEB_SESSION_LIMIT) {
                problem = @"too many sessions; close one first";
                return;
            }
            session = [[TermiosWebSession alloc] initWithName:session_name persistent:persistent
                    viewport:CGSizeMake(width, height) userAgent:agent];
            session.fixedViewport = fixed;
            session.localTarget = guest_local_host(url.host);
            // A shown session is first hosted behind the terminal, then its
            // sheet is presented in turn below.
            if (![session hostHeadless]) {
                [session close];
                session = nil;
                problem = @"Termios is not in the foreground";
                return;
            }
            created = YES;
            web_sessions[session_name] = session;
        });
        if (session == nil && [problem containsString:@"other options"])
            return web_fail(stdout_fd, @"session-options-differ", problem, 1);
        if (session == nil)
            return web_fail(stdout_fd, problem != nil && [problem hasPrefix:@"too many"] ? @"too-many-sessions" :
                    @"not-foreground", problem ?: @"no answer from the main thread",
                    problem != nil && [problem hasPrefix:@"too many"] ? 1 : GUEST_EXIT_BACKGROUND);
        if (created && !headless) {
            int status = web_present(session, stderr_fd, name);
            if (status != 0) {
                guest_on_main(5, ^{
                    [session close];
                    if (web_sessions[session_name] == session)
                        [web_sessions removeObjectForKey:session_name];
                });
                return web_ui_failure(stdout_fd, status);
            }
        }
        return web_navigate(session, nil, timeout > 0 ? timeout : WEB_LOAD_TIMEOUT, stdout_fd,
                ^WKNavigation *(TermiosWebSession *s) {
            s.localTarget = guest_local_host(url.host);
            s.approvedHost = url.host.lowercaseString;
            return [s.webView loadRequest:[NSURLRequest requestWithURL:url]];
        });
    }

    if ([sub isEqualToString:@"close"]) {
        bool all = args.values[@"--all"] != nil;
        __block NSUInteger closed = 0;
        __block BOOL busy = NO, found = NO;
        guest_on_main(5, ^{
            NSArray *names = all ? web_sessions.allKeys : @[session_name];
            // Dismissing a sheet with an alert on top would tear the alert
            // down without its answer.
            for (NSString *key in names) {
                if (web_sessions[key].sheet.presentedViewController != nil)
                    busy = YES;
                if (web_sessions[key] != nil)
                    found = YES;
            }
            if (busy)
                return;
            for (NSString *key in names) {
                if (web_sessions[key] == nil)
                    continue;
                [web_sessions[key] close];
                [web_sessions removeObjectForKey:key];
                closed++;
            }
        });
        if (busy)
            return web_fail(stdout_fd, @"busy", @"a sheet or alert is shown over the session", GUEST_EXIT_BUSY);
        if (!found && !all)
            return web_fail(stdout_fd, @"no-such-session",
                    [NSString stringWithFormat:@"no web session named %@", session_name], 1);
        guest_print_json(stdout_fd, @{@"ok": @YES, @"closed": all ? @"all" : session_name, @"count": @(closed)});
        return 0;
    }

    __block TermiosWebSession *session = nil;
    guest_on_main(5, ^{
        session = web_sessions[session_name];
    });
    if (session == nil)
        return web_fail(stdout_fd, @"no-such-session",
                [NSString stringWithFormat:@"no web session named %@; start one with open", session_name], 1);
    // Every action asks the broker for the page shown now, also on the host
    // its open or goto was approved for: "Allow Once" covers one command, and
    // only "always" or a session grant lets later actions go without a
    // prompt. In a persistent session the page has the owner's saved
    // sign-ins, which the prompt says. goto leaves the page, and asks for its
    // destination instead.
    bool asks = ![sub isEqualToString:@"goto"];
    // These work without a living page.
    bool runs_in_page = ![@[@"show", @"hide", @"back", @"forward", @"reload", @"console", @"network", @"viewport",
            @"cookies"] containsObject:sub];
    for (int i = 0; i < WEB_ASK_LIMIT; i++) {
        TermiosWebApproval *approval = nil;
        int status = asks ? web_approve(session, runs_in_page, timeout > 0 ? timeout : WEB_WAIT_TIMEOUT, stdout_fd,
                &approval) : 0;
        if (status != 0)
            return status;
        status = web_action(sub, args, session, approval, timeout, stdout_fd, stderr_fd, name);
        if (status != WEB_ASK_AGAIN)
            return status;
        if (guest_cancelled())
            return 1;
    }
    return web_fail(stdout_fd, @"page-changed", @"the page changed each time before the action; nothing was done", 1);
}

// One action on the approved page. WEB_ASK_AGAIN, with nothing done or
// printed, when another page is shown by now.
API_AVAILABLE(ios(14.0))
static int web_action(NSString *sub, TermiosWebArguments *args, TermiosWebSession *session,
        TermiosWebApproval *approval, double timeout, int stdout_fd, int stderr_fd, const char *name) {
    NSString *session_name = session.name;
    NSArray<NSString *> *positional = args.positional;
    if ([sub isEqualToString:@"show"] || [sub isEqualToString:@"hide"]) {
        bool show = [sub isEqualToString:@"show"];
        if (!guest_foreground(3))
            return web_fail(stdout_fd, @"not-foreground", @"Termios is not in the foreground", GUEST_EXIT_BACKGROUND);
        __block BOOL ok = NO, shown = NO, busy = NO, changed = NO;
        guest_on_main(5, ^{
            changed = ![session permits:approval];
            if (changed)
                return;
            shown = session.shown;
            busy = session.sheet.presentedViewController != nil;
            if (!show && !busy)
                ok = [session hostHeadless];
        });
        if (changed)
            return WEB_ASK_AGAIN;
        if (busy)
            return web_fail(stdout_fd, @"busy", @"a sheet or alert is shown over the session", GUEST_EXIT_BUSY);
        if (show && !shown) {
            int status = web_present(session, stderr_fd, name);
            if (status != 0)
                return web_ui_failure(stdout_fd, status);
            ok = YES;
        } else if (show) {
            ok = YES;
        }
        if (!ok)
            return web_fail(stdout_fd, @"not-foreground", @"the session could not be moved", 1);
        guest_print_json(stdout_fd, @{@"ok": @YES, @"session": session_name, @"mode": show ? @"shown" : @"headless"});
        return 0;
    }
    if ([sub isEqualToString:@"goto"] || [sub isEqualToString:@"back"] || [sub isEqualToString:@"forward"] ||
            [sub isEqualToString:@"reload"]) {
        NSURL *url = nil;
        if ([sub isEqualToString:@"goto"]) {
            if (positional.count == 1) {
                int denied = guest_policy_check_web_url(stderr_fd, name, positional[0].UTF8String,
                        session.persistent, &url);
                if (denied)
                    return web_fail(stdout_fd, denied == GUEST_EXIT_USAGE ? @"usage" : @"policy",
                            denied == GUEST_EXIT_USAGE ? @"goto takes one http or https URL" :
                            @(guest_policy_last_denial()), denied);
            }
            NSString *scheme = url.scheme.lowercaseString;
            if (url == nil || url.host.length == 0 ||
                    !([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"]))
                return web_fail(stdout_fd, @"usage", @"goto takes one http or https URL", GUEST_EXIT_USAGE);
        }
        __block BOOL possible = YES;
        guest_on_main(5, ^{
            if ([sub isEqualToString:@"back"])
                possible = session.webView.canGoBack;
            else if ([sub isEqualToString:@"forward"])
                possible = session.webView.canGoForward;
        });
        if (!possible)
            return web_fail(stdout_fd, @"no-history", [NSString stringWithFormat:@"cannot go %@", sub], 1);
        return web_navigate(session, approval, timeout > 0 ? timeout : WEB_LOAD_TIMEOUT, stdout_fd,
                ^WKNavigation *(TermiosWebSession *s) {
            // Each explicit navigation decides again whether the session is a
            // local one, so a public page reached by goto gets the rule.
            if (url != nil) {
                s.localTarget = guest_local_host(url.host);
                s.approvedHost = url.host.lowercaseString;
            }
            if (url != nil)
                return [s.webView loadRequest:[NSURLRequest requestWithURL:url]];
            if ([sub isEqualToString:@"back"])
                return [s.webView goBack];
            if ([sub isEqualToString:@"forward"])
                return [s.webView goForward];
            return [s.webView reload];
        });
    }
    if ([sub isEqualToString:@"wait"]) {
        double limit = timeout > 0 ? timeout : WEB_WAIT_TIMEOUT;
        if (args.values[@"--ms"] != nil) {
            long ms = 0;
            if (!web_integer(args.values[@"--ms"], 1, WEB_SLEEP_LIMIT_MS, &ms))
                return web_fail(stdout_fd, @"usage", @"--ms takes 1 to 60000", GUEST_EXIT_USAGE);
            dispatch_semaphore_t never = dispatch_semaphore_create(0);
            guest_wait(never, ms / 1000.0);
            if (guest_cancelled())
                return 1;
            guest_print_json(stdout_fd, @{@"ok": @YES, @"session": session_name, @"waited_ms": @(ms)});
            return 0;
        }
        if (args.values[@"--idle"] != nil)
            return web_wait_idle(session, approval, limit, stdout_fd);
        NSDictionary *target = args.values[@"--selector"] != nil ? web_target(args.values[@"--selector"]) :
                args.values[@"--text"] != nil ? @{@"text": args.values[@"--text"]} : nil;
        if (target == nil)
            return web_fail(stdout_fd, @"usage", @"wait needs --selector, --text, --idle or --ms", GUEST_EXIT_USAGE);
        return web_print(stdout_fd, web_driver_call(session, approval, @"return await __termios.waitFor(target, ms);",
                @{@"target": target, @"ms": @(limit * 1000)}, limit + WEB_CALL_MARGIN), @{@"session": session_name});
    }
    if ([sub isEqualToString:@"click"]) {
        if (args.values[@"--at"] != nil) {
            NSArray *parts = [args.values[@"--at"] componentsSeparatedByString:@","];
            if (parts.count != 2)
                return web_fail(stdout_fd, @"usage", @"--at takes X,Y", GUEST_EXIT_USAGE);
            return web_print(stdout_fd, web_driver_call(session, approval, @"return __termios.clickAt(x, y);",
                    @{@"x": @([parts[0] doubleValue]), @"y": @([parts[1] doubleValue])}, WEB_WAIT_TIMEOUT), nil);
        }
        NSDictionary *target = args.values[@"--text"] != nil ? @{@"text": args.values[@"--text"]} :
                positional.count == 1 ? web_target(positional[0]) : nil;
        if (target == nil)
            return web_fail(stdout_fd, @"usage", @"click takes TARGET, --text STRING or --at X,Y", GUEST_EXIT_USAGE);
        return web_print(stdout_fd, web_driver_call(session, approval, @"return __termios.click(target);", @{@"target": target},
                WEB_WAIT_TIMEOUT), nil);
    }
    if ([sub isEqualToString:@"type"] || [sub isEqualToString:@"fill"]) {
        if (positional.count != 2)
            return web_fail(stdout_fd, @"usage", [NSString stringWithFormat:@"%@ takes TARGET and TEXT", sub],
                    GUEST_EXIT_USAGE);
        NSString *body = [sub isEqualToString:@"type"] ? @"return __termios.type(target, text, submit);" :
                @"return __termios.fill(target, text);";
        return web_print(stdout_fd, web_driver_call(session, approval, body, @{@"target": web_target(positional[0]),
                @"text": positional[1], @"submit": @(args.values[@"--submit"] != nil)}, WEB_WAIT_TIMEOUT), nil);
    }
    if ([sub isEqualToString:@"select"]) {
        if (positional.count < 2)
            return web_fail(stdout_fd, @"usage", @"select takes TARGET and one or more values", GUEST_EXIT_USAGE);
        return web_print(stdout_fd, web_driver_call(session, approval, @"return __termios.select(target, values);",
                @{@"target": web_target(positional[0]),
                  @"values": [positional subarrayWithRange:NSMakeRange(1, positional.count - 1)]}, WEB_WAIT_TIMEOUT), nil);
    }
    if ([sub isEqualToString:@"scroll"]) {
        double dx = 0, dy = 0;
        if (args.values[@"--by"] != nil) {
            NSArray *parts = [args.values[@"--by"] componentsSeparatedByString:@","];
            if (parts.count != 2)
                return web_fail(stdout_fd, @"usage", @"--by takes DX,DY", GUEST_EXIT_USAGE);
            dx = [parts[0] doubleValue];
            dy = [parts[1] doubleValue];
        } else if (positional.count == 0) {
            dy = 600;
        }
        return web_print(stdout_fd, web_driver_call(session, approval, @"return __termios.scroll(target, dx, dy);",
                @{@"target": positional.count == 1 ? web_target(positional[0]) : [NSNull null], @"dx": @(dx), @"dy": @(dy)},
                WEB_WAIT_TIMEOUT), nil);
    }
    if ([sub isEqualToString:@"press"]) {
        NSDictionary *key = positional.count == 1 ? guest_key_event(positional[0]) : nil;
        if (key == nil)
            return web_fail(stdout_fd, @"usage", @"press takes one key: Enter, Tab, Escape, Backspace, an arrow key or a character",
                    GUEST_EXIT_USAGE);
        return web_print(stdout_fd, web_driver_call(session, approval, @"return __termios.press(info);", @{@"info": key},
                WEB_WAIT_TIMEOUT), nil);
    }
    if ([sub isEqualToString:@"text"] || [sub isEqualToString:@"html"]) {
        NSString *body = [NSString stringWithFormat:@"return __termios.%@(target);", sub];
        NSDictionary *result = web_driver_call(session, approval, body,
                @{@"target": positional.count == 1 ? web_target(positional[0]) : [NSNull null]}, WEB_WAIT_TIMEOUT);
        NSString *content = result[sub];
        if ([content isKindOfClass:NSString.class] && content.length > WEB_HTML_LIMIT) {
            NSMutableDictionary *capped = [result mutableCopy];
            capped[sub] = [content substringToIndex:[content rangeOfComposedCharacterSequenceAtIndex:WEB_HTML_LIMIT].location];
            capped[@"truncated"] = @YES;
            result = capped;
        }
        return web_print(stdout_fd, result, nil);
    }
    if ([sub isEqualToString:@"query"]) {
        if (positional.count != 1)
            return web_fail(stdout_fd, @"usage", @"query takes one TARGET", GUEST_EXIT_USAGE);
        long limit = 50;
        if (args.values[@"--limit"] != nil && !web_integer(args.values[@"--limit"], 1, 1000, &limit))
            return web_fail(stdout_fd, @"usage", @"--limit takes 1 to 1000", GUEST_EXIT_USAGE);
        return web_print(stdout_fd, web_driver_call(session, approval, @"return __termios.query(target, limit);",
                @{@"target": web_target(positional[0]), @"limit": @(limit)}, WEB_WAIT_TIMEOUT), nil);
    }
    if ([sub isEqualToString:@"eval"]) {
        if (positional.count != 1)
            return web_fail(stdout_fd, @"usage", @"eval takes one SCRIPT", GUEST_EXIT_USAGE);
        NSString *script = positional[0];
        double limit = timeout > 0 ? timeout : WEB_WAIT_TIMEOUT;
        // The page's own world, awaiting a returned Promise when the script is
        // an expression; run exactly once either way.
        // In the page's process the script looks at the host once more, as
        // driver calls do; the mark it then throws is a new one each time.
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            web_changed = [NSObject new];
        });
        NSString *mark = NSUUID.UUID.UUIDString;
        NSString *host = [[NSString alloc] initWithData:[NSJSONSerialization dataWithJSONObject:@[approval.host]
                options:0 error:nil] encoding:NSUTF8StringEncoding];
        NSString *guard = [NSString stringWithFormat:@"if (location.hostname !== %@[0]) throw '%@'; ", host, mark];
        id result = on_main_async(limit, ^(void (^done)(id)) {
            if (![session permits:approval]) {
                done(@{@"error": @"page-changed"});
                return;
            }
            void (^finish)(id, NSError *) = ^(id value, NSError *error) {
                NSString *thrown = string_value(error.userInfo[@"WKJavaScriptExceptionMessage"], 2000);
                if (value == web_changed || [thrown containsString:mark])
                    done(@{@"error": @"page-changed"});
                else if (error != nil)
                    done(@{@"error": @"script-error", @"message":
                            error.userInfo[@"WKJavaScriptExceptionMessage"] ?: error.localizedDescription});
                else if (value == nil || [NSJSONSerialization isValidJSONObject:@[value]])
                    done(@{@"result": value ?: [NSNull null]});
                else
                    done(@{@"result": [value description]});
            };
            evaluate_guarded(session.webView, script, guard, ^BOOL {
                return [session permits:approval];
            }, finish);
        });
        if (result == nil)
            return web_fail(stdout_fd, @"timeout", [NSString stringWithFormat:@"no result within %g s", limit],
                    GUEST_EXIT_TIMEOUT);
        NSData *encoded = [NSJSONSerialization isValidJSONObject:result] ?
                [NSJSONSerialization dataWithJSONObject:result options:0 error:nil] : nil;
        if (encoded.length > WEB_RESULT_LIMIT)
            return web_fail(stdout_fd, @"result-too-large", @"the result is larger than 1 MiB", 1);
        return web_print(stdout_fd, result, @{@"session": session_name});
    }
    if ([sub isEqualToString:@"snapshot"]) {
        if (positional.count != 1)
            return web_fail(stdout_fd, @"usage", @"snapshot takes one FILE", GUEST_EXIT_USAGE);
        return web_snapshot(session, approval, positional[0], args.values[@"--full-page"] != nil,
                args.values[@"--selector"], stdout_fd);
    }
    if ([sub isEqualToString:@"console"] || [sub isEqualToString:@"network"]) {
        long since = 0;
        if (args.values[@"--since"] != nil && !web_integer(args.values[@"--since"], 0, LONG_MAX, &since))
            return web_fail(stdout_fd, @"usage", @"--since takes a sequence number", GUEST_EXIT_USAGE);
        return web_log(session, approval, [sub isEqualToString:@"console"], since > 0 ? (NSUInteger) since : 0, stdout_fd);
    }
    if ([sub isEqualToString:@"viewport"]) {
        int width = 0, height = 0;
        if (positional.count != 1 || !guest_parse_viewport(positional[0].UTF8String, &width, &height))
            return web_fail(stdout_fd, @"usage", @"viewport takes WIDTHxHEIGHT", GUEST_EXIT_USAGE);
        double scale = 1;
        if (args.values[@"--scale"] != nil && !web_decimal(args.values[@"--scale"], 0.25, 5, &scale))
            return web_fail(stdout_fd, @"usage", @"--scale takes 0.25 to 5", GUEST_EXIT_USAGE);
        NSString *agent = args.values[@"--user-agent"];
        __block BOOL changed = NO;
        guest_on_main(5, ^{
            changed = ![session permits:approval];
            if (changed)
                return;
            session.viewport = CGSizeMake(width, height);
            session.fixedViewport = YES;
            session.window.frame = CGRectMake(0, 0, width, height);
            [session layout];
            session.webView.pageZoom = scale;
            [session applyUserAgent:agent];
        });
        if (changed)
            return WEB_ASK_AGAIN;
        guest_print_json(stdout_fd, @{@"ok": @YES, @"session": session_name, @"width": @(width), @"height": @(height),
                @"scale": @(scale), @"note": agent != nil ? @"the user agent applies from the next navigation" : @""});
        return 0;
    }
    if ([sub isEqualToString:@"cookies"]) {
        bool clear = args.values[@"--clear"] != nil;
        id cookies = on_main_async(10, ^(void (^done)(id)) {
            if (![session permits:approval]) {
                done(NSNull.null);
                return;
            }
            WKWebsiteDataStore *store = session.webView.configuration.websiteDataStore;
            // The store holds the cookies of every page the session, or for
            // a persistent one any session, has visited. Only those the
            // approved page's host is sent are listed or cleared.
            NSString *host = bare_host(session.pageURL.host);
            BOOL (^matches)(NSHTTPCookie *) = ^BOOL(NSHTTPCookie *cookie) {
                return web_cookie_belongs(host.UTF8String, bare_host(cookie.domain).UTF8String);
            };
            void (^list)(void) = ^{
                [store.httpCookieStore getAllCookies:^(NSArray<NSHTTPCookie *> *all) {
                    NSMutableArray *out = [NSMutableArray array];
                    for (NSHTTPCookie *cookie in all) {
                        if (!matches(cookie))
                            continue;
                        [out addObject:@{@"name": cookie.name, @"value": string_value(cookie.value, 4096),
                                @"domain": cookie.domain, @"path": cookie.path, @"secure": @(cookie.secure),
                                @"http_only": @(cookie.HTTPOnly),
                                @"expires": cookie.expiresDate != nil ?
                                        @((long long) cookie.expiresDate.timeIntervalSince1970) : [NSNull null]}];
                    }
                    done(out);
                }];
            };
            if (clear) {
                [store.httpCookieStore getAllCookies:^(NSArray<NSHTTPCookie *> *all) {
                    dispatch_group_t group = dispatch_group_create();
                    for (NSHTTPCookie *cookie in all) {
                        if (!matches(cookie))
                            continue;
                        dispatch_group_enter(group);
                        [store.httpCookieStore deleteCookie:cookie completionHandler:^{
                            dispatch_group_leave(group);
                        }];
                    }
                    dispatch_group_notify(group, dispatch_get_main_queue(), list);
                }];
            } else {
                list();
            }
        });
        if (cookies == NSNull.null)
            return WEB_ASK_AGAIN;
        if (cookies == nil)
            return web_fail(stdout_fd, @"timeout", @"no answer from the cookie store", GUEST_EXIT_TIMEOUT);
        guest_print_json(stdout_fd, @{@"ok": @YES, @"session": session_name, @"cookies": cookies,
                @"cleared": @(clear), @"scope": @"host"});
        return 0;
    }
    if ([sub isEqualToString:@"storage"]) {
        return web_print(stdout_fd, web_driver_call(session, approval, @"return __termios.storage(clear);",
                @{@"clear": @(args.values[@"--clear"] != nil)}, WEB_WAIT_TIMEOUT), @{@"session": session_name});
    }
    web_usage(stderr_fd, name);
    return web_fail(stdout_fd, @"usage", [NSString stringWithFormat:@"unknown subcommand %@", sub], GUEST_EXIT_USAGE);
}

int guest_web_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv) || argc < 2) {
        web_usage(argc < 2 ? stderr_fd : stdout_fd, name);
        return argc < 2 ? GUEST_EXIT_USAGE : 0;
    }
    if (@available(iOS 14.0, *)) {
        NSSet *flags = [NSSet setWithArray:@[@"--headless", @"--persistent", @"--idle", @"--submit", @"--full-page",
                @"--clear", @"--all"]];
        NSSet *valued = [NSSet setWithArray:@[@"--session", @"--viewport", @"--user-agent", @"-T", @"--selector",
                @"--text", @"--ms", @"--at", @"--by", @"--since", @"--scale", @"--limit"]];
        @autoreleasepool {
            // The subcommand is the first argument that is not an option, so
            // --session may come before it.
            TermiosWebArguments *args = parse_web_arguments(argc, argv, 1, flags, valued);
            if (args == nil || args.positional.count == 0) {
                web_usage(stderr_fd, name);
                return web_fail(stdout_fd, @"usage", args == nil ? @"unknown option or missing value" :
                        @"no subcommand", GUEST_EXIT_USAGE);
            }
            NSString *sub = args.positional.firstObject;
            [args.positional removeObjectAtIndex:0];
            return web_command(sub, args, stdout_fd, stderr_fd, name);
        }
    }
    return web_fail(stdout_fd, @"unsupported", @"termios web needs iOS 14 or later", 1);
}

#endif
