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
    // Permission check point: capability "torch", target the action, after
    // parsing and before the torch is touched.
    if (level >= 0 && !guest_foreground(3)) {
        dprintf(stderr_fd, "%s: TermiOS is not in the foreground\n", name);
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
        dprintf(stdout_fd, "usage: %s [LEVEL]\nPrints, or sets (0 to 1), the screen brightness while TermiOS is "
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
        // Permission check point: capability "brightness", target the level,
        // after parsing and before the screen is changed.
        if (!guest_foreground(3)) {
            dprintf(stderr_fd, "%s: TermiOS is not in the foreground\n", name);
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
    // Permission check point: capability "audio-info", target "route", after
    // parsing and before the session is read.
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
        dprintf(stdout_fd, "usage: %s [-p]\nPrints one reading of motion, attitude, magnetic field and proximity;\n"
                "-p adds barometric pressure (asks for motion access the first time).\n", name);
        return 0;
    }
    __block bool pressure = false;
    char *positional[argc > 0 ? argc : 1];
    int count;
    if (!only_options(argc, argv, "p", ^bool(char option, const char *value) { pressure = true; return true; },
            positional, &count) || count != 0) {
        dprintf(stderr_fd, "usage: %s [-p]\n", name);
        return GUEST_EXIT_USAGE;
    }
    // Permission check point: capability "sensor", target "motion" (and
    // "pressure" with -p), after parsing and before any sensor starts.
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
            output[@"attitude"] = @{@"roll": @(sample.attitude.roll), @"pitch": @(sample.attitude.pitch),
                    @"yaw": @(sample.attitude.yaw)};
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
    // Permission check point: capability "network-info", target "interfaces",
    // after parsing and before anything is read.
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

static int confirm_owner_action(NSString *title, NSString *detail, int stderr_fd, const char *name);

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
    // Permission check point: capability "auth", target the reason text,
    // after parsing and before the system prompt. The reason is free guest
    // text, so it identifies nothing; a broker should key a grant on the
    // calling program rather than on the reason.
    if (!guest_foreground(3)) {
        dprintf(stderr_fd, "%s: TermiOS is not in the foreground\n", name);
        return GUEST_EXIT_BACKGROUND;
    }
    LAContext *context = [LAContext new];
    LAPolicy policy = biometric ? LAPolicyDeviceOwnerAuthenticationWithBiometrics : LAPolicyDeviceOwnerAuthentication;
    NSError *error = nil;
    if (![context canEvaluatePolicy:policy error:&error]) {
        dprintf(stderr_fd, "%s: %s\n", name, error.localizedDescription.UTF8String ?: "authentication unavailable");
        return 1;
    }
    int confirmed = confirm_owner_action(@"Confirm with your identity?", line, stderr_fd, name);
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

// Face ID succeeds while the owner simply looks at the phone and shows no
// reason text, so a request is first shown in an alert of the app's own that
// needs a deliberate tap (Continue is enabled after a moment). Until the
// permission broker's consent window takes over at the check points, this is
// what turns "the owner is present" into "the owner agreed to this".
static int confirm_owner_action(NSString *title, NSString *detail, int stderr_fd, const char *name) {
    return guest_run_ui(GUEST_UI_DEFAULT_TIMEOUT, stderr_fd, name,
            ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
        UIAlertController *alert = [UIAlertController alertControllerWithTitle:title
                message:[detail stringByAppendingString:@"\n\nThis request comes from a program in the Linux guest."]
                preferredStyle:UIAlertControllerStyleAlert];
        UIAlertAction *cancel = [UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel
                                                       handler:^(UIAlertAction *action) { finish(1); }];
        UIAlertAction *proceed = [UIAlertAction actionWithTitle:@"Continue" style:UIAlertActionStyleDefault
                                                        handler:^(UIAlertAction *action) { finish(0); }];
        proceed.enabled = NO;
        [alert addAction:cancel];
        [alert addAction:proceed];
        alert.preferredAction = cancel;
        [presenter presentViewController:alert animated:YES completion:^{
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (0.6 * NSEC_PER_SEC)),
                    dispatch_get_main_queue(), ^{
                proceed.enabled = YES;
            });
        }];
        return alert;
    }, NULL);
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
    // Permission check point: capability "secret", target the action and NAME,
    // after parsing and before the Keychain is touched.
    NSString *secret = list ? nil : guest_string(positional[1]);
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
    if (strcmp(action, "set") == 0) {
        // The old value is deleted before the new one is added, so check
        // first what would make the add fail: no passcode, or a locked phone.
        LAContext *check = [LAContext new];
        if (![check canEvaluatePolicy:LAPolicyDeviceOwnerAuthentication error:nil]) {
            dprintf(stderr_fd, "%s: set a device passcode first; secrets need one\n", name);
            return 1;
        }
        __block BOOL unlocked = NO;
        guest_on_main(5, ^{
            unlocked = UIApplication.sharedApplication.protectedDataAvailable;
        });
        if (!unlocked) {
            dprintf(stderr_fd, "%s: the phone is locked\n", name);
            return 1;
        }
        NSData *value = nil;
        if (prompt || stdin_fd < 0) {
            int outcome = 1;
            NSString *typed = prompt_secret(secret, stderr_fd, name, &outcome);
            if (typed == nil)
                return outcome == 0 ? 1 : outcome;
            value = [typed dataUsingEncoding:NSUTF8StringEncoding];
        } else {
            value = guest_read_fd(stdin_fd, SECRET_LIMIT);
            if (value == nil) {
                if (guest_cancelled())
                    return 1;
                dprintf(stderr_fd, "%s: cannot read stdin, or a value over 64 KiB\n", name);
                return GUEST_EXIT_USAGE;
            }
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
        SecItemDelete((__bridge CFDictionaryRef) query);
        NSMutableDictionary *item = [query mutableCopy];
        item[(__bridge id) kSecValueData] = value;
        item[(__bridge id) kSecAttrAccessControl] = (__bridge_transfer id) access;
        OSStatus status = SecItemAdd((__bridge CFDictionaryRef) item, NULL);
        if (status != errSecSuccess) {
            dprintf(stderr_fd, "%s: %s\n", name, keychain_message(status).UTF8String);
            return 1;
        }
        guest_print_json(stdout_fd, @{@"stored": @YES, @"name": secret, @"bytes": @(value.length)});
        return 0;
    }
    if (strcmp(action, "get") == 0) {
        if (!guest_foreground(3)) {
            dprintf(stderr_fd, "%s: TermiOS is not in the foreground\n", name);
            return GUEST_EXIT_BACKGROUND;
        }
        int confirmed = confirm_owner_action(@"Read a secret?",
                [NSString stringWithFormat:@"A Linux program asks to read the secret \"%@\".", secret], stderr_fd, name);
        if (confirmed != 0)
            return confirmed;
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
