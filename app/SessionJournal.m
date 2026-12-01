// Session journal, suspension gaps, memory status and MetricKit payloads (see
// SessionJournal.h).

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <MetricKit/MetricKit.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <os/proc.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/sysctl.h>
#include <unistd.h>
#import "SessionJournal.h"
#include "GapDetector.h"
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "fs/path.h"
#include "fs/real.h"

#define JOURNAL_VERSION 1
#define EVENT_FORMAT_VERSION 1
#define HEARTBEAT_SECONDS 60
#define MEMORY_REFRESH_SECONDS 30
#define LOG_LIMIT (256 * 1024)
#define GAP_INTERVAL 2.0
#define GAP_THRESHOLD 3.0
#define MAX_MEMORY_WATCHERS 8

void keepalive_on_main(dispatch_block_t block) {
    if (NSThread.isMainThread)
        block();
    else
        dispatch_sync(dispatch_get_main_queue(), block);
}

// --- Files ---

NSString *journal_run_directory(void) {
    static NSString *directory;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSString *support = NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask,
                YES).firstObject;
        directory = [[support stringByAppendingPathComponent:@"TermiOS"] stringByAppendingPathComponent:@"run"];
        // Writable while the phone is locked once it has been unlocked after
        // a restart; the system default, stated so nothing narrows it.
        [NSFileManager.defaultManager createDirectoryAtPath:directory withIntermediateDirectories:YES
                attributes:@{NSFileProtectionKey: NSFileProtectionCompleteUntilFirstUserAuthentication} error:nil];
    });
    return directory;
}

static NSString *run_path(NSString *name) {
    return [journal_run_directory() stringByAppendingPathComponent:name];
}

void journal_write_json(NSString *name, NSDictionary *object) {
    if (![NSJSONSerialization isValidJSONObject:object])
        return;
    NSData *data = [NSJSONSerialization dataWithJSONObject:object
            options:NSJSONWritingSortedKeys | NSJSONWritingPrettyPrinted error:nil];
    NSString *path = run_path(name);
    [NSFileManager.defaultManager createDirectoryAtPath:path.stringByDeletingLastPathComponent
            withIntermediateDirectories:YES attributes:nil error:nil];
    [data writeToFile:path options:NSDataWritingAtomic |
            NSDataWritingFileProtectionCompleteUntilFirstUserAuthentication error:nil];
}

static void append_line(NSString *name, NSString *line) {
    NSString *path = run_path(name);
    NSDictionary *attributes = [NSFileManager.defaultManager attributesOfItemAtPath:path error:nil];
    if (attributes.fileSize > LOG_LIMIT) {
        NSString *rotated = [path stringByAppendingString:@".1"];
        [NSFileManager.defaultManager removeItemAtPath:rotated error:nil];
        [NSFileManager.defaultManager moveItemAtPath:path toPath:rotated error:nil];
    }
    NSData *data = [[line stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
    int fd = open(path.fileSystemRepresentation, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0)
        return;
    // One write, so lines from different threads do not interleave.
    ssize_t written = write(fd, data.bytes, data.length);
    (void) written;
    close(fd);
}

static NSString *iso_time(double wall) {
    char buffer[32];
    gap_format_time(wall, buffer, sizeof(buffer));
    return @(buffer);
}

static NSString *now_text(void) {
    return iso_time(NSDate.date.timeIntervalSince1970);
}

void journal_mount(void) {
    NSString *directory = journal_run_directory();
    generic_mkdirat(AT_PWD, "/run", 0755);
    generic_mkdirat(AT_PWD, "/run/termios", 0755);
    int err = do_mount(&realfs, directory.fileSystemRepresentation, "/run/termios", "", 0);
    if (err < 0)
        NSLog(@"session journal: cannot mount /run/termios: %d", err);
}

// --- Journal and the previous run ---

// Main thread only.
static NSMutableDictionary *journal;
static long launch_id; // identifies this run in events
static NSDictionary *last_exit;
static NSTimer *heartbeat_timer;

static double boot_time(void) {
    struct timeval boot;
    size_t size = sizeof(boot);
    int mib[2] = {CTL_KERN, KERN_BOOTTIME};
    if (sysctl(mib, 2, &boot, &size, NULL, 0) != 0)
        return 0;
    return (double) boot.tv_sec + (double) boot.tv_usec / 1e6;
}

static NSString *app_version(void) {
    NSDictionary *info = NSBundle.mainBundle.infoDictionary;
    return [NSString stringWithFormat:@"%@ (%@)", info[@"CFBundleShortVersionString"] ?: @"?",
            info[@"CFBundleVersion"] ?: @"?"];
}

static void write_journal(void) {
    journal[@"heartbeat"] = @(NSDate.date.timeIntervalSince1970);
    journal_write_json(@"journal.json", journal);
}

static NSDictionary *classify_previous(NSDictionary *previous) {
    if (previous == nil)
        return @{@"reason": @"no record of a previous run"};
    NSMutableDictionary *result = [NSMutableDictionary dictionary];
    for (NSString *key in @[@"launch", @"heartbeat", @"state", @"version", @"keepalive", @"busy_jobs",
            @"memory_warnings", @"available_memory", @"exit", @"launched_for"]) {
        if (previous[key] != nil)
            result[key] = previous[key];
    }
    double heartbeat = [previous[@"heartbeat"] doubleValue];
    result[@"last_seen"] = iso_time(heartbeat);
    result[@"clean"] = previous[@"clean"] ?: @NO;
    NSString *state = previous[@"state"];
    bool memory = [previous[@"memory_warnings"] integerValue] > 0;
    // reason: precise, for last-exit.json; summary: a short phrase for people,
    // such as the terminal's note about the previous session.
    NSString *reason, *summary;
    if ([previous[@"clean"] boolValue]) {
        reason = [NSString stringWithFormat:@"exited (%@)", previous[@"exit"] ?: @"normal"];
        summary = @"TermiOS was quit";
    } else if (boot_time() > heartbeat + 1) {
        reason = @"the device restarted or shut down";
        summary = @"the phone restarted";
    } else if (![previous[@"version"] isEqual:app_version()]) {
        reason = @"the app was updated or reinstalled";
        summary = @"TermiOS was updated";
    } else if ([state isEqualToString:@"background"]) {
        NSArray *held = previous[@"keepalive"][@"held"];
        if (memory) {
            reason = @"terminated in the background, probably for memory";
            summary = @"iOS closed the app in the background to free memory";
        } else if (held.count > 0) {
            reason = @"terminated in the background while kept alive (closed from the app switcher, "
                    "memory or the system)";
            summary = @"the app was closed while it was kept running in the background";
        } else {
            reason = @"terminated while suspended in the background (closed from the app switcher, or "
                    "the system reclaimed it)";
            summary = @"iOS closed the app while it was in the background";
        }
    } else if ([state isEqualToString:@"launching"]) {
        reason = @"terminated during startup";
        summary = @"the app stopped while starting";
    } else {
        reason = memory ? @"terminated in the foreground, probably for memory" :
                @"terminated in the foreground (crash, watchdog or memory limit)";
        summary = memory ? @"the app ran out of memory" : @"the app stopped unexpectedly";
    }
    result[@"reason"] = reason;
    result[@"summary"] = summary;
    NSArray *busy = previous[@"busy_jobs"];
    if (busy.count > 0)
        result[@"interrupted_jobs"] = busy;
    return result;
}

static NSString *gap_context = @"";
static NSObject *gap_context_lock;
static NSString *memory_level = @"normal";
static unsigned long memory_warnings;
static NSString *memory_last_warning;
static NSMutableArray<NSDictionary *> *memory_watchers;
static NSObject *memory_lock;

void journal_start(void) {
    // Guest commands may use these before launching finishes.
    gap_context_lock = [NSObject new];
    memory_lock = [NSObject new];
    memory_watchers = [NSMutableArray array];
    NSData *data = [NSData dataWithContentsOfFile:run_path(@"journal.json")];
    NSDictionary *previous = data != nil ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
    if (![previous isKindOfClass:NSDictionary.class])
        previous = nil;
    last_exit = classify_previous(previous);
    journal_write_json(@"last-exit.json", last_exit);
    launch_id = (long) NSDate.date.timeIntervalSince1970;
    journal_event(@"launch", @"");
    if (previous != nil && ![previous[@"clean"] boolValue])
        journal_event(@"previous-run", last_exit[@"reason"]);

    journal = [@{
        @"journal_version": @JOURNAL_VERSION,
        @"launch": @(NSDate.date.timeIntervalSince1970),
        @"pid": @(getpid()),
        @"version": app_version(),
        @"state": @"launching",
        @"clean": @NO,
        @"memory_warnings": @0,
    } mutableCopy];
    write_journal();
    heartbeat_timer = [NSTimer scheduledTimerWithTimeInterval:HEARTBEAT_SECONDS repeats:YES
            block:^(NSTimer *timer) {
        write_journal();
    }];
    heartbeat_timer.tolerance = 10;
    atexit(journal_clean_exit);
}

void journal_set(NSString *key, id value) {
    if (journal == nil)
        return;
    journal[key] = value;
    write_journal();
}

NSDictionary *journal_last_exit(void) {
    return last_exit ?: @{};
}

NSString *journal_previous_run_summary(void) {
    NSDictionary *last = last_exit;
    if (last == nil || last[@"summary"] == nil || [last[@"clean"] boolValue])
        return nil;
    return last[@"summary"];
}

void journal_clean_exit(void) {
    // From atexit on any thread, or the will-terminate notification on main.
    static atomic_bool done;
    if (atomic_exchange(&done, true))
        return;
    if (NSThread.isMainThread && journal != nil) {
        journal[@"clean"] = @YES;
        journal[@"state"] = @"exited";
        journal[@"exit"] = journal[@"exit"] ?: @"normal";
        write_journal();
    } else {
        // Off the main thread journal may be changing; read the file instead.
        NSData *data = [NSData dataWithContentsOfFile:run_path(@"journal.json")];
        NSMutableDictionary *saved = data != nil ? [[NSJSONSerialization JSONObjectWithData:data
                options:NSJSONReadingMutableContainers error:nil] mutableCopy] : nil;
        if ([saved isKindOfClass:NSMutableDictionary.class]) {
            saved[@"clean"] = @YES;
            saved[@"state"] = @"exited";
            saved[@"heartbeat"] = @(NSDate.date.timeIntervalSince1970);
            journal_write_json(@"journal.json", saved);
        }
    }
}

// --- Events ---
//
// events.log, format version 1: one line per event,
//   VERSION TIME LAUNCH SEQUENCE EVENT [DETAIL]
// VERSION is 1; TIME is UTC ISO 8601; LAUNCH identifies the run of the app
// (its start in seconds since the epoch); SEQUENCE counts from 1 in each run;
// EVENT is one word of lowercase letters and hyphens; DETAIL is the rest of
// the line, with newlines replaced by spaces. docs/BACKGROUND.md lists the
// events.

#define EVENT_HISTORY 256

static NSCondition *event_condition;
static unsigned long event_sequence;
static NSMutableArray<NSDictionary *> *event_history;

static NSCondition *events(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        event_condition = [NSCondition new];
        event_history = [NSMutableArray array];
    });
    return event_condition;
}

NSString *journal_event_line(NSDictionary *event) {
    NSString *detail = event[@"detail"];
    return [NSString stringWithFormat:@"%@ %@ %@ %@ %@%@%@", event[@"version"], event[@"time"], event[@"launch"],
            event[@"seq"], event[@"event"], detail.length > 0 ? @" " : @"", detail];
}

void journal_event(NSString *event, NSString *detail) {
    NSString *flat = [[detail ?: @"" componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet]
            componentsJoinedByString:@" "];
    NSCondition *condition = events();
    [condition lock];
    NSDictionary *record = @{
        @"version": @EVENT_FORMAT_VERSION,
        @"time": now_text(),
        @"launch": @(launch_id),
        @"seq": @(++event_sequence),
        @"event": event,
        @"detail": flat,
    };
    [event_history addObject:record];
    if (event_history.count > EVENT_HISTORY)
        [event_history removeObjectAtIndex:0];
    // Written under the lock, so the file's lines stay in sequence order.
    append_line(@"events.log", journal_event_line(record));
    [condition broadcast];
    [condition unlock];
}

unsigned long journal_event_sequence(void) {
    NSCondition *condition = events();
    [condition lock];
    unsigned long sequence = event_sequence;
    [condition unlock];
    return sequence;
}

long journal_launch_id(void) {
    return launch_id;
}

bool journal_wait_event(unsigned long after, double seconds, NSDictionary **event, bool (*cancelled)(void)) {
    NSCondition *condition = events();
    NSDate *deadline = seconds > 0 ? [NSDate dateWithTimeIntervalSinceNow:seconds] : NSDate.distantFuture;
    [condition lock];
    while (event_sequence <= after) {
        if (cancelled != NULL && cancelled()) {
            [condition unlock];
            return false;
        }
        // Short slices, so a guest signal cancels the wait promptly.
        NSDate *slice = [NSDate dateWithTimeIntervalSinceNow:0.1];
        [condition waitUntilDate:[slice earlierDate:deadline]];
        if (event_sequence <= after && [deadline timeIntervalSinceNow] <= 0) {
            [condition unlock];
            return false;
        }
    }
    // The first event after `after` that is still in the history, so a
    // reader that passes the last sequence it saw misses nothing.
    NSDictionary *found = event_history.lastObject;
    for (NSDictionary *record in event_history) {
        if ([record[@"seq"] unsignedLongValue] > after) {
            found = record;
            break;
        }
    }
    *event = found;
    [condition unlock];
    return true;
}

// --- Gaps ---

void journal_set_gap_context(NSString *context) {
    @synchronized (gap_context_lock) {
        gap_context = [context copy];
    }
}

static void gap_found(const struct gap_record *gap, void *context) {
    (void) context;
    NSString *where;
    @synchronized (gap_context_lock) {
        where = gap_context;
    }
    gap_log_append(run_path(@"gaps.log").fileSystemRepresentation, gap, where.UTF8String, LOG_LIMIT);
    journal_event(@"resume", [NSString stringWithFormat:@"after %.1f s frozen (asleep %.1f s)", gap->duration,
            gap->asleep]);
}

void journal_start_gap_monitor(void) {
    if (gap_monitor_start(GAP_INTERVAL, GAP_THRESHOLD, gap_found, NULL) != 0)
        NSLog(@"session journal: cannot start the gap detector");
    // Report a gap the moment the app comes back rather than at the next tick.
    for (NSNotificationName name in @[UIApplicationWillEnterForegroundNotification,
            UIApplicationDidBecomeActiveNotification]) {
        [NSNotificationCenter.defaultCenter addObserverForName:name object:nil queue:nil
                usingBlock:^(NSNotification *note) {
            gap_monitor_poke();
        }];
    }
}

// --- Memory ---

static uint64_t footprint(void) {
    task_vm_info_data_t info = {0};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t) &info, &count) != KERN_SUCCESS)
        return 0;
    return info.phys_footprint;
}

NSDictionary *journal_memory_status(void) {
    uint64_t used = footprint();
    uint64_t available = os_proc_available_memory();
    NSMutableDictionary *status = [@{
        @"footprint": @(used),
        @"available": @(available),
        @"physical_memory": @(NSProcessInfo.processInfo.physicalMemory),
        @"time": now_text(),
    } mutableCopy];
    // os_proc_available_memory is the limit minus the footprint; 0 means
    // unknown or already over the limit.
    if (available > 0)
        status[@"limit"] = @(used + available);
    @synchronized (memory_lock) {
        status[@"level"] = memory_level;
        status[@"warnings"] = @(memory_warnings);
        if (memory_last_warning != nil)
            status[@"last_warning"] = memory_last_warning;
    }
    return status;
}

static void write_memory_status(void) {
    journal_write_json(@"memory.json", journal_memory_status());
}

bool journal_memory_watch(int pid, int signal) {
    @synchronized (memory_lock) {
        NSUInteger index = [memory_watchers indexOfObjectPassingTest:^BOOL(NSDictionary *watcher, NSUInteger i,
                BOOL *stop) {
            return [watcher[@"pid"] intValue] == pid;
        }];
        if (index != NSNotFound)
            [memory_watchers removeObjectAtIndex:index];
        if (signal == 0)
            return true;
        if (memory_watchers.count >= MAX_MEMORY_WATCHERS)
            return false;
        [memory_watchers addObject:@{@"pid": @(pid), @"signal": @(signal)}];
        return true;
    }
}

NSArray<NSDictionary *> *journal_memory_watchers(void) {
    @synchronized (memory_lock) {
        return [memory_watchers copy];
    }
}

static void signal_watchers(void) {
    NSArray<NSDictionary *> *watchers = journal_memory_watchers();
    NSMutableArray *gone = [NSMutableArray array];
    for (NSDictionary *watcher in watchers) {
        int pid = [watcher[@"pid"] intValue];
        lock(&pids_lock);
        struct task *task = pid_get_task(pid);
        if (task != NULL)
            send_signal(task, [watcher[@"signal"] intValue], SIGINFO_NIL);
        unlock(&pids_lock);
        if (task == NULL)
            [gone addObject:@(pid)];
    }
    for (NSNumber *pid in gone)
        journal_memory_watch(pid.intValue, 0);
}

static void memory_pressure(NSString *level) {
    @synchronized (memory_lock) {
        memory_level = level;
        if (![level isEqualToString:@"normal"]) {
            memory_warnings++;
            memory_last_warning = now_text();
        }
    }
    NSDictionary *status = journal_memory_status();
    journal_write_json(@"memory.json", status);
    if ([level isEqualToString:@"normal"])
        return;
    append_line(@"memory.log", [NSString stringWithFormat:@"%@ %@ footprint=%@ available=%@", now_text(), level,
            status[@"footprint"], status[@"available"]]);
    journal_event(@"memory", level);
    NSLog(@"HOST_MEMORY: %@ footprint=%@ available=%@", level, status[@"footprint"], status[@"available"]);
    dispatch_async(dispatch_get_main_queue(), ^{
        journal_set(@"memory_warnings", status[@"warnings"]);
        journal_set(@"available_memory", status[@"available"]);
    });
    // Sending takes the kernel's pids_lock; keep it off the main thread.
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        signal_watchers();
    });
}

void journal_start_memory_monitor(void) {
    static dispatch_source_t source;
    source = dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
            DISPATCH_MEMORYPRESSURE_NORMAL | DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL,
            dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    dispatch_source_set_event_handler(source, ^{
        unsigned long data = dispatch_source_get_data(source);
        memory_pressure(data & DISPATCH_MEMORYPRESSURE_CRITICAL ? @"critical" :
                data & DISPATCH_MEMORYPRESSURE_WARN ? @"warning" : @"normal");
    });
    dispatch_resume(source);
    [NSNotificationCenter.defaultCenter addObserverForName:UIApplicationDidReceiveMemoryWarningNotification
            object:nil queue:nil usingBlock:^(NSNotification *note) {
        memory_pressure(@"warning");
    }];
    write_memory_status();
    static NSTimer *refresh;
    refresh = [NSTimer scheduledTimerWithTimeInterval:MEMORY_REFRESH_SECONDS repeats:YES block:^(NSTimer *timer) {
        write_memory_status();
    }];
    refresh.tolerance = 10;
}

// --- MetricKit ---

@interface JournalMetrics : NSObject <MXMetricManagerSubscriber>
@end

@implementation JournalMetrics

static void save_payload(NSString *kind, NSData *json) {
    if (json == nil)
        return;
    NSString *name = [NSString stringWithFormat:@"metrickit/%@-%.0f-%@.json", kind,
            NSDate.date.timeIntervalSince1970, [NSUUID.UUID.UUIDString substringToIndex:8]];
    [json writeToFile:run_path(name) options:NSDataWritingAtomic error:nil];
}

- (void)didReceiveMetricPayloads:(NSArray<MXMetricPayload *> *)payloads {
    [NSFileManager.defaultManager createDirectoryAtPath:run_path(@"metrickit") withIntermediateDirectories:YES
            attributes:nil error:nil];
    for (MXMetricPayload *payload in payloads) {
        save_payload(@"metrics", payload.JSONRepresentation);
        MXAppExitMetric *exits = payload.applicationExitMetrics;
        if (exits == nil)
            continue;
        MXBackgroundExitData *background = exits.backgroundExitData;
        MXForegroundExitData *foreground = exits.foregroundExitData;
        journal_write_json(@"exit-counts.json", @{
            @"time": now_text(),
            @"background": @{
                @"normal": @(background.cumulativeNormalAppExitCount),
                @"abnormal": @(background.cumulativeAbnormalExitCount),
                @"watchdog": @(background.cumulativeAppWatchdogExitCount),
                @"cpu_limit": @(background.cumulativeCPUResourceLimitExitCount),
                @"memory_limit": @(background.cumulativeMemoryResourceLimitExitCount),
                @"memory_pressure": @(background.cumulativeMemoryPressureExitCount),
                @"locked_file": @(background.cumulativeSuspendedWithLockedFileExitCount),
                @"bad_access": @(background.cumulativeBadAccessExitCount),
                @"illegal_instruction": @(background.cumulativeIllegalInstructionExitCount),
                @"background_task_timeout": @(background.cumulativeBackgroundTaskAssertionTimeoutExitCount),
            },
            @"foreground": @{
                @"normal": @(foreground.cumulativeNormalAppExitCount),
                @"abnormal": @(foreground.cumulativeAbnormalExitCount),
                @"watchdog": @(foreground.cumulativeAppWatchdogExitCount),
                @"memory_limit": @(foreground.cumulativeMemoryResourceLimitExitCount),
                @"bad_access": @(foreground.cumulativeBadAccessExitCount),
                @"illegal_instruction": @(foreground.cumulativeIllegalInstructionExitCount),
            },
        });
    }
    journal_event(@"metrickit", @"metrics");
}

- (void)didReceiveDiagnosticPayloads:(NSArray<MXDiagnosticPayload *> *)payloads API_AVAILABLE(ios(14.0)) {
    [NSFileManager.defaultManager createDirectoryAtPath:run_path(@"metrickit") withIntermediateDirectories:YES
            attributes:nil error:nil];
    for (MXDiagnosticPayload *payload in payloads)
        save_payload(@"diagnostics", payload.JSONRepresentation);
    journal_event(@"metrickit", @"diagnostics");
}

@end

void journal_start_metrickit(void) {
    static JournalMetrics *metrics;
    metrics = [JournalMetrics new];
    [MXMetricManager.sharedManager addSubscriber:metrics];
}

#endif
