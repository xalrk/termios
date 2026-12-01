// The "clipboard" host-bus service: get, set and a change-event stream, so a
// guest clipboard daemon or editor integration can wait for changes instead
// of polling /dev/clipboard. Access goes through the broker's clipboard.read
// and clipboard.write capabilities (HostBus.m maps the methods).
//
//   get     (call)   -> {"text": STRING or null, "change": N}
//   set     (call)   {"text": STRING} (or raw UTF-8 with BINARY) -> {"change": N}
//   changes (events) {"change": N, "has_text": BOOL} after each change; a
//                    reader that falls behind gets the latest change only
//
// Change detection reads only UIPasteboard.changeCount and hasStrings, which
// do not show the system's paste prompt; reading the text (get) may.
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <errno.h>
#import "HostBus.h"

static NSLock *lock;
// Subscribed channels (retained with hostbus_chan_retain) -> pending flag.
static NSMutableDictionary<NSValue *, NSNumber *> *subscribers;
static NSInteger last_change = -1;
static bool watching;

static NSData *json(NSDictionary *object) {
    return [NSJSONSerialization dataWithJSONObject:object options:NSJSONWritingWithoutEscapingSlashes error:nil];
}

static void reply_json(struct hostbus_chan *chan, NSDictionary *object) {
    NSData *data = json(object);
    if (data == nil)
        hostbus_fail(chan, 0, EIO, "provider", "cannot encode the reply");
    else
        hostbus_reply(chan, 0, data.bytes, data.length);
}

// Any thread; emits the latest change to one subscriber or marks it pending.
static void emit_to(struct hostbus_chan *chan, NSInteger change, BOOL has_text) {
    NSData *data = json(@{@"change": @(change), @"has_text": @(has_text)});
    NSValue *key = [NSValue valueWithPointer:chan];
    int r = data != nil ? hostbus_emit(chan, data.bytes, data.length) : -EIO;
    [lock lock];
    if (subscribers[key] != nil)
        subscribers[key] = @(r == -EAGAIN);
    [lock unlock];
}

// Main thread.
static void check_change(void) {
    UIPasteboard *pasteboard = UIPasteboard.generalPasteboard;
    NSInteger change = pasteboard.changeCount;
    if (change == last_change)
        return;
    last_change = change;
    BOOL has_text = pasteboard.hasStrings;
    [lock lock];
    NSArray<NSValue *> *chans = subscribers.allKeys;
    [lock unlock];
    for (NSValue *chan in chans)
        emit_to(chan.pointerValue, change, has_text);
}

// Main thread.
static void start_watching(void) {
    if (watching)
        return;
    watching = true;
    last_change = UIPasteboard.generalPasteboard.changeCount;
    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    [center addObserverForName:UIPasteboardChangedNotification object:nil queue:NSOperationQueue.mainQueue
            usingBlock:^(NSNotification *note) {
        check_change();
    }];
    [center addObserverForName:UIApplicationDidBecomeActiveNotification object:nil queue:NSOperationQueue.mainQueue
            usingBlock:^(NSNotification *note) {
        check_change();
    }];
    // Changes made by other apps arrive without a notification.
    [NSTimer scheduledTimerWithTimeInterval:1 repeats:YES block:^(NSTimer *timer) {
        if (UIApplication.sharedApplication.applicationState == UIApplicationStateActive)
            check_change();
    }];
}

static int clipboard_open(void *ctx, struct hostbus_chan *chan, const char *method, const void *params, size_t len) {
    (void) ctx;
    if (strcmp(method, "get") == 0) {
        hostbus_chan_retain(chan);
        dispatch_async(dispatch_get_main_queue(), ^{
            UIPasteboard *pasteboard = UIPasteboard.generalPasteboard;
            NSString *text = pasteboard.string;
            reply_json(chan, @{@"text": text ?: (id) NSNull.null, @"change": @(pasteboard.changeCount)});
            hostbus_chan_release(chan);
        });
        return 0;
    }
    if (strcmp(method, "set") == 0) {
        NSData *data = [NSData dataWithBytes:params length:len];
        NSString *text = nil;
        id object = len > 0 ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
        if ([object isKindOfClass:NSDictionary.class] && [object[@"text"] isKindOfClass:NSString.class])
            text = object[@"text"];
        else if (object == nil)
            text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
        if (text == nil)
            return -EINVAL;
        hostbus_chan_retain(chan);
        dispatch_async(dispatch_get_main_queue(), ^{
            UIPasteboard *pasteboard = UIPasteboard.generalPasteboard;
            pasteboard.string = text;
            reply_json(chan, @{@"change": @(pasteboard.changeCount)});
            hostbus_chan_release(chan);
        });
        return 0;
    }
    if (strcmp(method, "changes") == 0) {
        hostbus_chan_retain(chan);
        [lock lock];
        subscribers[[NSValue valueWithPointer:chan]] = @NO;
        [lock unlock];
        dispatch_async(dispatch_get_main_queue(), ^{
            start_watching();
        });
        return 0;
    }
    return -ENOSYS;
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
        UIPasteboard *pasteboard = UIPasteboard.generalPasteboard;
        emit_to(chan, pasteboard.changeCount, pasteboard.hasStrings);
    });
}

static void clipboard_close(void *ctx, struct hostbus_chan *chan, int reason) {
    (void) ctx;
    (void) reason;
    NSValue *key = [NSValue valueWithPointer:chan];
    [lock lock];
    bool subscribed = subscribers[key] != nil;
    [subscribers removeObjectForKey:key];
    [lock unlock];
    if (subscribed) {
        // Main-thread emitters may still hold the pointer; release after them.
        dispatch_async(dispatch_get_main_queue(), ^{
            hostbus_chan_release(chan);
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
    {"get", HOSTBUS_CALL},
    {"set", HOSTBUS_CALL},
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
    .version = 1,
    .capabilities = "[\"text\",\"changes\"]",
    .methods = clipboard_methods,
    .n_methods = sizeof(clipboard_methods) / sizeof(clipboard_methods[0]),
    .ops = &clipboard_ops,
};

int host_bus_clipboard_register(void) {
    lock = [NSLock new];
    subscribers = [NSMutableDictionary dictionary];
    return hostbus_register(&clipboard_service);
}
