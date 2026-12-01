// Host-watch backend for inotify on Apple platforms. See FsnotifyBackend.h
// and docs/FSNOTIFY.md. The core (kernel/fsnotify.c) coalesces reports,
// compares snapshots, caps the number of watched host objects and falls back
// to timed comparisons; this file only says when something may have changed.

#import <Foundation/Foundation.h>
#include <sys/resource.h>
#include <TargetConditionals.h>
#if TARGET_OS_IOS
#import <UIKit/UIKit.h>
#import "KeepAlive.h"
#endif
#import "FsnotifyBackend.h"
#include "kernel/fsnotify.h"

// Serial queue for every callback, at a priority that does not compete with
// the terminal or guest threads.
static dispatch_queue_t backend_queue;
static NSOperationQueue *presenter_queue;
// Every live watch, and the watches by resolved host path; backend_queue.
static NSMutableSet *watches;
static NSMutableDictionary<NSString *, NSMutableArray *> *watches_by_path;
static bool backgrounded; // backend_queue

static const unsigned long vnode_mask = DISPATCH_VNODE_WRITE | DISPATCH_VNODE_DELETE |
    DISPATCH_VNODE_RENAME | DISPATCH_VNODE_ATTRIB | DISPATCH_VNODE_EXTEND |
    DISPATCH_VNODE_LINK | DISPATCH_VNODE_REVOKE;

@class FsnotifyWatch;

// Reports coordinated changes in a watched folder: saves by the Files app
// and document-based editors (including in-place writes to files inside the
// folder, which change no directory entry and so raise no vnode event on it),
// and the remote updates that iCloud Drive and file providers apply with file
// coordination. Only notification methods are implemented: methods that let
// writers wait for this app (relinquish, accommodate deletion, save) would
// make other apps wait while this one is suspended.
@interface FsnotifyPresenter : NSObject <NSFilePresenter>
@property (weak) FsnotifyWatch *watch;
@property (readonly, copy) NSURL *presentedItemURL;
@end

@interface FsnotifyWatch : NSObject
@property struct fsnotify_host_target *target;
@property dispatch_source_t source;
@property bool sourceSuspended;
@property bool isDir;
@property bool cancelled;
@property FsnotifyPresenter *presenter;
@property bool presenterAdded;
@property (copy) NSString *path; // resolved host path
- (void)report;
@end

@implementation FsnotifyWatch
- (void)report {
    if (!self.cancelled)
        fsnotify_host_event(self.target, NULL);
}
@end

@implementation FsnotifyPresenter {
    NSURL *_url;
}
- (instancetype)initWithURL:(NSURL *)url watch:(FsnotifyWatch *)watch {
    if ((self = [super init])) {
        _url = url;
        _watch = watch;
    }
    return self;
}
- (NSURL *)presentedItemURL { return _url; }
- (NSOperationQueue *)presentedItemOperationQueue { return presenter_queue; }
static void report_url(NSURL *url);
- (void)presentedItemDidChange { [self.watch report]; }
- (void)presentedItemDidMoveToURL:(NSURL *)newURL { [self.watch report]; }
- (void)presentedSubitemDidChangeAtURL:(NSURL *)url { report_url(url); }
- (void)presentedSubitemDidAppearAtURL:(NSURL *)url { report_url(url); }
- (void)presentedSubitemAtURL:(NSURL *)oldURL didMoveToURL:(NSURL *)newURL {
    report_url(oldURL);
    report_url(newURL);
}
- (void)presentedItemDidGainVersion:(NSFileVersion *)version { [self.watch report]; }
- (void)presentedSubitemAtURL:(NSURL *)url didGainVersion:(NSFileVersion *)version { report_url(url); }
@end

static NSString *resolved(NSString *path) {
    return path.stringByResolvingSymlinksInPath.stringByStandardizingPath;
}

// A change at url concerns the watches of url itself and of its folder.
// Presenters of ancestors hear about deeper items too; those map to nothing
// or to a watch of their own folder. backend_queue.
static void report_url(NSURL *url) {
    NSString *path = resolved(url.path);
    for (NSString *key in @[path, path.stringByDeletingLastPathComponent]) {
        for (FsnotifyWatch *w in watches_by_path[key])
            [w report];
    }
}

static void add_presenter(FsnotifyWatch *w) {
    if (w.presenter != nil && !w.presenterAdded && !w.cancelled) {
        [NSFileCoordinator addFilePresenter:w.presenter];
        w.presenterAdded = true;
    }
}

static void remove_presenter(FsnotifyWatch *w) {
    if (w.presenterAdded) {
        [NSFileCoordinator removeFilePresenter:w.presenter];
        w.presenterAdded = false;
    }
}

static void *apple_watch(int host_fd, bool is_dir, struct fsnotify_host_target *target) {
    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_VNODE,
            (uintptr_t) host_fd, vnode_mask, backend_queue);
    if (source == NULL)
        return NULL;
    FsnotifyWatch *w = [FsnotifyWatch new];
    w.target = target;
    w.source = source;
    w.isDir = is_dir;
    // The descriptor and the target stay valid until the cancel handler.
    fsnotify_host_target_retain(target);
    dispatch_source_set_event_handler(source, ^{
        [w report];
    });
    dispatch_source_set_cancel_handler(source, ^{
        fsnotify_host_target_release(target);
    });
    const char *path = fsnotify_host_target_path(target);
    NSString *hostPath = path != NULL ? [NSString stringWithUTF8String:path] : nil;
    // Registration and the presenter decision happen on the queue: the
    // caller is a guest thread, which must not wait for a provider.
    dispatch_async(backend_queue, ^{
        [watches addObject:w];
        if (backgrounded) {
            w.sourceSuspended = true; // created suspended; resumed on return
        } else {
            dispatch_resume(source);
        }
        if (hostPath != nil) {
            w.path = resolved(hostPath);
            NSMutableArray *list = watches_by_path[w.path];
            if (list == nil)
                watches_by_path[w.path] = list = [NSMutableArray new];
            [list addObject:w];
        }
        if (is_dir && hostPath != nil) {
            NSURL *url = [NSURL fileURLWithPath:hostPath isDirectory:YES];
            w.presenter = [[FsnotifyPresenter alloc] initWithURL:url watch:w];
            if (!backgrounded)
                add_presenter(w);
        }
    });
    return (__bridge_retained void *) w;
}

static void apple_unwatch(void *handle) {
    FsnotifyWatch *w = (__bridge_transfer FsnotifyWatch *) handle;
    // Never waits: the source is cancelled on the queue, and the target is
    // released by the cancel handler afterwards. A suspended source must be
    // resumed for its cancel handler to run.
    dispatch_async(backend_queue, ^{
        w.cancelled = true;
        remove_presenter(w);
        dispatch_source_cancel(w.source);
        if (w.sourceSuspended) {
            w.sourceSuspended = false;
            dispatch_resume(w.source);
        }
        [watches removeObject:w];
        if (w.path != nil) {
            NSMutableArray *list = watches_by_path[w.path];
            [list removeObject:w];
            if (list.count == 0)
                [watches_by_path removeObjectForKey:w.path];
        }
    });
}

static const struct fsnotify_host_backend apple_backend = {
    .name = "dispatch-vnode",
    .watch = apple_watch,
    .unwatch = apple_unwatch,
};

void fsnotify_backend_set_background(bool background, bool keep_alive) {
    bool suspend = background && !keep_alive;
    if (suspend)
        fsnotify_host_set_suspended(true);
    dispatch_async(backend_queue, ^{
        if (suspend == backgrounded)
            return;
        backgrounded = suspend;
        for (FsnotifyWatch *w in watches) {
            if (suspend) {
                remove_presenter(w);
                if (!w.sourceSuspended) {
                    dispatch_suspend(w.source);
                    w.sourceSuspended = true;
                }
            } else {
                if (w.sourceSuspended) {
                    w.sourceSuspended = false;
                    dispatch_resume(w.source);
                }
                add_presenter(w);
            }
        }
        if (!suspend)
            fsnotify_host_set_suspended(false); // compares every target once
    });
}

void fsnotify_backend_install(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
                DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
        backend_queue = dispatch_queue_create("termios.fsnotify", attr);
        presenter_queue = [NSOperationQueue new];
        presenter_queue.underlyingQueue = backend_queue;
        presenter_queue.maxConcurrentOperationCount = 1;
        watches = [NSMutableSet new];
        watches_by_path = [NSMutableDictionary new];

        // One descriptor per watched host object: keep them to a quarter of
        // the soft limit (the guest's own files use the same table), between
        // 16 and the default cap. The rest are compared on a timer.
        struct rlimit limit;
        if (getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur != RLIM_INFINITY) {
            rlim_t cap = limit.rlim_cur / 4;
            if (cap < 16)
                cap = 16;
            if (cap < FSNOTIFY_DEFAULT_MAX_HOST_WATCHES)
                atomic_store(&fsnotify_max_host_watches, (unsigned) cap);
            // The guest may lower the cap but never raise it past this.
            if (cap < FSNOTIFY_HOST_WATCH_CEILING)
                atomic_store(&fsnotify_host_watch_ceiling, (unsigned) atomic_load(&fsnotify_max_host_watches));
        }
        fsnotify_set_host_backend(&apple_backend);

#if TARGET_OS_IOS
        NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
        [center addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil
                             queue:nil usingBlock:^(NSNotification *note) {
            fsnotify_backend_set_background(true, keepalive_held());
        }];
        [center addObserverForName:UIApplicationWillEnterForegroundNotification object:nil
                             queue:nil usingBlock:^(NSNotification *note) {
            fsnotify_backend_set_background(false, true);
        }];
#endif
    });
}
