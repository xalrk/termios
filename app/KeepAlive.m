// Background keep-alive coordinator and the termios keepalive command (see
// KeepAlive.h and docs/BACKGROUND.md). All coordinator state lives on the main
// thread; command handlers run on guest threads and hop there.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <BackgroundTasks/BackgroundTasks.h>
#import <CoreLocation/CoreLocation.h>
#import <UserNotifications/UserNotifications.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <unistd.h>
#import "KeepAlive.h"
#import "KeepAliveInternal.h"
#import "GuestCommandsSupport.h"
#import "GuestPolicy.h"
#import "NativeProgram.h"
#if __has_include("Terminal.h")
#import "Terminal.h"
#endif
#import "TerminalKeyBar.h"
#import "TerminalSessions.h"
#include "GapDetector.h"
#include "KeepAlivePolicy.h"
#include "LocationKeepAlive.h"
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/path.h"
#include "kernel/native_offload.h"

#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 260000
#define HAVE_CONTINUED_PROCESSING 1
#else
#define HAVE_CONTINUED_PROCESSING 0
#endif

#define EVALUATE_SECONDS 30
#define JOB_WATCH_SECONDS 5
#define TASK_SETTLE_SECONDS 10
#define MAX_JOBS 64
#define PROGRESS_NOTIFY_SECONDS 10
#define LAUNCH_FAILURE_LIMIT 3
#define JOB_MAX_HOURS_DEFAULT 12

static NSString *const DefaultsPrefix = @"TermiosKeepAlive.";

// --- State (main thread) ---

static struct keepalive_policy policy;
static struct keepalive_decision decision;
static bool reduced_accuracy = true;
static NSMutableDictionary<NSNumber *, NSMutableDictionary *> *jobs;
static long next_job = 1;
static UIBackgroundTaskIdentifier grace_task; // set to UIBackgroundTaskInvalid at boot
static NSString *continued_state = @"idle";
static NSString *notification_status = @"unknown";
static NSDictionary *last_written_status;
static int refresh_minutes, processing_minutes;
static bool processing_power;
static NSString *refresh_identifier, *processing_identifier;
static NSString *background_task_state = @"none";
#if HAVE_CONTINUED_PROCESSING
static BGContinuedProcessingTask *continued_task API_AVAILABLE(ios(26.0));
#endif
static long continued_counter;
static bool booted;
static bool leaving_screen; // between resigning active and becoming active again
static bool seen_foreground; // the app has been on screen in this run
static NSDate *on_until; // "on --for MINUTES" turns off at this time
static bool progress_notifications = false; // opt-in: set progress-notifications on
static int job_max_hours = JOB_MAX_HOURS_DEFAULT;
static atomic_bool disabled_by_app;
static NSString *continued_identifier;

static NSUserDefaults *defaults(void) {
    return NSUserDefaults.standardUserDefaults;
}

static NSString *key(NSString *name) {
    return [DefaultsPrefix stringByAppendingString:name];
}

static void save_settings(void) {
    const struct keepalive_settings *s = &policy.settings;
    NSUserDefaults *d = defaults();
    [d setInteger:(NSInteger) s->mechanisms forKey:key(@"mechanisms")];
    [d setBool:s->automatic forKey:key(@"automatic")];
    [d setBool:s->persist forKey:key(@"persist")];
    [d setBool:s->persist && s->always forKey:key(@"always")];
    [d setInteger:s->low_battery_percent forKey:key(@"lowBattery")];
    [d setInteger:s->thermal_limit forKey:key(@"thermal")];
    [d setBool:reduced_accuracy forKey:key(@"reducedAccuracy")];
    [d setInteger:refresh_minutes forKey:key(@"refreshMinutes")];
    [d setInteger:processing_minutes forKey:key(@"processingMinutes")];
    [d setBool:processing_power forKey:key(@"processingPower")];
    [d setBool:progress_notifications forKey:key(@"progressNotifications")];
    [d setInteger:job_max_hours forKey:key(@"jobMaxHours")];
    [d setBool:YES forKey:key(@"saved")];
}

static void load_settings(void) {
    struct keepalive_settings s;
    keepalive_settings_default(&s);
    NSUserDefaults *d = defaults();
    if ([d boolForKey:key(@"saved")]) {
        s.mechanisms = (unsigned) [d integerForKey:key(@"mechanisms")] & KEEPALIVE_ALL;
        s.automatic = [d boolForKey:key(@"automatic")];
        s.persist = [d boolForKey:key(@"persist")];
        // "on" comes back only when the user asked for that.
        s.always = s.persist && [d boolForKey:key(@"always")];
        s.low_battery_percent = (int) [d integerForKey:key(@"lowBattery")];
        s.thermal_limit = (int) [d integerForKey:key(@"thermal")];
        reduced_accuracy = [d boolForKey:key(@"reducedAccuracy")];
        refresh_minutes = (int) [d integerForKey:key(@"refreshMinutes")];
        processing_minutes = (int) [d integerForKey:key(@"processingMinutes")];
        processing_power = [d boolForKey:key(@"processingPower")];
        progress_notifications = [d boolForKey:key(@"progressNotifications")];
        if ([d objectForKey:key(@"jobMaxHours")] != nil)
            job_max_hours = (int) [d integerForKey:key(@"jobMaxHours")];
    }
    keepalive_policy_init(&policy, &s);
    location_keepalive_set_reduced_accuracy(reduced_accuracy);
}

// --- Conditions ---

static bool location_authorized(int status) {
    return status == kCLAuthorizationStatusAuthorizedAlways || status == kCLAuthorizationStatusAuthorizedWhenInUse;
}

static NSArray<NSString *> *permitted_identifiers(void) {
    NSArray *list = NSBundle.mainBundle.infoDictionary[@"BGTaskSchedulerPermittedIdentifiers"];
    return [list isKindOfClass:NSArray.class] ? list : @[];
}

// Builds BUNDLE.SUFFIX from the running bundle identifier, which an installer
// may have changed, and checks it against the Info.plist list.
static NSString *derived_identifier(NSString *suffix) {
    NSArray<NSString *> *list = permitted_identifiers();
    const char *entries[16];
    size_t count = 0;
    for (NSString *entry in list) {
        if (count < 16 && [entry isKindOfClass:NSString.class])
            entries[count++] = entry.UTF8String;
    }
    char buffer[256];
    if (!keepalive_identifier_for(NSBundle.mainBundle.bundleIdentifier.UTF8String, suffix.UTF8String, entries,
            count, buffer, sizeof(buffer)))
        return nil;
    return @(buffer);
}

static NSString *exact_identifier(const char *suffix) {
    NSArray<NSString *> *list = permitted_identifiers();
    const char *entries[16];
    size_t count = 0;
    for (NSString *entry in list) {
        if (count < 16 && [entry isKindOfClass:NSString.class])
            entries[count++] = entry.UTF8String;
    }
    const char *found = keepalive_identifier_with_suffix(suffix, entries, count);
    return found != NULL ? @(found) : nil;
}

static bool continued_available(void) {
#if HAVE_CONTINUED_PROCESSING
    if (@available(iOS 26.0, *))
        return derived_identifier(@"continued.check") != nil;
#endif
    return false;
}

// Whether group, in the foreground of a session's terminal, is the session's
// shell. login may run the shell as a child instead of becoming it.
static bool is_session_shell(int group, int pid) {
    if (group == pid)
        return true;
    // Main thread: never wait for the process table. Unknown counts as a
    // program, which errs on the side of keeping it alive.
    if (trylock(&pids_lock) != 0)
        return false;
    bool shell = false;
    struct task *task = pid_get_task((dword_t) group);
    struct task *parent = task != NULL ? task->parent : NULL;
    if (parent != NULL && parent->group != NULL && parent->group->leader != NULL &&
            parent->group->leader->pid == pid)
        shell = strncmp(parent->comm, "login", sizeof(parent->comm)) == 0;
    unlock(&pids_lock);
    return shell;
}

static bool keeps_programs(void) {
    id value = [defaults() objectForKey:TerminalKeepProgramsKey];
    return value == nil || [value boolValue];
}

// Sessions with a program in the foreground, such as an editor, a build or an
// agent: iOS may end a suspended app at any time, and the program with it.
static unsigned running_programs(void) {
    unsigned count = 0;
    if (!keeps_programs())
        return 0;
    for (TerminalSession *session in TerminalSessionRegistry.allSessions) {
        int group = session.terminal.foregroundProcessGroup;
        if (group > 0 && !is_session_shell(group, session.pid))
            count++;
    }
    return count;
}

static struct keepalive_conditions current_conditions(void) {
    UIDevice *device = UIDevice.currentDevice;
    device.batteryMonitoringEnabled = YES;
    struct location_keepalive_state location;
    location_keepalive_get(&location);
    return (struct keepalive_conditions) {
        .battery_level = device.batteryLevel,
        .charging = device.batteryState == UIDeviceBatteryStateCharging ||
                device.batteryState == UIDeviceBatteryStateFull,
        .thermal_state = (int) NSProcessInfo.processInfo.thermalState,
        .busy_jobs = (unsigned) jobs.count,
        // From the moment the app leaves the screen: on screen nothing needs
        // holding, and a session of silent audio could move headphones here.
        .programs = UIApplication.sharedApplication.applicationState == UIApplicationStateActive && !leaving_screen ?
                0 : running_programs(),
        .location_authorized = location_authorized(location.authorization),
        .location_undetermined = location.authorization == kCLAuthorizationStatusNotDetermined,
        .continued_available = continued_available(),
        .disabled = atomic_load(&disabled_by_app),
    };
}

static bool app_in_foreground(void) {
    return UIApplication.sharedApplication.applicationState != UIApplicationStateBackground;
}

static NSArray<NSString *> *mechanism_list(unsigned mechanisms) {
    NSMutableArray *names = [NSMutableArray array];
    if (mechanisms & KEEPALIVE_LOCATION)
        [names addObject:@"location"];
    if (mechanisms & KEEPALIVE_AUDIO)
        [names addObject:@"audio"];
    if (mechanisms & KEEPALIVE_CONTINUED)
        [names addObject:@"continued"];
    return names;
}

static NSString *mode_text(void) {
    char text[64];
    keepalive_format_mode(policy.settings.mechanisms, policy.settings.automatic, text, sizeof(text));
    return @(text);
}

// --- Continued processing (iOS 26) ---

static NSString *jobs_subtitle(void) {
    if (jobs.count == 0)
        return @"";
    NSMutableDictionary *newest = nil;
    for (NSMutableDictionary *job in jobs.allValues)
        if (newest == nil || [job[@"id"] longValue] > [newest[@"id"] longValue])
            newest = job;
    NSString *label = [newest[@"label"] length] > 0 ? newest[@"label"] : @"busy";
    return jobs.count == 1 ? label : [NSString stringWithFormat:@"%lu jobs: %@", (unsigned long) jobs.count, label];
}

static int64_t jobs_progress(void) {
    // The lowest reported progress, in percent; -1 when no job reports any.
    int64_t lowest = -1;
    for (NSDictionary *job in jobs.allValues) {
        int64_t progress = [job[@"progress"] longLongValue];
        if (progress >= 0 && (lowest < 0 || progress < lowest))
            lowest = progress;
    }
    return lowest;
}

static void continued_update(void) {
#if HAVE_CONTINUED_PROCESSING
    if (@available(iOS 26.0, *)) {
        BGContinuedProcessingTask *task = continued_task;
        if (task == nil)
            return;
        [task updateTitle:@"Termios" subtitle:jobs_subtitle()];
        int64_t progress = jobs_progress();
        // Apple: tasks reporting little or no progress are the first ended.
        task.progress.totalUnitCount = 100;
        if (progress >= 0)
            task.progress.completedUnitCount = progress > 100 ? 100 : progress;
    }
#endif
}

static void continued_finish(void) {
#if HAVE_CONTINUED_PROCESSING
    if (@available(iOS 26.0, *)) {
        BGContinuedProcessingTask *task = continued_task;
        continued_task = nil;
        if (task != nil) {
            task.progress.completedUnitCount = task.progress.totalUnitCount;
            [task setTaskCompletedWithSuccess:YES];
            continued_state = @"completed";
        }
    }
#endif
}

// The busy jobs, as a key: a continued-processing task that was refused, got
// no response, or was ended by the system or the user is not submitted again
// until this changes.
static NSString *jobs_key(void) {
    NSArray *ids = [jobs.allKeys sortedArrayUsingSelector:@selector(compare:)];
    return [ids componentsJoinedByString:@","];
}

static NSString *continued_blocked_for;

static void continued_block(NSString *state) {
    continued_state = state;
    continued_blocked_for = jobs_key();
}

static void continued_start(void) {
#if HAVE_CONTINUED_PROCESSING
    if (@available(iOS 26.0, *)) {
        if (continued_task != nil || [continued_state isEqualToString:@"starting"])
            return;
        if (continued_blocked_for != nil && [continued_blocked_for isEqualToString:jobs_key()])
            return;
        if (!app_in_foreground()) {
            continued_state = @"needs a job started with Termios in the foreground";
            return;
        }
        // Each submission needs its own identifier: a repeated one is refused,
        // and registering an identifier twice terminates the app.
        NSString *identifier = derived_identifier([NSString stringWithFormat:@"continued.%d-%ld", getpid(),
                ++continued_counter]);
        if (identifier == nil) {
            continued_state = @"unavailable: the bundle identifier does not match BGTaskSchedulerPermittedIdentifiers";
            return;
        }
        BGTaskScheduler *scheduler = BGTaskScheduler.sharedScheduler;
        BOOL registered = [scheduler registerForTaskWithIdentifier:identifier usingQueue:dispatch_get_main_queue()
                launchHandler:^(BGTask *task) {
            BGContinuedProcessingTask *continued = (BGContinuedProcessingTask *) task;
            // Only one task is tracked: one started late, after another, ends at once.
            if (continued_task != nil && continued_task != continued) {
                [continued setTaskCompletedWithSuccess:YES];
                return;
            }
            continued_task = continued;
            continued_state = @"running";
            journal_event(@"continued-start", identifier);
            task.expirationHandler = ^{
                // The system ended it, or the user tapped stop in its Live Activity.
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (continued_task == continued)
                        continued_task = nil;
                    // Not resubmitted for the same jobs: the user may have tapped Stop.
                    continued_block(@"ended by the system or the user");
                    journal_event(@"continued-expired", identifier);
                    [continued setTaskCompletedWithSuccess:NO];
                });
            };
            continued_update();
            if (jobs.count == 0)
                continued_finish();
        }];
        if (!registered) {
            continued_state = @"unavailable: registration refused";
            return;
        }
        BGContinuedProcessingTaskRequest *request = [[BGContinuedProcessingTaskRequest alloc]
                initWithIdentifier:identifier title:@"Termios" subtitle:jobs_subtitle()];
        request.strategy = BGContinuedProcessingTaskRequestSubmissionStrategyFail;
        NSError *error = nil;
        continued_identifier = identifier;
        continued_state = @"starting";
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            if ([continued_state isEqualToString:@"starting"] && [continued_identifier isEqualToString:identifier])
                continued_block(@"no response from the system");
        });
        if (![scheduler submitTaskRequest:request error:&error]) {
            continued_block([NSString stringWithFormat:@"refused: %@ (%ld)", error.localizedDescription,
                    (long) error.code]);
            journal_event(@"continued-refused", [NSString stringWithFormat:@"%ld", (long) error.code]);
        }
    }
#endif
}

// --- Applying the policy ---

static NSString *gap_context(void) {
    return [NSString stringWithFormat:@"%@ held=%@ jobs=%lu", app_in_foreground() ? @"foreground" : @"background",
            [mechanism_list(decision.hold) componentsJoinedByString:@","] ?: @"", (unsigned long) jobs.count];
}

static NSDictionary *status_dictionary(void);

static void write_status(void) {
    NSMutableDictionary *status = [status_dictionary() mutableCopy];
    // Ages change every second; compare without them.
    NSMutableDictionary *comparable = [status mutableCopy];
    [comparable removeObjectsForKeys:@[@"proof_of_life_age", @"time", @"mechanisms", @"busy_jobs"]];
    if ([comparable isEqual:last_written_status])
        return;
    last_written_status = comparable;
    NSData *data = [NSJSONSerialization isValidJSONObject:status] ? [NSJSONSerialization dataWithJSONObject:status
            options:NSJSONWritingSortedKeys | NSJSONWritingPrettyPrinted error:nil] : nil;
    if (data != nil)
        journal_export_set(@"keepalive.json", data);
}

// Main thread.
static void evaluate(void) {
    if (on_until != nil && on_until.timeIntervalSinceNow <= 0) {
        on_until = nil;
        policy.settings.always = false;
        save_settings();
        journal_event(@"keepalive-expired", @"");
    }
    struct keepalive_conditions conditions = current_conditions();
    unsigned before = decision.hold;
    keepalive_policy_update(&policy, &conditions, &decision);
    unsigned hold = decision.hold;

    // With persist on, a launch in the background brings an explicit
    // location mode back there, which needs Always permission.
    location_keepalive_set_background_start(policy.settings.persist && !policy.settings.automatic &&
            (policy.settings.mechanisms & KEEPALIVE_LOCATION));
    location_keepalive_set(hold & KEEPALIVE_LOCATION);
    if (hold & KEEPALIVE_AUDIO)
        [KeepAliveAudio.shared start];
    else
        [KeepAliveAudio.shared stop];
    if (hold & KEEPALIVE_CONTINUED)
        continued_start();
    else
        continued_finish();
    continued_update();

    if (hold != before)
        journal_event(@"keepalive", [NSString stringWithFormat:@"%@ (%@)",
                hold != 0 ? [mechanism_list(hold) componentsJoinedByString:@","] : @"released",
                @(keepalive_reason_name(decision.reason))]);
    journal_set_gap_context(gap_context());
    NSMutableArray *labels = [NSMutableArray array];
    for (NSDictionary *job in jobs.allValues)
        [labels addObject:job[@"label"] ?: @""];
    journal_set(@"keepalive", @{@"mode": mode_text(), @"on": @(policy.settings.always),
            @"held": mechanism_list(hold)});
    journal_set(@"busy_jobs", labels);
    write_status();
}

static void refresh_notification_status(void) {
    [UNUserNotificationCenter.currentNotificationCenter getNotificationSettingsWithCompletionHandler:
            ^(UNNotificationSettings *settings) {
        NSString *status = settings.authorizationStatus == UNAuthorizationStatusAuthorized ? @"authorized" :
                settings.authorizationStatus == UNAuthorizationStatusDenied ? @"denied" :
                settings.authorizationStatus == UNAuthorizationStatusProvisional ? @"provisional" :
                @"not determined";
        dispatch_async(dispatch_get_main_queue(), ^{
            notification_status = status;
        });
    }];
}

bool keepalive_disabled(void) {
    return atomic_load(&disabled_by_app);
}

static void schedule_tasks(void);

void keepalive_set_disabled(bool disabled) {
    if (atomic_exchange(&disabled_by_app, disabled) == disabled)
        return;
    if (disabled) {
        location_data_allow(false);
        // Programs that already have /dev/location open lose it too.
        location_data_revoke();
    }
    dispatch_block_t apply = ^{
        if (disabled) {
            on_until = nil;
            // No more background launches while disabled; schedule_tasks
            // submits again once re-enabled.
            [BGTaskScheduler.sharedScheduler cancelAllTaskRequests];
        } else if (booted) {
            schedule_tasks();
        }
        journal_event(disabled ? @"keepalive-disabled" : @"keepalive-enabled", @"");
        if (booted)
            evaluate();
    };
    // Never wait for main from main; from other threads, apply before returning.
    keepalive_on_main(apply);
}

bool keepalive_held(void) {
    __block bool held;
    keepalive_on_main(^{
        held = decision.hold != 0;
    });
    return held;
}

// --- Busy jobs ---

static NSString *duration_text(double seconds) {
    long total = (long) (seconds + 0.5);
    if (total < 60)
        return [NSString stringWithFormat:@"%ld s", total];
    if (total < 3600)
        return [NSString stringWithFormat:@"%ld min %ld s", total / 60, total % 60];
    return [NSString stringWithFormat:@"%ld h %ld min", total / 3600, (total % 3600) / 60];
}

long keepalive_busy_begin(NSString *label, int pid, bool notify, double max_seconds) {
    __block long identifier = 0;
    keepalive_on_main(^{
        if (jobs.count >= MAX_JOBS)
            return;
        identifier = next_job++;
        double start = NSDate.date.timeIntervalSince1970;
        jobs[@(identifier)] = [@{
            @"id": @(identifier),
            @"label": label ?: @"",
            @"pid": @(pid),
            @"start": @(start),
            @"progress": @(-1),
            @"notify": @(notify),
            // A forgotten job stops holding the app after this (0: never).
            @"deadline": @(max_seconds > 0 ? start + max_seconds : 0),
        } mutableCopy];
        journal_event(@"busy-begin", [NSString stringWithFormat:@"%ld %@", identifier, label ?: @""]);
        evaluate();
    });
    return identifier;
}

static void end_grace(void);

bool keepalive_busy_end(long identifier, int status, bool notify) {
    __block bool found = false;
    keepalive_on_main(^{
        NSMutableDictionary *job = jobs[@(identifier)];
        if (job == nil)
            return;
        found = true;
        [jobs removeObjectForKey:@(identifier)];
        double seconds = NSDate.date.timeIntervalSince1970 - [job[@"start"] doubleValue];
        NSString *label = [job[@"label"] length] > 0 ? job[@"label"] : @"Job";
        NSString *result = status >= 0 ? [NSString stringWithFormat:@"exit status %d", status] :
                @"exit status unknown";
        journal_event(@"busy-end", [NSString stringWithFormat:@"%ld %@ after %@", identifier, result,
                duration_text(seconds)]);
        NSString *outcome = status == 0 ? @" finished" : status > 0 ? @" failed" : @" ended";
        // The progress notification has the same id, so the result replaces it.
        NSString *notification = [NSString stringWithFormat:@"termios-busy-%ld", identifier];
        if (notify)
            guest_notify_post(notification, [label stringByAppendingString:outcome],
                    [NSString stringWithFormat:@"%@ after %@", result, duration_text(seconds)], false, true);
        else if (job[@"notified"] != nil)
            [UNUserNotificationCenter.currentNotificationCenter removeDeliveredNotificationsWithIdentifiers:
                    @[notification]];
        // Nothing left to warn about: give the grace period back at once.
        if (jobs.count == 0)
            end_grace();
        evaluate();
    });
    return found;
}

// Keeps a background launch (a notification answer, for example) running
// for a short while, so a guest program waiting for the event can start a
// busy job; iOS ends the extra time when it runs out.
void keepalive_hold_briefly(NSString *reason) {
    UIApplication *application = UIApplication.sharedApplication;
    if (application.applicationState != UIApplicationStateBackground)
        return;
    __block UIBackgroundTaskIdentifier task = UIBackgroundTaskInvalid;
    void (^end)(void) = ^{
        if (task != UIBackgroundTaskInvalid) {
            [application endBackgroundTask:task];
            task = UIBackgroundTaskInvalid;
        }
    };
    task = [application beginBackgroundTaskWithName:[@"Termios " stringByAppendingString:reason]
            expirationHandler:end];
    if (task == UIBackgroundTaskInvalid)
        return;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, TASK_SETTLE_SECONDS * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        [NSTimer scheduledTimerWithTimeInterval:JOB_WATCH_SECONDS repeats:YES block:^(NSTimer *timer) {
            if (task != UIBackgroundTaskInvalid && jobs.count > 0)
                return;
            [timer invalidate];
            end();
        }];
    });
}

static NSString *progress_text(long percent) {
    NSMutableString *bar = [NSMutableString string];
    for (int i = 0; i < 20; i++)
        [bar appendString:i < (percent + 2) / 5 ? @"#" : @"-"];
    return [NSString stringWithFormat:@"[%@] %ld%%", bar, percent];
}

// Main thread. One quiet notification per job, replaced as progress changes,
// at most every PROGRESS_NOTIFY_SECONDS except for 100 percent.
static void notify_progress(NSMutableDictionary *job, long percent) {
    double now = NSDate.date.timeIntervalSince1970;
    double last = [job[@"notified"] doubleValue];
    if (percent < 100 && now - last < PROGRESS_NOTIFY_SECONDS)
        return;
    job[@"notified"] = @(now);
    NSString *label = [job[@"label"] length] > 0 ? job[@"label"] : @"Busy job";
    guest_notify_post([NSString stringWithFormat:@"termios-busy-%@", job[@"id"]], label,
            [NSString stringWithFormat:@"%@, running for %@", progress_text(percent),
            duration_text(now - [job[@"start"] doubleValue])], true, true);
}

static long newest_job(void) {
    __block long newest = 0;
    keepalive_on_main(^{
        for (NSNumber *identifier in jobs)
            if (identifier.longValue > newest)
                newest = identifier.longValue;
    });
    return newest;
}

static bool job_exists(long identifier) {
    __block bool exists = false;
    keepalive_on_main(^{
        exists = jobs[@(identifier)] != nil;
    });
    return exists;
}

// Ends jobs whose guest process has exited without saying so.
static void watch_jobs(void) {
    journal_memory_prune_watchers();
    double now = NSDate.date.timeIntervalSince1970;
    for (NSDictionary *job in jobs.allValues) {
        double deadline = [job[@"deadline"] doubleValue];
        if (deadline > 0 && now > deadline) {
            journal_event(@"busy-expired", [NSString stringWithFormat:@"%@ %@", job[@"id"], job[@"label"]]);
            keepalive_busy_end([job[@"id"] longValue], -1, [job[@"notify"] boolValue]);
        }
    }
    NSMutableDictionary<NSNumber *, NSNumber *> *watched = [NSMutableDictionary dictionary];
    NSMutableDictionary<NSNumber *, NSNumber *> *notify = [NSMutableDictionary dictionary];
    for (NSDictionary *job in jobs.allValues) {
        if ([job[@"pid"] intValue] > 0) {
            watched[job[@"id"]] = job[@"pid"];
            notify[job[@"id"]] = job[@"notify"];
        }
    }
    if (watched.count == 0)
        return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        NSMutableArray<NSNumber *> *dead = [NSMutableArray array];
        lock(&pids_lock);
        for (NSNumber *identifier in watched) {
            if (!journal_process_running_locked(pid_get_task(watched[identifier].intValue)))
                [dead addObject:identifier];
        }
        unlock(&pids_lock);
        // As the job asked: a job begun with --no-notify ends quietly here too.
        for (NSNumber *identifier in dead)
            keepalive_busy_end(identifier.longValue, -1, [notify[identifier] boolValue]);
    });
}

// --- Lifecycle ---

static void end_grace(void) {
    if (grace_task != UIBackgroundTaskInvalid) {
        [UIApplication.sharedApplication endBackgroundTask:grace_task];
        grace_task = UIBackgroundTaskInvalid;
    }
}

static bool something_running(void) {
    struct location_keepalive_state location;
    location_keepalive_get(&location);
    bool location_running = (decision.hold & KEEPALIVE_LOCATION) && location.updating;
    bool continued_running = false;
#if HAVE_CONTINUED_PROCESSING
    if (@available(iOS 26.0, *))
        continued_running = continued_task != nil;
#endif
    return location_running || KeepAliveAudio.shared.running || continued_running;
}

static void did_enter_background(void) {
    UIApplication *application = UIApplication.sharedApplication;
    // A short task covers writing the journal and status files.
    UIBackgroundTaskIdentifier flush = [application beginBackgroundTaskWithName:@"Termios flush"
            expirationHandler:nil];
    journal_set(@"state", @"background");
    journal_event(@"background", gap_context());
    evaluate();
    // Busy jobs with nothing keeping the app alive: take the short grace
    // period iOS gives, and say before it ends that the jobs will pause.
    if (jobs.count > 0 && !something_running() && grace_task == UIBackgroundTaskInvalid) {
        background_task_state = @"grace";
        grace_task = [application beginBackgroundTaskWithName:@"Termios busy jobs" expirationHandler:^{
            // Counted now: jobs may have ended since the app left the screen.
            unsigned long count = jobs.count;
            if (count > 0) {
                NSString *advice = keepalive_disabled() ? @"Keep-alive is turned off in Termios." :
                        @"termios keepalive on keeps it running.";
                guest_notify_post(@"termios-suspending", @"Termios is being suspended",
                        [NSString stringWithFormat:@"%lu busy job%s will pause until Termios is opened again. %@",
                        count, count == 1 ? "" : "s", advice], false, false);
                journal_event(@"suspending", [NSString stringWithFormat:@"%lu busy jobs", count]);
            }
            background_task_state = @"none";
            end_grace();
        }];
    }
    if (flush != UIBackgroundTaskInvalid)
        [application endBackgroundTask:flush];
}

static void will_enter_foreground(void) {
    seen_foreground = true;
    end_grace();
    background_task_state = @"none";
    journal_set(@"state", @"foreground");
    journal_event(@"foreground", @"");
    refresh_notification_status();
    evaluate();
}

// --- Scheduled background launches ---

static void schedule_tasks(void) {
    BGTaskScheduler *scheduler = BGTaskScheduler.sharedScheduler;
    if (keepalive_disabled()) {
        [scheduler cancelAllTaskRequests];
        return;
    }
    if (refresh_identifier != nil) {
        [scheduler cancelTaskRequestWithIdentifier:refresh_identifier];
        if (refresh_minutes > 0) {
            BGAppRefreshTaskRequest *request = [[BGAppRefreshTaskRequest alloc] initWithIdentifier:refresh_identifier];
            request.earliestBeginDate = [NSDate dateWithTimeIntervalSinceNow:refresh_minutes * 60.0];
            NSError *error = nil;
            if (![scheduler submitTaskRequest:request error:&error])
                journal_event(@"schedule-refused", [NSString stringWithFormat:@"refresh %ld", (long) error.code]);
        }
    }
    if (processing_identifier != nil) {
        [scheduler cancelTaskRequestWithIdentifier:processing_identifier];
        if (processing_minutes > 0) {
            BGProcessingTaskRequest *request = [[BGProcessingTaskRequest alloc]
                    initWithIdentifier:processing_identifier];
            request.earliestBeginDate = [NSDate dateWithTimeIntervalSinceNow:processing_minutes * 60.0];
            request.requiresExternalPower = processing_power;
            request.requiresNetworkConnectivity = NO;
            NSError *error = nil;
            if (![scheduler submitTaskRequest:request error:&error])
                journal_event(@"schedule-refused", [NSString stringWithFormat:@"processing %ld", (long) error.code]);
        }
    }
}

// Holds a scheduled launch open while guest programs react to the event:
// done when no job is busy, checked after a settling delay.
static void run_scheduled_task(BGTask *task, NSString *kind) {
    background_task_state = kind;
    journal_set(@"launched_for", kind);
    journal_event(kind, @"");
    __block bool finished = false;
    void (^finish)(BOOL) = ^(BOOL success) {
        if (finished)
            return;
        finished = true;
        background_task_state = @"none";
        schedule_tasks();
        [task setTaskCompletedWithSuccess:success];
    };
    task.expirationHandler = ^{
        dispatch_async(dispatch_get_main_queue(), ^{
            journal_event(@"task-expired", kind);
            finish(NO);
        });
    };
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, TASK_SETTLE_SECONDS * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        [NSTimer scheduledTimerWithTimeInterval:JOB_WATCH_SECONDS repeats:YES block:^(NSTimer *timer) {
            if (!finished && jobs.count > 0)
                return;
            [timer invalidate];
            finish(YES);
        }];
    });
}

// A launch for a task when there is nothing to run (recovery mode, a failed
// boot, safe mode): complete it at once and stop asking for more.
static bool refuse_scheduled_task(BGTask *task) {
    if (booted && !keepalive_disabled())
        return false;
    [task setTaskCompletedWithSuccess:NO];
    [BGTaskScheduler.sharedScheduler cancelAllTaskRequests];
    return true;
}

// Called at every launch before anything can return early: iOS terminates an
// app it launches for a task with no registered handler.
static void register_scheduled_tasks(void) {
    static bool registered;
    if (registered)
        return; // a second registration of an identifier terminates the app
    registered = true;
    BGTaskScheduler *scheduler = BGTaskScheduler.sharedScheduler;
    NSString *refresh = exact_identifier("refresh");
    NSString *processing = exact_identifier("processing");
    if (refresh != nil && [scheduler registerForTaskWithIdentifier:refresh usingQueue:dispatch_get_main_queue()
            launchHandler:^(BGTask *task) {
        if (!refuse_scheduled_task(task))
            run_scheduled_task(task, @"refresh");
    }])
        refresh_identifier = refresh;
    if (processing != nil && [scheduler registerForTaskWithIdentifier:processing
            usingQueue:dispatch_get_main_queue() launchHandler:^(BGTask *task) {
        if (!refuse_scheduled_task(task))
            run_scheduled_task(task, @"processing");
    }])
        processing_identifier = processing;
}

bool keepalive_launch_guard(void) {
    if (!journal_launch_guard_begin(LAUNCH_FAILURE_LIMIT))
        return false;
    // Several launches in a row ended before finishing: start in recovery
    // mode, without the keep-alive coming back on.
    NSUserDefaults *d = defaults();
    [d setBool:YES forKey:@"recovery"];
    [d setBool:NO forKey:key(@"always")];
    [d setBool:YES forKey:key(@"recoveryAfterFailedLaunches")];
    NSLog(@"keep-alive: %d launches in a row failed; starting in recovery mode", LAUNCH_FAILURE_LIMIT);
    return true;
}

void keepalive_did_finish_launching(NSDictionary *launchOptions) {
    register_scheduled_tasks();
    // Reaching the run loop means this launch got through.
    dispatch_async(dispatch_get_main_queue(), ^{
        journal_launch_guard_end();
    });
    // Nothing to coordinate in recovery mode or when the boot failed early.
    if (!booted) {
        [BGTaskScheduler.sharedScheduler cancelAllTaskRequests];
        return;
    }
    guest_notify_launch();
    journal_start_metrickit();
    journal_start_memory_monitor();
    NSMutableArray *reasons = [NSMutableArray array];
    if (launchOptions[UIApplicationLaunchOptionsLocationKey] != nil)
        [reasons addObject:@"location"];
    if (reasons.count > 0)
        journal_set(@"launched_for", [reasons componentsJoinedByString:@","]);
    // A scene-based app may report the background state here even when it
    // is launching onto the screen; the state is set when it becomes active,
    // and a launch that stays in the background is marked as such shortly.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (!seen_foreground && UIApplication.sharedApplication.applicationState == UIApplicationStateBackground)
            journal_set(@"state", @"background");
    });
#ifdef TERMINAL_PREVIOUS_RUN_END_HOOK
    // The terminal's note on a restored session says how the last run ended.
    TerminalPreviousRunEndDescription = ^NSString *(void) {
        return journal_previous_run_summary();
    };
#endif

    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    [center addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil queue:nil
            usingBlock:^(NSNotification *note) {
        did_enter_background();
        schedule_tasks();
    }];
    [center addObserverForName:UIApplicationWillEnterForegroundNotification object:nil queue:nil
            usingBlock:^(NSNotification *note) {
        will_enter_foreground();
    }];
    // Audio starts more surely before the app is in the background.
    [center addObserverForName:UIApplicationWillResignActiveNotification object:nil queue:nil
            usingBlock:^(NSNotification *note) {
        leaving_screen = true;
        evaluate();
    }];
    [center addObserverForName:UIApplicationDidBecomeActiveNotification object:nil queue:nil
            usingBlock:^(NSNotification *note) {
        leaving_screen = false;
        journal_set(@"state", @"foreground");
        // A launch straight onto the screen may post no will-enter-foreground.
        if (!seen_foreground) {
            seen_foreground = true;
            journal_event(@"foreground", @"launch");
        }
        // Location permission may have changed in Settings, and sessions
        // that need the foreground can start now.
        evaluate();
    }];
    [center addObserverForName:UIApplicationWillTerminateNotification object:nil queue:nil
            usingBlock:^(NSNotification *note) {
        journal_set(@"exit", @"terminated by the system while running");
        journal_clean_exit();
    }];
    for (NSNotificationName name in @[UIDeviceBatteryLevelDidChangeNotification,
            UIDeviceBatteryStateDidChangeNotification, NSProcessInfoThermalStateDidChangeNotification,
            NSProcessInfoPowerStateDidChangeNotification]) {
        [center addObserverForName:name object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
            evaluate();
        }];
    }
    static NSTimer *timer, *watcher;
    timer = [NSTimer scheduledTimerWithTimeInterval:EVALUATE_SECONDS repeats:YES block:^(NSTimer *t) {
        evaluate();
    }];
    timer.tolerance = 10;
    watcher = [NSTimer scheduledTimerWithTimeInterval:JOB_WATCH_SECONDS repeats:YES block:^(NSTimer *t) {
        watch_jobs();
    }];
    watcher.tolerance = 2;
    refresh_notification_status();
    schedule_tasks();
    evaluate();
}

// --- Status ---

static NSString *authorization_name(int status) {
    switch (status) {
        case kCLAuthorizationStatusNotDetermined: return @"not determined";
        case kCLAuthorizationStatusRestricted: return @"restricted";
        case kCLAuthorizationStatusDenied: return @"denied";
        case kCLAuthorizationStatusAuthorizedAlways: return @"always";
        case kCLAuthorizationStatusAuthorizedWhenInUse: return @"when in use";
        default: return @"unknown";
    }
}

static NSString *session_text(struct location_keepalive_state *location) {
    if (@available(iOS 17.0, *)) {
        if (location->session)
            return @"held";
        if (location->session_waiting)
            return @"waiting for Termios in the foreground";
        return @"not held";
    }
    return @"not available before iOS 17";
}

static NSString *battery_state_name(UIDeviceBatteryState state) {
    switch (state) {
        case UIDeviceBatteryStateUnplugged: return @"unplugged";
        case UIDeviceBatteryStateCharging: return @"charging";
        case UIDeviceBatteryStateFull: return @"full";
        default: return @"unknown";
    }
}

static NSString *refresh_status_name(void) {
    switch (UIApplication.sharedApplication.backgroundRefreshStatus) {
        case UIBackgroundRefreshStatusAvailable: return @"available";
        case UIBackgroundRefreshStatusDenied: return @"denied";
        case UIBackgroundRefreshStatusRestricted: return @"restricted";
    }
    return @"unknown";
}

static id age_value(double age) {
    if (age < 0)
        return NSNull.null;
    return @(round(age * 10) / 10);
}

static id or_null(id value) {
    return value != nil ? value : NSNull.null;
}

// Whether a program would be held now if the app left the screen.
static bool programs_can_hold(void) {
    __block bool can = false;
    keepalive_on_main(^{
        struct keepalive_policy trial = policy;
        struct keepalive_conditions conditions = current_conditions();
        struct keepalive_decision result;
        conditions.programs = 1;
        keepalive_policy_update(&trial, &conditions, &result);
        can = result.hold != 0;
    });
    return can;
}

// Main thread.
static NSDictionary *status_dictionary(void) {
    struct location_keepalive_state location;
    location_keepalive_get(&location);
    KeepAliveAudio *audio = KeepAliveAudio.shared;
    UIDevice *device = UIDevice.currentDevice;
    device.batteryMonitoringEnabled = YES;

    struct gap_detector gaps;
    NSMutableDictionary *gap_summary = [NSMutableDictionary dictionary];
    double proof = -1;
    if (gap_monitor_snapshot(&gaps)) {
        proof = gap_sample_now().elapsed - gaps.last.elapsed;
        gap_summary[@"count"] = @(gaps.gaps);
        gap_summary[@"total_seconds"] = @(round(gaps.total));
        if (gaps.gaps > 0) {
            char line[128];
            gap_format_record(&gaps.longest, line, sizeof(line));
            gap_summary[@"longest"] = @(line);
            struct gap_record last;
            gap_detector_recent(&gaps, &last, 1);
            gap_format_record(&last, line, sizeof(line));
            gap_summary[@"last"] = @(line);
        }
    }

    NSMutableArray *job_list = [NSMutableArray array];
    double now = NSDate.date.timeIntervalSince1970;
    for (NSDictionary *job in [jobs.allValues sortedArrayUsingDescriptors:
            @[[NSSortDescriptor sortDescriptorWithKey:@"id" ascending:YES]]]) {
        [job_list addObject:@{
            @"id": job[@"id"],
            @"label": job[@"label"],
            @"pid": job[@"pid"],
            @"seconds": @(round(now - [job[@"start"] doubleValue])),
            @"progress": job[@"progress"],
        }];
    }

    NSString *app_state = @"background";
    if (UIApplication.sharedApplication.applicationState == UIApplicationStateActive)
        app_state = @"active";
    else if (UIApplication.sharedApplication.applicationState == UIApplicationStateInactive)
        app_state = @"inactive";

    NSString *thermal_names[] = {@"nominal", @"fair", @"serious", @"critical"};
    NSInteger thermal = NSProcessInfo.processInfo.thermalState;
    return @{
        @"time": @(now),
        @"mode": mode_text(),
        @"on": @(policy.settings.always),
        @"on_until": on_until != nil ? (id) @(on_until.timeIntervalSince1970) : (id) NSNull.null,
        @"location_data": @(location_data_allowed()),
        @"progress_notifications": @(progress_notifications),
        @"persist": @(policy.settings.persist),
        @"low_battery_percent": @(policy.settings.low_battery_percent),
        @"thermal_limit": @(keepalive_thermal_name(policy.settings.thermal_limit)),
        @"held": mechanism_list(decision.hold),
        @"reason": @(keepalive_reason_name(decision.reason)),
        @"busy_jobs": job_list,
        @"keeps_programs": @(keeps_programs()),
        @"app_state": app_state,
        @"proof_of_life_age": age_value(proof),
        @"suspensions": gap_summary,
        @"battery": @{
            @"level": device.batteryLevel >= 0 ? (id) @(device.batteryLevel) : (id) NSNull.null,
            @"state": battery_state_name(device.batteryState),
        },
        @"low_power_mode": @(NSProcessInfo.processInfo.lowPowerModeEnabled),
        @"thermal_state": thermal >= 0 && thermal <= 3 ? thermal_names[thermal] : @"unknown",
        @"authorizations": @{
            @"location": authorization_name(location.authorization),
            @"notifications": notification_status,
            @"background_refresh": refresh_status_name(),
        },
        @"mechanisms": @{
            @"location": @{
                @"held": @((decision.hold & KEEPALIVE_LOCATION) != 0),
                @"updating": @(location.updating),
                @"session": session_text(&location),
                @"last_update_age": age_value(location.latest_age),
                @"accuracy_m": location.accuracy < 0 ? (id) @"best" : (id) @(location.accuracy),
                @"readers": @(location.readers),
                @"paused": @(location.paused),
                @"error": @(location.last_error),
            },
            @"audio": @{
                @"held": @((decision.hold & KEEPALIVE_AUDIO) != 0),
                @"running": @(audio.running),
                @"state": audio.state ?: @"off",
                @"last_render_age": age_value(audio.lastRenderAge),
                @"interruptions": @(audio.interruptions),
                @"restarts": @(audio.restarts),
            },
            @"continued": @{
                @"held": @((decision.hold & KEEPALIVE_CONTINUED) != 0),
                @"available": @(continued_available()),
                @"state": continued_state,
                @"identifier": or_null(continued_identifier),
            },
            @"background_task": @{
                @"state": background_task_state,
            },
        },
        @"schedule": @{
            @"refresh_minutes": @(refresh_minutes),
            @"refresh_identifier": or_null(refresh_identifier),
            @"processing_minutes": @(processing_minutes),
            @"processing_needs_power": @(processing_power),
            @"processing_identifier": or_null(processing_identifier),
        },
    };
}

NSDictionary *keepalive_status(void) {
    return status_dictionary();
}

static void print_status(int fd, NSDictionary *status) {
    NSDictionary *location = status[@"mechanisms"][@"location"];
    NSDictionary *audio = status[@"mechanisms"][@"audio"];
    NSDictionary *continued = status[@"mechanisms"][@"continued"];
    NSArray *held = status[@"held"];
    guest_printf(fd, "keep-alive: %s (mode %s)\n", [status[@"on"] boolValue] ? "on" : "off", [status[@"mode"] UTF8String]);
    if (status[@"on_until"] != NSNull.null)
        guest_printf(fd, "turns off in: %s\n", duration_text([status[@"on_until"] doubleValue] -
                NSDate.date.timeIntervalSince1970).UTF8String);
    guest_printf(fd, "holding: %s\n", held.count > 0 ? [held componentsJoinedByString:@", "].UTF8String :
            [status[@"reason"] UTF8String]);
    guest_printf(fd, "location permission: %s\n", [status[@"authorizations"][@"location"] UTF8String]);
    guest_printf(fd, "background activity session: %s\n", [location[@"session"] UTF8String]);
    id age = location[@"last_update_age"];
    if (age != NSNull.null)
        guest_printf(fd, "latest location update: %.0f s ago\n", [age doubleValue]);
    else
        guest_printf(fd, "latest location update: none\n");
    guest_printf(fd, "audio: %s\n", [audio[@"state"] UTF8String]);
    if ([continued[@"available"] boolValue] || [continued[@"held"] boolValue])
        guest_printf(fd, "continued processing: %s\n", [continued[@"state"] UTF8String]);
    NSArray *job_list = status[@"busy_jobs"];
    guest_printf(fd, "busy jobs: %lu\n", (unsigned long) job_list.count);
    for (NSDictionary *job in job_list)
        guest_printf(fd, "  %ld %s (%s)\n", [job[@"id"] longValue], [job[@"label"] UTF8String],
                duration_text([job[@"seconds"] doubleValue]).UTF8String);
    id level = status[@"battery"][@"level"];
    if (level != NSNull.null)
        guest_printf(fd, "battery: %.0f%% %s, thermal state %s%s\n", [level doubleValue] * 100,
                [status[@"battery"][@"state"] UTF8String], [status[@"thermal_state"] UTF8String],
                [status[@"low_power_mode"] boolValue] ? ", Low Power Mode" : "");
    NSDictionary *gaps = status[@"suspensions"];
    guest_printf(fd, "suspensions: %lu", [gaps[@"count"] unsignedLongValue]);
    if (gaps[@"longest"] != nil)
        guest_printf(fd, ", longest %s", [gaps[@"longest"] UTF8String]);
    guest_printf(fd, "\n");
}

// --- Command ---

#define KEEPALIVE_USAGE \
    "usage: %s on [MODE] [--for MINUTES] | off | status [--json] | doctor | mode MODE [--while-busy]\n" \
    "       %s set persist|low-battery|thermal|location-accuracy|progress-notifications|job-max-hours VALUE\n" \
    "       %s job begin|end|progress|list ... | gaps [--json] [--clear] | last-exit\n" \
    "       %s wait-event [--after SEQUENCE] [--timeout SECONDS] [--json]\n" \
    "       %s memory [--json] | memory watch PID [SIGNAL] | memory unwatch PID\n" \
    "       %s schedule [refresh|processing MINUTES|off [--power]] | location-data [on|off]\n"

static int keepalive_usage(int fd, const char *name) {
    guest_printf(fd, KEEPALIVE_USAGE, name, name, name, name, name, name);
    return GUEST_EXIT_USAGE;
}

static void keepalive_help(int fd, const char *name) {
    guest_printf(fd, KEEPALIVE_USAGE, name, name, name, name, name, name);
    guest_printf(fd, "Keeps Termios running in the background. MODE is auto (default), location, audio,\n"
            "continued, both, off, or a comma-separated list. \"off\" still holds the app while a\n"
            "job is busy (termios busy); \"mode off\" holds nothing. See docs/BACKGROUND.md.\n");
}

static int signal_number(const char *text) {
    static const struct { const char *name; int number; } names[] = {
        {"HUP", 1}, {"INT", 2}, {"QUIT", 3}, {"USR1", 10}, {"USR2", 12}, {"TERM", 15}, {"CONT", 18}, {"WINCH", 28},
    };
    if (strncmp(text, "SIG", 3) == 0)
        text += 3;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (strcmp(text, names[i].name) == 0)
            return names[i].number;
    char *end = NULL;
    long number = strtol(text, &end, 10);
    return end != text && *end == '\0' && number >= 1 && number <= 31 ? (int) number : -1;
}

static bool parse_long(const char *text, long low, long high, long *value) {
    char *end = NULL;
    long result = strtol(text, &end, 10);
    if (end == text || *end != '\0' || result < low || result > high)
        return false;
    *value = result;
    return true;
}

static int caller_parent_pid(void) {
    lock(&pids_lock);
    int pid = current != NULL && current->parent != NULL ? current->parent->pid : 0;
    unlock(&pids_lock);
    return pid;
}

// True when pid is the caller's process, its parent shell's process (the
// shell that ran this command) or a descendant of either; *parent is pid's
// parent, recorded against pid reuse.
static bool caller_owns_pid(int pid, int *parent) {
    lock(&pids_lock);
    bool owned = false;
    struct task *task = pid_get_task(pid);
    if (task != NULL && current != NULL) {
        int caller = current->pid;
        int shell = current->parent != NULL ? current->parent->pid : -1;
        *parent = task->parent != NULL ? task->parent->pid : 0;
        for (struct task *t = task; t != NULL && !owned; t = t->parent)
            owned = t->pid == caller || t->pid == shell;
    }
    unlock(&pids_lock);
    return owned;
}

// --notify of a busy job: a notification like termios notify's, so under the
// same notify permission and its rate (5 at once, 30 per hour). A refusal is
// printed and drops only the notification: the job still begins or ends.
static bool job_notify_allowed(int stderr_fd, const char *name, const char *when) {
    return guest_policy_check(stderr_fd, name, GUEST_CAP_NOTIFY, "", when) == 0;
}

static int job_command(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    const char *action = argc >= 3 ? argv[2] : "list";
    if (strcmp(action, "begin") == 0) {
        int denied = guest_policy_check(stderr_fd, name, GUEST_CAP_BUSY, "", "mark work in progress");
        if (denied)
            return denied;
        int pid = -1;
        bool notify = false;
        __block long hours = -1;
        int i = 3;
        for (; i < argc; i++) {
            if (strcmp(argv[i], "--pid") == 0 && i + 1 < argc) {
                long value;
                if (!parse_long(argv[++i], 0, 1 << 30, &value))
                    return keepalive_usage(stderr_fd, name);
                pid = (int) value;
            } else if (strcmp(argv[i], "--notify") == 0) {
                notify = true;
            } else if (strcmp(argv[i], "--max-hours") == 0 && i + 1 < argc) {
                if (!parse_long(argv[++i], 0, 24 * 30, &hours))
                    return keepalive_usage(stderr_fd, name);
            } else if (strcmp(argv[i], "--") == 0) {
                i++;
                break;
            } else {
                break;
            }
        }
        NSMutableArray *words = [NSMutableArray array];
        for (; i < argc; i++)
            [words addObject:guest_string(argv[i])];
        if (notify && !job_notify_allowed(stderr_fd, name, "notify when a busy job ends")) {
            notify = false;
            guest_printf(stderr_fd, "%s: the job begins without a notification at its end\n", name);
        }
        if (hours < 0)
            keepalive_on_main(^{
                hours = job_max_hours;
            });
        long job = keepalive_busy_begin([words componentsJoinedByString:@" "], pid >= 0 ? pid : caller_parent_pid(),
                notify, hours * 3600.0);
        if (job == 0) {
            guest_printf(stderr_fd, "%s: too many busy jobs\n", name);
            return 1;
        }
        guest_printf(stdout_fd, "%ld\n", job);
        return 0;
    }
    if (strcmp(action, "end") == 0) {
        long job = 0, status = -1;
        bool notify = false;
        for (int i = 3; i < argc; i++) {
            if (strcmp(argv[i], "--status") == 0 && i + 1 < argc) {
                if (!parse_long(argv[++i], 0, 255, &status))
                    return keepalive_usage(stderr_fd, name);
            } else if (strcmp(argv[i], "--notify") == 0) {
                notify = true;
            } else if (!parse_long(argv[i], 1, LONG_MAX, &job)) {
                return keepalive_usage(stderr_fd, name);
            }
        }
        if (job == 0)
            job = newest_job();
        bool refused = false;
        if (job != 0 && notify && job_exists(job) && !job_notify_allowed(stderr_fd, name,
                "notify that a busy job ended")) {
            notify = false;
            refused = true;
        }
        if (job == 0 || !keepalive_busy_end(job, (int) status, notify)) {
            guest_printf(stderr_fd, "%s: no busy job%s%s\n", name, job != 0 ? " " : "",
                    job != 0 ? [NSString stringWithFormat:@"%ld", job].UTF8String : "");
            return 1;
        }
        if (refused)
            guest_printf(stderr_fd, "%s: job %ld ended without a notification\n", name, job);
        return 0;
    }
    if (strcmp(action, "progress") == 0) {
        long percent, job = 0;
        if (argc < 4 || !parse_long(argv[3], 0, 100, &percent) ||
                (argc >= 5 && !parse_long(argv[4], 1, LONG_MAX, &job)))
            return keepalive_usage(stderr_fd, name);
        if (job == 0)
            job = newest_job();
        __block bool found = false;
        keepalive_on_main(^{
            NSMutableDictionary *entry = jobs[@(job)];
            if (entry != nil) {
                entry[@"progress"] = @(percent);
                found = true;
                continued_update();
                if (progress_notifications)
                    notify_progress(entry, percent);
            }
        });
        if (!found) {
            guest_printf(stderr_fd, "%s: no busy job\n", name);
            return 1;
        }
        return 0;
    }
    if (strcmp(action, "list") == 0) {
        __block NSArray *list;
        keepalive_on_main(^{
            list = status_dictionary()[@"busy_jobs"];
        });
        bool json = argc >= 4 && strcmp(argv[3], "--json") == 0;
        for (NSDictionary *job in list) {
            if (json)
                guest_print_json(stdout_fd, job);
            else
                guest_printf(stdout_fd, "%ld\t%s\t%s\n", [job[@"id"] longValue],
                        duration_text([job[@"seconds"] doubleValue]).UTF8String, [job[@"label"] UTF8String]);
        }
        return 0;
    }
    return keepalive_usage(stderr_fd, name);
}

static int gaps_command(int argc, char **argv, int stdout_fd) {
    bool json = false, clear = false;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0)
            json = true;
        else if (strcmp(argv[i], "--clear") == 0)
            clear = true;
    }
    struct gap_detector gaps;
    if (!gap_monitor_snapshot(&gaps)) {
        guest_printf(stdout_fd, "the gap detector is not running\n");
        return 1;
    }
    struct gap_record recent[GAP_HISTORY];
    size_t count = gap_detector_recent(&gaps, recent, GAP_HISTORY);
    if (json) {
        NSMutableArray *list = [NSMutableArray array];
        for (size_t i = 0; i < count; i++)
            [list addObject:@{@"start": @(recent[i].wall_start), @"end": @(recent[i].wall_end),
                    @"seconds": @(recent[i].duration), @"asleep_seconds": @(recent[i].asleep)}];
        guest_print_json(stdout_fd, @{@"count": @(gaps.gaps), @"total_seconds": @(gaps.total),
                @"longest_seconds": @(gaps.longest.duration), @"recent": list,
                @"log": @"/run/termios/gaps.log"});
    } else {
        guest_printf(stdout_fd, "suspensions since launch: %llu, %s frozen in total\n", (unsigned long long) gaps.gaps,
                duration_text(gaps.total).UTF8String);
        for (size_t i = 0; i < count; i++) {
            char line[128];
            gap_format_record(&recent[i], line, sizeof(line));
            guest_printf(stdout_fd, "%s\n", line);
        }
    }
    if (clear)
        gap_monitor_clear();
    return 0;
}

static int memory_command(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    if (argc >= 3 && strcmp(argv[2], "watch") == 0) {
        long pid;
        int signal = 10;
        if (argc < 4 || !parse_long(argv[3], 1, 1 << 30, &pid) ||
                (argc >= 5 && (signal = signal_number(argv[4])) < 0))
            return keepalive_usage(stderr_fd, name);
        // Signals that stop or kill outright are not offered.
        if (signal == 9 || signal == 19) {
            guest_printf(stderr_fd, "%s: SIGKILL and SIGSTOP cannot be sent on memory pressure\n", name);
            return GUEST_EXIT_USAGE;
        }
        // Only the calling program's own process tree, never init.
        int parent = 0;
        if (pid == 1 || !caller_owns_pid((int) pid, &parent)) {
            guest_printf(stderr_fd, "%s: %ld is not this program or one of its children\n", name, pid);
            return 1;
        }
        if (!journal_memory_watch((int) pid, signal, parent)) {
            guest_printf(stderr_fd, "%s: too many processes watch memory\n", name);
            return 1;
        }
        return 0;
    }
    if (argc >= 3 && strcmp(argv[2], "unwatch") == 0) {
        long pid;
        if (argc < 4 || !parse_long(argv[3], 1, 1 << 30, &pid))
            return keepalive_usage(stderr_fd, name);
        journal_memory_watch((int) pid, 0, 0);
        return 0;
    }
    NSMutableDictionary *status = [journal_memory_status() mutableCopy];
    status[@"watchers"] = journal_memory_watchers();
    if (argc >= 3 && strcmp(argv[2], "--json") == 0) {
        guest_print_json(stdout_fd, status);
        return 0;
    }
    double mib = 1024.0 * 1024.0;
    guest_printf(stdout_fd, "footprint: %.0f MiB\n", [status[@"footprint"] doubleValue] / mib);
    guest_printf(stdout_fd, "available before the limit: %.0f MiB\n", [status[@"available"] doubleValue] / mib);
    if (status[@"limit"] != nil)
        guest_printf(stdout_fd, "limit: %.0f MiB of %.0f MiB on the device\n", [status[@"limit"] doubleValue] / mib,
                [status[@"physical_memory"] doubleValue] / mib);
    guest_printf(stdout_fd, "pressure: %s, %lu warnings\n", [status[@"level"] UTF8String],
            [status[@"warnings"] unsignedLongValue]);
    return 0;
}

static int schedule_command(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    if (argc >= 4) {
        int denied = guest_policy_check(stderr_fd, name, GUEST_CAP_KEEPALIVE, "", "schedule background launches");
        if (denied)
            return denied;
        bool refresh = strcmp(argv[2], "refresh") == 0;
        if (!refresh && strcmp(argv[2], "processing") != 0)
            return keepalive_usage(stderr_fd, name);
        long minutes = 0;
        if (strcmp(argv[3], "off") != 0 && !parse_long(argv[3], 15, 7 * 24 * 60, &minutes)) {
            guest_printf(stderr_fd, "%s: MINUTES is 15 to 10080, or off\n", name);
            return GUEST_EXIT_USAGE;
        }
        bool power = argc >= 5 && strcmp(argv[4], "--power") == 0;
        __block NSString *identifier;
        keepalive_on_main(^{
            if (refresh) {
                refresh_minutes = (int) minutes;
                identifier = refresh_identifier;
            } else {
                processing_minutes = (int) minutes;
                processing_power = power;
                identifier = processing_identifier;
            }
            save_settings();
            schedule_tasks();
        });
        if (identifier == nil && minutes > 0) {
            guest_printf(stderr_fd, "%s: no %s task identifier is registered (see BGTaskSchedulerPermittedIdentifiers)\n",
                    name, argv[2]);
            return 1;
        }
    }
    __block NSDictionary *schedule;
    keepalive_on_main(^{
        schedule = status_dictionary()[@"schedule"];
    });
    guest_print_json(stdout_fd, schedule);
    return 0;
}

static int set_command(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    if (argc != 4)
        return keepalive_usage(stderr_fd, name);
    const char *setting = argv[2], *value = argv[3];
    int denied = guest_policy_check(stderr_fd, name, GUEST_CAP_KEEPALIVE, "", "change keep-alive settings");
    if (denied)
        return denied;
    __block bool ok = true;
    if (strcmp(setting, "persist") == 0) {
        bool on = strcmp(value, "on") == 0;
        if (!on && strcmp(value, "off") != 0)
            return keepalive_usage(stderr_fd, name);
        if (!keepalive_guest_may_set_persist(on, guest_policy_allowed_always(GUEST_CAP_KEEPALIVE, ""))) {
            guest_printf(stderr_fd, "%s: persist on needs Background keep-alive set to Always in Settings > Permissions; "
                    "a permission for this session cannot make keep-alive come back at every launch\n", name);
            return GUEST_EXIT_DENIED;
        }
        keepalive_on_main(^{
            policy.settings.persist = on;
        });
    } else if (strcmp(setting, "low-battery") == 0) {
        long percent;
        if (!parse_long(value, 0, 90, &percent)) {
            guest_printf(stderr_fd, "%s: low-battery is a percentage from 0 (never) to 90\n", name);
            return GUEST_EXIT_USAGE;
        }
        keepalive_on_main(^{
            policy.settings.low_battery_percent = (int) percent;
        });
    } else if (strcmp(setting, "thermal") == 0) {
        int limit;
        if (!keepalive_parse_thermal(value, &limit)) {
            guest_printf(stderr_fd, "%s: thermal is serious, critical or never\n", name);
            return GUEST_EXIT_USAGE;
        }
        keepalive_on_main(^{
            policy.settings.thermal_limit = limit;
        });
    } else if (strcmp(setting, "job-max-hours") == 0) {
        long hours;
        if (!parse_long(value, 0, 24 * 30, &hours)) {
            guest_printf(stderr_fd, "%s: job-max-hours is a number of hours (0: no limit)\n", name);
            return GUEST_EXIT_USAGE;
        }
        keepalive_on_main(^{
            job_max_hours = (int) hours;
        });
    } else if (strcmp(setting, "progress-notifications") == 0) {
        bool on = strcmp(value, "on") == 0;
        if (!on && strcmp(value, "off") != 0)
            return keepalive_usage(stderr_fd, name);
        keepalive_on_main(^{
            progress_notifications = on;
        });
    } else if (strcmp(setting, "location-accuracy") == 0) {
        bool reduced = strcmp(value, "reduced") == 0;
        if (!reduced && strcmp(value, "100m") != 0) {
            guest_printf(stderr_fd, "%s: location-accuracy is reduced (3 km) or 100m\n", name);
            return GUEST_EXIT_USAGE;
        }
        keepalive_on_main(^{
            reduced_accuracy = reduced;
            location_keepalive_set_reduced_accuracy(reduced);
        });
    } else {
        ok = false;
    }
    if (!ok)
        return keepalive_usage(stderr_fd, name);
    keepalive_on_main(^{
        save_settings();
        evaluate();
    });
    guest_printf(stdout_fd, "%s: %s\n", setting, value);
    return 0;
}

// on, off and mode: change the settings, apply them and report what runs.
static int switch_command(int stdout_fd, int stderr_fd, const char *name, int on, const char *mode,
        bool while_busy, double minutes) {
    unsigned mechanisms = 0;
    bool automatic = false;
    if (mode != NULL && !keepalive_parse_mode(mode, &mechanisms, &automatic)) {
        guest_printf(stderr_fd, "%s: unknown mode %s (auto, location, audio, continued, both, off or a list)\n",
                name, mode);
        return GUEST_EXIT_USAGE;
    }
    int denied = on != 0 ? guest_policy_check(stderr_fd, name, GUEST_CAP_KEEPALIVE, "", mode != NULL ? mode : "on") : 0;
    if (denied)
        return denied;
    if (on != 0 && keepalive_disabled()) {
        guest_printf(stderr_fd, "%s: keep-alive is turned off by Termios (safe mode)\n", name);
        return 1;
    }
    __block NSDictionary *status;
    __block bool location_failed = false, audio_failed = false;
    keepalive_on_main(^{
        struct keepalive_settings *s = &policy.settings;
        if (on != 0)
            on_until = minutes > 0 ? [NSDate dateWithTimeIntervalSinceNow:minutes * 60] : nil;
        else
            on_until = nil;
        if (mode != NULL) {
            s->mechanisms = mechanisms;
            s->automatic = automatic;
            s->always = mechanisms != 0 && !while_busy;
        }
        if (on == 1) {
            if (s->mechanisms == 0) {
                s->mechanisms = KEEPALIVE_ALL;
                s->automatic = true;
            }
            s->always = true;
        } else if (on == 0) {
            s->always = false;
        }
        save_settings();
        evaluate();
        status = status_dictionary();
        struct location_keepalive_state location;
        location_keepalive_get(&location);
        location_failed = (decision.hold & KEEPALIVE_LOCATION) &&
                (location.authorization == kCLAuthorizationStatusDenied ||
                location.authorization == kCLAuthorizationStatusRestricted);
        audio_failed = (decision.hold & KEEPALIVE_AUDIO) && !KeepAliveAudio.shared.running;
    });
    print_status(stdout_fd, status);
    int result = 0;
    if ([status[@"authorizations"][@"location"] isEqual:@"not determined"] &&
            [status[@"held"] containsObject:@"location"])
        guest_printf(stdout_fd, "location: waiting for permission; answer the prompt in Termios\n");
    if (location_failed) {
        guest_printf(stderr_fd, "%s: location permission is %s; allow location for Termios in Settings, or use "
                "mode audio\n", name, [status[@"authorizations"][@"location"] UTF8String]);
        result = 1;
    }
    if (audio_failed) {
        guest_printf(stderr_fd, "%s: audio: %s\n", name, [status[@"mechanisms"][@"audio"][@"state"] UTF8String]);
        result = 1;
    }
    return result;
}

// Explains, in plain words, why the app is or is not protected now.
static int doctor_command(int stdout_fd) {
    __block NSDictionary *status;
    keepalive_on_main(^{
        status = status_dictionary();
    });
    NSDictionary *mechanisms = status[@"mechanisms"];
    NSDictionary *location = mechanisms[@"location"], *audio = mechanisms[@"audio"];
    NSDictionary *continued = mechanisms[@"continued"];
    NSString *location_permission = status[@"authorizations"][@"location"];
    // Counts only when updates are arriving or the background session holds:
    // starting updates from the background with when-in-use permission does
    // nothing.
    id location_age = location[@"last_update_age"];
    bool location_ok = [location[@"held"] boolValue] && [location[@"updating"] boolValue] &&
            ([location_permission isEqual:@"always"] || [location_permission isEqual:@"when in use"]) &&
            ([location[@"session"] isEqual:@"held"] ||
            (location_age != NSNull.null && [location_age doubleValue] < 120));
    bool audio_ok = [audio[@"held"] boolValue] && [audio[@"running"] boolValue];
    bool continued_ok = [continued[@"state"] isEqual:@"running"];
    bool protected_now = location_ok || audio_ok || continued_ok;
    NSMutableArray<NSString *> *working = [NSMutableArray array];
    if (audio_ok)
        [working addObject:@"the silent audio session"];
    if (location_ok)
        [working addObject:@"location updates"];
    if (continued_ok)
        [working addObject:@"the continued-processing task"];
    // On screen nothing is held yet; what counts is what happens on leaving.
    bool when_leaving = !protected_now && [status[@"reason"] isEqual:@(keepalive_reason_name(KEEPALIVE_RELEASED))] &&
            [status[@"keeps_programs"] boolValue] && programs_can_hold();
    if (when_leaving)
        guest_printf(stdout_fd, "Protected: yes, while a program runs in a session. Termios then keeps running in the "
                "background; with only shells at their prompts, iOS suspends it.\n");
    else if (protected_now)
        guest_printf(stdout_fd, "Protected: yes. Termios keeps running in the background through %s.\n",
                [working componentsJoinedByString:@" and "].UTF8String);
    else
        guest_printf(stdout_fd, "Protected: no. iOS suspends Termios a few seconds after it leaves the screen, and "
                "every program pauses until it is opened again.\n");

    NSMutableArray<NSString *> *notes = [NSMutableArray array];
    NSString *reason = status[@"reason"];
    NSUInteger jobs_count = [status[@"busy_jobs"] count];
    if ([reason isEqual:@(keepalive_reason_name(KEEPALIVE_DISABLED))])
        [notes addObject:@"Termios has turned the keep-alive off (safe mode). Fix: turn safe mode off in Termios."];
    else if ([reason isEqual:@(keepalive_reason_name(KEEPALIVE_MODE_OFF))])
        [notes addObject:@"The mode is off, so nothing is ever held, not even for busy jobs. Fix: termios keepalive on"];
    else if (when_leaving)
        [notes addObject:@"Settings, Terminal, Keep Programs Running turns this off. To hold Termios with no program "
                "running too: termios keepalive on"];
    else if ([reason isEqual:@(keepalive_reason_name(KEEPALIVE_RELEASED))])
        [notes addObject:@"Keep-alive is off and no job is busy. Fix: termios keepalive on, or run long work as "
                "termios-busy run -- COMMAND, which holds the app only while COMMAND runs."];
    else if ([reason isEqual:@(keepalive_reason_name(KEEPALIVE_LOW_BATTERY))])
        [notes addObject:[NSString stringWithFormat:@"Released because the battery is at or below %@ percent and "
                "not charging. It resumes when charging or 5 points higher. Fix: plug in, or lower the limit "
                "with termios keepalive set low-battery 10 (0 turns the limit off).", status[@"low_battery_percent"]]];
    else if ([reason isEqual:@(keepalive_reason_name(KEEPALIVE_THERMAL))])
        [notes addObject:[NSString stringWithFormat:@"Released because the phone is hot (thermal state %@). It "
                "resumes when the phone cools. termios keepalive set thermal critical holds longer.",
                status[@"thermal_state"]]];
    else if ([reason isEqual:@(keepalive_reason_name(KEEPALIVE_UNAVAILABLE))])
        [notes addObject:@"No chosen mechanism can run now: continued processing alone holds only busy jobs. Fix: "
                "termios-keepalive mode auto"];

    if ([location[@"held"] boolValue]) {
        if ([location_permission isEqual:@"denied"] || [location_permission isEqual:@"restricted"])
            [notes addObject:[NSString stringWithFormat:@"Location is chosen but its permission is %@. Fix: allow "
                    "location for Termios in Settings, Privacy & Security, Location Services, or use "
                    "termios-keepalive mode audio.", location_permission]];
        else if ([location_permission isEqual:@"not determined"])
            [notes addObject:@"Location permission has not been answered. Fix: open Termios and answer the prompt."];
        if ([location[@"session"] hasPrefix:@"waiting"])
            [notes addObject:@"The background location session starts the next time Termios is on screen."];
        id age = location[@"last_update_age"];
        if (age != NSNull.null && [age doubleValue] > 300)
            [notes addObject:[NSString stringWithFormat:@"No location update for %@. If the gap log shows "
                    "suspensions, try termios keepalive set location-accuracy 100m.",
                    duration_text([age doubleValue])]];
    } else if ([status[@"mode"] isEqual:@"auto"] && ![location_permission isEqual:@"always"] &&
            ![location_permission isEqual:@"when in use"]) {
        [notes addObject:@"Mode auto uses audio alone because location permission was not given. A phone call "
                "interrupts audio; termios keepalive mode location adds location (and asks for permission)."];
    }
    if ([audio[@"held"] boolValue] && ![audio[@"running"] boolValue])
        [notes addObject:[NSString stringWithFormat:@"The audio session is not playing: %@. It restarts when the "
                "interruption ends and when Termios returns to the screen.", audio[@"state"]]];
    if ([audio[@"interruptions"] unsignedIntegerValue] > 0)
        [notes addObject:[NSString stringWithFormat:@"Audio was interrupted %@ times since launch (calls, alarms, "
                "Siri) and restarted %@ times.", audio[@"interruptions"], audio[@"restarts"]]];
    if (([status[@"mode"] isEqual:@"auto"] || [status[@"mode"] containsString:@"continued"]) &&
            ![continued[@"available"] boolValue])
        [notes addObject:@"Continued processing is unavailable: it needs iOS 26 and an installer that keeps the "
                "task identifiers in step with the bundle identifier (SideStore does, AltStore does not)."];
    if ([location[@"readers"] intValue] > 0)
        [notes addObject:[NSString stringWithFormat:@"%@ program(s) read /dev/location. That never keeps Termios "
                "running in the background by itself; termios keepalive location-data off withdraws it.",
                location[@"readers"]]];
    if ([status[@"low_power_mode"] boolValue])
        [notes addObject:@"Low Power Mode is on; iOS may cut background work shorter."];
    if (jobs_count > 0)
        [notes addObject:[NSString stringWithFormat:@"%lu busy job%s.", (unsigned long) jobs_count,
                jobs_count == 1 ? "" : "s"]];
    NSString *notifications = status[@"authorizations"][@"notifications"];
    if (![notifications isEqual:@"authorized"] && ![notifications isEqual:@"provisional"])
        [notes addObject:[NSString stringWithFormat:@"Notifications are %@, so finished jobs and questions cannot "
                "reach the lock screen. Fix: run termios notify once and allow them, or enable them in Settings.",
                notifications]];
    NSDictionary *schedule = status[@"schedule"];
    if (([schedule[@"refresh_minutes"] intValue] > 0 || [schedule[@"processing_minutes"] intValue] > 0) &&
            ![status[@"authorizations"][@"background_refresh"] isEqual:@"available"])
        [notes addObject:@"Scheduled launches are set but Background App Refresh is off for Termios, so they never "
                "happen. Fix: Settings, General, Background App Refresh."];
    NSDictionary *gaps = status[@"suspensions"];
    if (gaps[@"last"] != nil)
        [notes addObject:[NSString stringWithFormat:@"Last suspension: %@ (%@ since launch; "
                "termios-keepalive gaps lists them).", gaps[@"last"], gaps[@"count"]]];
    else
        [notes addObject:@"No suspension recorded since Termios started."];
    for (NSString *note in notes)
        guest_printf(stdout_fd, "- %s\n", note.UTF8String);
    return protected_now || when_leaving ? 0 : 1;
}

// Location data for guest programs (/dev/location) is a capability of its
// own, off by default: keeping the app alive with location must not hand
// coordinates to every program. Turning it on needs a tap in Termios.
static int location_data_command(const char *action, int stdout_fd, int stderr_fd, const char *name) {
    if (strcmp(action, "status") == 0) {
        guest_printf(stdout_fd, "location data for programs: %s\n", location_data_allowed() ? "on" : "off");
        return 0;
    }
    if (strcmp(action, "off") == 0) {
        location_data_allow(false);
        location_data_revoke(); // programs that have it open lose it too
        guest_printf(stdout_fd, "location data for programs: off\n");
        return 0;
    }
    if (strcmp(action, "on") != 0)
        return keepalive_usage(stderr_fd, name);
    if (keepalive_disabled()) {
        guest_printf(stderr_fd, "%s: location data is turned off by Termios (safe mode)\n", name);
        return 1;
    }
    // The permission broker decides, with its own prompt.
    if (location_data_permission != NULL) {
        int denied = guest_policy_check(stderr_fd, name, GUEST_CAP_LOCATION, "", "location data for programs");
        if (denied != 0)
            return denied;
        bool on = location_data_allowed();
        guest_printf(stdout_fd, "location data for programs: %s\n", on ? "on" : "off");
        // Allow Once was for this request, and nothing of it is left.
        if (!on)
            guest_printf(stderr_fd, "%s: allowed once, which does not turn location data on: each program that opens "
                    "/dev/location asks\n", name);
        return on ? 0 : 1;
    }
    int status = guest_run_ui(120, stderr_fd, name, ^UIViewController *(UIViewController *presenter,
            void (^finish)(int)) {
        UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Share your location with programs?"
                message:@"Until Termios quits, any program running in it can read your location from /dev/location."
                preferredStyle:UIAlertControllerStyleAlert];
        [alert addAction:[UIAlertAction actionWithTitle:@"Don't Allow" style:UIAlertActionStyleCancel
                handler:^(UIAlertAction *action) {
            finish(1);
        }]];
        [alert addAction:[UIAlertAction actionWithTitle:@"Allow" style:UIAlertActionStyleDefault
                handler:^(UIAlertAction *action) {
            location_data_allow(true);
            finish(0);
        }]];
        [presenter presentViewController:alert animated:YES completion:nil];
        return alert;
    }, NULL);
    guest_printf(stdout_fd, "location data for programs: %s\n", location_data_allowed() ? "on" : "off");
    return status;
}

static int keepalive_run(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        keepalive_help(stdout_fd, name);
        return 0;
    }
    const char *action = argc >= 2 ? argv[1] : "status";
    @autoreleasepool {
        if (strcmp(action, "on") == 0) {
            const char *mode = NULL;
            long minutes = 0;
            for (int i = 2; i < argc; i++) {
                if (strcmp(argv[i], "--for") == 0 && i + 1 < argc) {
                    if (!parse_long(argv[++i], 1, 7 * 24 * 60, &minutes))
                        return keepalive_usage(stderr_fd, name);
                } else if (mode == NULL) {
                    mode = argv[i];
                } else {
                    return keepalive_usage(stderr_fd, name);
                }
            }
            return switch_command(stdout_fd, stderr_fd, name, 1, mode, false, minutes);
        }
        if (strcmp(action, "off") == 0 && argc == 2)
            return switch_command(stdout_fd, stderr_fd, name, 0, NULL, false, 0);
        if (strcmp(action, "mode") == 0 && (argc == 3 || (argc == 4 && strcmp(argv[3], "--while-busy") == 0)))
            return switch_command(stdout_fd, stderr_fd, name, -1, argv[2], argc == 4, 0);
        if (strcmp(action, "doctor") == 0 && argc == 2)
            return doctor_command(stdout_fd);
        if (strcmp(action, "location-data") == 0 && argc <= 3)
            return location_data_command(argc == 3 ? argv[2] : "status", stdout_fd, stderr_fd, name);
        if (strcmp(action, "status") == 0) {
            __block NSDictionary *status;
            keepalive_on_main(^{
                status = status_dictionary();
            });
            if (argc >= 3 && strcmp(argv[2], "--json") == 0)
                guest_print_json(stdout_fd, status);
            else
                print_status(stdout_fd, status);
            return 0;
        }
        if (strcmp(action, "set") == 0)
            return set_command(argc, argv, stdout_fd, stderr_fd, name);
        if (strcmp(action, "job") == 0)
            return job_command(argc, argv, stdout_fd, stderr_fd, name);
        if (strcmp(action, "gaps") == 0)
            return gaps_command(argc, argv, stdout_fd);
        if (strcmp(action, "memory") == 0)
            return memory_command(argc, argv, stdout_fd, stderr_fd, name);
        if (strcmp(action, "schedule") == 0)
            return schedule_command(argc, argv, stdout_fd, stderr_fd, name);
        if (strcmp(action, "last-exit") == 0) {
            __block NSDictionary *last;
            keepalive_on_main(^{
                last = journal_last_exit();
            });
            guest_print_json(stdout_fd, last);
            return 0;
        }
        if (strcmp(action, "wait-event") == 0) {
            double seconds = 0;
            bool json = false;
            long after = -1;
            for (int i = 2; i < argc; i++) {
                if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
                    if (!guest_parse_seconds(argv[++i], &seconds))
                        return keepalive_usage(stderr_fd, name);
                } else if (strcmp(argv[i], "--after") == 0 && i + 1 < argc) {
                    if (!parse_long(argv[++i], 0, LONG_MAX, &after))
                        return keepalive_usage(stderr_fd, name);
                } else if (strcmp(argv[i], "--json") == 0) {
                    json = true;
                } else {
                    return keepalive_usage(stderr_fd, name);
                }
            }
            // Without --after, only events from now on. A sequence from an
            // earlier run of the app (another launch id) should not be passed.
            NSDictionary *event;
            if (!journal_wait_event(after >= 0 ? (unsigned long) after : journal_event_sequence(), seconds, &event,
                    guest_cancelled))
                return guest_cancelled() ? 1 : GUEST_EXIT_TIMEOUT;
            if (json)
                guest_print_json(stdout_fd, event);
            else
                guest_printf(stdout_fd, "%s\n", journal_event_line(event).UTF8String);
            return 0;
        }
    }
    return keepalive_usage(stderr_fd, name);
}

int keepalive_command_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    return keepalive_run(argc, argv, stdin_fd, stdout_fd, stderr_fd);
}

// --- Registration ---

struct keepalive_command {
    const char *name;
    native_handler_func handler;
};

static const struct keepalive_command keepalive_commands[] = {
    {"termios-keepalive", keepalive_run},
    {"termios-notify", notify_command_main},
};

static int command_entry(void *context, const char *guest_file, int argc, char **argv, int stdin_fd, int stdout_fd,
        int stderr_fd) {
    (void) guest_file;
    const struct keepalive_command *command = context;
    // termios-NAME says "termios NAME" in its messages, like the subcommand.
    char name[64];
    char *saved = argv[0];
    snprintf(name, sizeof(name), "termios %s", command->name + strlen("termios-"));
    argv[0] = name;
    int status = guest_policy_command_gate(command->name, argc, argv, stderr_fd);
    if (status == 0)
        status = guest_policy_command_done(command->name,
                guest_run_cancellable(command->handler, argc, argv, stdin_fd, stdout_fd, stderr_fd));
    argv[0] = saved;
    return status;
}

static const char busy_script[] =
    "#!/bin/sh\n"
    "# termios-busy: installed by Termios; replaced at each launch while this line is here.\n"
    "# Marks work in progress, so Termios stays running in the background until it ends.\n"
    "case \"$1\" in\n"
    "run)\n"
    "    shift\n"
    "    label=\n"
    "    notify=--notify\n"
    "    while [ $# -gt 0 ]; do\n"
    "        case \"$1\" in\n"
    "            -l|--label) label=$2; shift 2 ;;\n"
    "            --no-notify) notify=; shift ;;\n"
    "            --) shift; break ;;\n"
    "            *) break ;;\n"
    "        esac\n"
    "    done\n"
    "    if [ $# -eq 0 ]; then\n"
    "        echo 'usage: termios busy run [--label LABEL] [--no-notify] -- COMMAND [ARGUMENT...]' >&2\n"
    "        exit 2\n"
    "    fi\n"
    "    [ -n \"$label\" ] || label=$*\n"
    "    job=$(termios keepalive job begin --pid $$ $notify -- \"$label\") || exit $?\n"
    "    # A signal to this shell ends the job record and is raised again, so the\n"
    "    # caller sees the signal itself and not an exit status.\n"
    "    termios_busy_stop() {\n"
    "        trap - INT TERM HUP\n"
    "        termios keepalive job end \"$job\" --status \"$2\" $notify >/dev/null 2>&1\n"
    "        kill -s \"$1\" $$\n"
    "        exit \"$2\"\n"
    "    }\n"
    "    trap 'termios_busy_stop INT 130' INT\n"
    "    trap 'termios_busy_stop TERM 143' TERM\n"
    "    trap 'termios_busy_stop HUP 129' HUP\n"
    "    \"$@\"\n"
    "    # Above 128 this is a signal that ended COMMAND or a status COMMAND chose:\n"
    "    # a shell cannot tell them apart, so it is passed on unchanged.\n"
    "    status=$?\n"
    "    trap - INT TERM HUP\n"
    "    termios keepalive job end \"$job\" --status \"$status\" $notify >/dev/null 2>&1\n"
    "    exit \"$status\"\n"
    "    ;;\n"
    "begin)\n"
    "    shift\n"
    "    exec termios keepalive job begin --pid \"$PPID\" -- \"$*\"\n"
    "    ;;\n"
    "end|progress|list)\n"
    "    exec termios keepalive job \"$@\"\n"
    "    ;;\n"
    "*)\n"
    "    echo 'usage: termios busy begin [LABEL] | end [ID] [--status N] [--notify] | progress PERCENT [ID] | list' >&2\n"
    "    echo '       termios busy run [--label LABEL] [--no-notify] -- COMMAND [ARGUMENT...]' >&2\n"
    "    [ \"$1\" = -h ] || [ \"$1\" = --help ]\n"
    "    exit $(( $? == 0 ? 0 : 2 ))\n"
    "    ;;\n"
    "esac\n";

static const char wake_lock_script[] =
    "#!/bin/sh\n"
    "# termios-wake-lock: installed by Termios; replaced at each launch while this line is here.\n"
    "# Like Termux's command: keeps Termios running until termios wake-unlock.\n"
    "exec termios keepalive on \"$@\"\n";

static const char wake_unlock_script[] =
    "#!/bin/sh\n"
    "# termios-wake-unlock: installed by Termios; replaced at each launch while this line is here.\n"
    "exec termios keepalive off \"$@\"\n";

// Writes /usr/local/bin/NAME unless a file there was not written by the app
// (its second line differs), so a user's own script is never replaced. Runs
// during boot on the main thread, so it never opens anything but a small
// regular file: a FIFO, a device, a link or a large file at NAME is left
// alone (the guest's own choice) and nothing is installed.
static void install_script(const char *name, const char *script) {
    char path[256];
    snprintf(path, sizeof(path), "/usr/local/bin/%s", name);
    const char *marker = strchr(script, '\n') + 1;
    size_t marker_length = (size_t) (strchr(marker, '\n') - marker);
    struct statbuf st;
    bool exists = generic_statat(AT_PWD, path, &st, false) == 0;
    if (exists) {
        if ((st.mode & S_IFMT) != S_IFREG || st.size >= 4096)
            return;
        struct fd *fd = generic_open(path, O_RDONLY_ | O_NONBLOCK_ | O_NOFOLLOW_, 0);
        if (IS_ERR(fd))
            return;
        char existing[4096];
        ssize_t n = fd->ops->read != NULL ? fd->ops->read(fd, existing, sizeof(existing) - 1) : -1;
        fd_close(fd);
        if (n < 0)
            return;
        existing[n] = '\0';
        if (strcmp(existing, script) == 0)
            return;
        const char *line = strchr(existing, '\n');
        if (line == NULL || strncmp(line + 1, marker, marker_length) != 0)
            return;
        // Ours, out of date: replace it with a new file rather than writing
        // through whatever the name points at.
        if (generic_unlinkat(AT_PWD, path) < 0)
            return;
    }
    generic_mkdirat(AT_PWD, "/usr", 0755);
    generic_mkdirat(AT_PWD, "/usr/local", 0755);
    generic_mkdirat(AT_PWD, "/usr/local/bin", 0755);
    struct fd *fd = generic_open(path, O_WRONLY_ | O_CREAT_ | O_EXCL_ | O_NOFOLLOW_ | O_NONBLOCK_, 0755);
    if (IS_ERR(fd)) {
        NSLog(@"keep-alive: cannot write %s: %ld", path, (long) PTR_ERR(fd));
        return;
    }
    if (fd->ops->write != NULL)
        fd->ops->write(fd, script, strlen(script));
    fd_close(fd);
    generic_setattrat(AT_PWD, path, (struct attr) {.type = attr_mode, .mode = 0755}, false);
}

void keepalive_boot(void) {
    booted = true;
    grace_task = UIBackgroundTaskInvalid;
    jobs = [NSMutableDictionary dictionary];
    load_settings();
    journal_start();
    journal_install_exports();
    journal_start_gap_monitor();
    // Registered before guest_commands_init, so these replace the older
    // handlers of the same names: the registry refuses a second registration.
    // Arguments arrive as the guest wrote them: a message such as "/tmp is
    // full" is text, not a path.
    for (size_t i = 0; i < sizeof(keepalive_commands) / sizeof(keepalive_commands[0]); i++) {
        const struct keepalive_command *command = &keepalive_commands[i];
        if (native_offload_add_context_handler(command->name, command_entry, (void *) command,
                NATIVE_HANDLER_EXACT_OUTPUT | NATIVE_HANDLER_LOCAL_BIN | NATIVE_HANDLER_GUEST_ARGS) != 0) {
            NSLog(@"keep-alive: cannot register %s", command->name);
            continue;
        }
        native_command_install_stub(command->name);
    }
    install_script("termios-busy", busy_script);
    install_script("termios-wake-lock", wake_lock_script);
    install_script("termios-wake-unlock", wake_unlock_script);
}

#endif
