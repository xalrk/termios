// Built-in guest commands that reach iOS services, and their registration.
// Each runs as a legacy native offload handler on the calling guest thread, so
// arguments that begin with "/" arrive as host paths.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <CoreLocation/CoreLocation.h>
#import <UserNotifications/UserNotifications.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "GuestCommands.h"
#import "GuestCommandsSupport.h"
#import "GuestFiles.h"
#include "LocationKeepAlive.h"
#include "NativeProgram.h"
#include "kernel/native_offload.h"

#define OPEN_TIMEOUT_SECONDS 10
#define AUTHORIZATION_TIMEOUT_SECONDS 120
#define NOTIFY_TIMEOUT_SECONDS 10

// --- termios-open, xdg-open ---

static int open_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s [-a] URL\nOpens an http or https URL in the system browser;\n"
                "-a also allows other apps' URL schemes, except file: and javascript:.\n", name);
        return 0;
    }
    bool any_scheme = argc == 3 && strcmp(argv[1], "-a") == 0;
    if (argc != 2 + any_scheme) {
        dprintf(stderr_fd, "usage: %s [-a] URL\n", name);
        return GUEST_EXIT_USAGE;
    }
    const char *address = argv[argc - 1];
    @autoreleasepool {
        NSURL *url = [NSURL URLWithString:guest_string(address)];
        NSString *scheme = url.scheme.lowercaseString;
        bool web = [scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"];
        bool forbidden = scheme.length == 0 || [scheme isEqualToString:@"file"] ||
                [scheme isEqualToString:@"javascript"];
        if (url == nil || forbidden || !(web || any_scheme)) {
            if (any_scheme)
                dprintf(stderr_fd, "%s: not a URL that can be opened (file: and javascript: are refused): %s\n",
                        name, address);
            else
                dprintf(stderr_fd, "%s: only http and https URLs can be opened without -a: %s\n", name, address);
            return GUEST_EXIT_USAGE;
        }
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block BOOL opened = NO;
        dispatch_async(dispatch_get_main_queue(), ^{
            [UIApplication.sharedApplication openURL:url options:@{} completionHandler:^(BOOL success) {
                opened = success;
                dispatch_semaphore_signal(done);
            }];
        });
        if (!guest_wait(done, OPEN_TIMEOUT_SECONDS)) {
            if (guest_cancelled())
                return 1;
            dprintf(stderr_fd, "%s: no answer from the system; the link may still open\n", name);
            return 0;
        }
        if (!opened) {
            dprintf(stderr_fd, "%s: the system did not open %s\n", name, address);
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
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s [-t TITLE] MESSAGE...\nPosts a local notification.\n", name);
        return 0;
    }
    const char *title = "TermiOS";
    int first = 1;
    if (first < argc && strcmp(argv[first], "-t") == 0) {
        if (first + 1 >= argc) {
            dprintf(stderr_fd, "usage: %s [-t TITLE] MESSAGE...\n", name);
            return GUEST_EXIT_USAGE;
        }
        title = argv[first + 1];
        first += 2;
    }
    if (first < argc && strcmp(argv[first], "--") == 0)
        first++;
    if (first >= argc) {
        dprintf(stderr_fd, "usage: %s [-t TITLE] MESSAGE...\n", name);
        return GUEST_EXIT_USAGE;
    }
    @autoreleasepool {
        NSMutableArray<NSString *> *words = [NSMutableArray array];
        for (int i = first; i < argc; i++)
            [words addObject:guest_string(argv[i])];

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
        if (!guest_wait(authorized, AUTHORIZATION_TIMEOUT_SECONDS)) {
            if (guest_cancelled())
                return 1;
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
        content.title = guest_string(title);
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
        if (!guest_wait(posted, NOTIFY_TIMEOUT_SECONDS)) {
            if (guest_cancelled())
                return 1;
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
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s on|off|status\nKeeps the app running in the background.\n", name);
        return 0;
    }
    const char *action = argc == 2 ? argv[1] : "";
    if (strcmp(action, "on") == 0) {
        location_keepalive_set(true);
    } else if (strcmp(action, "off") == 0) {
        location_keepalive_set(false);
    } else if (strcmp(action, "status") != 0) {
        dprintf(stderr_fd, "usage: %s on|off|status\n", name);
        return GUEST_EXIT_USAGE;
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

struct guest_command {
    const char *name;
    native_handler_func handler;
};

static const struct guest_command guest_commands[] = {
    {"termios-open", open_main},
    {"xdg-open", open_main},
    {"termios-notify", notify_main},
    {"termios-keepalive", keepalive_main},
    {"termios-info", guest_info_main},
    {"termios-share", guest_share_main},
    {"termios-open-in", guest_open_in_main},
    {"termios-dialog", guest_dialog_main},
    {"termios-say", guest_say_main},
    {"termios-haptic", guest_haptic_main},
    {"termios-shortcut", guest_shortcut_main},
    {"termios-preview", guest_preview_main},
    {"termios-pick", guest_pick_main},
    {"termios-mounts", guest_mounts_main},
    {"termios-export", guest_export_main},
    {"termios-quicklook", guest_quicklook_main},
};

static int guest_command_main(void *context, const char *guest_file, int argc, char **argv,
        int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) guest_file;
    const struct guest_command *command = context;
    return guest_run_cancellable(command->handler, argc, argv, stdin_fd, stdout_fd, stderr_fd);
}

// Output is forwarded byte for byte (JSON and files written to stdout stay
// intact), and only /usr/local/bin/NAME runs the command, so a guest program
// of the same name elsewhere is never shadowed.
void guest_commands_init(void) {
    for (size_t i = 0; i < sizeof(guest_commands) / sizeof(guest_commands[0]); i++) {
        if (native_offload_add_context_handler(guest_commands[i].name, guest_command_main,
                (void *) &guest_commands[i], NATIVE_HANDLER_EXACT_OUTPUT | NATIVE_HANDLER_LOCAL_BIN) != 0) {
            NSLog(@"guest command: cannot register %s", guest_commands[i].name);
            continue;
        }
        native_command_install_stub(guest_commands[i].name);
    }
}

#endif
