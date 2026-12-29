//
//  LocationDevice.m
//  iSH
//
//  Created by Theodore Dubois on 10/20/19.
//

#import <Foundation/Foundation.h>
#import <CoreLocation/CoreLocation.h>
#import <UIKit/UIKit.h>
#include "kernel/fs.h"
#include "fs/dev.h"
#include "fs/poll.h"
#include "util/sync.h"
#include "kernel/errno.h"
#include <stdatomic.h>
#import "LocationKeepAlive.h"
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
#import "GuestPolicy.h"
#endif

// The location manager and the tracker belong to the main thread: they are
// created, changed and released there.
static void run_on_main(dispatch_block_t block) {
    if (NSThread.isMainThread)
        block();
    else
        dispatch_sync(dispatch_get_main_queue(), block);
}

static BOOL reduced_accuracy = YES;
// The keep-alive may have to start location updates while Termios is in the
// background (location_keepalive_set_background_start). Main thread only.
static BOOL background_start = NO;
// Bumped when location data is withdrawn: files opened before then fail with
// EIO and no longer count as readers.
static atomic_uint data_generation;

@interface LocationTracker : NSObject <CLLocationManagerDelegate>

+ (LocationTracker *)instance;

@property CLLocationManager *locationManager;
// Held while updates run and the app was in the foreground when they started
// (iOS 17 and later). Apple documents the session as what lets an app with
// when-in-use permission keep receiving location updates in the background;
// it must be started in the foreground and has no effect without permission.
@property id backgroundSession;
@property (nonatomic) CLLocation *latest;
@property lock_t lock;
@property cond_t updateCond;
@property int readers;
// The keep-alive holds this tracker: only then may updates continue in the
// background. A guest reader alone gets updates while the app is on screen
// or kept alive for another reason, and never keeps the app running itself.
@property BOOL heldByKeepalive;
@property BOOL updating;
// Updates were started in the background with when-in-use permission, which
// iOS does not run (Apple: "Attempts to start location updates while your
// app runs in the background will fail"); they are started again at the
// next return to the foreground.
@property BOOL startedInBackground;
@property BOOL paused;
@property int lastError;

- (int)waitForUpdate:(unsigned)generation;
- (CLLocation *)latestLocation;
- (void)refresh;

@end

static BOOL CLIsAuthorized(CLAuthorizationStatus status) {
    return status == kCLAuthorizationStatusAuthorizedWhenInUse || status == kCLAuthorizationStatusAuthorizedAlways;
}

static BOOL app_in_foreground(void) {
    return UIApplication.sharedApplication.applicationState != UIApplicationStateBackground;
}

// The permission prompts, in the foreground only (iOS shows them only there).
// Reading the location and the keep-alive ask for when-in-use permission,
// which covers both while Termios is on screen and, with the location
// background mode, updates started on screen that go on in the background.
// Always is asked for only by a keep-alive that may have to start updates
// in the background (a launch in the background with persist on), which
// when-in-use permission does not allow; iOS shows that prompt at most once.
// Main thread.
static void ask_permission(CLLocationManager *manager, BOOL keepalive) {
    if (!app_in_foreground())
        return;
    CLAuthorizationStatus status = manager.authorizationStatus;
    if (status == kCLAuthorizationStatusNotDetermined)
        [manager requestWhenInUseAuthorization];
    else if (status == kCLAuthorizationStatusAuthorizedWhenInUse && keepalive && background_start)
        [manager requestAlwaysAuthorization];
}

// Main thread only.
static __weak LocationTracker *shared_tracker;

@implementation LocationTracker

+ (LocationTracker *)instance {
    __block LocationTracker *tracker;
    run_on_main(^{
        tracker = shared_tracker;
        if (tracker == nil) {
            tracker = [LocationTracker new];
            shared_tracker = tracker;
        }
    });
    return tracker;
}

- (instancetype)init {
    if (self = [super init]) {
        lock_init(&_lock);
        cond_init(&_updateCond);
        self.locationManager = [CLLocationManager new];
        self.locationManager.delegate = self;
        // A paused app with when-in-use permission gets no more updates until
        // it is launched again, and is suspended meanwhile.
        self.locationManager.pausesLocationUpdatesAutomatically = NO;
        self.locationManager.activityType = CLActivityTypeOther;
        self.locationManager.distanceFilter = kCLDistanceFilterNone;
        // Affects only apps with Always permission; with when-in-use permission
        // iOS shows the indicator anyway. Either way the user sees that the app
        // runs in the background.
        self.locationManager.showsBackgroundLocationIndicator = YES;
        [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(refresh)
                name:UIApplicationDidBecomeActiveNotification object:nil];
        [self refresh];
    }
    return self;
}

- (CLAuthorizationStatus)authorization {
    return self.locationManager.authorizationStatus;
}

// Main thread. Starts updates once permitted, sets the accuracy for the
// current readers, and creates the background session when it can work.
- (void)refresh {
    CLAuthorizationStatus status = self.authorization;
    ask_permission(self.locationManager, self.heldByKeepalive);
    if (!CLIsAuthorized(status))
        return;
    CLLocationAccuracy accuracy = self.readers > 0 ? kCLLocationAccuracyBest :
            reduced_accuracy ? kCLLocationAccuracyThreeKilometers : kCLLocationAccuracyHundredMeters;
    if (self.locationManager.desiredAccuracy != accuracy)
        self.locationManager.desiredAccuracy = accuracy;
    if (self.locationManager.allowsBackgroundLocationUpdates != self.heldByKeepalive)
        self.locationManager.allowsBackgroundLocationUpdates = self.heldByKeepalive;
    if (self.updating && self.startedInBackground && app_in_foreground()) {
        [self.locationManager stopUpdatingLocation];
        self.updating = NO;
    }
    if (!self.updating) {
        [self.locationManager startUpdatingLocation];
        self.updating = YES;
        self.startedInBackground = status != kCLAuthorizationStatusAuthorizedAlways && !app_in_foreground();
    }
    if (@available(iOS 17.0, *)) {
        if (!self.heldByKeepalive && self.backgroundSession != nil) {
            [(CLBackgroundActivitySession *) self.backgroundSession invalidate];
            self.backgroundSession = nil;
        } else if (self.heldByKeepalive && self.backgroundSession == nil && app_in_foreground()) {
            self.backgroundSession = [CLBackgroundActivitySession backgroundActivitySession];
        }
    }
}

// Main thread. Wakes readers waiting for an update so they see the
// withdrawal, and stops counting them.
- (void)revokeReaders {
    lock(&_lock);
    notify(&_updateCond);
    unlock(&_lock);
    self.readers = 0;
    [self refresh];
}

- (void)readerOpened {
    self.readers++;
    [self refresh];
}

- (void)readerClosed:(unsigned)generation {
    // A reader from before a withdrawal was already uncounted.
    if (generation == atomic_load(&data_generation) && self.readers > 0)
        self.readers--;
    [self refresh];
}

- (void)locationManager:(CLLocationManager *)manager didUpdateLocations:(NSArray<CLLocation *> *)locations {
    lock(&_lock);
    self.latest = locations.lastObject;
    notify(&_updateCond);
    unlock(&_lock);
}

- (void)locationManager:(CLLocationManager *)manager didFailWithError:(NSError *)error {
    NSLog(@"location failed %@", error);
    self.lastError = (int) error.code;
}

- (void)locationManagerDidPauseLocationUpdates:(CLLocationManager *)manager {
    NSLog(@"location updates paused");
    self.paused = YES;
}

- (void)locationManagerDidResumeLocationUpdates:(CLLocationManager *)manager {
    self.paused = NO;
}

- (void)locationManagerDidChangeAuthorization:(CLLocationManager *)manager {
    if (CLIsAuthorized(self.authorization)) {
        NSLog(@"got auth, starting updates");
        self.lastError = 0;
    }
    [self refresh];
}

- (void)dealloc {
    // The last reference is always released on the main thread (see
    // LocationFile and location_keepalive_set).
    [NSNotificationCenter.defaultCenter removeObserver:self];
    [self.locationManager stopUpdatingLocation];
    if (@available(iOS 17.0, *))
        [(CLBackgroundActivitySession *) self.backgroundSession invalidate];
    cond_destroy(&_updateCond);
}

- (CLLocation *)latestLocation {
    lock(&_lock);
    CLLocation *location = self.latest;
    unlock(&_lock);
    return location;
}

- (int)waitForUpdate:(unsigned)generation {
    lock(&_lock);
    CLLocation *oldLatest = self.latest;
    int err = 0;
    while (self.latest == oldLatest) {
        if (atomic_load(&data_generation) != generation) {
            err = _EIO;
            break;
        }
        err = wait_for(&_updateCond, &_lock, NULL);
        if (err < 0)
            break;
    }
    unlock(&_lock);
    return err;
}

@end

@interface LocationFile : NSObject {
    NSData *buffer;
    size_t bufferOffset;
}

@property LocationTracker *tracker;
@property unsigned generation;
// Set while part of a line is left from an earlier read. Read by poll
// without taking the file's lock, which a blocked read holds.
@property (atomic) BOOL pending;

- (ssize_t)readIntoBuffer:(void *)buf size:(size_t)size;

@end

@implementation LocationFile

- (instancetype)init {
    if (self = [super init]) {
        __block LocationTracker *tracker;
        self.generation = atomic_load(&data_generation);
        run_on_main(^{
            tracker = [LocationTracker instance];
            [tracker readerOpened];
        });
        self.tracker = tracker;
    }
    return self;
}

- (void)dealloc {
    // Runs on the guest thread that closed the file; the tracker may be the
    // last reference, so hand it to the main thread.
    LocationTracker *tracker = _tracker;
    _tracker = nil;
    if (tracker != nil) {
        void *owned = (__bridge_retained void *) tracker;
        unsigned generation = _generation;
        tracker = nil;
        dispatch_async(dispatch_get_main_queue(), ^{
            [(__bridge LocationTracker *) owned readerClosed:generation];
            CFRelease(owned);
        });
    }
}

- (int)waitForUpdate {
    if (atomic_load(&data_generation) != self.generation)
        return _EIO;
    if (buffer != nil)
        return 0;
    int err = [self.tracker waitForUpdate:self.generation];
    if (err < 0)
        return err;
    CLLocation *location = [self.tracker latestLocation];
    NSString *output = [NSString stringWithFormat:@"%+f,%+f\n", location.coordinate.latitude, location.coordinate.longitude];
    buffer = [output dataUsingEncoding:NSUTF8StringEncoding];
    bufferOffset = 0;
    return 0;
}

- (ssize_t)readIntoBuffer:(void *)buf size:(size_t)size {
    @synchronized (self) {
        int err = [self waitForUpdate];
        if (err < 0)
            return err;
        size_t remaining = buffer.length - bufferOffset;
        if (size > remaining)
            size = remaining;
        [buffer getBytes:buf range:NSMakeRange(bufferOffset, size)];
        bufferOffset += size;
        if (bufferOffset == buffer.length)
            buffer = nil;
        self.pending = buffer != nil;
        return size;
    }
}

@end

static atomic_bool data_allowed;
bool (*location_data_permission)(void);

void location_data_revoke(void) {
    atomic_fetch_add(&data_generation, 1);
    run_on_main(^{
        [shared_tracker revokeReaders];
    });
}

void location_data_allow(bool allowed) {
    atomic_store(&data_allowed, allowed);
}

bool location_data_allowed(void) {
    bool (*broker)(void) = location_data_permission;
    return broker != NULL ? broker() : atomic_load(&data_allowed);
}

static int location_open(int major, int minor, struct fd *fd) {
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
    if (guest_policy_device_open(GUEST_CAP_LOCATION) != 0)
        return _EACCES;
#endif
    if (!location_data_allowed())
        return _EACCES;
    fd->data = (void *) CFBridgingRetain([LocationFile new]);
    return 0;
}

static int location_close(struct fd *fd) {
    CFBridgingRelease(fd->data);
    return 0;
}

static ssize_t location_read(struct fd *fd, void *buf, size_t size) {
    LocationFile *file = (__bridge LocationFile *) fd->data;
    return [file readIntoBuffer:buf size:size];
}

// A read waits for a location reported after it starts, so a new update
// does not make the file readable by itself. It is ready while part of a line
// is left from an earlier read, or once access was withdrawn (read fails at
// once). Otherwise never ready: without a poll operation, fs/poll.c would
// report the file always ready and a program waiting in poll() would spin.
static int location_poll(struct fd *fd) {
    LocationFile *file = (__bridge LocationFile *) fd->data;
    if (file.pending || atomic_load(&data_generation) != file.generation)
        return POLL_READ;
    return 0;
}

const struct dev_ops location_dev = {
    .open = location_open,
    .fd.close = location_close,
    .fd.read = location_read,
    .fd.poll = location_poll,
};

// --- Keep-alive without an open /dev/location ---

// Main thread only, so the tracker is always released there.
static LocationTracker *keepalive_tracker;

void location_keepalive_set(bool enabled) {
    run_on_main(^{
        if (enabled) {
            if (keepalive_tracker == nil)
                keepalive_tracker = [LocationTracker instance];
            keepalive_tracker.heldByKeepalive = YES;
            [keepalive_tracker refresh];
        } else if (keepalive_tracker != nil) {
            // Readers may keep the tracker, without background updates.
            keepalive_tracker.heldByKeepalive = NO;
            [keepalive_tracker refresh];
            keepalive_tracker = nil;
        }
    });
}

void location_keepalive_set_reduced_accuracy(bool reduced) {
    run_on_main(^{
        reduced_accuracy = reduced;
        [shared_tracker refresh];
    });
}

void location_keepalive_request_permission(void) {
    run_on_main(^{
        static CLLocationManager *prompter;
        if (prompter == nil)
            prompter = [CLLocationManager new];
        ask_permission(prompter, YES);
    });
}

void location_keepalive_set_background_start(bool needed) {
    run_on_main(^{
        if (background_start == needed)
            return;
        background_start = needed;
        [keepalive_tracker refresh];
    });
}

void location_keepalive_get(struct location_keepalive_state *state) {
    __block struct location_keepalive_state result = {
        .latest_age = -1,
        .authorization = -1,
        .accuracy = 0,
    };
    run_on_main(^{
        static CLLocationManager *status_manager;
        if (status_manager == nil)
            status_manager = [CLLocationManager new];
        result.authorization = (int) status_manager.authorizationStatus;
        result.enabled = keepalive_tracker != nil;
        LocationTracker *tracker = shared_tracker;
        if (tracker == nil)
            return;
        result.session = tracker.backgroundSession != nil;
        result.updating = tracker.updating;
        result.paused = tracker.paused;
        result.readers = tracker.readers;
        result.accuracy = tracker.locationManager.desiredAccuracy;
        result.last_error = tracker.lastError;
        if (@available(iOS 17.0, *))
            result.session_waiting = tracker.updating && tracker.backgroundSession == nil;
        CLLocation *latest = [tracker latestLocation];
        if (latest != nil)
            result.latest_age = -latest.timestamp.timeIntervalSinceNow;
    });
    *state = result;
}

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
#include <signal.h>
#import "GuestCommandsSupport.h"

// --- termios location ---

// One position with everything Core Location reports for it, which
// /dev/location's "latitude,longitude" lines leave out. The command reads
// the same tracker as /dev/location, as a reader: best accuracy while it
// waits, and never background updates of its own.

#define LOCATION_DEFAULT_WAIT 30
// A position delivered after the command starts may still be one iOS had
// cached; one older than this is not reported as a new position.
#define LOCATION_FRESH_SECONDS 10
// --last takes a position Termios already has only up to this age, so that
// one taken long before (perhaps before the permission was given) is never
// printed.
#define LOCATION_LAST_SECONDS 300
// Positions of --watch that wait for a slow reader; past this the oldest
// not yet begun are dropped.
#define LOCATION_QUEUE_MAX 16

static struct guest_location_fix location_fix(CLLocation *location) {
    struct guest_location_fix fix = {
        .latitude = location.coordinate.latitude,
        .longitude = location.coordinate.longitude,
        .horizontal_accuracy = location.horizontalAccuracy,
        .altitude = location.altitude,
        .vertical_accuracy = location.verticalAccuracy,
        .speed = location.speed,
        .speed_accuracy = location.speedAccuracy,
        .course = location.course,
        .course_accuracy = location.courseAccuracy,
        .timestamp = location.timestamp.timeIntervalSince1970,
        .has_floor = location.floor != nil,
        .floor = location.floor != nil ? (long) location.floor.level : 0,
        .simulated = location.sourceInformation != nil ? location.sourceInformation.isSimulatedBySoftware : -1,
    };
    return fix;
}

static void location_usage(int fd, const char *name) {
    guest_printf(fd, "usage: %s [--last | --watch] [-T SECONDS]\n", name);
}

int guest_location_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        location_usage(stdout_fd, name);
        guest_printf(stdout_fd, "Prints the device position as one JSON object: latitude, longitude and\n"
                "accuracy, altitude and vertical_accuracy in metres, speed (m/s), course\n"
                "(degrees), floor, timestamp and age (seconds), with null for what iOS does not\n"
                "report. Waits up to SECONDS (default %d) for a new position. --last prints the\n"
                "latest position Termios has at once when it is at most 5 minutes old (and\n"
                "otherwise waits for a new one); --watch\n"
                "prints one line per new position until interrupted. Needs the location\n"
                "permission (Settings > Permissions; off by default).\n", LOCATION_DEFAULT_WAIT);
        return 0;
    }
    static const struct guest_long_option long_options[] = {
        {"last", "-l", false}, {"watch", "-w", false}, {NULL, NULL, false},
    };
    char *mapped[2 * argc + 1];
    argc = guest_map_long_options(argc, argv, "T:", long_options, mapped);
    __block bool last = false, watch = false;
    __block double seconds = LOCATION_DEFAULT_WAIT;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, mapped, "T:lw", ^bool(char option, const char *value) {
        switch (option) {
            case 'l': last = true; return true;
            case 'w': watch = true; return true;
            case 'T': return guest_parse_timeout(value, &seconds) && seconds <= GUEST_LOCATION_MAX_WAIT;
        }
        return false;
    }, positional);
    if (count != 0 || (last && watch)) {
        location_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }

    __block CLAuthorizationStatus authorization = kCLAuthorizationStatusNotDetermined;
    guest_on_main(5, ^{
        static CLLocationManager *status_manager;
        if (status_manager == nil)
            status_manager = [CLLocationManager new];
        authorization = status_manager.authorizationStatus;
    });
    if (authorization == kCLAuthorizationStatusDenied || authorization == kCLAuthorizationStatusRestricted) {
        guest_printf(stderr_fd, "%s: location access is not allowed for Termios; enable it in Settings\n", name);
        return 1;
    }
    // iOS asks for location access only while the app is in front.
    if (authorization == kCLAuthorizationStatusNotDetermined && !guest_foreground(3)) {
        guest_printf(stderr_fd, "%s: Termios is not in the foreground to ask for location access\n", name);
        return GUEST_EXIT_BACKGROUND;
    }

    // A reader of the shared tracker, as an open /dev/location is.
    unsigned generation = atomic_load(&data_generation);
    __block LocationTracker *tracker = nil;
    run_on_main(^{
        tracker = [LocationTracker instance];
        [tracker readerOpened];
    });
    // --watch ends as soon as the permission no longer allows it, however
    // it was granted: allowed without asking (always, or for the session)
    // while that lasts, as termios midi monitor does; approved once, until
    // the permission is switched off.
    bool without_asking = watch && guest_policy_allowed_now(GUEST_CAP_LOCATION, "");
    CLLocation *printed = last ? nil : [tracker latestLocation];
    double start = NSDate.date.timeIntervalSince1970;
    CFAbsoluteTime began = CFAbsoluteTimeGetCurrent();
    dispatch_semaphore_t never = dispatch_semaphore_create(0);
    // Lines wait here and are written only as far as the reader takes them
    // without waiting, as termios midi monitor does: a program that stops
    // reading costs positions (counted on standard error), never a thread
    // waiting in write with the tracker kept running.
    GuestPendingOutput *output = [[GuestPendingOutput alloc] initWithLimit:LOCATION_QUEUE_MAX];
    GuestPendingOutput *notices = [[GuestPendingOutput alloc] initWithLimit:4];
    unsigned long reported = 0;
    int status = 0;
    bool any = false;
    for (;;) {
        LocationTracker *current = tracker;
        __block CLAuthorizationStatus now_status = kCLAuthorizationStatusNotDetermined;
        __block BOOL precise = YES;
        guest_on_main(2, ^{
            now_status = current.authorization;
            precise = current.locationManager.accuracyAuthorization == CLAccuracyAuthorizationFullAccuracy;
        });
        if (now_status == kCLAuthorizationStatusDenied || now_status == kCLAuthorizationStatusRestricted) {
            guest_printf(stderr_fd, "%s: location access is not allowed for Termios; enable it in Settings\n", name);
            status = 1;
            break;
        }
        bool withdrawn = watch && (without_asking ? !guest_policy_allowed_now(GUEST_CAP_LOCATION, "")
                                                  : guest_policy_level_now(GUEST_CAP_LOCATION) == GUEST_LEVEL_OFF);
        if (atomic_load(&data_generation) != generation || withdrawn) {
            guest_printf(stderr_fd, "%s: the permission to read the location has ended\n", name);
            status = GUEST_EXIT_DENIED;
            break;
        }
        CLLocation *latest = [tracker latestLocation];
        bool report = latest != nil && latest != printed && latest.horizontalAccuracy >= 0 &&
                latest.timestamp.timeIntervalSince1970 >=
                        start - (last ? LOCATION_LAST_SECONDS : LOCATION_FRESH_SECONDS);
        if (report) {
            struct guest_location_fix fix = location_fix(latest);
            NSMutableDictionary *json = [guest_location_json(&fix, NSDate.date.timeIntervalSince1970) mutableCopy];
            if (json != nil) {
                json[@"precise"] = @(precise);
                [output add:guest_json_line(json)];
                any = true;
            }
            printed = latest;
            if (!watch)
                break;
        }
        if (watch) {
            bool flushed = [output flushNow:stdout_fd];
            unsigned long lost = output.dropped;
            if (lost > reported) {
                [notices add:[[NSString stringWithFormat:@"%s: %lu positions dropped: the output is read too slowly\n",
                        name, lost - reported] dataUsingEncoding:NSUTF8StringEncoding]];
                reported = lost;
            }
            [notices flushNow:stderr_fd];
            if (guest_stdout_reader_gone()) {
                status = 128 + SIGPIPE;
                break;
            }
            if (!flushed) {
                status = 1;
                break;
            }
        }
        if (!any && CFAbsoluteTimeGetCurrent() - began >= seconds) {
            guest_printf(stderr_fd, "%s: no position within %g s\n", name, seconds);
            status = GUEST_EXIT_TIMEOUT;
            break;
        }
        guest_wait(never, 0.2);
        if (guest_cancelled()) {
            status = 1;
            break;
        }
    }
    // The tracker's last reference may be this one: release it on the main
    // thread, as LocationFile does.
    void *owned = (__bridge_retained void *) tracker;
    tracker = nil;
    dispatch_async(dispatch_get_main_queue(), ^{
        [(__bridge LocationTracker *) owned readerClosed:generation];
        CFRelease(owned);
    });
    // The one position, or what --watch still holds when it ends, once the
    // tracker is let go, as a reply: waits for the reader only until the
    // command is cancelled.
    [output flushAll:stdout_fd cancelled:guest_reply_cancelled(stdout_fd, ^bool {
        return guest_cancelled();
    })];
    return status;
}

#endif
