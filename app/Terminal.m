//
//  Terminal.m
//  iSH
//
//  Created by Theodore Dubois on 10/18/17.
//

#import "Terminal.h"
#import "TerminalView.h"
#import "TerminalOutputBuffer.h"
#import "TerminalArgs.h"
#import "TerminalPaste.h"
#import "TerminalPageRetry.h"
#import <UserNotifications/UserNotifications.h>
#import "DelayedUITask.h"
#import "UserPreferences.h"
#include "LinuxInterop.h"
#include "fs/devices.h"
#include "fs/tty.h"
#if !ISH_LINUX
#include "kernel/signal.h"
#endif

// The app's permission broker for guest requests, where this build has it.
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX && __has_include("GuestPolicy.h")
#import "GuestPolicy.h"
#include "kernel/task.h"
#define TERMINAL_GUEST_POLICY 1
#endif
#import "DevMode.h"

extern struct tty_driver ios_pty_driver;

#if !ISH_LINUX
typedef struct tty *tty_t;
#else
typedef struct linux_tty *tty_t;
#endif

@class TerminalMessageRelay;

@interface Terminal () <WKScriptMessageHandler, WKNavigationDelegate> {
#if !ISH_LINUX
    lock_t _dataLock;
    cond_t _dataConsumed;
#endif
    // Output waiting for the page; lock with dataLock for !linux and
    // @synchronized(self) for linux
    TerminalOutputBuffer _output;
#if !ISH_LINUX
    // The line mode last put in the output (see sendOutput:length:lineMode:),
    // or -1 when the page has not been told.
    int _lineModeSent;
    // The same for the process group that writes in the foreground, 0 when the
    // page has not been told, and the token that marks the app's own word.
    int _writerGroupSent;
    NSString *_writerToken;
#endif
    BOOL _onScreen;
    CFAbsoluteTime _lastOutputTime;
}

@property BOOL loaded;
@property (nonatomic) tty_t tty;
// sending output is an asynchronous thing due to javascript, this is used to ensure it doesn't happen twice at once
@property (nonatomic) BOOL outputInProgress;

@property DelayedUITask *refreshTask;
@property BOOL applicationCursor;
@property BOOL applicationScroll;
@property unsigned kittyKeyboardFlags;
@property int modifyOtherKeys;
@property BOOL bracketedPaste;
@property (copy) NSString *title;
@property (copy) NSString *workingDirectory;
@property int progressState;
@property int progressValue;
@property BOOL hasPromptMarks;
@property (copy) NSString *shellState;
// Escape sequences that restore the program's terminal modes (bridge
// modePrefix), kept for replaying after the web process restarts.
@property (copy) NSString *modePrefix;
@property NSUInteger outputCount;
@property (nonatomic) NSUInteger windowSizeRequestID;
// Input the tty could not take yet; main thread only
@property (nonatomic) NSMutableData *pendingInput;
@property (nonatomic) NSUInteger pendingInputOffset;
@property (nonatomic) BOOL inputRetryScheduled;
// How long the program has taken nothing, counted while the app runs.
@property (nonatomic) int inputStalledMilliseconds;
// Recent output, replayed if the web content process has to be restarted;
// main thread only
@property (nonatomic) NSMutableData *replayData;
@property (nonatomic) BOOL replayTrimmed;
@property (nonatomic) BOOL needsReplay;
// The text restored from the previous run, kept as long as all output since
// is: a reloaded page shows it again above that output.
@property (nonatomic, copy) NSString *snapshot;
@property (nonatomic) TerminalMessageRelay *messageRelay;
@property (nonatomic, copy) NSString *snapshotNote;
// Bumped when the web content process restarts, so a write still in flight
// to the old page does not release the next one early
@property (nonatomic) NSUInteger outputGeneration;
@property (nonatomic) NSUInteger loadWatch;
// Pages in a row that ended soon after they were loaded, when the last load
// began (systemUptime), and whether the next waits because this is hidden.
@property (nonatomic) unsigned pageFailures;
@property (nonatomic) NSTimeInterval pageLoadUptime;
@property (nonatomic) BOOL hiddenPageWaits;
@property (nonatomic) int lastWindowCols;
@property (nonatomic) int lastWindowRows;

@property NSNumber *terminalsKey;
@property NSUUID *uuid;

@end

@interface CustomWebView : WKWebView
@end
@implementation CustomWebView
- (BOOL)becomeFirstResponder {
    if (@available(iOS 13.4, *)) {
        return [super becomeFirstResponder];
    }
    return NO;
}

- (BOOL)canPerformAction:(SEL)action withSender:(id)sender {
    if (action == @selector(copy:) || action == @selector(paste:)) {
        return NO;
    }
    return [super canPerformAction:action withSender:sender];
}
@end

NSString *(^TerminalPreviousRunEndDescription)(void) = nil;
NSString *const TerminalDidChangeNotification = @"TerminalDidChangeNotification";
NSString *const TerminalNotificationRequestNotification = @"TerminalNotificationRequestNotification";
NSString *const TerminalBellNotification = @"TerminalBellNotification";

@interface TerminalNotificationPresenter : NSObject <UNUserNotificationCenterDelegate>
@end
@implementation TerminalNotificationPresenter
- (void)userNotificationCenter:(UNUserNotificationCenter *)center
       willPresentNotification:(UNNotification *)notification
         withCompletionHandler:(void (^)(UNNotificationPresentationOptions))completionHandler {
    completionHandler(UNNotificationPresentationOptionBanner | UNNotificationPresentationOptionList |
                      UNNotificationPresentationOptionSound);
}
@end

BOOL TerminalOutputMayUse(TerminalCapability capability, NSString *detail) {
#if TERMINAL_GUEST_POLICY
    enum guest_capability guestCapability;
    switch (capability) {
        case TerminalCapabilityClipboardWrite: guestCapability = GUEST_CAP_CLIPBOARD_WRITE; break;
        case TerminalCapabilityClipboardRead: guestCapability = GUEST_CAP_CLIPBOARD_READ; break;
        case TerminalCapabilityNotify: guestCapability = GUEST_CAP_NOTIFY; break;
        default: return NO;
    }
    // On the main thread the broker never prompts: a request that would ask
    // is refused, so terminal output cannot raise a permission prompt. It
    // applies safe mode, levels and rate limits and records the activity
    // log. The request is the app's own, not the last task started from
    // this thread.
    __block BOOL allowed = NO;
    void (^ask)(void) = ^{
        struct task *saved = current;
        current = NULL;
        allowed = guest_policy_request(guestCapability, "", detail.UTF8String) == 0;
        current = saved;
    };
    if (NSThread.isMainThread)
        ask();
    else
        dispatch_sync(dispatch_get_main_queue(), ask);
    return allowed;
#else
    return YES;
#endif
}

void TerminalPostGuestNotification(NSString *title, NSString *body) {
    // Same labelling as termios notify. Terminal output never triggers the
    // permission prompt; termios notify asks for it.
    if (!TerminalOutputMayUse(TerminalCapabilityNotify, @"notification from terminal output"))
        return;
    static TerminalNotificationPresenter *presenter;
    UNUserNotificationCenter *center = UNUserNotificationCenter.currentNotificationCenter;
    if (center.delegate == nil) {
        presenter = [TerminalNotificationPresenter new];
        center.delegate = presenter;
    }
    [center getNotificationSettingsWithCompletionHandler:^(UNNotificationSettings *settings) {
        if (settings.authorizationStatus != UNAuthorizationStatusAuthorized)
            return;
        UNMutableNotificationContent *content = [UNMutableNotificationContent new];
        content.title = title.length > 0 ? title : @"Termios";
        content.subtitle = @"From a Linux program";
        content.body = body ?: @"";
        content.sound = UNNotificationSound.defaultSound;
        [center addNotificationRequest:[UNNotificationRequest requestWithIdentifier:NSUUID.UUID.UUIDString content:content trigger:nil]
                 withCompletionHandler:nil];
    }];
}

// Forwards the page's messages to its Terminal. A web view made ahead of
// time has no Terminal yet; its messages wait here until one adopts it.
@interface TerminalMessageRelay : NSObject <WKScriptMessageHandler, WKNavigationDelegate>
@property (weak, nonatomic) Terminal *target;
@property NSMutableArray<WKScriptMessage *> *queued;
// A spare page whose content process ended or whose load failed before a
// Terminal took it; it is discarded instead of adopted.
@property BOOL failed;
@end

@implementation TerminalMessageRelay
- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message {
    if (self.target != nil) {
        [self.target userContentController:controller didReceiveScriptMessage:message];
        return;
    }
    if (self.queued == nil)
        self.queued = [NSMutableArray new];
    // The page reports its size again once it is in a view; an early report
    // would be for the big off-screen frame.
    if (![message.name isEqualToString:@"resize"] && self.queued.count < 1000)
        [self.queued addObject:message];
}
- (BOOL)hasQueuedMessageNamed:(NSString *)name {
    for (WKScriptMessage *message in self.queued) {
        if ([message.name isEqualToString:name])
            return YES;
    }
    return NO;
}
- (void)webViewWebContentProcessDidTerminate:(WKWebView *)webView {
    NSLog(@"terminal: spare web content process ended before use");
    self.failed = YES;
}
- (void)webView:(WKWebView *)webView didFailNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    self.failed = YES;
}
- (void)webView:(WKWebView *)webView didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    self.failed = YES;
#if TERMIOS_DEV_MODE
    if (dev_frontend_showing_guest(webView))
        dev_frontend_failed(error.localizedDescription ?: @"the load failed");
#endif
}
#if TERMIOS_DEV_MODE
- (void)webView:(WKWebView *)webView decidePolicyForNavigationAction:(WKNavigationAction *)action
        decisionHandler:(void (^)(WKNavigationActionPolicy))decisionHandler {
    decisionHandler(dev_frontend_navigation_allowed(webView, action) ? WKNavigationActionPolicyAllow :
            WKNavigationActionPolicyCancel);
}
#endif
- (void)setTarget:(Terminal *)target {
    _target = target;
    NSArray<WKScriptMessage *> *queued = self.queued;
    self.queued = nil;
    for (WKScriptMessage *message in queued)
        [target userContentController:message.webView.configuration.userContentController didReceiveScriptMessage:message];
}
@end

#if !ISH_LINUX
// The terminal's tty with a reference of its own, or NULL. The last process
// of a session drops its reference on a guest thread, so without one the tty
// could be freed while it is in use here. ttys_lock is taken first, as in
// fs/tty.c: the tty's cleanup clears the property while it is held. Not to
// be called inside @synchronized (terminal), which the cleanup takes.
static tty_t retain_tty(Terminal *terminal) {
    lock(&ttys_lock);
    tty_t tty = terminal.tty;
    if (tty != NULL) {
        lock(&tty->lock);
        tty->refcount++;
        unlock(&tty->lock);
    }
    unlock(&ttys_lock);
    return tty;
}

static void release_tty(tty_t tty) {
    lock(&ttys_lock);
    tty_release(tty);
    unlock(&ttys_lock);
}
#endif

@implementation Terminal
@synthesize webView = _webView;

static const int BUF_SIZE = 1<<16;
// While no view shows the terminal, output is kept up to this size, then
// dropped from the middle (TerminalOutputBuffer.h).
static const size_t HIDDEN_OUTPUT_LIMIT = 4 * 1024 * 1024;
static const size_t HIDDEN_OUTPUT_HEAD = 256 * 1024;
static const NSUInteger REPLAY_SIZE = 256 * 1024;
static const NSUInteger PENDING_INPUT_LIMIT = 16 * 1024 * 1024;

static NSMapTable<NSNumber *, Terminal *> *terminals;
static NSMapTable<NSUUID *, Terminal *> *terminalsByUUID;

- (instancetype)initWithType:(int)type number:(int)num {
    @synchronized (Terminal.class) {
        self.terminalsKey = @(dev_make(type, num));
        Terminal *terminal = [terminals objectForKey:self.terminalsKey];
        if (terminal)
            return terminal;

        if (self = [super init]) {
            terminal_output_init(&_output, HIDDEN_OUTPUT_LIMIT, HIDDEN_OUTPUT_HEAD);
            self.refreshTask = [[DelayedUITask alloc] initWithTarget:self action:@selector(refresh)];
#if !ISH_LINUX
            lock_init(&_dataLock);
            _lineModeSent = -1;
            _writerToken = [NSUUID.UUID.UUIDString stringByReplacingOccurrencesOfString:@"-" withString:@""];
            cond_init(&_dataConsumed);
#endif

            [terminals setObject:self forKey:self.terminalsKey];
            self.uuid = [NSUUID UUID];
            [terminalsByUUID setObject:self forKey:self.uuid];
        }
        return self;
    }
}

static NSString *const kTerminalMessageNames[] = {
    @"load", @"log", @"sendInput", @"sendBinary", @"resize", @"propUpdate",
    @"clipboardWrite", @"notify", @"clipboardRead", @"bell", @"announce",
};

static WKWebView *spareWebView;
static TerminalMessageRelay *spareRelay;
static CFAbsoluteTime spareCreated;

+ (WKWebView *)newWebViewWithStyle:(NSString *)bootstrapStyleJSON relay:(TerminalMessageRelay *)relay {
    WKWebViewConfiguration *config = [WKWebViewConfiguration new];
    NSString *bootstrapStyleScript = [NSString stringWithFormat:
        @"(() => {"
         "const style = %@;"
         "window.__terminalInitialStyle = style;"
         "const apply = () => {"
            "const root = document.documentElement;"
            "if (!root) return;"
            "if (style.backgroundColor) root.style.setProperty('--terminal-background', style.backgroundColor);"
            "if (style.foregroundColor) root.style.setProperty('--terminal-foreground', style.foregroundColor);"
         "};"
         "apply();"
         "document.addEventListener('DOMContentLoaded', apply, {once: true});"
        "})();", bootstrapStyleJSON];
    WKUserScript *bootstrapStyleUserScript = [[WKUserScript alloc] initWithSource:bootstrapStyleScript
                                                                    injectionTime:WKUserScriptInjectionTimeAtDocumentStart
                                                                 forMainFrameOnly:YES];
    [config.userContentController addUserScript:bootstrapStyleUserScript];
    for (size_t i = 0; i < sizeof(kTerminalMessageNames) / sizeof(kTerminalMessageNames[0]); i++)
        [config.userContentController addScriptMessageHandler:relay name:kTerminalMessageNames[i]];
#if TERMIOS_DEV_MODE
    dev_frontend_configure(config);
#endif
    terminal_fonts_configure(config);
    // Make the web view really big so that if a program tries to write to the terminal before it's displayed, the text probably won't wrap too badly.
    CGRect webviewSize = CGRectMake(0, 0, 10000, 10000);
    WKWebView *webView = [[CustomWebView alloc] initWithFrame:webviewSize configuration:config];
#ifndef NS_BLOCK_ASSERTIONS
    // Web Inspector only in debug builds (release builds block assertions).
    if (@available(macOS 13.3, iOS 16.4, tvOS 16.4, *))
        webView.inspectable = YES;
#endif
    webView.layer.drawsAsynchronously = YES;
    webView.scrollView.scrollEnabled = NO;
    return webView;
}

// Starts loading a terminal page while the guest boots, so the first
// session's terminal is ready sooner.
// Off unless "Pre-load Terminal Page" is on: an optimisation that has not
// been measured on a device yet, and the first launch should be plain.
+ (void)prewarmWebView {
    if (spareWebView != nil || ![NSUserDefaults.standardUserDefaults boolForKey:@"Pre-load Terminal Page"])
        return;
    spareRelay = [TerminalMessageRelay new];
    spareWebView = [self newWebViewWithStyle:[self defaultBootstrapStyleJSON] relay:spareRelay];
    spareWebView.navigationDelegate = spareRelay;
    spareCreated = CFAbsoluteTimeGetCurrent();
    [self loadTerminalPageInto:spareWebView];
}

- (WKWebView *)webView {
    if (_webView == nil) {
        TerminalMessageRelay *relay;
        // A spare that failed, or has not loaded in 10 seconds, is replaced
        // by a fresh page.
        BOOL spareUsable = spareWebView != nil && !spareRelay.failed &&
            ([spareRelay hasQueuedMessageNamed:@"load"] || CFAbsoluteTimeGetCurrent() - spareCreated < 10);
        if (spareUsable) {
            _webView = spareWebView;
            relay = spareRelay;
        }
        spareWebView = nil;
        spareRelay = nil;
        if (!spareUsable) {
            relay = [TerminalMessageRelay new];
            _webView = [Terminal newWebViewWithStyle:[self bootstrapStyleJSONForNewWebView] relay:relay];
            [Terminal loadTerminalPageInto:_webView];
        }
        self.messageRelay = relay;
        _webView.navigationDelegate = self;
        relay.target = self;
        [self watchForLoad:2];
        [self watchGuestPage];
    }
    return _webView;
}

#if TERMIOS_DEV_MODE
// A terminal page from the guest (developer mode) that has not said it
// loaded within a few seconds is replaced by the bundled page.
- (void)watchGuestPage {
    if (!dev_frontend_showing_guest(_webView))
        return;
    __weak Terminal *weakSelf = self;
    WKWebView *webView = _webView;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        Terminal *terminal = weakSelf;
        if (terminal == nil || terminal.loaded || terminal->_webView != webView || !dev_frontend_showing_guest(webView))
            return;
        dev_frontend_failed(@"it did not report loading within 5 seconds");
        [terminal reloadPage];
    });
}

- (void)webView:(WKWebView *)webView decidePolicyForNavigationAction:(WKNavigationAction *)action
        decisionHandler:(void (^)(WKNavigationActionPolicy))decisionHandler {
    decisionHandler(dev_frontend_navigation_allowed(webView, action) ? WKNavigationActionPolicyAllow :
            WKNavigationActionPolicyCancel);
}

- (void)webView:(WKWebView *)webView didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    [self guestPageFailed:webView error:error];
}

- (void)webView:(WKWebView *)webView didFailNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    [self guestPageFailed:webView error:error];
}

- (void)guestPageFailed:(WKWebView *)webView error:(NSError *)error {
    if (webView != _webView || self.loaded || !dev_frontend_showing_guest(webView))
        return;
    dev_frontend_failed(error.localizedDescription ?: @"the load failed");
    [self reloadPage];
}
#else
- (void)watchGuestPage {
}
#endif

// Loads every terminal's page again (developer mode switched pages), with
// its recent output replayed; a spare page is dropped.
+ (void)reloadTerminalPages {
    spareWebView = nil;
    spareRelay = nil;
    NSArray<Terminal *> *all;
    @synchronized (Terminal.class) {
        all = terminals.objectEnumerator.allObjects;
    }
    for (Terminal *terminal in all) {
        if (terminal->_webView != nil)
            [terminal reloadPage];
    }
}

// If the page has not said it loaded within 10 seconds (its content process
// may have ended unseen, or the load stalled), load it again.
- (void)watchForLoad:(int)attempts {
    __weak Terminal *weakSelf = self;
    // Only the newest watch acts, so that two reloads close together do not
    // interrupt each other's load.
    NSUInteger watch = ++self.loadWatch;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        Terminal *terminal = weakSelf;
        if (terminal == nil || terminal.loaded || attempts <= 0 || watch != terminal.loadWatch)
            return;
        NSLog(@"terminal: page did not load, loading it again");
        [terminal loadTerminalPage];
        [terminal watchForLoad:attempts - 1];
    });
}

- (void)loadTerminalPage {
    self.pageLoadUptime = NSProcessInfo.processInfo.systemUptime;
    [Terminal loadTerminalPageInto:_webView];
    [self watchGuestPage];
}

+ (void)loadTerminalPageInto:(WKWebView *)webView {
#if USE_XTERM_RENDERER
    NSURL *xtermHtmlFile = [NSBundle.mainBundle URLForResource:@"xterm-term" withExtension:@"html"];
#else
    NSURL *xtermHtmlFile = [NSBundle.mainBundle URLForResource:@"term" withExtension:@"html"];
#endif
#if TERMIOS_DEV_MODE
    if (dev_frontend_load(webView, xtermHtmlFile))
        return;
#endif
    // Give WebKit access to the containing bundle directory so the
    // terminal frontend can load adjacent classic scripts and assets.
    [webView loadFileURL:xtermHtmlFile allowingReadAccessToURL:xtermHtmlFile.URLByDeletingLastPathComponent];
}

// iOS ends the web content process under memory pressure, most often while
// the app is in the background, which leaves the terminal blank. Load the
// page again and replay recent output into it; later each time while memory
// stays short, so that the loads do not add to it (TerminalPageRetry.h).
- (void)webViewWebContentProcessDidTerminate:(WKWebView *)webView {
    if (NSProcessInfo.processInfo.systemUptime - self.pageLoadUptime > TERMINAL_PAGE_LASTED)
        self.pageFailures = 0;
    BOOL visible = self.onScreen;
    double delay = terminal_page_retry_delay(self.pageFailures++, visible);
    NSLog(@"terminal web content process terminated, reloading in %.0f s", delay);
    if (delay <= 0) {
        [self reloadPage];
        return;
    }
    [self forgetPage];
    self.hiddenPageWaits = !visible;
    __weak Terminal *weakSelf = self;
    NSUInteger watch = ++self.loadWatch;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (delay * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        if (weakSelf.loadWatch == watch)
            [weakSelf reloadPage];
    });
}

- (void)reloadPage {
    [self forgetPage];
    [self loadTerminalPage];
    // This load can stall too, as the first one can.
    [self watchForLoad:2];
}

- (void)forgetPage {
    self.hiddenPageWaits = NO;
    self.loaded = NO;
    self.needsReplay = YES;
    self.outputGeneration++;
#if !ISH_LINUX
    lock(&_dataLock);
    _outputInProgress = NO;
    unlock(&_dataLock);
#else
    @synchronized (self) {
        _outputInProgress = NO;
    }
#endif
}

- (void)rememberOutput:(NSData *)data {
    if (self.replayData == nil)
        self.replayData = [NSMutableData new];
    [self.replayData appendData:data];
    if (self.replayData.length > 2 * REPLAY_SIZE) {
        NSUInteger drop = self.replayData.length - REPLAY_SIZE;
        [self.replayData replaceBytesInRange:NSMakeRange(0, drop) withBytes:NULL length:0];
        self.replayTrimmed = YES;
        // The text of the previous run came before what is gone now.
        self.snapshot = nil;
        self.snapshotNote = nil;
    }
}

- (void)replayOutput {
    NSData *data = self.replayData;
    NSUInteger start = 0;
    if (self.replayTrimmed) {
        // Start on a new line, not partway through a character or an
        // escape sequence.
        const char *bytes = data.bytes;
        const char *newline = memchr(bytes, '\n', data.length);
        if (newline == NULL)
            return;
        start = (NSUInteger) (newline - bytes) + 1;
    }
    if (data.length <= start)
        return;
    NSString *string = [[NSString alloc] initWithBytes:(const char *) data.bytes + start
                                                length:data.length - start
                                              encoding:NSISOLatin1StringEncoding];
    // Then the modes the program had, which the recent part may not set.
    NSData *json = [NSJSONSerialization dataWithJSONObject:@[string ?: @"", self.modePrefix ?: @""] options:0 error:nil];
    if (json == nil)
        return;
    NSString *args = [[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding];
    [self.webView evaluateJavaScript:[NSString stringWithFormat:@"exports.replay?.apply(null, %@)", args]
                   completionHandler:nil];
}

- (NSString *)bootstrapStyleJSONForNewWebView {
    if (self.bootstrapStyleJSON.length > 0)
        return self.bootstrapStyleJSON;
    return [Terminal defaultBootstrapStyleJSON];
}

+ (NSString *)defaultBootstrapStyleJSON {
    UserPreferences *prefs = UserPreferences.shared;
    Palette *palette = prefs.palette;
    NSMutableDictionary<NSString *, id> *themeInfo = [@{
        @"fontFamily": prefs.fontFamily,
        @"fontSize": prefs.fontSize,
        @"foregroundColor": palette.foregroundColor,
        @"backgroundColor": palette.backgroundColor,
        @"blinkCursor": @(prefs.blinkCursor),
        @"cursorShape": prefs.htermCursorShape,
        @"renderer": [NSUserDefaults.standardUserDefaults boolForKey:@"Use WebGL Renderer"] ? @"webgl" : @"canvas",
        @"inlineImages": @([NSUserDefaults.standardUserDefaults boolForKey:@"Show Inline Images"]),
        @"wrapAtWords": @([([NSUserDefaults.standardUserDefaults objectForKey:@"Wrap at Words"] ?: @YES) boolValue]),
    } mutableCopy];
    if (palette.colorPaletteOverrides)
        themeInfo[@"colorPaletteOverrides"] = palette.colorPaletteOverrides;
    [themeInfo addEntriesFromDictionary:[prefs terminalColorsForPalette:palette]];

    NSData *jsonData = [NSJSONSerialization dataWithJSONObject:themeInfo options:0 error:nil];
    NSString *json = [[NSString alloc] initWithData:jsonData encoding:NSUTF8StringEncoding];
    return json ?: @"{}";
}

#if !ISH_LINUX
+ (Terminal *)createPseudoTerminal:(struct tty **)tty {
    *tty = pty_open_fake(&ios_pty_driver);
    if (IS_ERR(*tty))
        return nil;
    return (__bridge Terminal *) (*tty)->data;
}
#endif

- (void)setTty:(tty_t)tty {
    @synchronized (self) {
        _tty = tty;
        _lastWindowCols = 0;
        _lastWindowRows = 0;
        _windowSizeRequestID++;
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        [self discardPendingInput];
        [self syncWindowSize];
    });
}

- (void)userContentController:(WKUserContentController *)userContentController didReceiveScriptMessage:(WKScriptMessage *)message {
    if ([message.name isEqualToString:@"load"]) {
        NSLog(@"terminal frontend loaded");
        self.loaded = YES;
#if !ISH_LINUX
        // A new page starts without the line mode; the next output tells it.
        lock(&_dataLock);
        _lineModeSent = -1;
        _writerGroupSent = 0;
        unlock(&_dataLock);
        [self.webView evaluateJavaScript:[NSString stringWithFormat:@"exports.setWriterToken?.('%@')", _writerToken]
                       completionHandler:nil];
#endif
        [self showSnapshot];
        if (self.needsReplay) {
            self.needsReplay = NO;
            [self replayOutput];
            // The size is likely unchanged, but setting it still sends
            // SIGWINCH, which makes full-screen programs redraw.
            @synchronized (self) {
                _lastWindowCols = 0;
                _lastWindowRows = 0;
            }
            [self syncWindowSize];
        }
        [self.refreshTask schedule];
        // make sure this setting works if it's set before loading
        self.enableVoiceOverAnnounce = self.enableVoiceOverAnnounce && UIAccessibilityIsVoiceOverRunning();
    } else if ([message.name isEqualToString:@"log"]) {
        NSLog(@"%@", message.body);
    } else if ([message.name isEqualToString:@"sendInput"]) {
        if (![message.body isKindOfClass:NSString.class])
            return;
        NSData *data = [message.body dataUsingEncoding:NSUTF8StringEncoding];
        if (data == nil)
            return;
        [self sendInput:data];
    } else if ([message.name isEqualToString:@"sendBinary"]) {
        // One byte per character, as xterm.js sends default-encoding mouse reports
        if (![message.body isKindOfClass:NSString.class])
            return;
        NSData *data = [message.body dataUsingEncoding:NSISOLatin1StringEncoding];
        if (data != nil)
            [self sendInput:data];
    } else if ([message.name isEqualToString:@"resize"]) {
        [self syncWindowSize];
    } else if ([message.name isEqualToString:@"clipboardWrite"]) {
        // OSC 52 from a program, such as a copy in tmux or an editor: only
        // from the session on screen while the app is in front, and only as
        // the permission policy allows.
        if (![message.body isKindOfClass:NSString.class] || [message.body length] == 0 || !self.onScreen ||
            UIApplication.sharedApplication.applicationState != UIApplicationStateActive)
            return;
        NSString *detail = [NSString stringWithFormat:@"OSC 52 from terminal output (%lu characters)",
                            (unsigned long) [message.body length]];
        if (TerminalOutputMayUse(TerminalCapabilityClipboardWrite, detail))
            UIPasteboard.generalPasteboard.string = message.body;
    } else if ([message.name isEqualToString:@"clipboardRead"]) {
        // OSC 52 read: off unless the user allowed it, and only while the
        // app is in front, so a program cannot read the clipboard unseen.
        if (![NSUserDefaults.standardUserDefaults boolForKey:@"Allow Clipboard Reads"] || !self.onScreen ||
            UIApplication.sharedApplication.applicationState != UIApplicationStateActive ||
            !TerminalOutputMayUse(TerminalCapabilityClipboardRead, @"OSC 52 read from terminal output"))
            return;
        NSString *text = UIPasteboard.generalPasteboard.string ?: @"";
        NSData *utf8 = [text dataUsingEncoding:NSUTF8StringEncoding];
        if (utf8.length > 1024 * 1024)
            return;
        NSString *reply = [NSString stringWithFormat:@"\x1b]52;c;%@\x07", [utf8 base64EncodedStringWithOptions:0]];
        [self sendInput:[reply dataUsingEncoding:NSUTF8StringEncoding]];
    } else if ([message.name isEqualToString:@"announce"]) {
        // New output lines, for VoiceOver, from the session on screen.
        if ([message.body isKindOfClass:NSString.class] && [message.body length] > 0 && self.onScreen &&
            UIAccessibilityIsVoiceOverRunning())
            UIAccessibilityPostNotification(UIAccessibilityAnnouncementNotification, message.body);
    } else if ([message.name isEqualToString:@"bell"]) {
        [NSNotificationCenter.defaultCenter postNotificationName:TerminalBellNotification object:self];
    } else if ([message.name isEqualToString:@"notify"]) {
        NSArray *body = [message.body isKindOfClass:NSArray.class] ? message.body : nil;
        if (body.count != 2 || ![body[0] isKindOfClass:NSString.class] || ![body[1] isKindOfClass:NSString.class])
            return;
        [NSNotificationCenter.defaultCenter postNotificationName:TerminalNotificationRequestNotification object:self
                                                        userInfo:@{@"title": body[0], @"body": body[1]}];
    } else if ([message.name isEqualToString:@"propUpdate"]) {
        if (![message.body isKindOfClass:NSArray.class])
            return;
        NSArray *body = message.body;
        if (body.count != 2 || ![body[0] isKindOfClass:NSString.class])
            return;
        NSString *property = body[0];
        if ([property isEqualToString:@"applicationCursor"] && [body[1] isKindOfClass:NSNumber.class])
            self.applicationCursor = [body[1] boolValue];
        else if ([property isEqualToString:@"kittyKeyboardFlags"] && [body[1] isKindOfClass:NSNumber.class])
            self.kittyKeyboardFlags = [body[1] unsignedIntValue];
        else if ([property isEqualToString:@"title"] && [body[1] isKindOfClass:NSString.class])
            [self changeProperty:^{ self.title = body[1]; }];
        else if ([property isEqualToString:@"workingDirectory"] && [body[1] isKindOfClass:NSString.class])
            [self changeProperty:^{ self.workingDirectory = body[1]; }];
        else if ([property isEqualToString:@"progressState"] && [body[1] isKindOfClass:NSNumber.class])
            [self changeProperty:^{ self.progressState = [body[1] intValue]; }];
        else if ([property isEqualToString:@"progressValue"] && [body[1] isKindOfClass:NSNumber.class])
            [self changeProperty:^{ self.progressValue = [body[1] intValue]; }];
        else if ([property isEqualToString:@"modePrefix"] && [body[1] isKindOfClass:NSString.class])
            self.modePrefix = body[1];
        else if ([property isEqualToString:@"shellState"] && [body[1] isKindOfClass:NSString.class])
            [self changeProperty:^{ self.shellState = body[1]; }];
        else if ([property isEqualToString:@"hasPromptMarks"] && [body[1] isKindOfClass:NSNumber.class])
            self.hasPromptMarks = [body[1] boolValue];
        else if ([property isEqualToString:@"bracketedPaste"] && [body[1] isKindOfClass:NSNumber.class])
            self.bracketedPaste = [body[1] boolValue];
        else if ([property isEqualToString:@"modifyOtherKeys"] && [body[1] isKindOfClass:NSNumber.class])
            self.modifyOtherKeys = [body[1] intValue];
        else if ([property isEqualToString:@"applicationScroll"] && [body[1] isKindOfClass:NSNumber.class] &&
                 self.applicationScroll != [body[1] boolValue])
            self.applicationScroll = [body[1] boolValue];
    }
}

- (void)syncWindowSize {
    // Only a page shown in a view at its real size knows the grid; one off
    // screen is laid out at a placeholder size.
    if (!self.onScreen)
        return;
    NSUInteger requestID;
    @synchronized (self) {
        requestID = ++_windowSizeRequestID;
    }
    [self.webView evaluateJavaScript:@"exports.getSize()" completionHandler:^(NSArray<NSNumber *> *dimensions, NSError *error) {
        if (error != nil || ![dimensions isKindOfClass:NSArray.class] || dimensions.count < 2 ||
            ![dimensions[0] isKindOfClass:NSNumber.class] || ![dimensions[1] isKindOfClass:NSNumber.class])
            return;
        int cols = dimensions[0].intValue;
        int rows = dimensions[1].intValue;
#if !ISH_LINUX
        tty_t tty = retain_tty(self);
        if (tty == NULL)
            return;
#else
        tty_t tty = self.tty;
#endif
        BOOL changed = NO;
        @synchronized (self) {
            if (requestID == self->_windowSizeRequestID && tty == self->_tty && cols > 0 && rows > 0 && tty != NULL &&
                (cols != self->_lastWindowCols || rows != self->_lastWindowRows)) {
                self->_lastWindowCols = cols;
                self->_lastWindowRows = rows;
                changed = YES;
            }
        }
#if !ISH_LINUX
        if (changed)
            tty_resize(tty, (struct winsize_) {.col = cols, .row = rows});
        release_tty(tty);
#else
        if (!changed)
            return;
        async_do_in_workqueue(^{
            @synchronized (self) {
                if (self->_tty != tty)
                    return;
                tty->ops->resize(tty, cols, rows);
            }
        });
#endif
    }];
}

- (void)setInitialWindowSizeColumns:(int)columns rows:(int)rows {
#if !ISH_LINUX
    tty_t tty = retain_tty(self);
    if (tty == NULL)
        return;
    BOOL changed = NO;
    @synchronized (self) {
        if (tty == _tty && _lastWindowCols == 0 && columns > 0 && rows > 0) {
            _lastWindowCols = columns;
            _lastWindowRows = rows;
            changed = YES;
        }
    }
    if (changed)
        tty_resize(tty, (struct winsize_) {.col = columns, .row = rows});
    release_tty(tty);
#endif
}

- (void)serializeWithScrollback:(int)maxLines completion:(void (^)(NSString *))completion {
    if (!self.loaded) {
        completion(nil);
        return;
    }
    [self.webView evaluateJavaScript:[NSString stringWithFormat:@"exports.serialize?.(%d) ?? null", maxLines]
                   completionHandler:^(id result, NSError *error) {
        completion(error == nil && [result isKindOfClass:NSString.class] ? result : nil);
    }];
}

- (void)changeProperty:(void (^)(void))change {
    change();
    [NSNotificationCenter.defaultCenter postNotificationName:TerminalDidChangeNotification object:self];
}

- (void)jumpToPrompt:(int)direction {
    if (self.loaded)
        [self.webView evaluateJavaScript:[NSString stringWithFormat:@"exports.jumpToPrompt?.(%d)", direction < 0 ? -1 : 1]
                       completionHandler:nil];
}

- (void)lastCommandOutputSelecting:(BOOL)select completion:(void (^)(NSString *))completion {
    if (!self.loaded) {
        completion(nil);
        return;
    }
    NSString *script = select ? @"exports.selectLastCommandOutput?.() ?? null" : @"exports.lastCommandOutput?.() ?? null";
    [self.webView evaluateJavaScript:script completionHandler:^(id result, NSError *error) {
        completion([result isKindOfClass:NSString.class] ? result : nil);
    }];
}

- (void)lastLineWithCompletion:(void (^)(NSString *))completion {
    if (!self.loaded) {
        completion(nil);
        return;
    }
    [self.webView evaluateJavaScript:@"exports.lastLine?.() ?? null" completionHandler:^(id result, NSError *error) {
        completion([result isKindOfClass:NSString.class] ? result : nil);
    }];
}

- (void)restoreSnapshot:(NSString *)snapshot note:(NSString *)note {
    self.snapshot = snapshot;
    self.snapshotNote = note;
    if (self.loaded)
        [self showSnapshot];
}

// Runs before the first output is sent to a newly loaded page.
- (void)showSnapshot {
    if (self.snapshot == nil)
        return;
    NSData *json = [NSJSONSerialization dataWithJSONObject:@[self.snapshot, self.snapshotNote ?: @""] options:0 error:nil];
    if (json == nil)
        return;
    NSString *args = [[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding];
    [self.webView evaluateJavaScript:[NSString stringWithFormat:@"exports.restore?.apply(null, %@)", args] completionHandler:nil];
}

- (void)setEnableVoiceOverAnnounce:(BOOL)enableVoiceOverAnnounce {
    _enableVoiceOverAnnounce = enableVoiceOverAnnounce;
    [self.webView evaluateJavaScript:[NSString stringWithFormat:@"exports.setAccessibilityEnabled(%@)",
                                      enableVoiceOverAnnounce ? @"true" : @"false"]
                   completionHandler:nil];
}

- (void)dealloc {
    terminal_output_free(&_output);
}

- (NSDate *)lastOutputDate {
    CFAbsoluteTime time;
#if !ISH_LINUX
    lock(&_dataLock);
    time = _lastOutputTime;
    unlock(&_dataLock);
#else
    @synchronized (self) {
        time = _lastOutputTime;
    }
#endif
    return time > 0 ? [NSDate dateWithTimeIntervalSinceReferenceDate:time] : nil;
}

- (BOOL)onScreen {
#if !ISH_LINUX
    lock(&_dataLock);
    BOOL onScreen = _onScreen;
    unlock(&_dataLock);
    return onScreen;
#else
    @synchronized (self) {
        return _onScreen;
    }
#endif
}

- (void)setOnScreen:(BOOL)onScreen {
#if !ISH_LINUX
    lock(&_dataLock);
    _onScreen = onScreen;
    // A hidden terminal never holds up its program; let waiting writers go.
    notify(&_dataConsumed);
    unlock(&_dataLock);
#else
    @synchronized (self) {
        _onScreen = onScreen;
    }
    if (!onScreen) {
        tty_t tty = self.tty;
        if (tty != NULL)
            async_do_in_irq(^{
                @synchronized (self) {
                    if (self->_tty == tty)
                        tty->ops->can_output(tty);
                }
            });
    }
#endif
    if (onScreen && self.hiddenPageWaits)
        [self reloadPage];
    [self.refreshTask schedule];
}

- (int)sendOutput:(const void *)buf length:(int)len {
#if !ISH_LINUX
    return [self sendOutput:buf length:len lineMode:-1 writerGroup:0 session:0];
}

// lineMode: 1 while the program reads whole lines with echo (canonical mode,
// as a shell runs its commands), 0 otherwise, -1 if not known. A change is
// put in the output where it happens, as OSC 6974, for the page's word wrap
// (xterm-term-bridge.js): only such output is wrapped at words.
// writerGroup: the writer's process group when it is the foreground one,
// otherwise 0; session: the terminal's session, whose number is the group of
// its shell. A change goes in the output too, as OSC 6975: the page then ends
// the paste, mouse, and keyboard modes that programs left on.
- (int)sendOutput:(const void *)buf length:(int)len lineMode:(int)lineMode writerGroup:(int)writerGroup session:(int)session {
    lock(&_dataLock);
    if (!NSThread.isMainThread) {
        // The main thread is the only one that can unblock this, so sleeping here would be a deadlock.
        // The only reason for this to be called on the main thread is if input is echoed.
        // Only an on-screen terminal makes its program wait: a hidden web
        // view may be throttled or frozen by the system.
        while (terminal_output_writer_must_wait(&_output, _onScreen, BUF_SIZE))
            wait_for_ignore_signals(&_dataConsumed, &_dataLock, NULL);
    }
    unsigned long long dropped = _output.dropped;
    if (lineMode >= 0 && lineMode != _lineModeSent) {
        char mode[16];
        int length = snprintf(mode, sizeof(mode), "\x1b]6974;%d\a", lineMode);
        if (terminal_output_append(&_output, mode, (size_t) length, !_onScreen))
            _lineModeSent = lineMode;
    }
    if (writerGroup > 0 && writerGroup != _writerGroupSent) {
        char writer[80];
        int length = snprintf(writer, sizeof(writer), "\x1b]6975;%s;%d;%d\a", _writerToken.UTF8String,
                              writerGroup, session);
        if (terminal_output_append(&_output, writer, (size_t) length, !_onScreen))
            _writerGroupSent = writerGroup;
    }
    terminal_output_append(&_output, buf, (size_t) len, !_onScreen);
    if (_output.dropped != dropped) {
        // The notes above can be in what was skipped: write them again.
        _lineModeSent = -1;
        _writerGroupSent = 0;
    }
    _lastOutputTime = CFAbsoluteTimeGetCurrent();
    [self.refreshTask schedule];
    unlock(&_dataLock);
#else
    @synchronized (self) {
        int room = [self roomForOutput];
        if (len > room)
            len = room;
        if (len > 0) {
            terminal_output_append(&_output, buf, (size_t) len, !_onScreen);
            _lastOutputTime = CFAbsoluteTimeGetCurrent();
            [_refreshTask schedule];
        }
    }
#endif
    return len;
}

#if ISH_LINUX
- (int)roomForOutput {
    @synchronized (self) {
        if (!_onScreen)
            return 1 << 20;
        if (_output.length > BUF_SIZE)
            return 0;
        return BUF_SIZE - (int) _output.length;
    }
}
#endif

- (void)sendInput:(NSData *)input {
    if (input == nil || input.length == 0)
        return;
#if !ISH_LINUX
    if (!NSThread.isMainThread) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self sendInput:input];
        });
        return;
    }
    // An interrupt, quit or suspend key cancels a paste that is still waiting
    // for the program to read it, instead of queueing behind it.
    if (input.length == 1 && self.pendingInput.length > self.pendingInputOffset) {
        char ch = ((const char *) input.bytes)[0];
        if (ch == '\x03' || ch == '\x1a' || ch == '\x1c')
            [self discardPendingInput];
    }
    if (self.pendingInput == nil) {
        self.pendingInput = [NSMutableData new];
        self.inputStalledMilliseconds = 0;
    }
    // Input waiting for the program is capped; beyond that it is refused
    // with a bell rather than held without limit.
    if (self.pendingInput.length - self.pendingInputOffset + input.length > PENDING_INPUT_LIMIT) {
        [self ringBell];
        return;
    }
    [self.pendingInput appendData:input];
    [self drainPendingInput];
#else
    tty_t tty;
    @synchronized (self) {
        tty = self->_tty;
    }
    if (tty == NULL)
        return;
    async_do_in_workqueue(^{
        NSData *inputRef = input;
        @synchronized (self) {
            if (self->_tty != tty)
                return;
            tty->ops->send_input(tty, inputRef.bytes, inputRef.length);
        }
    });
#endif
}

#if !ISH_LINUX
// tty_input takes only what fits in the tty's input buffer (4 KiB) and says
// how much that was. Keep the rest and offer it again once the program has
// read some, so that large pastes are not cut short.
- (void)drainPendingInput {
    tty_t tty = retain_tty(self);
    if (tty == NULL) {
        [self discardPendingInput];
        return;
    }
    NSMutableData *pending = self.pendingInput;
    while (pending.length > self.pendingInputOffset) {
        ssize_t written = tty_input(tty, (const char *) pending.bytes + self.pendingInputOffset,
                                    pending.length - self.pendingInputOffset, 0);
        if (written <= 0)
            break;
        self.pendingInputOffset += (NSUInteger) written;
        self.inputStalledMilliseconds = 0;
    }
    lock(&tty->lock);
    bool lineMode = (tty->termios.lflags & ICANON_) != 0;
    unlock(&tty->lock);
    release_tty(tty);
    if (self.pendingInputOffset >= pending.length) {
        [self discardPendingInput];
        return;
    }
    // Give up on the rest, with a bell, so typing works again.
    if (terminal_paste_stalled(self.inputStalledMilliseconds, lineMode)) {
        NSLog(@"terminal: dropped %lu bytes of input the program did not read",
              (unsigned long) (pending.length - self.pendingInputOffset));
        [self discardPendingInput];
        [self ringBell];
        return;
    }
    if (self.pendingInputOffset > 64 * 1024) {
        [pending replaceBytesInRange:NSMakeRange(0, self.pendingInputOffset) withBytes:NULL length:0];
        self.pendingInputOffset = 0;
    }
    if (!self.inputRetryScheduled) {
        self.inputRetryScheduled = YES;
        int delay = terminal_paste_retry_delay(self.inputStalledMilliseconds);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay * (int64_t) NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
            self.inputRetryScheduled = NO;
            self.inputStalledMilliseconds += delay;
            [self drainPendingInput];
        });
    }
}
#endif

- (void)discardPendingInput {
    self.pendingInput = nil;
    self.pendingInputOffset = 0;
}

// Rings the terminal's bell, as the app's own signal that input was refused.
- (void)ringBell {
    if (self.loaded)
        [self.webView evaluateJavaScript:@"exports.write?.('\\x07')" completionHandler:nil];
}

- (NSString *)arrow:(char)direction {
    return [NSString stringWithFormat:@"\x1b%c%c", self.applicationCursor ? 'O' : '[', direction];
}

- (void)refresh {
    if (!self.loaded)
        return;

#if !ISH_LINUX
    lock(&_dataLock);
    if (_outputInProgress || _output.length == 0) {
        unlock(&_dataLock);
        return;
    }
    NSData *data = [NSData dataWithBytes:_output.data length:_output.length];
    terminal_output_reset(&_output);
    _outputInProgress = YES;
    notify(&self->_dataConsumed);
    unlock(&_dataLock);
#else
    NSData *data;
    @synchronized (self) {
        if (_outputInProgress || _output.length == 0)
            return;
        data = [NSData dataWithBytes:_output.data length:_output.length];
        terminal_output_reset(&_output);
        _outputInProgress = YES;
        tty_t tty = self->_tty;
        if (tty != NULL)
            async_do_in_irq(^{
                @synchronized (self) {
                    if (self->_tty != tty)
                        return;
                    tty->ops->can_output(tty);
                }
            });
    }
#endif

    [self rememberOutput:data];
    self.outputCount++;
    NSString *dataString = [[NSString alloc] initWithBytes:data.bytes length:data.length encoding:NSISOLatin1StringEncoding];
    NSUInteger generation = self.outputGeneration;
    // The xterm.js bridge returns a promise that settles when the data has
    // been parsed; waiting for it is the flow control between the guest and
    // the web view.
    [self.webView callAsyncJavaScript:@"return await exports.write(data);"
                            arguments:@{@"data": dataString ?: @""}
                              inFrame:nil
                       inContentWorld:WKContentWorld.pageWorld
                    completionHandler:^(id result, NSError *error) {
        if (generation != self.outputGeneration)
            return;
        BOOL needsRefresh = NO;
#if !ISH_LINUX
        lock(&self->_dataLock);
        self->_outputInProgress = NO;
        needsRefresh = self->_output.length > 0;
        unlock(&self->_dataLock);
#else
        @synchronized (self) {
            self->_outputInProgress = NO;
            needsRefresh = self->_output.length > 0;
        }
#endif
        if (needsRefresh)
            [self.refreshTask schedule];
        if (error != nil) {
            NSLog(@"error sending bytes to the terminal: %@", error);
            return;
        }
    }];
}

+ (BOOL)convertCommand:(NSArray<NSString *> *)command toArgs:(char *)argv limitSize:(size_t)maxSize {
    const char **args = calloc(command.count ?: 1, sizeof(*args));
    if (args == NULL)
        return NO;
    for (NSUInteger i = 0; i < command.count; i++)
        args[i] = command[i].UTF8String ?: "";
    size_t used = terminal_pack_args(args, command.count, argv, maxSize);
    free(args);
    return used != 0;
}

+ (Terminal *)terminalWithType:(int)type number:(int)number {
    return [[Terminal alloc] initWithType:type number:number];
}

+ (Terminal *)terminalWithUUID:(NSUUID *)uuid {
    @synchronized (Terminal.class) {
        return [terminalsByUUID objectForKey:uuid];
    }
}

- (int)foregroundProcessGroup {
#if !ISH_LINUX
    // ttys_lock first, as fs/tty.c takes them: the tty's cleanup clears
    // self.tty while holding it, so the tty cannot go away meanwhile.
    lock(&ttys_lock);
    tty_t tty = self.tty;
    int group = 0;
    if (tty != NULL) {
        lock(&tty->lock);
        group = tty->fg_group;
        unlock(&tty->lock);
    }
    unlock(&ttys_lock);
    return group;
#else
    return 0;
#endif
}

- (void)destroy {
#if !ISH_LINUX
    tty_t tty = retain_tty(self);
#else
    tty_t tty = self.tty;
#endif
    if (tty != NULL) {
#if !ISH_LINUX
        {
            lock(&tty->lock);
            pid_t_ session = tty->session;
            pid_t_ foreground = tty->fg_group;
            tty_hangup(tty);
            unlock(&tty->lock);
            // A hang-up, as when a real terminal goes away: SIGHUP (and
            // SIGCONT for stopped jobs) to the foreground group and to the
            // session leader's group, so jobs that are not reading the
            // terminal stop too.
            for (int i = 0; i < 2; i++) {
                pid_t_ group = i == 0 ? foreground : session;
                if (group <= 0 || (i == 1 && group == foreground))
                    continue;
                send_group_signal(group, SIGHUP_, SIGINFO_NIL);
                send_group_signal(group, SIGCONT_, SIGINFO_NIL);
            }
        }
        release_tty(tty);
#else
        tty->ops->hangup(tty);
#endif
    }
    @synchronized (Terminal.class) {
        // Another terminal can have the number by now.
        if ([terminals objectForKey:self.terminalsKey] == self)
            [terminals removeObjectForKey:self.terminalsKey];
    }
}

+ (void)initialize {
    if (self == Terminal.class) {
        terminals = [NSMapTable strongToWeakObjectsMapTable];
        terminalsByUUID = [NSMapTable strongToWeakObjectsMapTable];
    }
}

@end

#if ISH_LINUX
nsobj_t Terminal_terminalWithType_number(int type, int number) {
    return CFBridgingRetain([Terminal terminalWithType:type number:number]);
}
int Terminal_sendOutput_length(nsobj_t _self, const char *data, int size) {
    return [(__bridge Terminal *) _self sendOutput:data length:size];
}
int Terminal_roomForOutput(nsobj_t _self) {
    return [(__bridge Terminal *) _self roomForOutput];
}
void Terminal_setLinuxTTY(nsobj_t _self, struct linux_tty *tty) {
    return [(__bridge Terminal *) _self setTty:tty];
}
#endif

#if !ISH_LINUX
static int ios_tty_init(struct tty *tty) {
    // This is called with ttys_lock but that results in deadlock since the main thread can also acquire ttys_lock. So release it.
    unlock(&ttys_lock);
    void (^init_block)(void) = ^{
        Terminal *terminal = [Terminal terminalWithType:tty->type number:tty->num];
        tty->data = (void *) CFBridgingRetain(terminal);
        terminal.tty = tty;
    };
    if ([NSThread isMainThread])
        init_block();
    else
        dispatch_sync(dispatch_get_main_queue(), init_block);

    lock(&ttys_lock);
    return 0;
}

static int ios_tty_write(struct tty *tty, const void *buf, size_t len, bool blocking) {
    Terminal *terminal = (__bridge Terminal *) tty->data;
    bool lines = (tty->termios.lflags & (ICANON_ | ECHO_)) == (ICANON_ | ECHO_);
    // An echo runs on the thread of the input, which is the app's main one:
    // no program wrote it.
    int writer = 0, session = 0;
    if (!NSThread.isMainThread && current != NULL) {
        lock(&tty->lock);
        if (current->group->pgid == tty->fg_group)
            writer = tty->fg_group;
        session = tty->session;
        unlock(&tty->lock);
    }
    return [terminal sendOutput:buf length:(int) len lineMode:lines writerGroup:writer session:session];
}

static void ios_tty_cleanup(struct tty *tty) {
    Terminal *terminal = CFBridgingRelease(tty->data);
    tty->data = NULL;
    terminal.tty = NULL;
}

struct tty_driver_ops ios_tty_ops = {
    .init = ios_tty_init,
    .write = ios_tty_write,
    .cleanup = ios_tty_cleanup,
};
DEFINE_TTY_DRIVER(ios_console_driver, &ios_tty_ops, TTY_CONSOLE_MAJOR, 64);
struct tty_driver ios_pty_driver = {.ops = &ios_tty_ops};
#endif
