// termios jit-exec: runs a JIT lane job (docs/JIT_LANE.md) in a web view the
// user never sees, where JavaScript and WebAssembly run with WebKit's JIT,
// and writes the response file.
//
//   termios jit-exec [-T SECONDS] REQUEST RESPONSE
//
// The runner page (JitLane.bundle) is served read-only from the app bundle
// by a URL scheme handler on termios-lane:, with its Content-Security-Policy
// as a header on every response; a content rule list that blocks every load
// except the scheme's is a second layer. The web view uses a non-persistent
// data store, has one script message handler (termiosLane) whose messages
// are checked strictly (GuestJitPure.m), never navigates after loading the
// runner page and opens no windows. Tools' own files (the TypeScript
// compiler, esbuild.wasm) are not in the app: they arrive in the request
// like any other file, after termios jit setup installed them in the guest.
//
// One job runs at a time (another call exits 6). A request may carry its
// manifest, or ask the command to list and hash the project itself
// ("collect"), which is much faster than doing it in interpreted Python and
// lets this side answer the page's reads of files that were not sent.
//
// The page's code runs what the program supplies (the tools' files arrive in
// the request), so every job asks the broker for jit first. Files reach the
// page only as bytes from memory, through the scheme handler: WebKit gets no
// file URL and nothing is written to the app's storage. Guest files are read
// and the response written through the guest filesystem with the calling
// program's credentials. A page serves jobs of one set of credentials only,
// and is torn down after a time-out, a cancellation or a failure.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <CommonCrypto/CommonDigest.h>
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#import "GuestCommandsSupport.h"
#import "GuestJit.h"
#import "GuestJitPure.h"
#import "GuestPolicy.h"
#import "GuestWebNavigation.h"
#include "GuestJitCore.h"
#include "GuestRegularFile.h"
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/stat.h"
#include "fs/path.h"

#define JIT_SCHEME @"termios-lane"
#define JIT_RUNNER @"termios-lane://lane/runner.html"
#define JIT_LOAD_SECONDS 20
#define JIT_IDLE_SECONDS 120
#define JIT_MARGIN_SECONDS 60
#define JIT_DEFAULT_TIMEOUT_MS 600000
#define JIT_MAX_TIMEOUT_MS 600000
#define JIT_QUEUE_LIMIT 4096
#define JIT_MAX_ROUNDS 4
#define JIT_EXIT_UNAVAILABLE 69
#define JIT_IO_CHUNK 65536

static atomic_bool jit_busy;

// --- The runner page host (main thread) ---

@interface TermiosJitWindow : UIWindow
@end

@implementation TermiosJitWindow
- (BOOL)canBecomeKeyWindow {
    return NO;
}
@end

@interface TermiosJitLane : NSObject <WKScriptMessageHandler, WKURLSchemeHandler, WKNavigationDelegate, WKUIDelegate>
@property WKWebView *webView;
@property UIWindow *window;
@property BOOL loaded;
@property BOOL ready;
@property NSString *engine;
@property NSString *job;            // the running job's id, nil between jobs
@property NSData *pack;             // served once as jobs/NAME (the slot)
@property NSString *owner;          // credentials key of the jobs the page served
@property NSUInteger generation;
@property NSUInteger rejected;      // invalid page messages since the job began
// Messages for the guest thread, guarded by @synchronized (queue).
@property NSMutableArray<NSDictionary *> *queue;
@property dispatch_semaphore_t signal;
@end

static WKContentRuleList *jit_rules;

static void jit_forget_hashes(void);

@implementation TermiosJitLane {
    struct jit_pack_slot _slot;
}

+ (instancetype)shared {
    static TermiosJitLane *lane;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        lane = [TermiosJitLane new];
        lane.queue = [NSMutableArray array];
        lane.signal = dispatch_semaphore_create(0);
    });
    return lane;
}

- (void)enqueue:(NSDictionary *)message {
    @synchronized (self.queue) {
        // Progress reports are the only messages that may be dropped.
        if (self.queue.count >= JIT_QUEUE_LIMIT && [message[@"t"] isEqual:@"progress"])
            return;
        [self.queue addObject:message];
    }
    dispatch_semaphore_signal(self.signal);
}

- (NSDictionary *)dequeue {
    @synchronized (self.queue) {
        if (self.queue.count == 0)
            return nil;
        NSDictionary *message = self.queue.firstObject;
        [self.queue removeObjectAtIndex:0];
        return message;
    }
}

- (void)clearQueue {
    @synchronized (self.queue) {
        [self.queue removeAllObjects];
    }
}

- (UIWindowScene *)scene {
    for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
        if ([scene isKindOfClass:UIWindowScene.class] && scene.activationState == UISceneActivationStateForegroundActive)
            return (UIWindowScene *) scene;
    }
    for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
        if ([scene isKindOfClass:UIWindowScene.class])
            return (UIWindowScene *) scene;
    }
    return nil;
}

// Every load is blocked except the runner's own scheme (and the blob: URLs
// the page makes from a job's tool files). The page's CSP already forbids
// network loads; this holds even if a policy were bypassed. Without the
// compiled list the page does not start (tried again at the next job).
- (void)prepareRules:(void (^)(void))then {
    if (jit_rules != nil) {
        then();
        return;
    }
    NSString *rules = @"[{\"trigger\":{\"url-filter\":\".*\"},\"action\":{\"type\":\"block\"}},"
            "{\"trigger\":{\"url-filter\":\"^termios-lane:\"},\"action\":{\"type\":\"ignore-previous-rules\"}},"
            "{\"trigger\":{\"url-filter\":\"^blob:\"},\"action\":{\"type\":\"ignore-previous-rules\"}}]";
    [WKContentRuleListStore.defaultStore compileContentRuleListForIdentifier:@"termios-jit-block-all"
            encodedContentRuleList:rules completionHandler:^(WKContentRuleList *list, NSError *error) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (list == nil)
                NSLog(@"termios jit-exec: content rules not compiled: %@", error);
            jit_rules = list;
            then();
        });
    }];
}

// Starts the runner page unless it is running; "ready" or "lane-failed"
// reaches the queue.
- (void)start {
    self.generation++;
    if (self.webView != nil) {
        if (self.ready)
            [self enqueue:@{@"t": @"ready"}];
        return;
    }
    [self prepareRules:^{
        if (self.webView != nil)
            return;
        if (jit_rules == nil) {
            [self enqueue:@{@"t": @"lane-failed", @"message": @"the lane's content rules could not be compiled"}];
            return;
        }
        WKWebViewConfiguration *configuration = [WKWebViewConfiguration new];
        configuration.websiteDataStore = WKWebsiteDataStore.nonPersistentDataStore;
        [configuration setURLSchemeHandler:self forURLScheme:JIT_SCHEME];
        WKUserContentController *content = [WKUserContentController new];
        [content addScriptMessageHandler:self name:@"termiosLane"];
        [content addContentRuleList:jit_rules];
        configuration.userContentController = content;
        configuration.preferences.javaScriptCanOpenWindowsAutomatically = NO;
        configuration.allowsInlineMediaPlayback = NO;
        configuration.mediaTypesRequiringUserActionForPlayback = WKAudiovisualMediaTypeAll;
        self.webView = [[WKWebView alloc] initWithFrame:CGRectMake(0, 0, 1, 1) configuration:configuration];
        self.webView.navigationDelegate = self;
        self.webView.UIDelegate = self;
        self.webView.userInteractionEnabled = NO;
        self.webView.accessibilityElementsHidden = YES;
        // WebKit throttles timers and may suspend the content process of a
        // web view that is in no window, or hidden or fully transparent. The
        // view therefore sits in a window of its own behind the terminal
        // window (like termios web's headless sessions): on screen as far as
        // WebKit is concerned, 1 x 1 point and covered, never seen and never
        // taking touches.
        UIWindowScene *scene = [self scene];
        if (scene != nil) {
            self.window = [[TermiosJitWindow alloc] initWithWindowScene:scene];
            self.window.windowLevel = UIWindowLevelNormal - 1;
            self.window.userInteractionEnabled = NO;
            self.window.accessibilityElementsHidden = YES;
            self.window.frame = CGRectMake(0, 0, 1, 1);
            self.window.rootViewController = [UIViewController new];
            [self.window.rootViewController.view addSubview:self.webView];
            self.window.hidden = NO;
        }
        self.loaded = NO;
        self.ready = NO;
        [self.webView loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:JIT_RUNNER]]];
    }];
}

- (void)teardown {
    if (self.webView != nil) {
        [self.webView.configuration.userContentController removeScriptMessageHandlerForName:@"termiosLane"];
        self.webView.navigationDelegate = nil;
        self.webView.UIDelegate = nil;
        [self.webView stopLoading];
        [self.webView removeFromSuperview];
    }
    self.window.hidden = YES;
    self.window = nil;
    self.webView = nil;
    self.loaded = NO;
    self.ready = NO;
    [self clearPack];
}

// The page, its workers and its content cache hold what earlier jobs sent.
// A job with other guest credentials starts a new page and hashes its files
// again, so nothing one guest user's job read reaches another's.
- (void)useFor:(NSString *)owner {
    if (self.owner != nil && ![self.owner isEqualToString:owner]) {
        [self teardown];
        jit_forget_hashes();
    }
    self.owner = owner;
}

- (void)armPack:(NSData *)pack name:(NSString *)name {
    if (jit_pack_slot_arm(&_slot, name.UTF8String))
        self.pack = pack;
    else
        [self clearPack];
}

- (void)clearPack {
    jit_pack_slot_clear(&_slot);
    self.pack = nil;
}

// Tears the page down after a quiet period, releasing its memory (the
// content cache and the tools' workers) until the next job.
- (void)scheduleIdleTeardown {
    NSUInteger generation = ++self.generation;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (JIT_IDLE_SECONDS * NSEC_PER_SEC)),
            dispatch_get_main_queue(), ^{
        if (self.generation == generation && self.job == nil)
            [self teardown];
    });
}

- (void)post:(NSDictionary *)message {
    if (self.webView == nil) {
        [self enqueue:@{@"t": @"lane-failed", @"message": @"the runner page is gone"}];
        return;
    }
    NSData *json = [NSJSONSerialization dataWithJSONObject:message options:0 error:nil];
    NSString *text = json != nil ? [[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding] : nil;
    if (text == nil) {
        [self enqueue:@{@"t": @"lane-failed", @"message": @"a message could not be encoded"}];
        return;
    }
    [self.webView callAsyncJavaScript:@"termiosLane.post(m); return true;" arguments:@{@"m": text} inFrame:nil
            inContentWorld:WKContentWorld.pageWorld completionHandler:^(id value, NSError *error) {
        if (error != nil)
            [self enqueue:@{@"t": @"lane-failed", @"message": error.localizedDescription ?: @"script error"}];
    }];
}

// --- WKScriptMessageHandler ---

- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message {
    if (message.webView != self.webView || !message.frameInfo.isMainFrame ||
            ![message.frameInfo.securityOrigin.protocol isEqualToString:JIT_SCHEME])
        return;
    NSString *error = nil;
    NSDictionary *checked = jit_check_page_message(message.body, self.job, &error);
    if (checked == nil) {
        if (++self.rejected == 1)
            NSLog(@"termios jit-exec: refused a page message: %@", error);
        if (self.job != nil && self.rejected == 100)
            [self enqueue:@{@"t": @"lane-failed", @"message": @"the runner page sent invalid messages"}];
        return;
    }
    NSString *type = checked[@"t"];
    if ([type isEqualToString:@"ready"]) {
        self.ready = YES;
        self.engine = checked[@"engine"] == NSNull.null ? nil : checked[@"engine"];
    }
    if ([type isEqualToString:@"stats"])
        return;
    [self enqueue:checked];
}

// --- WKURLSchemeHandler ---

- (void)webView:(WKWebView *)webView startURLSchemeTask:(id<WKURLSchemeTask>)task {
    NSURL *url = task.request.URL;
    NSData *body = nil;
    const char *mime = NULL;
    if ([url.host isEqualToString:@"lane"] && [task.request.HTTPMethod isEqualToString:@"GET"]) {
        char file[256];
        enum jit_resource kind = jit_scheme_resolve(url.path.UTF8String, file, sizeof(file), &mime);
        if (kind == JIT_RESOURCE_FILE) {
            NSURL *bundle = [NSBundle.mainBundle URLForResource:@"JitLane" withExtension:@"bundle"];
            body = bundle != nil ? [NSData dataWithContentsOfURL:[bundle URLByAppendingPathComponent:[NSString stringWithUTF8String:file]]] : nil;
        } else if (kind == JIT_RESOURCE_PACK && jit_pack_slot_take(&_slot, file)) {
            // Served once: the page fetches each job's pack a single time.
            body = self.pack;
            self.pack = nil;
        }
    }
    NSMutableDictionary *headers = [@{
        @"Content-Type": body != nil && mime != NULL ? @(mime) : @"text/plain; charset=utf-8",
        @"Content-Length": [NSString stringWithFormat:@"%lu", (unsigned long) body.length],
        @"Content-Security-Policy": @(jit_csp),
        @"X-Content-Type-Options": @"nosniff",
        @"Cache-Control": @"no-store",
    } mutableCopy];
    NSHTTPURLResponse *response = [[NSHTTPURLResponse alloc] initWithURL:url statusCode:body != nil ? 200 : 404
            HTTPVersion:@"HTTP/1.1" headerFields:headers];
    [task didReceiveResponse:response];
    [task didReceiveData:body ?: [NSData data]];
    [task didFinish];
}

- (void)webView:(WKWebView *)webView stopURLSchemeTask:(id<WKURLSchemeTask>)task {
    // Tasks finish synchronously in startURLSchemeTask.
}

// --- WKNavigationDelegate, WKUIDelegate ---

// The runner page is loaded once; every other navigation is cancelled.
- (void)webView:(WKWebView *)webView decidePolicyForNavigationAction:(WKNavigationAction *)action
        decisionHandler:(void (^)(WKNavigationActionPolicy))decisionHandler {
    bool main_frame = action.targetFrame == nil || action.targetFrame.isMainFrame;
    bool allowed = !self.loaded && main_frame && [action.request.URL.absoluteString isEqualToString:JIT_RUNNER];
    if (allowed)
        self.loaded = YES;
    decisionHandler(allowed ? GuestNavigationActionPolicyAllowHere : WKNavigationActionPolicyCancel);
}

// Only the runner page itself is displayed; nothing becomes a download.
- (void)webView:(WKWebView *)webView decidePolicyForNavigationResponse:(WKNavigationResponse *)response
        decisionHandler:(void (^)(WKNavigationResponsePolicy))decisionHandler {
    bool runner = response.isForMainFrame && [response.response.URL.absoluteString isEqualToString:JIT_RUNNER];
    decisionHandler(runner ? WKNavigationResponsePolicyAllow : WKNavigationResponsePolicyCancel);
}

// window.open opens nothing.
- (WKWebView *)webView:(WKWebView *)webView createWebViewWithConfiguration:(WKWebViewConfiguration *)configuration
        forNavigationAction:(WKNavigationAction *)action windowFeatures:(WKWindowFeatures *)features {
    return nil;
}

// No camera, microphone or motion sensors for the page, and no prompt.
- (void)webView:(WKWebView *)webView requestMediaCapturePermissionForOrigin:(WKSecurityOrigin *)origin
        initiatedByFrame:(WKFrameInfo *)frame type:(WKMediaCaptureType)type
        decisionHandler:(void (^)(WKPermissionDecision))decisionHandler API_AVAILABLE(ios(15.0)) {
    decisionHandler(WKPermissionDecisionDeny);
}

- (void)webView:(WKWebView *)webView requestDeviceOrientationAndMotionPermissionForOrigin:(WKSecurityOrigin *)origin
        initiatedByFrame:(WKFrameInfo *)frame
        decisionHandler:(void (^)(WKPermissionDecision))decisionHandler API_AVAILABLE(ios(15.0)) {
    decisionHandler(WKPermissionDecisionDeny);
}

- (void)loadFailed:(NSError *)error {
    if (self.ready)
        return;
    [self enqueue:@{@"t": @"lane-failed", @"message": [NSString stringWithFormat:@"the runner page did not load: %@",
            error.localizedDescription ?: @"unknown error"]}];
}

- (void)webView:(WKWebView *)webView didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    [self loadFailed:error];
}

- (void)webView:(WKWebView *)webView didFailNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    [self loadFailed:error];
}

// Usually the WebContent memory limit. The running job fails with
// lane-crashed and the next call starts a new page.
- (void)webViewWebContentProcessDidTerminate:(WKWebView *)webView {
    [self teardown];
    [self enqueue:@{@"t": @"crashed"}];
}

@end

// --- The guest filesystem for the manifest (guest thread) ---

static int guest_jit_lstat(void *context, const char *path, struct jit_stat *out) {
    (void) context;
    struct statbuf stat;
    int err = generic_statat(AT_PWD, path, &stat, false);
    if (err < 0)
        return err;
    memset(out, 0, sizeof(*out));
    switch (stat.mode & S_IFMT) {
        case S_IFDIR: out->kind = JIT_DIR; break;
        case S_IFREG: out->kind = JIT_FILE; break;
        case S_IFLNK: out->kind = JIT_LINK; break;
        default: out->other = true; break;
    }
    out->size = stat.size;
    out->mode = stat.mode & 07777;
    out->mtime_ns = (int64_t) stat.mtime * 1000000000 + stat.mtime_nsec;
    out->inode = stat.inode;
    return 0;
}

static int guest_jit_list(void *context, const char *path, char ***names, size_t *count) {
    (void) context;
    struct fd *fd = generic_open(path, O_RDONLY_ | O_DIRECTORY_ | O_NONBLOCK_, 0);
    if (IS_ERR(fd))
        return (int) PTR_ERR(fd);
    if (fd->ops->readdir == NULL) {
        fd_close(fd);
        return _ENOTDIR;
    }
    size_t n = 0, capacity = 32;
    char **list = malloc(capacity * sizeof(*list));
    int err = 0;
    while (list != NULL) {
        struct dir_entry entry = {0};
        err = fd->ops->readdir(fd, &entry);
        if (err <= 0)
            break;
        if (strcmp(entry.name, ".") == 0 || strcmp(entry.name, "..") == 0)
            continue;
        if (n == capacity) {
            char **grown = realloc(list, (capacity *= 2) * sizeof(*list));
            if (grown == NULL)
                break;
            list = grown;
        }
        list[n] = strdup(entry.name);
        if (list[n] != NULL)
            n++;
    }
    fd_close(fd);
    if (list == NULL)
        return _ENOMEM;
    if (err < 0) {
        for (size_t i = 0; i < n; i++)
            free(list[i]);
        free(list);
        return err;
    }
    *names = list;
    *count = n;
    return 0;
}

static long guest_jit_readlink(void *context, const char *path, char *buffer, size_t size) {
    (void) context;
    ssize_t n = generic_readlinkat(AT_PWD, path, buffer, size - 1);
    if (n < 0)
        return (long) n;
    buffer[n] = '\0';
    return (long) n;
}

static int guest_jit_read(void *context, const char *path, size_t limit, uint8_t **data, size_t *length) {
    (void) context;
    // Non-blocking, and only a regular file is read: a FIFO put in the
    // tree would otherwise hold the command in open() or read() beyond any
    // cancel (GuestRegularFile.h). Links are followed, as os.stat does.
    struct fd *fd = guest_regular_only(generic_open(path, O_RDONLY_ | O_NONBLOCK_, 0));
    if (IS_ERR(fd))
        return (int) PTR_ERR(fd);
    if (fd->ops->read == NULL) {
        fd_close(fd);
        return _EISDIR;
    }
    size_t capacity = 65536, n = 0;
    uint8_t *buffer = malloc(capacity);
    ssize_t got = 0;
    while (buffer != NULL && n <= limit) {
        if (capacity - n < JIT_IO_CHUNK) {
            uint8_t *grown = realloc(buffer, capacity *= 2);
            if (grown == NULL) {
                free(buffer);
                buffer = NULL;
                break;
            }
            buffer = grown;
        }
        got = fd->ops->read(fd, buffer + n, JIT_IO_CHUNK);
        if (got <= 0)
            break;
        n += (size_t) got;
    }
    fd_close(fd);
    if (buffer == NULL)
        return _ENOMEM;
    if (got < 0) {
        free(buffer);
        return (int) got;
    }
    *data = buffer;
    *length = n;
    return 0;
}

static void guest_jit_sha256(void *context, const uint8_t *data, size_t length, char hex[65]) {
    (void) context;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data, (CC_LONG) length, digest);
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++)
        snprintf(hex + 2 * i, 3, "%02x", digest[i]);
}

// Hashes kept for the app session, by path, while size, modification time
// and inode are unchanged: a warm run hashes only what changed.
static NSMutableDictionary<NSString *, NSArray *> *jit_hash_cache;

static void jit_forget_hashes(void) {
    @synchronized (NSMutableDictionary.class) {
        jit_hash_cache = nil;
    }
}

static bool guest_jit_cached_hash(void *context, const char *path, const struct jit_stat *stat, char hex[65]) {
    (void) context;
    // A remembered hash stands in for reading the file, so the caller must
    // still be allowed to read it.
    if (generic_accessat(AT_PWD, path, AC_R, true) < 0)
        return false;
    NSArray *item;
    @synchronized (NSMutableDictionary.class) {
        item = jit_hash_cache[@(path)];
    }
    if (item == nil || [item[0] unsignedLongLongValue] != stat->size || [item[1] longLongValue] != stat->mtime_ns ||
            [item[2] unsignedLongLongValue] != stat->inode)
        return false;
    memcpy(hex, [item[3] UTF8String], 65);
    return true;
}

static void guest_jit_store_hash(void *context, const char *path, const struct jit_stat *stat, const char hex[65]) {
    (void) context;
    @synchronized (NSMutableDictionary.class) {
        if (jit_hash_cache == nil || jit_hash_cache.count > 300000)
            jit_hash_cache = [NSMutableDictionary dictionary];
        jit_hash_cache[@(path)] = @[@(stat->size), @(stat->mtime_ns), @(stat->inode), @(hex)];
    }
}

static const struct jit_fs_ops guest_jit_ops = {
    .lstat = guest_jit_lstat, .list = guest_jit_list, .readlink = guest_jit_readlink, .read = guest_jit_read,
    .sha256 = guest_jit_sha256, .cached_hash = guest_jit_cached_hash, .store_hash = guest_jit_store_hash,
};

// --- A job (guest thread) ---

struct jit_job {
    NSDictionary *header;                         // the request header
    NSDictionary<NSString *, NSData *> *blobs;    // contents carried by the request
    struct jit_manifest manifest;                 // collect mode
    bool collect;
    NSMutableDictionary<NSString *, NSString *> *paths;  // collect mode: hash -> guest path
};

static NSArray *manifest_files(const struct jit_manifest *manifest, NSMutableDictionary *paths) {
    NSMutableArray *files = [NSMutableArray arrayWithCapacity:manifest->count];
    for (size_t i = 0; i < manifest->count; i++) {
        const struct jit_entry *e = &manifest->entries[i];
        NSString *p = @(e->path);
        if (p == nil || [p isEqualToString:@"/"])
            continue;
        if (e->kind == JIT_DIR) {
            [files addObject:@{@"p": p, @"d": @YES}];
        } else if (e->kind == JIT_LINK) {
            [files addObject:@{@"p": p, @"l": @(e->link) ?: @""}];
        } else if (e->hashed) {
            NSString *h = @(e->hash);
            paths[h] = p;
            [files addObject:@{@"p": p, @"s": @(e->size), @"m": @(e->mode), @"h": h}];
        } else {
            [files addObject:@{@"p": p, @"s": @(e->size), @"m": @(e->mode)}];
        }
    }
    return files;
}

static NSArray *manifest_roots(const struct jit_manifest *manifest) {
    NSMutableArray *roots = [NSMutableArray array];
    for (size_t i = 0; i < manifest->root_count; i++)
        [roots addObject:@(manifest->roots[i])];
    return roots;
}

// Contents for a hash the page asked for: from the request, or read from
// the guest file the manifest names (checked against the hash).
static NSData *job_content(struct jit_job *job, NSString *h) {
    NSData *data = job->blobs[h];
    if (data != nil || !job->collect)
        return data;
    NSString *path = job->paths[h];
    if (path == nil)
        return nil;
    uint8_t *bytes = NULL;
    size_t length = 0;
    if (guest_jit_read(NULL, path.UTF8String, JIT_MAX_TOOL_FILE, &bytes, &length) != 0)
        return nil;
    data = [NSData dataWithBytesNoCopy:bytes length:length freeWhenDone:YES];
    return [jit_sha256_hex(data) isEqualToString:h] ? data : nil;
}

static void post_message(TermiosJitLane *lane, NSDictionary *message) {
    guest_on_main(5, ^{
        [lane post:message];
    });
}

// Waits for the next message until deadline (seconds since 1970); nil on
// timeout or cancellation (check guest_cancelled()).
static NSDictionary *next_message(TermiosJitLane *lane, double deadline) {
    for (;;) {
        NSDictionary *message = [lane dequeue];
        if (message != nil)
            return message;
        double left = deadline - NSDate.date.timeIntervalSince1970;
        if (left <= 0 || !guest_wait(lane.signal, left < 0.25 ? left : 0.25)) {
            if (guest_cancelled() || deadline - NSDate.date.timeIntervalSince1970 <= 0)
                return [lane dequeue];
        }
    }
}

static NSDictionary *error_response(NSString *status, NSString *code, NSString *message) {
    return @{@"protocol": @1, @"kind": @"response", @"status": status,
            @"error": @{@"code": code, @"message": message ?: @""}};
}

// The calling guest program's credentials as a key (jit_caller_key).
static NSString *caller_key(void) {
    uint32_t groups[MAX_GROUPS];
    unsigned count = current->ngroups < MAX_GROUPS ? current->ngroups : MAX_GROUPS;
    for (unsigned i = 0; i < count; i++)
        groups[i] = current->groups[i];
    char key[512];
    jit_caller_key(current->euid, current->egid, groups, count, key, sizeof(key));
    return @(key);
}

// Starts the page if needed, a new one when the credentials differ from the
// previous job's, and waits until it is ready.
static NSString *lane_ready(TermiosJitLane *lane, NSString *owner) {
    guest_on_main(5, ^{
        [lane clearQueue];
        lane.job = nil;
        lane.rejected = 0;
        [lane useFor:owner];
        [lane start];
    });
    double deadline = NSDate.date.timeIntervalSince1970 + JIT_LOAD_SECONDS;
    for (;;) {
        NSDictionary *message = next_message(lane, deadline);
        if (message == nil)
            return guest_cancelled() ? @"cancelled" : @"the runner page did not start in time";
        if ([message[@"t"] isEqual:@"ready"])
            return nil;
        if ([message[@"t"] isEqual:@"lane-failed"] || [message[@"t"] isEqual:@"crashed"])
            return message[@"message"] ?: @"the runner page stopped";
    }
}

static NSString *new_job_id(void) {
    uint8_t random[16];
    if (SecRandomCopyBytes(kSecRandomDefault, sizeof(random), random) != errSecSuccess)
        arc4random_buf(random, sizeof(random));
    char hex[33];
    for (int i = 0; i < 16; i++)
        snprintf(hex + 2 * i, 3, "%02x", random[i]);
    return @(hex);
}

// One run of the tool in the page. Returns the response header and fills
// outputs (hash -> contents).
static NSDictionary *run_once(TermiosJitLane *lane, struct jit_job *job, NSArray *files, NSArray *roots,
        double deadline, NSMutableDictionary<NSString *, NSData *> *outputs) {
    NSDictionary *header = job->header;
    NSString *ident = new_job_id();
    guest_on_main(5, ^{
        lane.job = ident;
        lane.rejected = 0;
        lane.generation++;
    });
    post_message(lane, @{@"t": @"begin", @"id": ident, @"tool": header[@"tool"], @"args": header[@"args"],
            @"cwd": header[@"cwd"], @"env": header[@"env"] ?: @{}, @"options": header[@"options"],
            @"files": files, @"roots": roots});
    NSDictionary *result = nil;
    NSDictionary *failure = nil;
    bool cancel_sent = false;
    struct jit_budget budget = {0, 0};
    while (result == nil && failure == nil) {
        NSDictionary *message = next_message(lane, deadline);
        if (message == nil) {
            if (cancel_sent) {
                failure = guest_cancelled() ? error_response(@"cancelled", @"cancelled", @"cancelled") :
                        error_response(@"timeout", @"timeout", @"the job did not finish in time");
                break;
            }
            // Cancelled or out of time: ask the page to stop and give it a moment.
            post_message(lane, @{@"t": @"cancel", @"id": ident});
            cancel_sent = true;
            deadline = NSDate.date.timeIntervalSince1970 + 2;
            continue;
        }
        NSString *type = message[@"t"];
        if ([type isEqualToString:@"need"]) {
            if (!jit_budget_need(&budget)) {
                post_message(lane, @{@"t": @"cancel", @"id": ident});
                failure = error_response(@"error", @"bad-request", @"the runner page asked for contents too often");
                break;
            }
            NSMutableDictionary<NSString *, NSData *> *send = [NSMutableDictionary dictionary];
            NSMutableArray *missing = [NSMutableArray array];
            for (NSString *h in message[@"h"]) {
                NSData *data = job_content(job, h);
                if (data != nil)
                    send[h] = data;
                else
                    [missing addObject:h];
            }
            if (missing.count > 0) {
                post_message(lane, @{@"t": @"cancel", @"id": ident});
                if (job->collect) {
                    failure = error_response(@"error", @"file-changed", @"a file changed or vanished during the job");
                } else {
                    failure = @{@"protocol": @1, @"kind": @"response", @"status": @"need", @"missing": missing};
                }
                break;
            }
            if (send.count > 0) {
                NSData *pack = jit_pack_encode(@{@"kind": @"data"}, send);
                guest_on_main(5, ^{
                    [lane armPack:pack name:[ident stringByAppendingString:@".pack"]];
                });
                post_message(lane, @{@"t": @"pack", @"id": ident, @"url": [NSString stringWithFormat:@"jobs/%@.pack", ident]});
            }
            post_message(lane, @{@"t": @"run", @"id": ident});
        } else if ([type isEqualToString:@"out"]) {
            for (NSDictionary *file in message[@"files"]) {
                NSData *data = file[@"data"];
                if (outputs[file[@"h"]] != nil)
                    continue;
                if (!jit_budget_output(&budget, data.length)) {
                    post_message(lane, @{@"t": @"cancel", @"id": ident});
                    failure = error_response(@"error", @"output-too-large", @"the outputs exceed the lane's limit");
                    break;
                }
                outputs[file[@"h"]] = data;
            }
        } else if ([type isEqualToString:@"result"]) {
            result = message;
        } else if ([type isEqualToString:@"error"]) {
            failure = error_response(@"error", message[@"code"], message[@"message"] == NSNull.null ? nil : message[@"message"]);
        } else if ([type isEqualToString:@"crashed"]) {
            failure = error_response(@"error", @"lane-crashed", @"the web content process ended (often its memory limit)");
        } else if ([type isEqualToString:@"lane-failed"]) {
            failure = error_response(@"error", @"lane-unavailable", message[@"message"]);
        }
    }
    guest_on_main(5, ^{
        if ([lane.job isEqualToString:ident])
            lane.job = nil;
        [lane clearPack];
    });
    if (failure != nil)
        return failure;
    NSMutableDictionary *response = [result mutableCopy];
    [response removeObjectForKey:@"t"];
    [response removeObjectForKey:@"id"];
    response[@"protocol"] = @1;
    response[@"kind"] = @"response";
    for (NSDictionary *output in result[@"outputs"]) {
        if (outputs[output[@"h"]] == nil)
            return error_response(@"error", @"output-missing", @"an output file did not arrive");
    }
    return response;
}

static bool special_path(NSString *path) {
    return [path hasPrefix:@"/proc"] || [path hasPrefix:@"/sys"] || [path hasPrefix:@"/dev"];
}

// Supplies what the tool read without having it, as the Python front end does.
static bool supply_misses(struct jit_job *job, NSDictionary *response) {
    bool added = false;
    for (NSString *path in response[@"misses"]) {
        if (jit_manifest_supply(&job->manifest, &guest_jit_ops, path.UTF8String))
            added = true;
    }
    for (NSString *path in response[@"outside"]) {
        if (special_path(path) || jit_manifest_find(&job->manifest, path.UTF8String) != NULL)
            continue;
        struct jit_stat stat;
        if (guest_jit_lstat(NULL, path.UTF8String, &stat) != 0)
            continue;
        if (jit_manifest_add_path(&job->manifest, &guest_jit_ops, path.UTF8String)) {
            if (stat.kind == JIT_FILE)
                jit_manifest_supply(&job->manifest, &guest_jit_ops, path.UTF8String);
            added = true;
        }
    }
    return added && job->manifest.error == 0;
}

static NSString *manifest_error(const struct jit_manifest *manifest) {
    switch (manifest->error) {
        case JIT_ERROR_TOO_MANY: return @"too many files";
        case JIT_ERROR_TOO_LARGE: return [NSString stringWithFormat:@"file set too large at %s", manifest->error_path];
        case JIT_ERROR_CHANGED: return [NSString stringWithFormat:@"%s changed while being read", manifest->error_path];
        case JIT_ERROR_NO_TOOL: return [NSString stringWithFormat:@"the tool's files are not installed in %s (run termios jit setup)",
                manifest->error_path];
    }
    return @"out of memory";
}

static NSDictionary *run_job(struct jit_job *job, NSString *owner, double deadline, NSMutableDictionary *outputs) {
    TermiosJitLane *lane = TermiosJitLane.shared;
    double started = NSDate.date.timeIntervalSince1970;
    NSDictionary *collect = job->header[@"collect"];
    NSArray *files = job->header[@"files"];
    NSArray *roots = job->header[@"roots"] ?: @[];
    double collect_ms = 0;
    if (collect != nil) {
        enum jit_policy policy;
        jit_policy_named([collect[@"policy"] UTF8String], &policy);
        jit_manifest_init(&job->manifest, policy);
        job->collect = true;
        for (NSString *root in collect[@"roots"])
            jit_manifest_add_path(&job->manifest, &guest_jit_ops, root.UTF8String);
        NSArray *patterns = collect[@"tool_files"];
        const char *list[64];
        for (NSUInteger i = 0; i < patterns.count; i++)
            list[i] = [patterns[i] UTF8String];
        jit_manifest_add_tool(&job->manifest, &guest_jit_ops, [collect[@"tool_dir"] UTF8String], list, patterns.count);
        if (job->manifest.error != 0)
            return error_response(@"error", @"too-large", manifest_error(&job->manifest));
        collect_ms = (NSDate.date.timeIntervalSince1970 - started) * 1000;
    }
    NSString *problem = lane_ready(lane, owner);
    if (problem != nil)
        return error_response(guest_cancelled() ? @"cancelled" : @"error", @"lane-unavailable", problem);
    NSDictionary *response = nil;
    for (int round = 1; round <= JIT_MAX_ROUNDS; round++) {
        if (job->collect) {
            jit_manifest_sort(&job->manifest);
            job->paths = [NSMutableDictionary dictionary];
            files = manifest_files(&job->manifest, job->paths);
            roots = manifest_roots(&job->manifest);
        }
        [outputs removeAllObjects];
        response = run_once(lane, job, files, roots, deadline, outputs);
        if (!job->collect || ![response[@"status"] isEqual:@"ok"] || round == JIT_MAX_ROUNDS ||
                !supply_misses(job, response)) {
            NSMutableDictionary *final = [response mutableCopy];
            NSMutableDictionary *timing = [final[@"timing"] isKindOfClass:NSDictionary.class] ? [final[@"timing"] mutableCopy] :
                    [NSMutableDictionary dictionary];
            timing[@"rounds"] = @(round);
            timing[@"native_collect_ms"] = @(collect_ms);
            timing[@"native_total_ms"] = @((NSDate.date.timeIntervalSince1970 - started) * 1000);
            timing[@"entries"] = @(files.count);
            final[@"timing"] = timing;
            final[@"engine"] = lane.engine ?: NSNull.null;
            return final;
        }
    }
    return response;
}

// The consent prompt's detail: one labelled row per field the job names.
static NSString *prompt_rows(NSDictionary *header) {
    NSArray *args = header[@"args"];
    NSDictionary *collect = header[@"collect"];
    NSString *files = collect != nil ?
            [NSString stringWithFormat:@"read by Termios under %@", [collect[@"roots"] componentsJoinedByString:@", "]] :
            [NSString stringWithFormat:@"%lu listed by the program", (unsigned long) [header[@"files"] count]];
    return [@[
        [@"Tool: " stringByAppendingString:guest_clean_line(header[@"tool"], 40)],
        [@"Arguments: " stringByAppendingString:guest_clean_line([args componentsJoinedByString:@" "], 300)],
        [@"Directory: " stringByAppendingString:guest_clean_line(header[@"cwd"], 300)],
        [@"Files: " stringByAppendingString:guest_clean_line(files, 300)],
        [@"Tool files: " stringByAppendingString:guest_clean_line(header[@"options"][@"tool_dir"], 300)],
    ] componentsJoinedByString:@GUEST_POLICY_ROW];
}

static void usage(int fd, const char *name) {
    guest_printf(fd, "usage: %s [-T SECONDS] REQUEST RESPONSE\n", name);
}

int guest_jit_exec_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        usage(stdout_fd, name);
        guest_printf(stdout_fd, "Runs a JIT lane job (a TLP1 request file from termios jit) in a hidden web view and\n"
                "writes the response file. See docs/JIT_LANE.md.\n"
                "  -T SEC    give up after this long (default: the job's time limit plus %d s)\n"
                "Exits 0 when a response was written, 2 for an invalid request, 4 on timeout,\n"
                "6 while another job runs, 69 when the lane cannot start.\n", JIT_MARGIN_SECONDS);
        return 0;
    }
    __block double limit = 0;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "T:", ^bool(char option, const char *value) {
        return option == 'T' && guest_parse_timeout(value, &limit);
    }, positional);
    if (count != 2) {
        usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    @autoreleasepool {
        NSString *error = nil;
        NSData *request = guest_read_file(positional[0], JIT_MAX_REQUEST, &error);
        if (request == nil) {
            guest_printf(stderr_fd, "%s: %s\n", name, error.UTF8String);
            return GUEST_EXIT_USAGE;
        }
        NSDictionary<NSString *, NSData *> *blobs = nil;
        NSDictionary *header = jit_pack_decode(request, NO, &blobs, &error);
        if (header != nil)
            error = jit_check_request(header);
        if (header == nil || error != nil) {
            guest_printf(stderr_fd, "%s: invalid request: %s\n", name, error.UTF8String);
            return GUEST_EXIT_USAGE;
        }
        request = nil;
        // The program's own code runs in the lane: the jit capability, off
        // until the user turns it on. The prompt shows what the job names.
        int denied = guest_policy_check_rows(stderr_fd, name, GUEST_CAP_JIT, "", prompt_rows(header).UTF8String);
        if (denied)
            return denied;
        for (NSString *h in blobs) {
            if (![jit_sha256_hex(blobs[h]) isEqualToString:h]) {
                guest_printf(stderr_fd, "%s: invalid request: blob %s does not match its hash\n", name, h.UTF8String);
                return GUEST_EXIT_USAGE;
            }
        }
        bool expected = false;
        if (!atomic_compare_exchange_strong(&jit_busy, &expected, true)) {
            guest_printf(stderr_fd, "%s: another job is running\n", name);
            return GUEST_EXIT_BUSY;
        }
        double timeout_ms = [header[@"options"][@"timeout_ms"] doubleValue];
        if (!(timeout_ms > 0) || timeout_ms > JIT_MAX_TIMEOUT_MS)
            timeout_ms = JIT_DEFAULT_TIMEOUT_MS;
        double seconds = limit > 0 ? limit : timeout_ms / 1000 + JIT_MARGIN_SECONDS;
        double deadline = NSDate.date.timeIntervalSince1970 + seconds;
        struct jit_job job = {.header = header, .blobs = blobs};
        NSMutableDictionary<NSString *, NSData *> *outputs = [NSMutableDictionary dictionary];
        NSDictionary *response = run_job(&job, caller_key(), deadline, outputs);
        if (job.collect)
            jit_manifest_free(&job.manifest);
        // A page that finished a job keeps its warm workers and cache for a
        // while; after a time-out, a cancellation or any failure it goes at
        // once, with whatever the tool's code left running.
        TermiosJitLane *lane = TermiosJitLane.shared;
        bool keep = [response[@"status"] isEqual:@"ok"] || [response[@"status"] isEqual:@"need"];
        dispatch_async(dispatch_get_main_queue(), ^{
            if (keep)
                [lane scheduleIdleTeardown];
            else
                [lane teardown];
        });
        int status = 0;
        if (guest_cancelled()) {
            status = 1;
        } else if ([response[@"status"] isEqual:@"error"] &&
                [response[@"error"][@"code"] isEqual:@"lane-unavailable"]) {
            guest_printf(stderr_fd, "%s: %s\n", name, [response[@"error"][@"message"] UTF8String] ?: "lane unavailable");
            status = JIT_EXIT_UNAVAILABLE;
        } else if (NSDate.date.timeIntervalSince1970 > deadline && ![response[@"status"] isEqual:@"ok"]) {
            status = GUEST_EXIT_TIMEOUT;
        }
        if (status == 0 || status == GUEST_EXIT_TIMEOUT) {
            NSMutableDictionary<NSString *, NSData *> *send = [NSMutableDictionary dictionary];
            for (NSDictionary *output in response[@"outputs"]) {
                if (outputs[output[@"h"]] != nil)
                    send[output[@"h"]] = outputs[output[@"h"]];
            }
            NSData *data = jit_pack_encode(response, send);
            // Written through the guest filesystem with the program's own
            // permissions, as any file the program names.
            if (data == nil || !guest_replace_file(positional[1], data, &error)) {
                guest_printf(stderr_fd, "%s: %s\n", name, error.UTF8String ?: "cannot encode the response");
                status = 1;
            }
        }
        atomic_store(&jit_busy, false);
        return status;
    }
}

#endif
