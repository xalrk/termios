// Guest commands for device hardware and state: torch, screen brightness,
// audio route, motion and pressure sensors, network interfaces, device owner
// authentication and a Keychain-backed secret store.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreMotion/CoreMotion.h>
#import <LocalAuthentication/LocalAuthentication.h>
#import <Network/Network.h>
#import <Security/Security.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#import "GuestCommandsSupport.h"
#import "GuestPolicy.h"

#define SECRET_LIMIT ((size_t) 64 << 10)
#define SECRET_NAME_LIMIT 128

static bool only_options(int argc, char **argv, const char *spec, guest_option_handler handler, char **positional,
        int *count) {
    *count = guest_parse_options(argc, argv, spec, handler, positional);
    return *count >= 0;
}

// --- termios torch ---

int guest_torch_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s on | off | LEVEL | status\nSwitches the torch; LEVEL is 0.01 to 1.\n", name);
        return 0;
    }
    char *positional[argc > 0 ? argc : 1];
    int count;
    if (!only_options(argc, argv, "", ^bool(char option, const char *value) { return false; }, positional, &count) ||
            count != 1) {
        dprintf(stderr_fd, "usage: %s on | off | LEVEL | status\n", name);
        return GUEST_EXIT_USAGE;
    }
    const char *action = positional[0];
    double level = -1;
    if (strcmp(action, "on") == 0)
        level = 1;
    else if (strcmp(action, "off") == 0)
        level = 0;
    else if (strcmp(action, "status") != 0) {
        char *end = NULL;
        level = strtod(action, &end);
        if (end == action || *end != '\0' || !(level >= 0.01 && level <= 1)) {
            dprintf(stderr_fd, "usage: %s on | off | LEVEL | status\n", name);
            return GUEST_EXIT_USAGE;
        }
    }
    if (level >= 0 && !guest_foreground(3)) {
        dprintf(stderr_fd, "%s: Termios is not in the foreground\n", name);
        return GUEST_EXIT_BACKGROUND;
    }
    AVCaptureDevice *device = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
    if (device == nil || !device.hasTorch) {
        dprintf(stderr_fd, "%s: this device has no torch\n", name);
        return 1;
    }
    if (level >= 0) {
        NSError *error = nil;
        if (![device lockForConfiguration:&error]) {
            dprintf(stderr_fd, "%s: %s\n", name, error.localizedDescription.UTF8String);
            return 1;
        }
        bool ok = true;
        if (level == 0)
            device.torchMode = AVCaptureTorchModeOff;
        else
            ok = [device setTorchModeOnWithLevel:(float) MIN(level, AVCaptureMaxAvailableTorchLevel) error:&error];
        [device unlockForConfiguration];
        if (!ok) {
            dprintf(stderr_fd, "%s: %s\n", name, error.localizedDescription.UTF8String ?: "cannot switch the torch");
            return 1;
        }
    }
    guest_print_json(stdout_fd, @{@"on": @(device.torchActive), @"level": @(device.torchLevel),
            @"available": @(device.torchAvailable)});
    return 0;
}

// --- termios brightness ---

int guest_brightness_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s [LEVEL]\nPrints, or sets (0 to 1), the screen brightness while Termios is "
                "in front.\n", name);
        return 0;
    }
    char *positional[argc > 0 ? argc : 1];
    int count;
    if (!only_options(argc, argv, "", ^bool(char option, const char *value) { return false; }, positional, &count) ||
            count > 1) {
        dprintf(stderr_fd, "usage: %s [LEVEL]\n", name);
        return GUEST_EXIT_USAGE;
    }
    double level = -1;
    if (count == 1) {
        char *end = NULL;
        level = strtod(positional[0], &end);
        if (end == positional[0] || *end != '\0' || !(level >= 0 && level <= 1)) {
            dprintf(stderr_fd, "usage: %s [LEVEL]\n", name);
            return GUEST_EXIT_USAGE;
        }
        if (!guest_foreground(3)) {
            dprintf(stderr_fd, "%s: Termios is not in the foreground\n", name);
            return GUEST_EXIT_BACKGROUND;
        }
    }
    __block double current = -1;
    guest_on_main(5, ^{
        if (level >= 0)
            UIScreen.mainScreen.brightness = level;
        current = UIScreen.mainScreen.brightness;
    });
    guest_print_json(stdout_fd, @{@"brightness": @(current)});
    return 0;
}

// --- termios audio ---

static NSArray *ports(NSArray<AVAudioSessionPortDescription *> *list) {
    NSMutableArray *out = [NSMutableArray array];
    for (AVAudioSessionPortDescription *port in list)
        [out addObject:@{@"type": port.portType ?: @"", @"name": port.portName ?: @""}];
    return out;
}

int guest_audio_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s\nPrints the output volume and the audio route as JSON.\n", name);
        return 0;
    }
    if (argc != 1) {
        dprintf(stderr_fd, "usage: %s\n", name);
        return GUEST_EXIT_USAGE;
    }
    AVAudioSession *session = AVAudioSession.sharedInstance;
    AVAudioSessionRouteDescription *route = session.currentRoute;
    guest_print_json(stdout_fd, @{
        @"output_volume": @(session.outputVolume),
        @"category": session.category ?: @"",
        @"sample_rate": @(session.sampleRate),
        @"other_audio_playing": @(session.isOtherAudioPlaying),
        @"inputs": ports(route.inputs),
        @"outputs": ports(route.outputs),
    });
    return 0;
}

// --- termios sensor ---

static NSDictionary *vector(double x, double y, double z) {
    return @{@"x": @(x), @"y": @(y), @"z": @(z)};
}

int guest_sensor_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s [-p] [-s]\nPrints one reading of motion, attitude (angles and a quaternion),\n"
                "magnetic field and proximity; -p adds barometric pressure and -s (--steps) the steps\n"
                "counted since midnight (each asks for motion access the first time).\n", name);
        return 0;
    }
    static const struct guest_long_option long_options[] = {{"steps", "-s", false}, {NULL, NULL, false}};
    char *mapped[2 * (argc > 0 ? argc : 1) + 1];
    argc = guest_map_long_options(argc, argv, "", long_options, mapped);
    __block bool pressure = false, steps = false;
    char *positional[argc > 0 ? argc : 1];
    int count;
    if (!only_options(argc, mapped, "ps", ^bool(char option, const char *value) {
                if (option == 'p')
                    pressure = true;
                else
                    steps = true;
                return true;
            }, positional, &count) || count != 0) {
        dprintf(stderr_fd, "usage: %s [-p] [-s]\n", name);
        return GUEST_EXIT_USAGE;
    }
    NSMutableDictionary *output = [NSMutableDictionary dictionary];
    CMMotionManager *motion = [CMMotionManager new];
    NSOperationQueue *queue = [NSOperationQueue new];
    output[@"device_motion_available"] = @(motion.deviceMotionAvailable);
    if (motion.deviceMotionAvailable) {
        dispatch_semaphore_t sampled = dispatch_semaphore_create(0);
        __block CMDeviceMotion *sample = nil;
        motion.deviceMotionUpdateInterval = 0.05;
        // The magnetic-north frame is the one that reports a heading. The
        // first samples are often uncalibrated, so a calibrated one is awaited
        // for up to a second, keeping the latest otherwise.
        bool north = (CMMotionManager.availableAttitudeReferenceFrames &
                CMAttitudeReferenceFrameXMagneticNorthZVertical) != 0;
        __block CMDeviceMotion *latest = nil;
        [motion startDeviceMotionUpdatesUsingReferenceFrame:north ? CMAttitudeReferenceFrameXMagneticNorthZVertical :
                        CMAttitudeReferenceFrameXArbitraryCorrectedZVertical
                toQueue:queue withHandler:^(CMDeviceMotion *data, NSError *error) {
            if (data == nil || sample != nil)
                return;
            latest = data;
            if (data.magneticField.accuracy != CMMagneticFieldCalibrationAccuracyUncalibrated) {
                sample = data;
                dispatch_semaphore_signal(sampled);
            }
        }];
        guest_wait(sampled, 1);
        [motion stopDeviceMotionUpdates];
        [queue waitUntilAllOperationsAreFinished];
        if (sample == nil)
            sample = latest;
        bool got = sample != nil;
        if (got && sample != nil) {
            CMQuaternion q = sample.attitude.quaternion;
            output[@"attitude"] = @{@"roll": @(sample.attitude.roll), @"pitch": @(sample.attitude.pitch),
                    @"yaw": @(sample.attitude.yaw),
                    @"quaternion": @{@"w": @(q.w), @"x": @(q.x), @"y": @(q.y), @"z": @(q.z)},
                    // The reference frame: x towards magnetic north and z up,
                    // or x in an arbitrary horizontal direction.
                    @"frame": north ? @"magnetic_north" : @"arbitrary"};
            output[@"gravity"] = vector(sample.gravity.x, sample.gravity.y, sample.gravity.z);
            output[@"user_acceleration"] = vector(sample.userAcceleration.x, sample.userAcceleration.y,
                    sample.userAcceleration.z);
            output[@"rotation_rate"] = vector(sample.rotationRate.x, sample.rotationRate.y, sample.rotationRate.z);
            if (sample.magneticField.accuracy != CMMagneticFieldCalibrationAccuracyUncalibrated)
                output[@"magnetic_field"] = vector(sample.magneticField.field.x, sample.magneticField.field.y,
                        sample.magneticField.field.z);
            output[@"heading"] = sample.heading >= 0 ? @(sample.heading) : [NSNull null];
        }
    }
    if (pressure) {
        output[@"pressure_available"] = @(CMAltimeter.isRelativeAltitudeAvailable);
        if (CMAltimeter.isRelativeAltitudeAvailable) {
            CMAltimeter *altimeter = [CMAltimeter new];
            dispatch_semaphore_t sampled = dispatch_semaphore_create(0);
            __block CMAltitudeData *sample = nil;
            __block NSString *failure = nil;
            [altimeter startRelativeAltitudeUpdatesToQueue:queue withHandler:^(CMAltitudeData *data, NSError *error) {
                if (sample != nil || failure != nil)
                    return;
                sample = data;
                failure = error.localizedDescription;
                dispatch_semaphore_signal(sampled);
            }];
            // The first reading can wait for the motion permission prompt.
            bool got = guest_wait(sampled, 30);
            [altimeter stopRelativeAltitudeUpdates];
            if (got && sample != nil)
                output[@"pressure_kpa"] = sample.pressure;
            else
                output[@"pressure_error"] = failure ?: @"no reading";
        }
    }
    if (steps) {
        output[@"steps_available"] = @(CMPedometer.isStepCountingAvailable);
        if (CMPedometer.isStepCountingAvailable) {
            CMPedometer *pedometer = [CMPedometer new];
            NSDate *now = [NSDate date];
            NSDate *midnight = [NSCalendar.currentCalendar startOfDayForDate:now];
            dispatch_semaphore_t answered = dispatch_semaphore_create(0);
            __block NSNumber *counted = nil;
            __block NSString *failure = nil;
            [pedometer queryPedometerDataFromDate:midnight toDate:now
                    withHandler:^(CMPedometerData *data, NSError *error) {
                counted = data.numberOfSteps;
                failure = error.localizedDescription;
                dispatch_semaphore_signal(answered);
            }];
            // The answer can wait for the motion permission prompt.
            if (guest_wait(answered, 30) && counted != nil)
                output[@"steps"] = counted;
            else
                output[@"steps_error"] = failure ?: @"no reading";
        }
    }
    // The proximity state is only meaningful a moment after monitoring
    // starts.
    __block BOOL proximity_available = NO, near = NO, was = NO;
    guest_on_main(5, ^{
        UIDevice *device = UIDevice.currentDevice;
        was = device.proximityMonitoringEnabled;
        device.proximityMonitoringEnabled = YES;
        proximity_available = device.proximityMonitoringEnabled;
    });
    if (proximity_available) {
        dispatch_semaphore_t pause = dispatch_semaphore_create(0);
        guest_wait(pause, 0.3);
    }
    guest_on_main(5, ^{
        UIDevice *device = UIDevice.currentDevice;
        near = device.proximityState;
        device.proximityMonitoringEnabled = was;
    });
    output[@"proximity"] = proximity_available ? @(near) : [NSNull null];
    guest_print_json(stdout_fd, output);
    return 0;
}

// --- termios network ---

int guest_network_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s\nPrints network interfaces and the current path (Wi-Fi, cellular, wired) as "
                "JSON.\n", name);
        return 0;
    }
    if (argc != 1) {
        dprintf(stderr_fd, "usage: %s\n", name);
        return GUEST_EXIT_USAGE;
    }
    NSMutableDictionary *interfaces = [NSMutableDictionary dictionary];
    struct ifaddrs *list = NULL;
    if (getifaddrs(&list) == 0) {
        for (struct ifaddrs *entry = list; entry != NULL; entry = entry->ifa_next) {
            if (entry->ifa_addr == NULL)
                continue;
            int family = entry->ifa_addr->sa_family;
            if (family != AF_INET && family != AF_INET6)
                continue;
            char address[INET6_ADDRSTRLEN] = "";
            const void *raw = family == AF_INET ? (const void *) &((struct sockaddr_in *) entry->ifa_addr)->sin_addr :
                    (const void *) &((struct sockaddr_in6 *) entry->ifa_addr)->sin6_addr;
            inet_ntop(family, raw, address, sizeof(address));
            NSString *key = @(entry->ifa_name);
            NSMutableDictionary *interface = interfaces[key];
            if (interface == nil) {
                interface = [@{@"up": @((entry->ifa_flags & IFF_UP) != 0),
                        @"loopback": @((entry->ifa_flags & IFF_LOOPBACK) != 0), @"addresses": [NSMutableArray array]}
                        mutableCopy];
                interfaces[key] = interface;
            }
            [interface[@"addresses"] addObject:@{@"family": family == AF_INET ? @"ipv4" : @"ipv6", @"address": @(address)}];
        }
        freeifaddrs(list);
    }
    // The current path, from one update of a path monitor.
    nw_path_monitor_t monitor = nw_path_monitor_create();
    dispatch_queue_t queue = dispatch_queue_create("termios.network", DISPATCH_QUEUE_SERIAL);
    dispatch_semaphore_t updated = dispatch_semaphore_create(0);
    __block NSDictionary *path = nil;
    nw_path_monitor_set_queue(monitor, queue);
    nw_path_monitor_set_update_handler(monitor, ^(nw_path_t current) {
        if (path != nil)
            return;
        nw_path_status_t status = nw_path_get_status(current);
        path = @{
            @"status": status == nw_path_status_satisfied ? @"satisfied" :
                    status == nw_path_status_unsatisfied ? @"unsatisfied" :
                    status == nw_path_status_satisfiable ? @"satisfiable" : @"invalid",
            @"wifi": @(nw_path_uses_interface_type(current, nw_interface_type_wifi)),
            @"cellular": @(nw_path_uses_interface_type(current, nw_interface_type_cellular)),
            @"wired": @(nw_path_uses_interface_type(current, nw_interface_type_wired)),
            @"expensive": @(nw_path_is_expensive(current)),
            @"constrained": @(nw_path_is_constrained(current)),
            @"ipv4": @(nw_path_has_ipv4(current)),
            @"ipv6": @(nw_path_has_ipv6(current)),
            @"dns": @(nw_path_has_dns(current)),
        };
        dispatch_semaphore_signal(updated);
    });
    nw_path_monitor_start(monitor);
    guest_wait(updated, 2);
    nw_path_monitor_cancel(monitor);
    guest_print_json(stdout_fd, @{@"interfaces": interfaces, @"path": path ?: [NSNull null]});
    return 0;
}

// --- termios auth ---

int guest_auth_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s [-b] REASON...\nAsks the device owner to authenticate (Face ID, Touch ID or the "
                "passcode;\n-b biometrics only). Exit 0 only when they did.\n", name);
        return 0;
    }
    __block bool biometric = false;
    char *words[argc > 0 ? argc : 1];
    int count;
    if (!only_options(argc, argv, "b", ^bool(char option, const char *value) { biometric = true; return true; },
            words, &count) || count == 0) {
        dprintf(stderr_fd, "usage: %s [-b] REASON...\n", name);
        return GUEST_EXIT_USAGE;
    }
    NSMutableArray *parts = [NSMutableArray array];
    for (int i = 0; i < count; i++)
        [parts addObject:guest_string(words[i])];
    // The reason is guest text: shown cleaned, and marked as coming from a
    // Linux program.
    NSString *line = guest_clean_line([parts componentsJoinedByString:@" "], 200);
    NSString *reason = [NSString stringWithFormat:@"A Linux program asks: %@", line];
    if (!guest_foreground(3)) {
        dprintf(stderr_fd, "%s: Termios is not in the foreground\n", name);
        return GUEST_EXIT_BACKGROUND;
    }
    LAContext *context = [LAContext new];
    LAPolicy policy = biometric ? LAPolicyDeviceOwnerAuthenticationWithBiometrics : LAPolicyDeviceOwnerAuthentication;
    NSError *error = nil;
    if (![context canEvaluatePolicy:policy error:&error]) {
        dprintf(stderr_fd, "%s: %s\n", name, error.localizedDescription.UTF8String ?: "authentication unavailable");
        return 1;
    }
    // The consent window comes first: Face ID alone shows no text and needs no
    // deliberate act.
    int confirmed = guest_policy_check(stderr_fd, name, GUEST_CAP_AUTH, "", line.UTF8String);
    if (confirmed != 0)
        return confirmed;
    dispatch_semaphore_t answered = dispatch_semaphore_create(0);
    __block BOOL success = NO;
    __block NSString *failure = nil;
    [context evaluatePolicy:policy localizedReason:reason reply:^(BOOL ok, NSError *reply) {
        success = ok;
        failure = reply.localizedDescription;
        dispatch_semaphore_signal(answered);
    }];
    if (!guest_wait(answered, 120)) {
        [context invalidate];
        if (guest_cancelled())
            return 1;
        dprintf(stderr_fd, "%s: no answer within 120 s\n", name);
        return GUEST_EXIT_TIMEOUT;
    }
    if (!success) {
        dprintf(stderr_fd, "%s: not authenticated%s%s\n", name, failure != nil ? ": " : "",
                failure != nil ? failure.UTF8String : "");
        return 1;
    }
    guest_print_json(stdout_fd, @{@"authenticated": @YES, @"biometry": context.biometryType == LABiometryTypeFaceID ?
            @"face" : context.biometryType == LABiometryTypeTouchID ? @"touch" : @"none"});
    return 0;
}

static NSString *keychain_message(OSStatus status) {
    switch (status) {
        case errSecMissingEntitlement:
            return @"the app's signature lacks the keychain entitlement (errSecMissingEntitlement)";
        case errSecInteractionNotAllowed:
            return @"the Keychain is not available while the phone is locked";
        case errSecUserCanceled:
        case errSecAuthFailed:
            return @"not authenticated";
    }
    NSString *text = CFBridgingRelease(SecCopyErrorMessageString(status, NULL));
    return [NSString stringWithFormat:@"Keychain error %d%@%@", (int) status, text != nil ? @": " : @"", text ?: @""];
}

// --- termios secret ---

static NSString *secret_service(void) {
    return [NSBundle.mainBundle.bundleIdentifier ?: @"termios" stringByAppendingString:@".guest-secret"];
}

static bool valid_secret_name(const char *text) {
    size_t length = strlen(text);
    if (length == 0 || length > SECRET_NAME_LIMIT)
        return false;
    for (const char *p = text; *p; p++) {
        char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                c == '-'))
            return false;
    }
    return true;
}

static void secret_usage(int fd, const char *name) {
    dprintf(fd, "usage: %s set [-p] NAME    (value from stdin; -p or no readable stdin: a secure prompt)\n"
            "       %s get NAME | delete NAME | list\n", name, name);
}

// Asks for the value in a native secure text field when stdin cannot be read.
static NSString *prompt_secret(NSString *secret, int stderr_fd, const char *name, int *outcome) {
    __block NSString *value = nil;
    int status = guest_run_ui(GUEST_UI_DEFAULT_TIMEOUT, stderr_fd, name,
            ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
        UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"A Linux program asks"
                message:[NSString stringWithFormat:@"Enter the value to store as the secret \"%@\".", secret]
                preferredStyle:UIAlertControllerStyleAlert];
        [alert addTextFieldWithConfigurationHandler:^(UITextField *field) {
            field.secureTextEntry = YES;
        }];
        __weak UIAlertController *weakAlert = alert;
        [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel
                                                handler:^(UIAlertAction *action) { finish(1); }]];
        [alert addAction:[UIAlertAction actionWithTitle:@"Store" style:UIAlertActionStyleDefault
                                                handler:^(UIAlertAction *action) {
            value = weakAlert.textFields.firstObject.text ?: @"";
            finish(0);
        }]];
        [presenter presentViewController:alert animated:YES completion:nil];
        return alert;
    }, NULL);
    *outcome = status;
    return status == 0 ? value : nil;
}

int guest_secret_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        secret_usage(stdout_fd, name);
        dprintf(stdout_fd, "Stores secrets in the iOS Keychain on this device. get asks the device owner to\n"
                "authenticate every time; list prints names only.\n");
        return 0;
    }
    char *positional[argc > 0 ? argc : 1];
    int count;
    __block bool prompt = false;
    if (!only_options(argc, argv, "p", ^bool(char option, const char *value) { prompt = true; return true; },
            positional, &count) || count < 1) {
        secret_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    const char *action = positional[0];
    bool list = strcmp(action, "list") == 0;
    if ((list && count != 1) || (!list && (count != 2 || !valid_secret_name(positional[1])))) {
        secret_usage(stderr_fd, name);
        if (!list && count == 2)
            dprintf(stderr_fd, "%s: NAME is 1 to 128 letters, digits, '.', '_' or '-'\n", name);
        return GUEST_EXIT_USAGE;
    }
    NSString *secret = list ? nil : guest_string(positional[1]);
    // A value from stdin is read and its size checked first: one over the
    // limit is a usage error (status 2), not a request worth a prompt.
    bool set = strcmp(action, "set") == 0;
    NSData *value = nil;
    if (set && !prompt && stdin_fd >= 0) {
        value = guest_read_fd(stdin_fd, SECRET_LIMIT);
        if (value == nil) {
            if (guest_cancelled())
                return 1;
            dprintf(stderr_fd, "%s: cannot read stdin, or a value over 64 KiB\n", name);
            return GUEST_EXIT_USAGE;
        }
        if (value.length > SECRET_LIMIT) {
            dprintf(stderr_fd, "%s: a secret is at most 64 KiB\n", name);
            return GUEST_EXIT_USAGE;
        }
    }
    // Every action, before the Keychain is touched; for get the consent window
    // precedes the passive Face ID check.
    int denied = guest_policy_check(stderr_fd, name, GUEST_CAP_SECRET, "",
            [NSString stringWithFormat:@"%s %@", action, secret ?: @""].UTF8String);
    if (denied)
        return denied;
    NSMutableDictionary *query = [@{(__bridge id) kSecClass: (__bridge id) kSecClassGenericPassword,
            (__bridge id) kSecAttrService: secret_service()} mutableCopy];
    if (secret != nil)
        query[(__bridge id) kSecAttrAccount] = secret;

    if (list) {
        query[(__bridge id) kSecMatchLimit] = (__bridge id) kSecMatchLimitAll;
        query[(__bridge id) kSecReturnAttributes] = @YES;
        // Attributes only: reading them needs no authentication.
        CFTypeRef result = NULL;
        OSStatus status = SecItemCopyMatching((__bridge CFDictionaryRef) query, &result);
        NSMutableArray *names = [NSMutableArray array];
        if (status == errSecSuccess) {
            for (NSDictionary *item in (__bridge_transfer NSArray *) result)
                if ([item[(__bridge id) kSecAttrAccount] isKindOfClass:NSString.class])
                    [names addObject:item[(__bridge id) kSecAttrAccount]];
        } else if (status != errSecItemNotFound) {
            dprintf(stderr_fd, "%s: %s\n", name, keychain_message(status).UTF8String);
            return 1;
        }
        [names sortUsingSelector:@selector(compare:)];
        guest_print_json(stdout_fd, @{@"names": names});
        return 0;
    }
    if (strcmp(action, "delete") == 0) {
        OSStatus status = SecItemDelete((__bridge CFDictionaryRef) query);
        if (status != errSecSuccess && status != errSecItemNotFound) {
            dprintf(stderr_fd, "%s: %s\n", name, keychain_message(status).UTF8String);
            return 1;
        }
        guest_print_json(stdout_fd, @{@"deleted": @(status == errSecSuccess), @"name": secret});
        return status == errSecSuccess ? 0 : 1;
    }
    if (set) {
        // An existing value is replaced in place and never deleted first,
        // so a failure leaves it as it was. Check what makes the Keychain
        // unusable before prompting for a value: no passcode, or a locked
        // phone.
        LAContext *check = [LAContext new];
        if (![check canEvaluatePolicy:LAPolicyDeviceOwnerAuthentication error:nil]) {
            dprintf(stderr_fd, "%s: set a device passcode first; secrets need one\n", name);
            return GUEST_SECRET_EXIT_UNAVAILABLE;
        }
        __block BOOL unlocked = NO;
        guest_on_main(5, ^{
            unlocked = UIApplication.sharedApplication.protectedDataAvailable;
        });
        if (!unlocked) {
            dprintf(stderr_fd, "%s: the phone is locked\n", name);
            return GUEST_SECRET_EXIT_UNAVAILABLE;
        }
        if (value == nil) {
            int outcome = 1;
            NSString *typed = prompt_secret(secret, stderr_fd, name, &outcome);
            if (typed == nil)
                return outcome == 0 ? 1 : outcome;
            value = [typed dataUsingEncoding:NSUTF8StringEncoding];
        }
        if (value.length > SECRET_LIMIT) {
            dprintf(stderr_fd, "%s: a secret is at most 64 KiB\n", name);
            return GUEST_EXIT_USAGE;
        }
        CFErrorRef error = NULL;
        SecAccessControlRef access = SecAccessControlCreateWithFlags(NULL,
                kSecAttrAccessibleWhenUnlockedThisDeviceOnly, kSecAccessControlUserPresence, &error);
        if (access == NULL) {
            dprintf(stderr_fd, "%s: cannot create the access control\n", name);
            if (error != NULL)
                CFRelease(error);
            return 1;
        }
        NSMutableDictionary *item = [query mutableCopy];
        item[(__bridge id) kSecValueData] = value;
        item[(__bridge id) kSecAttrAccessControl] = (__bridge_transfer id) access;
        NSDictionary *existing = [query copy];
        OSStatus status = guest_secret_store(^int32_t {
            return SecItemAdd((__bridge CFDictionaryRef) item, NULL);
        }, ^int32_t {
            return SecItemUpdate((__bridge CFDictionaryRef) existing,
                    (__bridge CFDictionaryRef) @{(__bridge id) kSecValueData: value});
        });
        if (status != errSecSuccess) {
            dprintf(stderr_fd, "%s: %s; nothing was changed\n", name, keychain_message(status).UTF8String);
            return guest_secret_exit_status(status);
        }
        guest_print_json(stdout_fd, @{@"stored": @YES, @"name": secret, @"bytes": @(value.length)});
        return 0;
    }
    if (strcmp(action, "get") == 0) {
        if (!guest_foreground(3)) {
            dprintf(stderr_fd, "%s: Termios is not in the foreground\n", name);
            return GUEST_EXIT_BACKGROUND;
        }
        LAContext *context = [LAContext new];
        context.localizedReason = [NSString stringWithFormat:@"A Linux program asks to read the secret \"%@\"", secret];
        query[(__bridge id) kSecReturnData] = @YES;
        query[(__bridge id) kSecMatchLimit] = (__bridge id) kSecMatchLimitOne;
        query[(__bridge id) kSecUseAuthenticationContext] = context;
        // On a queue of its own, so this guest thread can still be cancelled
        // (the context is then invalidated, which ends the system prompt).
        dispatch_semaphore_t answered = dispatch_semaphore_create(0);
        __block OSStatus status = errSecUserCanceled;
        __block NSData *data = nil;
        NSDictionary *request = [query copy];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            CFTypeRef result = NULL;
            status = SecItemCopyMatching((__bridge CFDictionaryRef) request, &result);
            if (status == errSecSuccess)
                data = (__bridge_transfer NSData *) result;
            dispatch_semaphore_signal(answered);
        });
        if (!guest_wait(answered, 120)) {
            [context invalidate];
            dispatch_semaphore_wait(answered, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
            if (guest_cancelled())
                return 1;
            dprintf(stderr_fd, "%s: no answer within 120 s\n", name);
            return GUEST_EXIT_TIMEOUT;
        }
        if (status == errSecItemNotFound) {
            dprintf(stderr_fd, "%s: no secret named %s\n", name, positional[1]);
            return 1;
        }
        if (status != errSecSuccess) {
            dprintf(stderr_fd, "%s: %s\n", name, keychain_message(status).UTF8String);
            return 1;
        }
        const char *bytes = data.bytes;
        size_t remaining = data.length;
        while (remaining > 0) {
            ssize_t written = write(stdout_fd, bytes, remaining);
            if (written <= 0)
                break;
            bytes += written;
            remaining -= (size_t) written;
        }
        return remaining == 0 ? 0 : 1;
    }
    secret_usage(stderr_fd, name);
    return GUEST_EXIT_USAGE;
}

#endif
