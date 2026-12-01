// Built-in guest commands that reach iOS services: opening web links,
// posting notifications and keeping the app running in the background. Each runs as a legacy native offload handler on the
// calling guest thread, so arguments that begin with "/" arrive as host paths.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <CoreLocation/CoreLocation.h>
#import <UserNotifications/UserNotifications.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "GuestCommands.h"
#include "LocationKeepAlive.h"
#include "NativeProgram.h"
#include "kernel/native_offload.h"

#define EXIT_USAGE 2
#define OPEN_TIMEOUT_SECONDS 10
#define AUTHORIZATION_TIMEOUT_SECONDS 120
#define NOTIFY_TIMEOUT_SECONDS 10

static const char *command_name(char **argv) {
    const char *name = strrchr(argv[0], '/');
    return name != NULL ? name + 1 : argv[0];
}

static bool wait_seconds(dispatch_semaphore_t semaphore, int64_t seconds) {
    return dispatch_semaphore_wait(semaphore, dispatch_time(DISPATCH_TIME_NOW, seconds * (int64_t) NSEC_PER_SEC)) == 0;
}

// Guest arguments need not be UTF-8; never let a conversion return nil.
static NSString *argument_string(const char *argument) {
    NSString *string = [NSString stringWithUTF8String:argument];
    return string != nil ? string : [NSString stringWithCString:argument encoding:NSISOLatin1StringEncoding];
}

// --- termios-open, xdg-open ---

static int open_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    (void) stdout_fd;
    const char *name = command_name(argv);
    if (argc != 2) {
        dprintf(stderr_fd, "usage: %s URL\n", name);
        return EXIT_USAGE;
    }
    @autoreleasepool {
        NSURL *url = [NSURL URLWithString:argument_string(argv[1])];
        NSString *scheme = url.scheme.lowercaseString;
        if (url == nil || !([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"])) {
            dprintf(stderr_fd, "%s: only http and https URLs can be opened: %s\n", name, argv[1]);
            return EXIT_USAGE;
        }
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block BOOL opened = NO;
        dispatch_async(dispatch_get_main_queue(), ^{
            [UIApplication.sharedApplication openURL:url options:@{} completionHandler:^(BOOL success) {
                opened = success;
                dispatch_semaphore_signal(done);
            }];
        });
        if (!wait_seconds(done, OPEN_TIMEOUT_SECONDS)) {
            dprintf(stderr_fd, "%s: no answer from the system; the link may still open\n", name);
            return 0;
        }
        if (!opened) {
            dprintf(stderr_fd, "%s: the system did not open %s\n", name, argv[1]);
            return 1;
        }
    }
    return 0;
}

// --- termios-notify ---

@interface TermiosNotificationPresenter : NSObject <UNUserNotificationCenterDelegate>
@end

@implementation TermiosNotificationPresenter

- (void)userNotificationCenter:(UNUserNotificationCenter *)center
       willPresentNotification:(UNNotification *)notification
         withCompletionHandler:(void (^)(UNNotificationPresentationOptions))completionHandler {
    if (@available(iOS 14.0, *))
        completionHandler(UNNotificationPresentationOptionBanner | UNNotificationPresentationOptionList |
                UNNotificationPresentationOptionSound);
    else
        completionHandler(UNNotificationPresentationOptionSound);
}

@end

// The notification center keeps a weak reference to its delegate.
static TermiosNotificationPresenter *notification_presenter;

static int notify_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    (void) stdout_fd;
    const char *name = command_name(argv);
    const char *title = "TermiOS";
    int first = 1;
    if (first < argc && strcmp(argv[first], "-t") == 0) {
        if (first + 1 >= argc) {
            dprintf(stderr_fd, "usage: %s [-t TITLE] MESSAGE...\n", name);
            return EXIT_USAGE;
        }
        title = argv[first + 1];
        first += 2;
    }
    if (first < argc && strcmp(argv[first], "--") == 0)
        first++;
    if (first >= argc) {
        dprintf(stderr_fd, "usage: %s [-t TITLE] MESSAGE...\n", name);
        return EXIT_USAGE;
    }
    @autoreleasepool {
        NSMutableArray<NSString *> *words = [NSMutableArray array];
        for (int i = first; i < argc; i++)
            [words addObject:argument_string(argv[i])];

        UNUserNotificationCenter *center = UNUserNotificationCenter.currentNotificationCenter;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (notification_presenter == nil)
                notification_presenter = [TermiosNotificationPresenter new];
            if (center.delegate == nil)
                center.delegate = notification_presenter;
        });

        // Asks the user on first use; later calls return the stored decision.
        dispatch_semaphore_t authorized = dispatch_semaphore_create(0);
        __block BOOL granted = NO;
        __block NSString *authorizationError = nil;
        [center requestAuthorizationWithOptions:UNAuthorizationOptionAlert | UNAuthorizationOptionSound
                              completionHandler:^(BOOL allowed, NSError *error) {
            granted = allowed;
            authorizationError = error.localizedDescription;
            dispatch_semaphore_signal(authorized);
        }];
        if (!wait_seconds(authorized, AUTHORIZATION_TIMEOUT_SECONDS)) {
            dprintf(stderr_fd, "%s: no answer to the notification permission request\n", name);
            return 1;
        }
        if (!granted) {
            dprintf(stderr_fd, "%s: notifications are not allowed for this app%s%s; enable them in Settings\n",
                    name, authorizationError != nil ? ": " : "",
                    authorizationError != nil ? authorizationError.UTF8String : "");
            return 1;
        }

        UNMutableNotificationContent *content = [UNMutableNotificationContent new];
        content.title = argument_string(title);
        content.body = [words componentsJoinedByString:@" "];
        content.sound = UNNotificationSound.defaultSound;
        UNNotificationRequest *request = [UNNotificationRequest requestWithIdentifier:NSUUID.UUID.UUIDString
                                                                              content:content
                                                                              trigger:nil];
        dispatch_semaphore_t posted = dispatch_semaphore_create(0);
        __block NSString *postError = nil;
        [center addNotificationRequest:request withCompletionHandler:^(NSError *error) {
            postError = error.localizedDescription;
            dispatch_semaphore_signal(posted);
        }];
        if (!wait_seconds(posted, NOTIFY_TIMEOUT_SECONDS)) {
            dprintf(stderr_fd, "%s: no answer from the notification system\n", name);
            return 1;
        }
        if (postError != nil) {
            dprintf(stderr_fd, "%s: %s\n", name, postError.UTF8String);
            return 1;
        }
    }
    return 0;
}

// --- termios-keepalive ---

static const char *authorization_name(int status) {
    switch (status) {
        case kCLAuthorizationStatusNotDetermined: return "not determined";
        case kCLAuthorizationStatusRestricted: return "restricted";
        case kCLAuthorizationStatusDenied: return "denied";
        case kCLAuthorizationStatusAuthorizedAlways: return "always";
        case kCLAuthorizationStatusAuthorizedWhenInUse: return "when in use";
        default: return "unknown";
    }
}

static int keepalive_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = command_name(argv);
    const char *action = argc == 2 ? argv[1] : "";
    if (strcmp(action, "on") == 0) {
        location_keepalive_set(true);
    } else if (strcmp(action, "off") == 0) {
        location_keepalive_set(false);
    } else if (strcmp(action, "status") != 0) {
        dprintf(stderr_fd, "usage: %s on|off|status\n", name);
        return EXIT_USAGE;
    }
    struct location_keepalive_state state;
    location_keepalive_get(&state);
    dprintf(stdout_fd, "keep-alive: %s\n", state.enabled ? "on" : "off");
    dprintf(stdout_fd, "location permission: %s\n", authorization_name(state.authorization));
    const char *session = "not held";
    if (@available(iOS 17.0, *)) {
        if (state.session)
            session = "held";
    } else {
        session = "not available before iOS 17";
    }
    dprintf(stdout_fd, "background activity session: %s\n", session);
    if (state.latest_age >= 0)
        dprintf(stdout_fd, "latest location update: %.0f s ago\n", state.latest_age);
    else
        dprintf(stdout_fd, "latest location update: none\n");
    return 0;
}

// --- Registration ---

static const struct {
    const char *name;
    native_handler_func handler;
} guest_commands[] = {
    {"termios-open", open_main},
    {"xdg-open", open_main},
    {"termios-notify", notify_main},
    {"termios-keepalive", keepalive_main},
};

void guest_commands_init(void) {
    for (size_t i = 0; i < sizeof(guest_commands) / sizeof(guest_commands[0]); i++) {
        if (native_offload_add_handler(guest_commands[i].name, guest_commands[i].handler) != 0) {
            NSLog(@"guest command: cannot register %s", guest_commands[i].name);
            continue;
        }
        native_command_install_stub(guest_commands[i].name);
    }
}

#endif
