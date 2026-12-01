// Background keep-alive coordinator and the termios-keepalive command (see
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
#include <unistd.h>
#import "KeepAlive.h"
#import "KeepAliveInternal.h"
#import "GuestCommandsSupport.h"
#import "NativeProgram.h"
#include "GapDetector.h"
#include "KeepAlivePolicy.h"
#include "LocationKeepAlive.h"
#include "kernel/calls.h"
#include "kernel/fs.h"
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

static NSString *const DefaultsPrefix = @"TermiOSKeepAlive.";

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
        .location_authorized = location_authorized(location.authorization),
        .location_undetermined = location.authorization == kCLAuthorizationStatusNotDetermined,
        .continued_available = continued_available(),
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
        [task updateTitle:@"TermiOS" subtitle:jobs_subtitle()];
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

static void continued_start(void) {
#if HAVE_CONTINUED_PROCESSING
    if (@available(iOS 26.0, *)) {
        if (continued_task != nil || [continued_state isEqualToString:@"starting"])
            return;
        if (!app_in_foreground()) {
            continued_state = @"needs a job started with TermiOS in the foreground";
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
            continued_task = continued;
            continued_state = @"running";
            journal_event(@"continued-start", identifier);
            task.expirationHandler = ^{
                // The system ended it, or the user tapped stop in its Live Activity.
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (continued_task == continued)
                        continued_task = nil;
                    continued_state = @"ended by the system or the user";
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
                initWithIdentifier:identifier title:@"TermiOS" subtitle:jobs_subtitle()];
        request.strategy = BGContinuedProcessingTaskRequestSubmissionStrategyFail;
        NSError *error = nil;
        continued_identifier = identifier;
        continued_state = @"starting";
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            if ([continued_state isEqualToString:@"starting"] && [continued_identifier isEqualToString:identifier])
                continued_state = @"no response from the system";
        });
        if (![scheduler submitTaskRequest:request error:&error]) {
            continued_state = [NSString stringWithFormat:@"refused: %@ (%ld)", error.localizedDescription,
                    (long) error.code];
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
    journal_write_json(@"keepalive.json", status);
}

// Main thread.
static void evaluate(void) {
    struct keepalive_conditions conditions = current_conditions();
    unsigned before = decision.hold;
    keepalive_policy_update(&policy, &conditions, &decision);
    unsigned hold = decision.hold;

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

long keepalive_busy_begin(NSString *label, int pid) {
    __block long identifier = 0;
    keepalive_on_main(^{
        if (jobs.count >= MAX_JOBS)
            return;
        identifier = next_job++;
        jobs[@(identifier)] = [@{
            @"id": @(identifier),
            @"label": label ?: @"",
            @"pid": @(pid),
            @"start": @(NSDate.date.timeIntervalSince1970),
            @"progress": @(-1),
        } mutableCopy];
        journal_event(@"busy-begin", [NSString stringWithFormat:@"%ld %@", identifier, label ?: @""]);
        evaluate();
    });
    return identifier;
}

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
        if (notify)
            guest_notify_post([NSString stringWithFormat:@"termios-busy-%ld", identifier],
                    [label stringByAppendingString:outcome],
                    [NSString stringWithFormat:@"%@ after %@", result, duration_text(seconds)], false);
        evaluate();
    });
    return found;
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

// Ends jobs whose guest process has exited without saying so.
static void watch_jobs(void) {
    NSMutableDictionary<NSNumber *, NSNumber *> *watched = [NSMutableDictionary dictionary];
    for (NSDictionary *job in jobs.allValues)
        if ([job[@"pid"] intValue] > 0)
            watched[job[@"id"]] = job[@"pid"];
    if (watched.count == 0)
        return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        NSMutableArray<NSNumber *> *dead = [NSMutableArray array];
        lock(&pids_lock);
        for (NSNumber *identifier in watched) {
            struct task *task = pid_get_task(watched[identifier].intValue);
            if (task == NULL || task->zombie || task->exiting)
                [dead addObject:identifier];
        }
        unlock(&pids_lock);
        for (NSNumber *identifier in dead)
            keepalive_busy_end(identifier.longValue, -1, true);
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
    UIBackgroundTaskIdentifier flush = [application beginBackgroundTaskWithName:@"TermiOS flush"
            expirationHandler:nil];
    journal_set(@"state", @"background");
    journal_event(@"background", gap_context());
    evaluate();
    // Busy jobs with nothing keeping the app alive: take the short grace
    // period iOS gives, and say before it ends that the jobs will pause.
    if (jobs.count > 0 && !something_running() && grace_task == UIBackgroundTaskInvalid) {
        unsigned long count = jobs.count;
        background_task_state = @"grace";
        grace_task = [application beginBackgroundTaskWithName:@"TermiOS busy jobs" expirationHandler:^{
            guest_notify_post(@"termios-suspending", @"TermiOS is being suspended",
                    [NSString stringWithFormat:@"%lu busy job%s will pause until TermiOS is opened again. "
                    "termios-keepalive on keeps it running.", count, count == 1 ? "" : "s"], false);
            journal_event(@"suspending", [NSString stringWithFormat:@"%lu busy jobs", count]);
            background_task_state = @"none";
            end_grace();
        }];
    }
    if (flush != UIBackgroundTaskInvalid)
        [application endBackgroundTask:flush];
}

static void will_enter_foreground(void) {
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

static void register_scheduled_tasks(void) {
    BGTaskScheduler *scheduler = BGTaskScheduler.sharedScheduler;
    NSString *refresh = exact_identifier("refresh");
    NSString *processing = exact_identifier("processing");
    if (refresh != nil && [scheduler registerForTaskWithIdentifier:refresh usingQueue:dispatch_get_main_queue()
            launchHandler:^(BGTask *task) {
        run_scheduled_task(task, @"refresh");
    }])
        refresh_identifier = refresh;
    if (processing != nil && [scheduler registerForTaskWithIdentifier:processing
            usingQueue:dispatch_get_main_queue() launchHandler:^(BGTask *task) {
        run_scheduled_task(task, @"processing");
    }])
        processing_identifier = processing;
}

void keepalive_did_finish_launching(NSDictionary *launchOptions) {
    // Nothing to coordinate in recovery mode or when the boot failed early.
    if (!booted)
        return;
    guest_notify_launch();
    register_scheduled_tasks();
    journal_start_metrickit();
    journal_start_memory_monitor();
    NSMutableArray *reasons = [NSMutableArray array];
    if (launchOptions[UIApplicationLaunchOptionsLocationKey] != nil)
        [reasons addObject:@"location"];
    if (reasons.count > 0)
        journal_set(@"launched_for", [reasons componentsJoinedByString:@","]);
    journal_set(@"state", app_in_foreground() ? @"foreground" : @"background");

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
    [center addObserverForName:UIApplicationDidBecomeActiveNotification object:nil queue:nil
            usingBlock:^(NSNotification *note) {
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
            return @"waiting for TermiOS in the foreground";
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
        @"persist": @(policy.settings.persist),
        @"low_battery_percent": @(policy.settings.low_battery_percent),
        @"thermal_limit": @(keepalive_thermal_name(policy.settings.thermal_limit)),
        @"held": mechanism_list(decision.hold),
        @"reason": @(keepalive_reason_name(decision.reason)),
        @"busy_jobs": job_list,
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

static void print_status(int fd, NSDictionary *status) {
    NSDictionary *location = status[@"mechanisms"][@"location"];
    NSDictionary *audio = status[@"mechanisms"][@"audio"];
    NSDictionary *continued = status[@"mechanisms"][@"continued"];
    NSArray *held = status[@"held"];
    dprintf(fd, "keep-alive: %s (mode %s)\n", [status[@"on"] boolValue] ? "on" : "off", [status[@"mode"] UTF8String]);
    dprintf(fd, "holding: %s\n", held.count > 0 ? [held componentsJoinedByString:@", "].UTF8String :
            [status[@"reason"] UTF8String]);
    dprintf(fd, "location permission: %s\n", [status[@"authorizations"][@"location"] UTF8String]);
    dprintf(fd, "background activity session: %s\n", [location[@"session"] UTF8String]);
    id age = location[@"last_update_age"];
    if (age != NSNull.null)
        dprintf(fd, "latest location update: %.0f s ago\n", [age doubleValue]);
    else
        dprintf(fd, "latest location update: none\n");
    dprintf(fd, "audio: %s\n", [audio[@"state"] UTF8String]);
    if ([continued[@"available"] boolValue] || [continued[@"held"] boolValue])
        dprintf(fd, "continued processing: %s\n", [continued[@"state"] UTF8String]);
    NSArray *job_list = status[@"busy_jobs"];
    dprintf(fd, "busy jobs: %lu\n", (unsigned long) job_list.count);
    for (NSDictionary *job in job_list)
        dprintf(fd, "  %ld %s (%s)\n", [job[@"id"] longValue], [job[@"label"] UTF8String],
                duration_text([job[@"seconds"] doubleValue]).UTF8String);
    id level = status[@"battery"][@"level"];
    if (level != NSNull.null)
        dprintf(fd, "battery: %.0f%% %s, thermal state %s%s\n", [level doubleValue] * 100,
                [status[@"battery"][@"state"] UTF8String], [status[@"thermal_state"] UTF8String],
                [status[@"low_power_mode"] boolValue] ? ", Low Power Mode" : "");
    NSDictionary *gaps = status[@"suspensions"];
    dprintf(fd, "suspensions: %lu", [gaps[@"count"] unsignedLongValue]);
    if (gaps[@"longest"] != nil)
        dprintf(fd, ", longest %s", [gaps[@"longest"] UTF8String]);
    dprintf(fd, "\n");
}

// --- Command ---

#define KEEPALIVE_USAGE \
    "usage: %s on [MODE] | off | status [--json] | mode MODE [--while-busy]\n" \
    "       %s set persist|low-battery|thermal|location-accuracy VALUE\n" \
    "       %s job begin|end|progress|list ... | gaps [--json] [--clear] | wait-event [--timeout S]\n" \
    "       %s memory [--json] | memory watch PID [SIGNAL] | memory unwatch PID | last-exit\n" \
    "       %s schedule [refresh|processing MINUTES|off [--power]]\n"

static int keepalive_usage(int fd, const char *name) {
    dprintf(fd, KEEPALIVE_USAGE, name, name, name, name, name);
    return GUEST_EXIT_USAGE;
}

static void keepalive_help(int fd, const char *name) {
    dprintf(fd, KEEPALIVE_USAGE, name, name, name, name, name);
    dprintf(fd, "Keeps TermiOS running in the background. MODE is auto (default), location, audio,\n"
            "continued, both, off, or a comma-separated list. \"off\" still holds the app while a\n"
            "job is busy (termios-busy); \"mode off\" holds nothing. See docs/BACKGROUND.md.\n");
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

static int job_command(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    const char *action = argc >= 3 ? argv[2] : "list";
    if (strcmp(action, "begin") == 0) {
        int pid = -1;
        int i = 3;
        for (; i < argc; i++) {
            if (strcmp(argv[i], "--pid") == 0 && i + 1 < argc) {
                long value;
                if (!parse_long(argv[++i], 0, 1 << 30, &value))
                    return keepalive_usage(stderr_fd, name);
                pid = (int) value;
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
        long job = keepalive_busy_begin([words componentsJoinedByString:@" "], pid >= 0 ? pid : caller_parent_pid());
        if (job == 0) {
            dprintf(stderr_fd, "%s: too many busy jobs\n", name);
            return 1;
        }
        dprintf(stdout_fd, "%ld\n", job);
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
        if (job == 0 || !keepalive_busy_end(job, (int) status, notify)) {
            dprintf(stderr_fd, "%s: no busy job%s%s\n", name, job != 0 ? " " : "",
                    job != 0 ? [NSString stringWithFormat:@"%ld", job].UTF8String : "");
            return 1;
        }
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
            }
        });
        if (!found) {
            dprintf(stderr_fd, "%s: no busy job\n", name);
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
                dprintf(stdout_fd, "%ld\t%s\t%s\n", [job[@"id"] longValue],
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
        dprintf(stdout_fd, "the gap detector is not running\n");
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
        dprintf(stdout_fd, "suspensions since launch: %llu, %s frozen in total\n", (unsigned long long) gaps.gaps,
                duration_text(gaps.total).UTF8String);
        for (size_t i = 0; i < count; i++) {
            char line[128];
            gap_format_record(&recent[i], line, sizeof(line));
            dprintf(stdout_fd, "%s\n", line);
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
        if (!journal_memory_watch((int) pid, signal)) {
            dprintf(stderr_fd, "%s: too many processes watch memory\n", name);
            return 1;
        }
        return 0;
    }
    if (argc >= 3 && strcmp(argv[2], "unwatch") == 0) {
        long pid;
        if (argc < 4 || !parse_long(argv[3], 1, 1 << 30, &pid))
            return keepalive_usage(stderr_fd, name);
        journal_memory_watch((int) pid, 0);
        return 0;
    }
    NSMutableDictionary *status = [journal_memory_status() mutableCopy];
    status[@"watchers"] = journal_memory_watchers();
    if (argc >= 3 && strcmp(argv[2], "--json") == 0) {
        guest_print_json(stdout_fd, status);
        return 0;
    }
    double mib = 1024.0 * 1024.0;
    dprintf(stdout_fd, "footprint: %.0f MiB\n", [status[@"footprint"] doubleValue] / mib);
    dprintf(stdout_fd, "available before the limit: %.0f MiB\n", [status[@"available"] doubleValue] / mib);
    if (status[@"limit"] != nil)
        dprintf(stdout_fd, "limit: %.0f MiB of %.0f MiB on the device\n", [status[@"limit"] doubleValue] / mib,
                [status[@"physical_memory"] doubleValue] / mib);
    dprintf(stdout_fd, "pressure: %s, %lu warnings\n", [status[@"level"] UTF8String],
            [status[@"warnings"] unsignedLongValue]);
    return 0;
}

static int schedule_command(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    if (argc >= 4) {
        bool refresh = strcmp(argv[2], "refresh") == 0;
        if (!refresh && strcmp(argv[2], "processing") != 0)
            return keepalive_usage(stderr_fd, name);
        long minutes = 0;
        if (strcmp(argv[3], "off") != 0 && !parse_long(argv[3], 15, 7 * 24 * 60, &minutes)) {
            dprintf(stderr_fd, "%s: MINUTES is 15 to 10080, or off\n", name);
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
            dprintf(stderr_fd, "%s: no %s task identifier is registered (see BGTaskSchedulerPermittedIdentifiers)\n",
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
    __block bool ok = true;
    if (strcmp(setting, "persist") == 0) {
        bool on = strcmp(value, "on") == 0;
        if (!on && strcmp(value, "off") != 0)
            return keepalive_usage(stderr_fd, name);
        keepalive_on_main(^{
            policy.settings.persist = on;
        });
    } else if (strcmp(setting, "low-battery") == 0) {
        long percent;
        if (!parse_long(value, 0, 90, &percent)) {
            dprintf(stderr_fd, "%s: low-battery is a percentage from 0 (never) to 90\n", name);
            return GUEST_EXIT_USAGE;
        }
        keepalive_on_main(^{
            policy.settings.low_battery_percent = (int) percent;
        });
    } else if (strcmp(setting, "thermal") == 0) {
        int limit;
        if (!keepalive_parse_thermal(value, &limit)) {
            dprintf(stderr_fd, "%s: thermal is serious, critical or never\n", name);
            return GUEST_EXIT_USAGE;
        }
        keepalive_on_main(^{
            policy.settings.thermal_limit = limit;
        });
    } else if (strcmp(setting, "location-accuracy") == 0) {
        bool reduced = strcmp(value, "reduced") == 0;
        if (!reduced && strcmp(value, "100m") != 0) {
            dprintf(stderr_fd, "%s: location-accuracy is reduced (3 km) or 100m\n", name);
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
    dprintf(stdout_fd, "%s: %s\n", setting, value);
    return 0;
}

// on, off and mode: change the settings, apply them and report what runs.
static int switch_command(int stdout_fd, int stderr_fd, const char *name, int on, const char *mode,
        bool while_busy) {
    unsigned mechanisms = 0;
    bool automatic = false;
    if (mode != NULL && !keepalive_parse_mode(mode, &mechanisms, &automatic)) {
        dprintf(stderr_fd, "%s: unknown mode %s (auto, location, audio, continued, both, off or a list)\n",
                name, mode);
        return GUEST_EXIT_USAGE;
    }
    __block NSDictionary *status;
    __block bool location_failed = false, audio_failed = false;
    keepalive_on_main(^{
        struct keepalive_settings *s = &policy.settings;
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
        dprintf(stdout_fd, "location: waiting for permission; answer the prompt in TermiOS\n");
    if (location_failed) {
        dprintf(stderr_fd, "%s: location permission is %s; allow location for TermiOS in Settings, or use "
                "mode audio\n", name, [status[@"authorizations"][@"location"] UTF8String]);
        result = 1;
    }
    if (audio_failed) {
        dprintf(stderr_fd, "%s: audio: %s\n", name, [status[@"mechanisms"][@"audio"][@"state"] UTF8String]);
        result = 1;
    }
    return result;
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
        if (strcmp(action, "on") == 0 && argc <= 3)
            return switch_command(stdout_fd, stderr_fd, name, 1, argc == 3 ? argv[2] : NULL, false);
        if (strcmp(action, "off") == 0 && argc == 2)
            return switch_command(stdout_fd, stderr_fd, name, 0, NULL, false);
        if (strcmp(action, "mode") == 0 && (argc == 3 || (argc == 4 && strcmp(argv[3], "--while-busy") == 0)))
            return switch_command(stdout_fd, stderr_fd, name, -1, argv[2], argc == 4);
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
            if (argc == 4 && strcmp(argv[2], "--timeout") == 0) {
                if (!guest_parse_seconds(argv[3], &seconds))
                    return keepalive_usage(stderr_fd, name);
            } else if (argc != 2) {
                return keepalive_usage(stderr_fd, name);
            }
            unsigned long sequence;
            NSString *text;
            if (!journal_wait_event(journal_event_sequence(), seconds, &sequence, &text, guest_cancelled))
                return guest_cancelled() ? 1 : GUEST_EXIT_TIMEOUT;
            dprintf(stdout_fd, "%s\n", text.UTF8String);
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
    return guest_run_cancellable(command->handler, argc, argv, stdin_fd, stdout_fd, stderr_fd);
}

static const char busy_script[] =
    "#!/bin/sh\n"
    "# termios-busy: installed by TermiOS; replaced at each launch while this line is here.\n"
    "# Marks work in progress, so TermiOS stays running in the background until it ends.\n"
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
    "        echo 'usage: termios-busy run [--label LABEL] [--no-notify] -- COMMAND [ARGUMENT...]' >&2\n"
    "        exit 2\n"
    "    fi\n"
    "    [ -n \"$label\" ] || label=$*\n"
    "    job=$(termios-keepalive job begin --pid $$ -- \"$label\") || exit $?\n"
    "    trap 'termios-keepalive job end \"$job\" --status 130 $notify >/dev/null 2>&1; exit 130' INT TERM HUP\n"
    "    \"$@\"\n"
    "    status=$?\n"
    "    trap - INT TERM HUP\n"
    "    termios-keepalive job end \"$job\" --status \"$status\" $notify >/dev/null 2>&1\n"
    "    exit \"$status\"\n"
    "    ;;\n"
    "begin)\n"
    "    shift\n"
    "    exec termios-keepalive job begin --pid \"$PPID\" -- \"$*\"\n"
    "    ;;\n"
    "end|progress|list)\n"
    "    exec termios-keepalive job \"$@\"\n"
    "    ;;\n"
    "*)\n"
    "    echo 'usage: termios-busy begin [LABEL] | end [ID] [--status N] [--notify] | progress PERCENT [ID] | list' >&2\n"
    "    echo '       termios-busy run [--label LABEL] [--no-notify] -- COMMAND [ARGUMENT...]' >&2\n"
    "    [ \"$1\" = -h ] || [ \"$1\" = --help ]\n"
    "    exit $(( $? == 0 ? 0 : 2 ))\n"
    "    ;;\n"
    "esac\n";

static const char wake_lock_script[] =
    "#!/bin/sh\n"
    "# termios-wake-lock: installed by TermiOS; replaced at each launch while this line is here.\n"
    "# Like Termux's command: keeps TermiOS running until termios-wake-unlock.\n"
    "exec termios-keepalive on \"$@\"\n";

static const char wake_unlock_script[] =
    "#!/bin/sh\n"
    "# termios-wake-unlock: installed by TermiOS; replaced at each launch while this line is here.\n"
    "exec termios-keepalive off \"$@\"\n";

// Writes /usr/local/bin/NAME unless a file there was not written by the app
// (its second line differs), so a user's own script is never replaced.
static void install_script(const char *name, const char *script) {
    char path[256];
    snprintf(path, sizeof(path), "/usr/local/bin/%s", name);
    const char *marker = strchr(script, '\n') + 1;
    size_t marker_length = (size_t) (strchr(marker, '\n') - marker);
    struct fd *fd = generic_open(path, O_RDONLY_, 0);
    if (!IS_ERR(fd)) {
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
    }
    generic_mkdirat(AT_PWD, "/usr", 0755);
    generic_mkdirat(AT_PWD, "/usr/local", 0755);
    generic_mkdirat(AT_PWD, "/usr/local/bin", 0755);
    fd = generic_open(path, O_WRONLY_ | O_CREAT_ | O_TRUNC_, 0755);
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
    journal_mount();
    journal_start();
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
