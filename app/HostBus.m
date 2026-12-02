// The app side of the host bus. See HostBus.h and docs/HOST_BUS.md.
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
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

// Broker requests wait for the consent prompt, so they never run on the bus
// thread or the shared global queues. They are decided one at a time on
// broker_queue, in the fair order of HostBusCore.h: a program is its
// executable path (its forks and connections share it), a process its pid
// and path. A program is known once first seen HB_PROGRAM_SETTLE_SECONDS ago
// or after a request of it was allowed; new names (a program copying itself)
// share one prompt bucket, hold half the places at most and go after every
// known program. Each waiting request holds its frame's params (up to 64
// KiB) in the kernel until it is decided.
static dispatch_queue_t broker_queue;
static NSLock *waiting_lock;

@interface HBWaitingRequest : NSObject
@property (copy) NSString *program, *process, *detail;
@property uint64_t token;
@property int capability;
@property BOOL standing;
@property double enqueued;
@property BOOL known;
@property (copy) dispatch_block_t declined; // the provider's, when not allowed
@property char *processText; // malloc'd, freed once decided
@end
@implementation HBWaitingRequest
@end

static NSMutableArray<HBWaitingRequest *> *waiting_requests;
static NSMutableDictionary<NSString *, NSNumber *> *program_served, *process_served;
// Programs seen: path -> @[first seen, last seen, allowed before (0 or 1)].
static NSMutableDictionary<NSString *, NSArray<NSNumber *> *> *programs_seen;
#define PROGRAMS_REMEMBERED 256

// waiting_lock held. Keeps at most limit entries, dropping the one with the
// smallest value (the least recently used), never the whole table.
static void trim_locked(NSMutableDictionary<NSString *, NSNumber *> *table, NSUInteger limit) {
    while (table.count > limit) {
        NSString *oldest = nil;
        for (NSString *key in table) {
            if (oldest == nil || table[key].doubleValue < table[oldest].doubleValue)
                oldest = key;
        }
        [table removeObjectForKey:oldest];
    }
}

// waiting_lock held. Records the program as seen now; returns whether it is
// known (HostBusCore.h).
static bool program_seen_locked(NSString *program, double now) {
    NSArray<NSNumber *> *seen = programs_seen[program];
    double first = seen != nil ? seen[0].doubleValue : now;
    bool allowed = seen != nil && seen[2].boolValue;
    programs_seen[program] = @[@(first), @(now), @(allowed)];
    while (programs_seen.count > PROGRAMS_REMEMBERED) {
        NSString *stale = nil;
        for (NSString *key in programs_seen) {
            if (stale == nil || programs_seen[key][1].doubleValue < programs_seen[stale][1].doubleValue)
                stale = key;
        }
        [programs_seen removeObjectForKey:stale];
    }
    return hb_program_known(first, allowed, now);
}

static double monotonic_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double) ts.tv_sec + (double) ts.tv_nsec / 1e9;
}

// waiting_lock held. The C view of the waiting requests (strings owned by
// the objects, valid while the lock is held).
static struct hb_waiting *waiting_view_locked(size_t *count) {
    size_t n = waiting_requests.count;
    struct hb_waiting *list = calloc(n + 1, sizeof(*list));
    if (list == NULL)
        return NULL;
    for (size_t i = 0; i < n; i++) {
        HBWaitingRequest *r = waiting_requests[i];
        NSNumber *program = program_served[r.program], *process = process_served[r.process];
        list[i] = (struct hb_waiting) {r.program.UTF8String, r.process.UTF8String, r.enqueued,
                program != nil ? program.doubleValue : -1, process != nil ? process.doubleValue : -1, r.known};
    }
    *count = n;
    return list;
}

static void decide_next(void);

static bool still_waiting(void *context) {
    return hostbus_policy_waiting((uint64_t) (uintptr_t) context);
}

// How the prompt names the program. Behind the SSH agent socket the program
// that asked cannot be identified: the frame comes from the shim, which
// forwards for every client of its socket.
static char *program_text(const struct hostbus_caller *caller) {
    const char *exe = caller->exe[0] != '\0' ? caller->exe : "an unknown program";
    const char *base = strrchr(exe, '/');
    char *text = NULL;
    int n = strcmp(base != NULL ? base + 1 : exe, "termios-ssh-agent") == 0 ?
            asprintf(&text, "through the SSH agent socket (the program that asked cannot be identified), carried by "
                    "%s (pid %d)", exe, caller->pid) :
            asprintf(&text, "%s (pid %d)", exe, caller->pid);
    return n < 0 ? NULL : text;
}

// Bus thread. Never blocks on a prompt: a broker request (which may show the
// consent prompt and wait for the user) runs on broker_queue and answers
// through hostbus_policy_complete.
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
        switch (hb_policy_step(rule, level)) {
            case HB_STEP_DENY:
                host_bus_record(what_text(req), @"", level == GUEST_LEVEL_OFF ?
                        [NSString stringWithFormat:@"denied: %s is off, or safe mode is on", rule->capability] :
                        [NSString stringWithFormat:@"denied: needs %s set to once per session or always",
                                rule->capability], req->caller, NO);
                return HOSTBUS_DENY;
            case HB_STEP_ALLOW:
                // Allowed listings and session-binds are recorded by app_audit.
                return HOSTBUS_ALLOW;
            case HB_STEP_BROKER:
                break;
        }
        bool refused = false;
        NSString *rows = nil;
        dispatch_block_t admitted = nil, declined = nil;
        host_bus_describer describer = describer_for(req->service);
        if (describer != nil)
            rows = describer(req, &refused, &admitted, &declined);
        if (refused)
            return HOSTBUS_DENY; // the provider recorded why
        const char *service_plain = hb_service_plain(req->service);
        NSString *detail = [NSString stringWithFormat:@"Request: %s, through %s", rule->plain,
                service_plain != NULL ? service_plain : req->service];
        if (rows.length > 0)
            detail = [detail stringByAppendingFormat:@"%s%@", GUEST_POLICY_ROW, rows];
        HBWaitingRequest *request = [HBWaitingRequest new];
        const char *exe = req->caller->exe[0] != '\0' ? req->caller->exe : "unknown";
        request.program = [[NSString alloc] initWithBytes:exe length:strlen(exe) encoding:NSISOLatin1StringEncoding];
        request.process = [NSString stringWithFormat:@"%d:%@", req->caller->pid, request.program];
        request.detail = detail;
        request.token = req->token;
        request.capability = capability;
        request.standing = rule->kind == HB_RULE_STANDING;
        request.enqueued = monotonic_seconds();
        request.declined = declined;
        [waiting_lock lock];
        request.known = program_seen_locked(request.program, request.enqueued);
        size_t n = 0;
        struct hb_waiting *list = waiting_view_locked(&n);
        enum hb_admit admit = list != NULL ? hb_admit(list, n, request.program.UTF8String, request.process.UTF8String,
                request.known) : HB_ADMIT_FULL;
        free(list);
        if (admit == HB_ADMIT)
            [waiting_requests addObject:request];
        [waiting_lock unlock];
        if (admit != HB_ADMIT) {
            host_bus_record(what_text(req), @"", admit == HB_ADMIT_PROCESS_BUSY ?
                    @"denied: this process already has a request waiting" :
                    @"denied: too many requests from this program are waiting", req->caller, NO);
            return HOSTBUS_DENY;
        }
        // Only now may the provider keep anything about the request.
        if (admitted != nil)
            admitted();
        request.processText = program_text(req->caller);
        dispatch_async(broker_queue, ^{
            decide_next();
        });
        return HOSTBUS_DEFER;
    }
}

// broker_queue: decides the fairest waiting request (one per call; each
// admitted request schedules one call).
static void decide_next(void) {
    @autoreleasepool {
        [waiting_lock lock];
        size_t n = 0;
        struct hb_waiting *list = waiting_view_locked(&n);
        HBWaitingRequest *request = nil;
        if (list != NULL && n > 0) {
            request = waiting_requests[hb_pick_next(list, n)];
            [waiting_requests removeObject:request];
        }
        free(list);
        NSUInteger others = waiting_requests.count;
        [waiting_lock unlock];
        if (request == nil)
            return;
        int status = GUEST_EXIT_DENIED;
        uint64_t token = request.token;
        // A program that stopped waiting while queued gets no prompt.
        if (hostbus_policy_waiting(token)) {
            // New names share one prompt bucket, so copies of a program
            // under new names gain no prompts by it.
            NSString *id = request.known ? [@"exe:" stringByAppendingString:request.program] : @"new-programs";
            struct guest_requester who = {request.processText, id.UTF8String, still_waiting,
                    (void *) (uintptr_t) token};
            NSString *detail = others == 0 ? request.detail : [request.detail stringByAppendingFormat:
                    @"%sWaiting: %lu other request%s from programs", GUEST_POLICY_ROW, (unsigned long) others,
                    others == 1 ? "" : "s"];
            status = guest_policy_request_for((enum guest_capability) request.capability, "", detail.UTF8String,
                    &who);
            double now = monotonic_seconds();
            [waiting_lock lock];
            program_served[request.program] = @(now);
            process_served[request.process] = @(now);
            trim_locked(program_served, PROGRAMS_REMEMBERED);
            trim_locked(process_served, PROGRAMS_REMEMBERED);
            NSArray<NSNumber *> *seen = programs_seen[request.program];
            if (status == 0 && seen != nil)
                programs_seen[request.program] = @[seen[0], seen[1], @YES];
            [waiting_lock unlock];
        }
        free(request.processText);
        request.processText = NULL;
        // A channel that keeps reading needs a grant that lasts: "Allow
        // once" is not one.
        if (status == 0 && request.standing &&
                !guest_policy_allowed_now((enum guest_capability) request.capability, ""))
            status = GUEST_EXIT_DENIED;
        if (status != 0 && request.declined != nil)
            request.declined();
        hostbus_policy_complete(token, status == 0 ? HOSTBUS_ALLOW : HOSTBUS_DENY);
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
    waiting_lock = [NSLock new];
    waiting_requests = [NSMutableArray array];
    program_served = [NSMutableDictionary dictionary];
    process_served = [NSMutableDictionary dictionary];
    programs_seen = [NSMutableDictionary dictionary];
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
