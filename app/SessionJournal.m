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
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#import "SessionJournal.h"
#include "GapDetector.h"
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "fs/path.h"
#include "fs/dev.h"
#include "fs/devices.h"
#include "fs/dyndev.h"
#include "fs/stat.h"
#include "kernel/errno.h"
#import "JournalRecord.h"
#include "SafeFile.h"

#define JOURNAL_VERSION 1
#define EVENT_FORMAT_VERSION 1
#define HEARTBEAT_SECONDS 60
#define MEMORY_REFRESH_SECONDS 30
#define LOG_LIMIT (256 * 1024)
#define TAIL_LIMIT (64 * 1024)
#define EXPORT_LINES 1000
#define GAP_INTERVAL 2.0
#define GAP_THRESHOLD 3.0
#define MAX_MEMORY_WATCHERS 8
#define MAX_PAYLOADS 8
#define LAUNCH_COUNTER @"launch-attempts"

void keepalive_on_main(dispatch_block_t block) {
    if (NSThread.isMainThread)
        block();
    else
        dispatch_sync(dispatch_get_main_queue(), block);
}

// --- Private state ---
//
// The app's own records live in Library/Application Support/Termios/state,
// which is never mounted into the guest. Guest programs see read-only copies
// through device nodes under /run/termios (see Exports below); nothing the
// guest writes is ever read back by the app.

NSString *journal_state_directory(void) {
    static NSString *directory;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSString *support = NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask,
                YES).firstObject;
        NSString *app = [support stringByAppendingPathComponent:@"Termios"];
        directory = [app stringByAppendingPathComponent:@"state"];
        // Writable while the phone is locked once it has been unlocked after
        // a restart; the system default, stated so nothing narrows it.
        [NSFileManager.defaultManager createDirectoryAtPath:directory withIntermediateDirectories:YES
                attributes:@{NSFileProtectionKey: NSFileProtectionCompleteUntilFirstUserAuthentication,
                NSFilePosixPermissions: @0700} error:nil];
    });
    return directory;
}

static NSString *state_path(NSString *name) {
    return [journal_state_directory() stringByAppendingPathComponent:name];
}

static void write_private(NSString *name, NSData *data) {
    safe_write_atomic(journal_state_directory().fileSystemRepresentation, name.UTF8String, data.bytes, data.length);
}

static NSData *json_data(NSDictionary *object) {
    if (![NSJSONSerialization isValidJSONObject:object])
        return nil;
    return [NSJSONSerialization dataWithJSONObject:object options:NSJSONWritingSortedKeys |
            NSJSONWritingPrettyPrinted error:nil];
}

static NSString *iso_time(double wall) {
    char buffer[32];
    gap_format_time(wall, buffer, sizeof(buffer));
    return @(buffer);
}

static NSString *now_text(void) {
    return iso_time(NSDate.date.timeIntervalSince1970);
}

bool journal_launch_guard_begin(int limit) {
    int count = launch_count_increment(journal_state_directory().fileSystemRepresentation,
            LAUNCH_COUNTER.UTF8String);
    if (count > limit) {
        launch_count_reset(journal_state_directory().fileSystemRepresentation, LAUNCH_COUNTER.UTF8String);
        return true;
    }
    return false;
}

void journal_launch_guard_end(void) {
    launch_count_reset(journal_state_directory().fileSystemRepresentation, LAUNCH_COUNTER.UTF8String);
}

// --- Exports: read-only copies for the guest ---
//
// Each file under /run/termios is a character device whose read returns a
// snapshot taken when it is opened. There is no shared directory: the guest
// may delete or replace the nodes in its own filesystem, which changes only
// its own view.

static const char *const export_names[] = {
    "keepalive.json", "events.log", "gaps.log", "last-exit.json", "journal.json", "memory.json", "memory.log",
    "exit-counts.json", "metrickit.json", "launch-id",
};
#define EXPORT_COUNT (sizeof(export_names) / sizeof(export_names[0]))

static NSObject *exports_lock;
static NSMutableDictionary<NSString *, NSData *> *export_data;
static NSMutableDictionary<NSString *, NSMutableArray<NSString *> *> *export_lines;
static NSMutableArray<NSData *> *metrickit_payloads;

static void exports_init(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        exports_lock = [NSObject new];
        export_data = [NSMutableDictionary dictionary];
        export_lines = [NSMutableDictionary dictionary];
        metrickit_payloads = [NSMutableArray array];
    });
}

void journal_export_set(NSString *name, NSData *data) {
    exports_init();
    @synchronized (exports_lock) {
        export_data[name] = data;
    }
}

static void export_add_line(NSString *name, NSString *line) {
    exports_init();
    @synchronized (exports_lock) {
        NSMutableArray *lines = export_lines[name];
        if (lines == nil)
            export_lines[name] = lines = [NSMutableArray array];
        [lines addObject:line];
        if (lines.count > EXPORT_LINES)
            [lines removeObjectsInRange:NSMakeRange(0, lines.count - EXPORT_LINES)];
    }
}

// Appends to the private log and to the export's lines.
static void append_line(NSString *name, NSString *line) {
    NSData *data = [[line stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
    safe_append(state_path(name).fileSystemRepresentation, data.bytes, data.length, LOG_LIMIT);
    export_add_line(name, line);
}

// Seeds an export's lines with the end of the private log from earlier runs.
static void load_tail(NSString *name) {
    char *bytes = NULL;
    size_t length = 0;
    if (safe_read_tail(state_path(name).fileSystemRepresentation, TAIL_LIMIT, &bytes, &length) != 0)
        return;
    NSString *text = [[NSString alloc] initWithBytes:bytes length:length encoding:NSUTF8StringEncoding];
    free(bytes);
    for (NSString *line in [text componentsSeparatedByString:@"\n"])
        if (line.length > 0)
            export_add_line(name, line);
}

void journal_write_json(NSString *name, NSDictionary *object) {
    NSData *data = json_data(object);
    if (data == nil)
        return;
    write_private(name, data);
    journal_export_set(name, data);
}

NSDictionary *journal_memory_status(void);

static NSData *export_snapshot(size_t index) {
    NSString *name = @(export_names[index]);
    if ([name isEqualToString:@"memory.json"])
        return json_data(journal_memory_status());
    exports_init();
    @synchronized (exports_lock) {
        if ([name isEqualToString:@"metrickit.json"]) {
            NSMutableData *array = [NSMutableData dataWithBytes:"[" length:1];
            for (NSUInteger i = 0; i < metrickit_payloads.count; i++) {
                if (i > 0)
                    [array appendBytes:",\n" length:2];
                [array appendData:metrickit_payloads[i]];
            }
            [array appendBytes:"]\n" length:2];
            return array;
        }
        NSArray *lines = export_lines[name];
        if (lines != nil)
            return [[[lines componentsJoinedByString:@"\n"] stringByAppendingString:@"\n"]
                    dataUsingEncoding:NSUTF8StringEncoding];
        return export_data[name] ?: [NSData data];
    }
}

@interface JournalExportFile : NSObject
@property NSData *data;
@end

@implementation JournalExportFile
@end

static int export_open(int major, int minor, struct fd *fd) {
    (void) major;
    int index = minor - JOURNAL_EXPORT_MINOR_BASE;
    if (index < 0 || (size_t) index >= EXPORT_COUNT)
        return _ENXIO;
    @autoreleasepool {
        JournalExportFile *file = [JournalExportFile new];
        file.data = export_snapshot((size_t) index);
        fd->data = (void *) CFBridgingRetain(file);
    }
    return 0;
}

static int export_close(struct fd *fd) {
    CFBridgingRelease(fd->data);
    return 0;
}

static ssize_t export_read(struct fd *fd, void *buf, size_t size) {
    JournalExportFile *file = (__bridge JournalExportFile *) fd->data;
    @synchronized (file) {
        size_t length = file.data.length;
        size_t offset = fd->offset < length ? (size_t) fd->offset : length;
        size_t count = size < length - offset ? size : length - offset;
        [file.data getBytes:buf range:NSMakeRange(offset, count)];
        fd->offset = offset + count;
        return (ssize_t) count;
    }
}

static off_t_ export_lseek(struct fd *fd, off_t_ off, int whence) {
    JournalExportFile *file = (__bridge JournalExportFile *) fd->data;
    @synchronized (file) {
        int err = generic_seek(fd, off, whence, file.data.length);
        return err < 0 ? err : (off_t_) fd->offset;
    }
}

static struct dev_ops export_dev = {
    .open = export_open,
    .fd.read = export_read,
    .fd.lseek = export_lseek,
    .fd.close = export_close,
};

// Guest context (-boot). Creates /run/termios and one read-only node per
// export, replacing whatever is at those names (a guest program may have put
// anything there; this is the guest's own filesystem).
void journal_install_exports(void) {
    for (size_t i = 0; i < EXPORT_COUNT; i++) {
        int err = dyn_dev_register(&export_dev, DEV_CHAR, DYN_DEV_MAJOR, JOURNAL_EXPORT_MINOR_BASE + (int) i);
        if (err != 0 && err != _EEXIST)
            NSLog(@"session journal: cannot register export %s: %d", export_names[i], err);
    }
    struct statbuf st;
    if (generic_statat(AT_PWD, "/run", &st, false) < 0)
        generic_mkdirat(AT_PWD, "/run", 0755);
    if (generic_statat(AT_PWD, "/run/termios", &st, false) == 0 && (st.mode & S_IFMT) != S_IFDIR)
        generic_unlinkat(AT_PWD, "/run/termios");
    generic_mkdirat(AT_PWD, "/run/termios", 0755);
    for (size_t i = 0; i < EXPORT_COUNT; i++) {
        char path[128];
        snprintf(path, sizeof(path), "/run/termios/%s", export_names[i]);
        dev_t_ device = dev_make(DYN_DEV_MAJOR, JOURNAL_EXPORT_MINOR_BASE + (int) i);
        if (generic_statat(AT_PWD, path, &st, false) == 0) {
            if ((st.mode & S_IFMT) == S_IFCHR && st.rdev == device)
                continue;
            if ((st.mode & S_IFMT) == S_IFDIR) {
                NSLog(@"session journal: %s is a directory; not exported", path);
                continue;
            }
            generic_unlinkat(AT_PWD, path);
        }
        int err = generic_mknodat(AT_PWD, path, S_IFCHR | 0444, device);
        if (err < 0)
            NSLog(@"session journal: cannot create %s: %d", path, err);
    }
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

static NSString *gap_context = @"";
static NSObject *gap_context_lock;
static NSString *memory_level = @"normal";
static unsigned long memory_warnings;
static NSString *memory_last_warning;
static NSMutableArray<NSDictionary *> *memory_watchers;
static NSObject *memory_lock;

// The directory this app used before version 2 of the journal: mounted into
// the guest read-write, so nothing in it is read. Removed in the background;
// removal never follows links inside it.
static void remove_old_shared_directory(void) {
    NSString *support = NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask,
            YES).firstObject;
    NSString *old = [[support stringByAppendingPathComponent:@"Termios"] stringByAppendingPathComponent:@"run"];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        struct stat st;
        if (lstat(old.fileSystemRepresentation, &st) != 0)
            return;
        if (S_ISDIR(st.st_mode))
            [NSFileManager.defaultManager removeItemAtPath:old error:nil];
        else
            unlink(old.fileSystemRepresentation);
    });
}

void journal_start(void) {
    // Guest commands may use these before launching finishes.
    gap_context_lock = [NSObject new];
    memory_lock = [NSObject new];
    memory_watchers = [NSMutableArray array];
    exports_init();
    remove_old_shared_directory();
    for (NSString *name in @[@"events.log", @"gaps.log", @"memory.log"])
        load_tail(name);

    // Every value read here is checked; a record that cannot be used is set
    // aside, so it cannot stop the next launch either.
    NSString *problem = nil;
    NSDictionary *previous = nil;
    @try {
        previous = journal_record_load(journal_state_directory(), @"journal.json", &problem);
        last_exit = journal_record_classify(previous, boot_time(), app_version());
    } @catch (NSException *exception) {
        problem = [NSString stringWithFormat:@"reading the record failed: %@", exception.reason];
        previous = nil;
        last_exit = journal_record_classify(nil, boot_time(), app_version());
    }
    if (problem != nil) {
        NSMutableDictionary *noted = [last_exit mutableCopy];
        noted[@"problem"] = problem;
        last_exit = noted;
    }
    journal_write_json(@"last-exit.json", last_exit);
    launch_id = (long) NSDate.date.timeIntervalSince1970;
    // One line that changes at each app launch, for guest scripts that do
    // something once per launch (the termios keep login hint).
    journal_export_set(@"launch-id", [[NSString stringWithFormat:@"%ld-%d\n", launch_id, (int) getpid()]
            dataUsingEncoding:NSUTF8StringEncoding]);
    journal_event(@"launch", @"");
    if (problem != nil)
        journal_event(@"journal-reset", problem);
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
    // Each write goes through to storage, and the keep-alive sets its state
    // twice a minute; the heartbeat keeps the time.
    if (journal == nil || [journal[key] isEqual:value])
        return;
    journal[key] = value;
    write_journal();
}

NSDictionary *journal_last_exit(void) {
    return last_exit ?: @{};
}

NSString *journal_previous_run_summary(void) {
    NSDictionary *last = last_exit;
    if (last == nil || ![last[@"summary"] isKindOfClass:NSString.class] || [last[@"clean"] boolValue])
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
        return;
    }
    // Off the main thread the dictionary may be changing: write the last
    // exported copy with the clean flag set.
    NSData *data;
    @synchronized (exports_lock) {
        data = export_data[@"journal.json"];
    }
    id saved = data != nil ? [NSJSONSerialization JSONObjectWithData:data options:NSJSONReadingMutableContainers
            error:nil] : nil;
    if ([saved isKindOfClass:NSMutableDictionary.class]) {
        saved[@"clean"] = @YES;
        saved[@"state"] = @"exited";
        saved[@"heartbeat"] = @(NSDate.date.timeIntervalSince1970);
        NSData *updated = json_data(saved);
        if (updated != nil)
            write_private(@"journal.json", updated);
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
    gap_log_append(state_path(@"gaps.log").fileSystemRepresentation, gap, where.UTF8String, LOG_LIMIT);
    char line[128];
    gap_format_record(gap, line, sizeof(line));
    export_add_line(@"gaps.log", [NSString stringWithFormat:@"%s %@", line, where]);
    if (gap->device_asleep)
        journal_event(@"wake", [NSString stringWithFormat:@"after %.1f s of device sleep", gap->duration]);
    else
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


bool journal_memory_watch(int pid, int signal, int parent) {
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
        [memory_watchers addObject:@{@"pid": @(pid), @"signal": @(signal), @"parent": @(parent)}];
        return true;
    }
}

static void signal_watchers(bool send);

void journal_memory_prune_watchers(void) {
    if (journal_memory_watchers().count == 0)
        return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        signal_watchers(false);
    });
}

NSArray<NSDictionary *> *journal_memory_watchers(void) {
    @synchronized (memory_lock) {
        return [memory_watchers copy];
    }
}

bool journal_process_running_locked(struct task *task) {
    if (task == NULL || task->zombie || task->group == NULL)
        return false;
    // A process runs while any of its threads does: its leader may have
    // ended (pthread_exit in main) while the others go on. Its threads
    // change only with pids_lock held.
    struct task *thread;
    list_for_each_entry(&task->group->threads, thread, group_links) {
        if (!thread->exiting)
            return true;
    }
    return false;
}

// Signals the watchers (send) or only forgets those that have exited. Takes
// the kernel's pids_lock: never call on the main thread.
static void signal_watchers(bool send) {
    NSArray<NSDictionary *> *watchers = journal_memory_watchers();
    NSMutableArray *gone = [NSMutableArray array];
    for (NSDictionary *watcher in watchers) {
        int pid = [watcher[@"pid"] intValue];
        lock(&pids_lock);
        struct task *task = pid_get_task(pid);
        // The same pid under another parent is a different process.
        bool same = journal_process_running_locked(task) && task->parent != NULL &&
                task->parent->pid == [watcher[@"parent"] intValue];
        // kill(2) of the process: on its shared queue, taken by whichever
        // of its threads does not block the signal, also when task, its
        // leader, has ended.
        if (same && send)
            send_process_signal_locked(task, [watcher[@"signal"] intValue], SIGINFO_NIL);
        unlock(&pids_lock);
        if (!same)
            [gone addObject:@(pid)];
    }
    for (NSNumber *pid in gone)
        journal_memory_watch(pid.intValue, 0, 0);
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
        signal_watchers(true);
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
    // memory.json is computed when it is opened; no timer is needed.
}

// --- MetricKit ---

@interface JournalMetrics : NSObject <MXMetricManagerSubscriber>
@end

@implementation JournalMetrics

static void save_payload(NSString *kind, NSData *json) {
    if (json == nil)
        return;
    NSString *directory = state_path(@"metrickit");
    struct stat st;
    if (lstat(directory.fileSystemRepresentation, &st) != 0)
        mkdir(directory.fileSystemRepresentation, 0700);
    NSString *name = [NSString stringWithFormat:@"%@-%.0f-%@.json", kind, NSDate.date.timeIntervalSince1970,
            [NSUUID.UUID.UUIDString substringToIndex:8]];
    safe_write_atomic(directory.fileSystemRepresentation, name.UTF8String, json.bytes, json.length);
    exports_init();
    @synchronized (exports_lock) {
        [metrickit_payloads addObject:json];
        if (metrickit_payloads.count > MAX_PAYLOADS)
            [metrickit_payloads removeObjectAtIndex:0];
    }
}

- (void)didReceiveMetricPayloads:(NSArray<MXMetricPayload *> *)payloads {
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
