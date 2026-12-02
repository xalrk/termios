// The app side of the host bus. See HostBus.h and docs/HOST_BUS.md.
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#import "HostBus.h"
#import "GuestActivity.h"
#import "GuestPolicy.h"
#import "KeepAlive.h"
#include "GapDetector.h"
#include "HostBusCore.h"
#include "kernel/fs.h"
#include "fs/dev.h"
#include "fs/devices.h"
#include "fs/path.h"

// --- Display helpers ---

static NSString *escaped(const char *text, size_t max_chars) {
    char *copy = guest_display_escape(text != NULL ? text : "", max_chars);
    NSString *result = copy != NULL ? @(copy) : @"";
    free(copy);
    return result ?: @"";
}

NSString *host_bus_caller_text(const struct hostbus_caller *caller) {
    if (caller == NULL)
        return @"unknown program";
    NSString *program = caller->exe[0] != '\0' ? escaped(caller->exe, 120) : @"an unknown program";
    return [NSString stringWithFormat:@"%@ (pid %d)", program, caller->pid];
}

void host_bus_record(NSString *what, NSString *target, NSString *decision, const struct hostbus_caller *caller,
        BOOL allowed) {
    guest_activity_record(what, target ?: @"", decision, host_bus_caller_text(caller), allowed);
}

// --- Describers ---

static NSMutableDictionary<NSString *, host_bus_describer> *describers;
static NSLock *describers_lock;

void host_bus_set_describer(const char *service, host_bus_describer describer) {
    [describers_lock lock];
    describers[@(service)] = [describer copy];
    [describers_lock unlock];
}

static host_bus_describer describer_for(const char *service) {
    [describers_lock lock];
    host_bus_describer d = describers[@(service)];
    [describers_lock unlock];
    return d;
}

// --- Policy ---

static NSString *what_text(const struct hostbus_policy_request *req) {
    return req->request != NULL ? [NSString stringWithFormat:@"Host bus %s %s/%s", req->service, req->method,
            req->request] : [NSString stringWithFormat:@"Host bus %s %s", req->service, req->method];
}

// Broker requests wait for the consent prompt, so they run here, one at a
// time, and never on the bus thread or the shared global queues (a guest
// cannot tie up the app's worker threads with pending prompts).
static dispatch_queue_t broker_queue;
// A deferred request holds its frame's params (up to 64 KiB) in the kernel
// until it is decided, and the queue may wait minutes for one prompt; past
// this many waiting requests, across all connections, more are refused at
// once, so a guest cannot pile up memory or prompts behind one another.
#define MAX_WAITING 16
static atomic_int waiting;

// Bus thread. Never blocks: a broker request (which may show the consent
// prompt and wait for the user) runs on broker_queue and answers through
// hostbus_policy_complete.
static int app_policy(void *ctx, const struct hostbus_policy_request *req) {
    (void) ctx;
    @autoreleasepool {
        const struct hb_rule *rule = hb_policy_rule(req->service, req->method, req->request);
        int capability = rule != NULL ? guest_capability_from_id(rule->capability) : -1;
        if (capability < 0) {
            host_bus_record(what_text(req), @"", @"denied: not offered by Termios", req->caller, NO);
            return HOSTBUS_DENY;
        }
        enum guest_level level = guest_policy_level_now((enum guest_capability) capability);
        bool preapproved = false, refused = false;
        NSString *rows = nil;
        host_bus_describer describer = level != GUEST_LEVEL_OFF ? describer_for(req->service) : nil;
        if (describer != nil)
            rows = describer(req, &preapproved, &refused);
        if (refused) {
            host_bus_record(what_text(req), @"", @"denied: the service would refuse it", req->caller, NO);
            return HOSTBUS_DENY;
        }
        switch (hb_policy_step(rule, level, preapproved)) {
            case HB_STEP_DENY:
                host_bus_record(what_text(req), @"", level == GUEST_LEVEL_OFF ?
                        [NSString stringWithFormat:@"denied: %s is off, or safe mode is on", rule->capability] :
                        [NSString stringWithFormat:@"denied: needs %s set to once per session or always",
                                rule->capability], req->caller, NO);
                return HOSTBUS_DENY;
            case HB_STEP_ALLOW:
                // Allowed listings and session-binds are recorded by app_audit.
                if (preapproved)
                    host_bus_record(what_text(req), @"", @"allowed: within the approval window", req->caller, YES);
                return HOSTBUS_ALLOW;
            case HB_STEP_BROKER:
                break;
        }
        const char *service_plain = hb_service_plain(req->service);
        NSString *detail = [NSString stringWithFormat:@"Request: %s, through %s", rule->plain,
                service_plain != NULL ? service_plain : req->service];
        if (rows.length > 0)
            detail = [detail stringByAppendingFormat:@"%s%@", GUEST_POLICY_ROW, rows];
        if (atomic_fetch_add(&waiting, 1) >= MAX_WAITING) {
            atomic_fetch_sub(&waiting, 1);
            host_bus_record(what_text(req), @"", @"denied: too many requests waiting for a decision", req->caller,
                    NO);
            return HOSTBUS_DENY;
        }
        uint64_t token = req->token;
        bool standing = rule->kind == HB_RULE_STANDING;
        // As the kernel names the program; the broker escapes it for display.
        char *process = NULL;
        if (asprintf(&process, "%s (pid %d)", req->caller->exe[0] != '\0' ? req->caller->exe :
                "an unknown program", req->caller->pid) < 0)
            process = NULL;
        dispatch_async(broker_queue, ^{
            int status = guest_policy_request_for((enum guest_capability) capability, "", detail.UTF8String,
                    process);
            free(process);
            // A channel that keeps reading needs a grant that lasts: "Allow
            // once" is not one.
            if (status == 0 && standing && !guest_policy_allowed_now((enum guest_capability) capability, ""))
                status = GUEST_EXIT_DENIED;
            hostbus_policy_complete(token, status == 0 ? HOSTBUS_ALLOW : HOSTBUS_DENY);
            atomic_fetch_sub(&waiting, 1);
        });
        return HOSTBUS_DEFER;
    }
}

// Bus thread. Broker decisions are already in the activity log; this adds
// what the broker does not see: requests allowed without a broker request,
// and channels that carried guest data or ended with an error.
static void app_audit(void *ctx, const struct hostbus_audit_record *rec) {
    (void) ctx;
    @autoreleasepool {
        NSString *what = rec->request != NULL ?
                [NSString stringWithFormat:@"Host bus %s %s/%s", rec->service, rec->method, rec->request] :
                [NSString stringWithFormat:@"Host bus %s %s", rec->service, rec->method];
        if (strcmp(rec->operation, "close") == 0) {
            if (rec->bytes_in == 0 && rec->err == 0)
                return;
            NSString *decision = [NSString stringWithFormat:@"closed%@, %llu bytes in, %llu out",
                    rec->err ? [NSString stringWithFormat:@" (error %d)", rec->err] : @"",
                    (unsigned long long) rec->bytes_in, (unsigned long long) rec->bytes_out];
            host_bus_record(what, @"", decision, rec->caller, rec->err == 0);
            return;
        }
        const struct hb_rule *rule = hb_policy_rule(rec->service, rec->method, rec->request);
        if (rule != NULL && rule->kind == HB_RULE_ENABLED && rec->decision == HOSTBUS_ALLOW)
            host_bus_record(what, @"", @"allowed: exposes nothing private", rec->caller, YES);
    }
}

// --- Lifecycle, in step with the keep-alive coordinator ---
//
// Leaving the screen is a suspension only when nothing keeps Termios alive
// (keepalive_held). While the keep-alive holds the app, programs keep running
// and providers keep streaming, so no notice is sent. A suspension the
// coordinator's gap detector finds later (the keep-alive was lost, or iOS
// froze the app anyway) is reported on thaw as a suspend and a resume.

static bool suspended;
static uint64_t gaps_seen;

static uint64_t gap_count(void) {
    struct gap_detector gaps;
    return gap_monitor_snapshot(&gaps) ? gaps.gaps : 0;
}

static void check_gaps(void) {
    uint64_t gaps = gap_count();
    if (gaps > gaps_seen) {
        gaps_seen = gaps;
        if (!suspended) {
            hostbus_suspend();
            hostbus_resume();
        }
    }
}

static void lifecycle_observe(void) {
    gaps_seen = gap_count();
    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    [center addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil queue:NSOperationQueue.mainQueue
            usingBlock:^(NSNotification *note) {
        check_gaps();
        if (!keepalive_held() && !suspended) {
            suspended = true;
            hostbus_suspend();
        }
    }];
    [center addObserverForName:UIApplicationWillEnterForegroundNotification object:nil queue:NSOperationQueue.mainQueue
            usingBlock:^(NSNotification *note) {
        if (suspended) {
            suspended = false;
            gaps_seen = gap_count();
            hostbus_resume();
        } else {
            check_gaps();
        }
    }];
    // While held in the background, a thaw after a freeze shows up here.
    [NSTimer scheduledTimerWithTimeInterval:5 repeats:YES block:^(NSTimer *timer) {
        if (!suspended)
            check_gaps();
    }];
}

// --- Boot ---

void host_bus_app_init(void) {
    describers = [NSMutableDictionary dictionary];
    describers_lock = [NSLock new];
    broker_queue = dispatch_queue_create("dev.termios.hostbus.policy", DISPATCH_QUEUE_SERIAL);
    int err = hostbus_init();
    if (err != 0) {
        NSLog(@"host bus: device registration failed (%d)", err);
        return;
    }
    // A policy before any provider: requests are denied until one exists.
    hostbus_set_policy(app_policy, NULL);
    hostbus_set_audit(app_audit, NULL);
    generic_mknodat(AT_PWD, "/dev/termios-bus", S_IFCHR | 0666, dev_make(DYN_DEV_MAJOR, DEV_HOSTBUS_MINOR));
    if (host_bus_clipboard_register() != 0)
        NSLog(@"host bus: clipboard provider not registered");
    if (host_bus_agent_register() != 0)
        NSLog(@"host bus: ssh-agent provider not registered");
    dispatch_async(dispatch_get_main_queue(), ^{
        lifecycle_observe();
    });
}
