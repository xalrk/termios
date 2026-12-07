// The app's side of the kept-session widgets and the Live Activity; see
// KeptWidgets.h and docs/WIDGETS.md.
//
// Where the state comes from: termios keep itself. The app runs
// `termios keep list --json` in the guest (state, attached, last output), and
// with "Show Session Text in Widgets" on, `termios keep screen NAME --lines 12`
// for each running program. Nothing polls every few seconds: the guest is
// emulated and slow, and WidgetKit gives an app a few dozen reloads a day. A
// snapshot is taken only
//
//   - when the app goes to the background (the moment widgets start to
//     matter) and when it comes back to the front;
//   - when the phone is unlocked while the app runs in the background;
//   - every 15 minutes while the app runs in the background with a kept
//     program running at the last snapshot;
//   - when one of the two settings changes,
//
// at most once every 10 seconds, only while the phone is unlocked (the file
// is written with complete protection), and only when a widget is on a Home
// or Lock Screen or the Live Activity is on. The file is written, and
// WidgetKit asked to reload, only when the content differs from the last
// file. A program's text is read only when the setting is on.

#import "KeptWidgets.h"

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import "AppGroup.h"
#import "GuestCommandsSupport.h"
#import "GuestConsent.h"
#import "SessionsPure.h"
#import "ShortcutsRun.h"
#import "TerminalKeyBar.h"
#import "TerminalViewController.h"

#define REFRESH_MIN_SECONDS 10.0
#define BACKGROUND_REFRESH_SECONDS (15 * 60.0)
#define RUN_TIMEOUT 10
#define EXTENSION_NAME @"TermiosWidgets.appex"

// app/WidgetBridge.swift: WidgetKit and ActivityKit have no Objective-C
// interface. Reached by name, so that every app target builds without a
// generated Swift header.
@interface NSObject (TermiosWidgetBridge)
+ (void)reloadWidgets;
+ (void)checkWidgetsInstalled:(void (^)(BOOL installed))completion;
+ (BOOL)updateKeptActivity:(NSDictionary *)state;
+ (void)endKeptActivityWaiting:(BOOL)wait;
@end

static Class bridge(void) {
    return NSClassFromString(@"TermiosWidgetBridge");
}

// Main thread only.
static NSDictionary *lastSnapshot;
static BOOL refreshing;
static BOOL refreshWaiting;
static NSTimeInterval lastRefresh;
static NSTimer *backgroundTimer;
static BOOL textSetting;
static BOOL activitySetting;
// A Live Activity was due but could not start (the app was in the
// background); it starts at the next return to the front.
static BOOL activityPending;

BOOL kept_widgets_available(void) {
    static BOOL available;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSURL *plugins = NSBundle.mainBundle.builtInPlugInsURL;
        available = plugins != nil && bridge() != nil &&
            [NSFileManager.defaultManager fileExistsAtPath:[plugins URLByAppendingPathComponent:EXTENSION_NAME].path];
    });
    return available;
}

static NSURL *snapshot_url(void) {
    NSURL *container = ContainerURL();
    if (container == nil)
        return nil;
    return [[container URLByAppendingPathComponent:@"widgets" isDirectory:YES]
            URLByAppendingPathComponent:@"snapshot.json"];
}

static NSDictionary *read_snapshot(void) {
    NSURL *url = snapshot_url();
    NSData *data = url != nil ? [NSData dataWithContentsOfURL:url options:0 error:nil] : nil;
    if (data == nil || data.length > WIDGET_SNAPSHOT_BYTES)
        return nil;
    id snapshot = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    return [snapshot isKindOfClass:NSDictionary.class] && [snapshot[@"format"] isEqual:WIDGET_SNAPSHOT_FORMAT] ?
            snapshot : nil;
}

// Left by the extension when it drew a widget while the phone was locked
// (it could not read the snapshot then): such a widget says "Unlock to see"
// until it is reloaded, and the snapshot itself may not change.
static void reload_after_unlock(void) {
    NSURL *container = ContainerURL();
    NSURL *mark = [container URLByAppendingPathComponent:@"widgets-locked" isDirectory:NO];
    if (mark == nil || ![NSFileManager.defaultManager fileExistsAtPath:mark.path])
        return;
    [NSFileManager.defaultManager removeItemAtURL:mark error:nil];
    [bridge() reloadWidgets];
}

static BOOL write_snapshot(NSDictionary *snapshot) {
    NSURL *url = snapshot_url();
    if (url == nil)
        return NO;
    NSFileManager *manager = NSFileManager.defaultManager;
    [manager createDirectoryAtURL:url.URLByDeletingLastPathComponent withIntermediateDirectories:YES
                       attributes:@{NSFileProtectionKey: NSFileProtectionComplete} error:nil];
    NSError *error = nil;
    if (![widget_snapshot_data(snapshot) writeToURL:url
            options:NSDataWritingAtomic | NSDataWritingFileProtectionComplete error:&error]) {
        NSLog(@"widgets: cannot write the snapshot: %@", error.localizedDescription);
        return NO;
    }
    return YES;
}

// The Live Activity: the number of running programs and the most recent one,
// names and states only.
static void update_activity(NSDictionary *snapshot) {
    activityPending = NO;
    if (!activitySetting || snapshot == nil) {
        [bridge() endKeptActivityWaiting:NO];
        return;
    }
    NSDictionary *recent = nil;
    NSUInteger running = 0;
    for (NSDictionary *session in snapshot[@"sessions"]) {
        if (![session[@"state"] isEqual:@"running"])
            continue;
        running++;
        if (recent == nil || [session[@"last_output"] doubleValue] > [recent[@"last_output"] doubleValue])
            recent = session;
    }
    if (recent == nil) {
        [bridge() endKeptActivityWaiting:NO];
        return;
    }
    activityPending = ![bridge() updateKeptActivity:@{
        @"count": @(running),
        @"name": recent[@"name"],
        @"state": [recent[@"attached"] boolValue] ? @"attached" : @"detached",
        @"updated": snapshot[@"generated"] ?: @0,
    }];
}

static void publish(NSDictionary *snapshot) {
    // Nothing a widget draws changed: no file and no reload (WidgetKit
    // allows a few dozen a day), but the Live Activity follows the newest
    // output times.
    if (widget_snapshot_same(snapshot, lastSnapshot)) {
        lastSnapshot = snapshot;
        if (activitySetting)
            update_activity(snapshot);
        return;
    }
    if (!write_snapshot(snapshot))
        return;
    lastSnapshot = snapshot;
    [bridge() reloadWidgets];
    update_activity(snapshot);
}

static NSDictionary *without_text(NSDictionary *snapshot) {
    NSMutableArray *sessions = [NSMutableArray array];
    for (NSDictionary *session in snapshot[@"sessions"]) {
        NSMutableDictionary *copy = [session mutableCopy];
        [copy removeObjectForKey:@"lines"];
        [sessions addObject:copy];
    }
    NSMutableDictionary *copy = [snapshot mutableCopy];
    copy[@"sessions"] = sessions;
    copy[@"text"] = @NO;
    return copy;
}

// One guest command; its standard output, or nil when it failed.
static NSString *run_guest(NSString *command) {
    TermiosRunRequest *request = [TermiosRunRequest new];
    request.action = TermiosRunActionCommand;
    request.command = command;
    request.timeout = RUN_TIMEOUT;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block NSString *output = nil;
    termios_run_for_app(request, ^(TermiosRunResult *result, NSError *error) {
        if (result != nil && result.exitStatus == 0 && !result.outputTruncated)
            output = result.standardOutput;
        dispatch_semaphore_signal(done);
    });
    dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t) ((RUN_TIMEOUT + 10) * NSEC_PER_SEC)));
    return output;
}

// Off the main thread: termios keep list --json and, with text, the screens.
static NSDictionary *gather(BOOL text) {
    NSString *list = run_guest(@"exec termios keep list --json");
    if (list == nil)
        return nil;
    NSArray<NSDictionary *> *kept = sessions_kept_rows([list dataUsingEncoding:NSUTF8StringEncoding], NULL);
    if (kept == nil)
        return nil;
    NSMutableDictionary<NSString *, NSString *> *screens = [NSMutableDictionary dictionary];
    NSUInteger asked = 0;
    for (NSDictionary *row in kept) {
        if (!text || asked >= WIDGET_SNAPSHOT_SESSIONS)
            break;
        // The name is checked (letters, digits, '_' and '-') before it
        // becomes part of a command.
        if (![row[@"state"] isEqual:@"alive"] || !sessions_valid_keep_name(row[@"name"]))
            continue;
        asked++;
        NSString *screen = run_guest([NSString stringWithFormat:@"exec termios keep screen '%@' --lines %d",
                row[@"name"], WIDGET_SNAPSHOT_LINES]);
        if (screen != nil)
            screens[row[@"name"]] = screen;
    }
    return widget_snapshot(kept, screens, text, NSDate.date.timeIntervalSince1970);
}

static void request_refresh(void);

static void refresh_now(void) {
    refreshing = YES;
    lastRefresh = NSProcessInfo.processInfo.systemUptime;
    BOOL text = textSetting;
    UIApplication *application = UIApplication.sharedApplication;
    __block UIBackgroundTaskIdentifier task = [application beginBackgroundTaskWithName:@"widgets" expirationHandler:^{
        [application endBackgroundTask:task];
        task = UIBackgroundTaskInvalid;
    }];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        NSDictionary *snapshot = gather(text);
        dispatch_async(dispatch_get_main_queue(), ^{
            refreshing = NO;
            // A snapshot with text taken just before the setting went off is
            // not written.
            if (snapshot != nil && (textSetting || ![snapshot[@"text"] boolValue]) &&
                    application.protectedDataAvailable)
                publish(snapshot);
            if (activityPending && application.applicationState != UIApplicationStateBackground)
                update_activity(lastSnapshot);
            if (task != UIBackgroundTaskInvalid) {
                [application endBackgroundTask:task];
                task = UIBackgroundTaskInvalid;
            }
        });
    });
}

static void request_refresh(void) {
    if (!kept_widgets_available() || !UIApplication.sharedApplication.protectedDataAvailable)
        return;
    if (refreshing || refreshWaiting)
        return;
    NSTimeInterval wait = lastRefresh > 0 ? lastRefresh + REFRESH_MIN_SECONDS - NSProcessInfo.processInfo.systemUptime : 0;
    if (wait > 0) {
        refreshWaiting = YES;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (wait * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            refreshWaiting = NO;
            request_refresh();
        });
        return;
    }
    // Only for someone who looks: a widget on a Home or Lock Screen, or
    // the Live Activity turned on.
    if (activitySetting) {
        refresh_now();
        return;
    }
    refreshing = YES;
    [bridge() checkWidgetsInstalled:^(BOOL installed) {
        dispatch_async(dispatch_get_main_queue(), ^{
            refreshing = NO;
            if (installed)
                refresh_now();
        });
    }];
}

static BOOL any_running(NSDictionary *snapshot) {
    for (NSDictionary *session in snapshot[@"sessions"]) {
        if ([session[@"state"] isEqual:@"running"])
            return YES;
    }
    return NO;
}

static void settings_changed(void) {
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    BOOL text = [defaults boolForKey:TerminalWidgetTextKey];
    BOOL activity = [defaults boolForKey:TerminalLiveActivityKey];
    if (text == textSetting && activity == activitySetting)
        return;
    BOOL textOff = textSetting && !text;
    textSetting = text;
    activitySetting = activity;
    // Text leaves the widgets at once, without waiting for the guest.
    if (textOff && lastSnapshot != nil && UIApplication.sharedApplication.protectedDataAvailable)
        publish(without_text(lastSnapshot));
    update_activity(lastSnapshot);
    request_refresh();
}

void kept_widgets_start(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (!kept_widgets_available())
            return;
        NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
        textSetting = [defaults boolForKey:TerminalWidgetTextKey];
        activitySetting = [defaults boolForKey:TerminalLiveActivityKey];
        lastSnapshot = read_snapshot();
        NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
        NSOperationQueue *main = NSOperationQueue.mainQueue;
        [center addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil queue:main
                        usingBlock:^(NSNotification *note) {
            request_refresh();
            [backgroundTimer invalidate];
            backgroundTimer = [NSTimer scheduledTimerWithTimeInterval:BACKGROUND_REFRESH_SECONDS repeats:YES
                                                                block:^(NSTimer *timer) {
                if (UIApplication.sharedApplication.applicationState == UIApplicationStateBackground &&
                        any_running(lastSnapshot))
                    request_refresh();
            }];
            backgroundTimer.tolerance = 60;
        }];
        [center addObserverForName:UIApplicationDidBecomeActiveNotification object:nil queue:main
                        usingBlock:^(NSNotification *note) {
            [backgroundTimer invalidate];
            backgroundTimer = nil;
            // From the last snapshot, without a guest command: starts an
            // activity that was due in the background, or replaces one iOS
            // has ended.
            if (activitySetting)
                update_activity(lastSnapshot);
            reload_after_unlock();
            request_refresh();
        }];
        // Still in front: the last moment a Live Activity can start before
        // the app leaves.
        [center addObserverForName:UIApplicationWillResignActiveNotification object:nil queue:main
                        usingBlock:^(NSNotification *note) {
            if (activitySetting)
                update_activity(lastSnapshot);
        }];
        [center addObserverForName:UIApplicationProtectedDataDidBecomeAvailable object:nil queue:main
                        usingBlock:^(NSNotification *note) {
            reload_after_unlock();
            request_refresh();
        }];
        [center addObserverForName:NSUserDefaultsDidChangeNotification object:nil queue:main
                        usingBlock:^(NSNotification *note) {
            settings_changed();
        }];
        // A clean end: the guest ends with the app, so nothing kept runs any
        // more; the Live Activity ends.
        [center addObserverForName:UIApplicationWillTerminateNotification object:nil queue:main
                        usingBlock:^(NSNotification *note) {
            kept_widgets_app_will_exit(NO);
        }];
        // A Live Activity left from a run that ended without the clean end.
        update_activity(nil);
        request_refresh();
    });
}

void kept_widgets_app_will_exit(BOOL clear) {
    if (!kept_widgets_available())
        return;
    if ((lastSnapshot != nil || clear) && UIApplication.sharedApplication.protectedDataAvailable) {
        NSTimeInterval now = NSDate.date.timeIntervalSince1970;
        NSDictionary *last = clear ? widget_snapshot(@[], nil, textSetting, now) :
                widget_snapshot_stopped(lastSnapshot, now);
        if (write_snapshot(last)) {
            lastSnapshot = last;
            [bridge() reloadWidgets];
        }
    }
    [bridge() endKeptActivityWaiting:YES];
}

NSString *kept_widgets_url_name(NSURL *url) {
    if (![url.scheme.lowercaseString isEqualToString:@"termios"] || ![url.host isEqualToString:@"kept"])
        return nil;
    NSString *name = nil;
    for (NSURLQueryItem *item in [NSURLComponents componentsWithURL:url resolvingAgainstBaseURL:NO].queryItems) {
        if ([item.name isEqualToString:@"name"])
            name = item.value;
    }
    if (!sessions_valid_keep_name(name))
        return nil;
    NSDictionary *snapshot = lastSnapshot ?: read_snapshot();
    for (NSDictionary *session in snapshot[@"sessions"]) {
        if ([session[@"name"] isEqual:name])
            return name;
    }
    return nil;
}

#define LINK_WINDOW_TRIES 20      // a quarter second each: the window of a launch
#define LINK_PROMPT_TRIES 1200    // a quarter second each: five minutes

// Waits briefly for the terminal window, which a launch from a widget
// connects just after the URL arrives, and for as long as a permission
// prompt or a Linux program's dialog shows (up to five minutes): nothing is
// presented under or over one. Then the sessions screen, unless another
// screen is open (showKeptProgramNamed: leaves it alone).
static void show_when_ready(TerminalViewController *terminal, NSString *name, int windowTries, int promptTries) {
    BOOL window = terminal.viewIfLoaded.window != nil;
    BOOL prompt = guest_consent_showing() || guest_ui_busy();
    if (!window && windowTries <= 0)
        return;
    if (prompt && promptTries <= 0)
        return;
    if (window && !prompt) {
        [terminal showKeptProgramNamed:name];
        return;
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (NSEC_PER_SEC / 4)), dispatch_get_main_queue(), ^{
        show_when_ready(terminal, name, window ? windowTries : windowTries - 1, prompt ? promptTries - 1 : promptTries);
    });
}

BOOL kept_widgets_handle_url(NSURL *url, UIViewController *terminal) {
    if (![url.scheme.lowercaseString isEqualToString:@"termios"] || ![url.host isEqualToString:@"kept"])
        return NO;
    if (![terminal isKindOfClass:TerminalViewController.class])
        return YES;
    NSString *name = kept_widgets_url_name(url);
    dispatch_async(dispatch_get_main_queue(), ^{
        show_when_ready((TerminalViewController *) terminal, name, LINK_WINDOW_TRIES, LINK_PROMPT_TRIES);
    });
    return YES;
}

#else

// Builds that cannot run guest commands have no widgets.
BOOL kept_widgets_available(void) {
    return NO;
}

void kept_widgets_start(void) {
}

void kept_widgets_app_will_exit(BOOL clear) {
}

BOOL kept_widgets_handle_url(NSURL *url, UIViewController *terminal) {
    return NO;
}

NSString *kept_widgets_url_name(NSURL *url) {
    return nil;
}

#endif
