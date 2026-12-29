// The "clipboard" host-bus service: change notices, so a guest clipboard
// daemon or editor integration can wait for the clipboard to change instead
// of polling. Reading and replacing the clipboard stay with termios clipboard
// (app/GuestClipboard.m) and the xclip, wl-paste and pbpaste launchers; the
// bus adds no second way to the clipboard's contents.
//
//   changes (events) {"change": N, "has_text": BOOL} after each change; a
//                    reader that falls behind gets the latest change only
//
// A notice tells a program that something was copied and whether it is text,
// as termios clipboard types does, so it needs clipboard.read like a read.
// The channel stays open, so it needs a standing grant (once per session, or
// always; HostBus.m refuses it otherwise): before every notice the grant is
// checked again, and the channel is closed with "denied" once it is gone (the
// session was cleared, the level lowered, safe mode turned on).
//
// Change detection reads only UIPasteboard.changeCount and hasStrings, which
// do not show the system's paste prompt.
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <errno.h>
#import "HostBus.h"
#import "GuestPolicy.h"

static NSLock *lock;
// Subscribed channels (retained with hostbus_chan_retain) -> pending flag.
static NSMutableDictionary<NSValue *, NSNumber *> *subscribers;
static NSInteger last_change = -1;
static bool watching;
static NSTimer *poll_timer; // while there are subscribers; main thread

static bool still_allowed(void) {
    return guest_policy_allowed_now(GUEST_CAP_CLIPBOARD_READ, "");
}

// Any thread. Ends a subscription whose grant is gone; the provider's close
// callback then drops it.
static void end_subscription(struct hostbus_chan *chan) {
    hostbus_fail(chan, 0, EACCES, "denied", "clipboard.read is no longer allowed");
}

// Any thread; emits the latest change to one subscriber or marks it pending.
static void emit_to(struct hostbus_chan *chan, NSInteger change, BOOL has_text) {
    if (!still_allowed()) {
        end_subscription(chan);
        return;
    }
    NSData *data = [NSJSONSerialization dataWithJSONObject:@{@"change": @(change), @"has_text": @(has_text)}
            options:0 error:nil];
    NSValue *key = [NSValue valueWithPointer:chan];
    int r = data != nil ? hostbus_emit(chan, data.bytes, data.length) : -EIO;
    [lock lock];
    if (subscribers[key] != nil)
        subscribers[key] = @(r == -EAGAIN);
    [lock unlock];
}

static NSArray<NSValue *> *subscribed(void) {
    [lock lock];
    NSArray<NSValue *> *chans = subscribers.allKeys;
    [lock unlock];
    return chans;
}

// Main thread.
static void check_change(void) {
    UIPasteboard *pasteboard = UIPasteboard.generalPasteboard;
    NSInteger change = pasteboard.changeCount;
    if (change == last_change)
        return;
    last_change = change;
    BOOL has_text = pasteboard.hasStrings;
    for (NSValue *chan in subscribed())
        emit_to(chan.pointerValue, change, has_text);
}

// Main thread.
static void start_watching(void) {
    // The subscriber can have left again by now.
    if (poll_timer == nil && subscribed().count > 0) {
        last_change = UIPasteboard.generalPasteboard.changeCount;
        // Changes made by other apps arrive without a notification.
        poll_timer = [NSTimer scheduledTimerWithTimeInterval:1 repeats:YES block:^(NSTimer *timer) {
            if (UIApplication.sharedApplication.applicationState == UIApplicationStateActive)
                check_change();
        }];
    }
    if (watching)
        return;
    watching = true;
    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    [center addObserverForName:UIPasteboardChangedNotification object:nil queue:NSOperationQueue.mainQueue
            usingBlock:^(NSNotification *note) {
        check_change();
    }];
    [center addObserverForName:UIApplicationDidBecomeActiveNotification object:nil queue:NSOperationQueue.mainQueue
            usingBlock:^(NSNotification *note) {
        check_change();
    }];
    // A lowered level or safe mode ends the subscriptions at once, not at the
    // next change.
    [center addObserverForName:GuestPolicyChangedNotification object:nil queue:NSOperationQueue.mainQueue
            usingBlock:^(NSNotification *note) {
        if (still_allowed())
            return;
        for (NSValue *chan in subscribed())
            end_subscription(chan.pointerValue);
    }];
}

static int clipboard_open(void *ctx, struct hostbus_chan *chan, const char *method, const void *params, size_t len) {
    (void) ctx;
    (void) params;
    (void) len;
    if (strcmp(method, "changes") != 0)
        return -ENOSYS;
    // The policy asked the broker just before; a grant cleared since then
    // ends here.
    if (!still_allowed())
        return -EACCES;
    hostbus_chan_retain(chan);
    [lock lock];
    subscribers[[NSValue valueWithPointer:chan]] = @NO;
    [lock unlock];
    dispatch_async(dispatch_get_main_queue(), ^{
        start_watching();
    });
    return 0;
}

static void clipboard_writable(void *ctx, struct hostbus_chan *chan) {
    (void) ctx;
    NSValue *key = [NSValue valueWithPointer:chan];
    [lock lock];
    bool pending = [subscribers[key] boolValue];
    [lock unlock];
    if (!pending)
        return;
    dispatch_async(dispatch_get_main_queue(), ^{
        // The channel may have closed meanwhile; only subscribers are used.
        [lock lock];
        bool live = subscribers[key] != nil;
        [lock unlock];
        if (!live)
            return;
        UIPasteboard *pasteboard = UIPasteboard.generalPasteboard;
        emit_to(chan, pasteboard.changeCount, pasteboard.hasStrings);
    });
}

static void clipboard_close(void *ctx, struct hostbus_chan *chan, int reason) {
    (void) ctx;
    (void) reason;
    NSValue *key = [NSValue valueWithPointer:chan];
    [lock lock];
    bool was_subscribed = subscribers[key] != nil;
    [subscribers removeObjectForKey:key];
    [lock unlock];
    if (was_subscribed) {
        // Main-thread emitters may still hold the pointer; release after them.
        dispatch_async(dispatch_get_main_queue(), ^{
            hostbus_chan_release(chan);
            if (subscribed().count == 0) {
                [poll_timer invalidate];
                poll_timer = nil;
            }
        });
    }
}

static void clipboard_lifecycle(void *ctx, int event) {
    (void) ctx;
    if (event == HOSTBUS_RESUME) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (watching)
                check_change();
        });
    }
}

static const struct hostbus_method clipboard_methods[] = {
    {"changes", HOSTBUS_EVENTS},
};

static const struct hostbus_service_ops clipboard_ops = {
    .open = clipboard_open,
    .writable = clipboard_writable,
    .close = clipboard_close,
    .lifecycle = clipboard_lifecycle,
};

static const struct hostbus_service clipboard_service = {
    .name = "clipboard",
    .version = 2,
    .capabilities = "[\"changes\"]",
    .methods = clipboard_methods,
    .n_methods = sizeof(clipboard_methods) / sizeof(clipboard_methods[0]),
    .ops = &clipboard_ops,
};

int host_bus_clipboard_register(void) {
    lock = [NSLock new];
    subscribers = [NSMutableDictionary dictionary];
    return hostbus_register(&clipboard_service);
}
