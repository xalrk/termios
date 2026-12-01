// Built-in guest commands that reach iOS services, and their registration.
// Each runs as a native offload handler on the calling guest thread, with the
// guest's argv unchanged.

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
                "-a also allows other apps' URL schemes, except a fixed list that includes\n"
                "Shortcuts, installers, settings, termios, file and javascript.\n", name);
        return 0;
    }
    __block bool any_scheme = false;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "a", ^bool(char option, const char *value) {
        any_scheme = true;
        return true;
    }, positional);
    if (count != 1) {
        dprintf(stderr_fd, "usage: %s [-a] URL\n", name);
        return GUEST_EXIT_USAGE;
    }
    const char *address = positional[0];
    @autoreleasepool {
        NSURL *url = [NSURL URLWithString:guest_string(address)];
        NSString *refusal = guest_url_refusal(url, any_scheme);
        if (refusal != nil) {
            dprintf(stderr_fd, "%s: %s: %s\n", name, refusal.UTF8String, address);
            return GUEST_EXIT_USAGE;
        }
        // Permission check point: capability "open", target the URL (scheme and
        // host), after the scheme checks above and before anything is opened.
        if (!guest_foreground(3)) {
            dprintf(stderr_fd, "%s: TermiOS is not in the foreground\n", name);
            return GUEST_EXIT_BACKGROUND;
        }
        int status = guest_open_url(url, OPEN_TIMEOUT_SECONDS);
        if (status == GUEST_EXIT_TIMEOUT) {
            if (guest_cancelled())
                return 1;
            dprintf(stderr_fd, "%s: no answer from the system; the link may still open\n", name);
            return 0;
        }
        if (status != 0) {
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
        // A fixed subtitle marks the notification as coming from the guest.
        content.subtitle = @"From a Linux program";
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

// --- termios: one command with subcommands ---

// Interface versions of the commands, reported by termios info. A version
// changes when options, output or exit statuses change incompatibly or gain
// a feature a caller may need to detect.
NSDictionary<NSString *, NSNumber *> *guest_command_versions(void) {
    return @{
        @"termios": @1, @"version": @1, @"info": @3, @"open": @2, @"notify": @1, @"keepalive": @1,
        @"share": @2, @"open-in": @2, @"dialog": @2, @"say": @2, @"haptic": @1, @"shortcut": @2,
        @"preview": @2, @"install-ipa": @2, @"web": @1, @"pick": @1, @"camera": @1, @"contacts": @1,
        @"scan": @1, @"ocr": @1, @"barcode": @1, @"record": @2, @"listen": @2, @"voices": @1, @"torch": @1,
        @"brightness": @1, @"audio": @1, @"sensor": @1, @"network": @1, @"auth": @2, @"secret": @2, @"download": @1, @"serve": @1, @"facts": @1, @"selftest": @1, @"clipboard": @1,
        @"files": @1, @"mounts": @1, @"export": @1, @"quicklook": @1,
    };
}

// The optional parts of each subcommand, reported by termios info as
// "features" so callers can check for one before relying on it. Entries
// starting with "-" are options, "--" means the end-of-options marker is
// accepted, "stdin" that input can come from stdin, and other words are
// actions or forms. Entries are only ever added within one features version.
NSDictionary<NSString *, NSArray<NSString *> *> *guest_command_features(void) {
    return @{
        @"version": @[], @"info": @[], @"facts": @[],
        @"open": @[@"-a", @"--"],
        @"notify": @[@"-t", @"--"],
        @"keepalive": @[@"on", @"off", @"status"],
        @"share": @[@"-t", @"-T", @"--", @"stdin"],
        @"open-in": @[@"-T", @"--"],
        @"dialog": @[@"confirm", @"input", @"choose", @"-T", @"-d", @"--"],
        @"say": @[@"-n", @"-r", @"-l", @"--", @"stdin"],
        @"haptic": @[@"light", @"medium", @"heavy", @"success", @"warning", @"error", @"--"],
        @"shortcut": @[@"-i", @"-f", @"-p", @"-w", @"--"],
        @"preview": @[@"-s", @"-e", @"-w", @"-T", @"-c", @"-k", @"-p", @"--"],
        @"install-ipa": @[@"--via", @"share", @"livecontainer", @"sidestore", @"--launch"],
        @"web": @[@"open", @"goto", @"back", @"forward", @"reload", @"wait", @"click", @"type", @"fill", @"select",
                @"scroll", @"press", @"eval", @"text", @"html", @"query", @"snapshot", @"console", @"network",
                @"viewport", @"cookies", @"storage", @"show", @"hide", @"close", @"sessions", @"--session",
                @"--headless", @"--persistent", @"--viewport", @"--user-agent", @"-T"],
        @"pick": @[@"-v", @"-a", @"-n", @"-T", @"--"],
        @"camera": @[@"-c", @"-T", @"--"],
        @"contacts": @[@"-m", @"-T", @"--"],
        @"scan": @[@"-T", @"--"],
        @"ocr": @[@"-f", @"-l", @"--"],
        @"barcode": @[@"--"],
        @"record": @[@"-d", @"--"],
        @"listen": @[@"-d", @"-l", @"-o", @"-n", @"--"],
        @"voices": @[@"-l", @"--"],
        @"torch": @[@"on", @"off", @"status", @"LEVEL"],
        @"brightness": @[@"LEVEL"],
        @"audio": @[],
        @"sensor": @[@"-p", @"--"],
        @"network": @[],
        @"auth": @[@"-b", @"--"],
        @"secret": @[@"get", @"set", @"delete", @"list", @"-p", @"stdin"],
        @"download": @[@"-o", @"-T", @"--list", @"--collect", @"--forget", @"--"],
        @"serve": @[@"-p", @"-a", @"--"],
        @"selftest": @[@"--interactive", @"--resume", @"--no-memory", @"--quick"],
        @"clipboard": @[@"get", @"set", @"--", @"stdin"],
        @"files": @[@"-d", @"-m", @"-t", @"--to", @"--in-place", @"--at", @"--ro", @"--git", @"-T"],
        @"mounts": @[@"list", @"remove", @"refresh"],
        @"export": @[@"--to-files", @"-T", @"--"],
        @"quicklook": @[@"-T", @"--"],
    };
}

static int version_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s\nPrints the TermiOS version and build.\n", name);
        return 0;
    }
    if (argc != 1) {
        dprintf(stderr_fd, "usage: %s\n", name);
        return GUEST_EXIT_USAGE;
    }
    NSDictionary *bundle = NSBundle.mainBundle.infoDictionary;
    dprintf(stdout_fd, "TermiOS %s (%s)\n", [bundle[@"CFBundleShortVersionString"] UTF8String] ?: "?",
            [bundle[@"CFBundleVersion"] UTF8String] ?: "?");
    return 0;
}


static const struct {
    const char *name;
    native_handler_func handler;
    const char *summary;
} subcommands[] = {
    {"version", version_main, "print the TermiOS version and build"},
    {"info", guest_info_main, "print device and app facts as JSON"},
    {"open", open_main, "open a URL in the browser or, with -a, in another app"},
    {"notify", notify_main, "post a notification"},
    {"keepalive", keepalive_main, "keep TermiOS running in the background (on|off|status)"},
    {"share", guest_share_main, "share files or stdin with the share sheet"},
    {"open-in", guest_open_in_main, "offer a file to another app"},
    {"dialog", guest_dialog_main, "ask with an alert (confirm|input|choose)"},
    {"say", guest_say_main, "speak text"},
    {"haptic", guest_haptic_main, "play a haptic pattern"},
    {"shortcut", guest_shortcut_main, "run a Shortcut and print its result"},
    {"preview", guest_preview_main, "show a web page, with snapshot, script and console capture"},
    {"install-ipa", guest_install_ipa_main, "hand an app package to an installer app"},
    {"serve", guest_serve_main, "serve a guest directory over HTTP on 127.0.0.1"},
    {"clipboard", guest_clipboard_main, "print or replace the text on the clipboard (get|set)"},
    {"facts", guest_facts_main, "print the app's signature, entitlements, memory and permission states"},
    {"web", guest_web_main, "drive a web page for testing: open, click, type, wait, query, snapshot"},
    {"pick", guest_pick_main, "copy photos or videos the user picks into a directory"},
    {"camera", guest_camera_main, "take a photo; -c also reads barcodes and QR codes"},
    {"contacts", guest_contacts_main, "print the contacts the user picks"},
    {"scan", guest_scan_main, "scan a document with the camera into a PDF"},
    {"ocr", guest_ocr_main, "recognise text in an image file, on the device"},
    {"barcode", guest_barcode_main, "read barcodes and QR codes in an image file"},
    {"record", guest_record_main, "record from the microphone to a file"},
    {"listen", guest_listen_main, "transcribe speech from the microphone or an audio file"},
    {"voices", guest_voices_main, "list the speech voices"},
    {"torch", guest_torch_main, "switch the torch on or off"},
    {"brightness", guest_brightness_main, "print or set the screen brightness"},
    {"audio", guest_audio_main, "print the output volume and audio route"},
    {"sensor", guest_sensor_main, "print a motion, attitude, pressure and proximity reading"},
    {"network", guest_network_main, "print network interfaces and the current path"},
    {"auth", guest_auth_main, "ask the device owner to authenticate"},
    {"secret", guest_secret_main, "store and read secrets in the Keychain"},
    {"download", guest_download_main, "download a URL in the background, even while suspended"},
    {"files", guest_files_main, "copy in files the user picks in Files, or mount a folder"},
    {"mounts", guest_mounts_main, "list, refresh or remove folders mounted from Files"},
    {"export", guest_export_main, "save copies of files to a place the user picks in Files"},
    {"quicklook", guest_quicklook_main, "preview files with Quick Look"},
};

static void termios_usage(int fd) {
    dprintf(fd, "usage: termios SUBCOMMAND [ARGUMENTS]\n\n");
    for (size_t i = 0; i < sizeof(subcommands) / sizeof(subcommands[0]); i++)
        dprintf(fd, "  %-12s %s\n", subcommands[i].name, subcommands[i].summary);
    dprintf(fd, "  %-12s %s\n", "selftest", "check what works on this device and write a report (also doctor)");
    dprintf(fd, "  %-12s %s\n\n", "help", "print this list");
    dprintf(fd, "termios SUBCOMMAND -h shows the options of a subcommand.\n");
}

static int termios_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    const char *subcommand = argc >= 2 ? argv[1] : "";
    if (strcmp(subcommand, "help") == 0 || strcmp(subcommand, "-h") == 0 || strcmp(subcommand, "--help") == 0) {
        termios_usage(stdout_fd);
        return 0;
    }
    for (size_t i = 0; i < sizeof(subcommands) / sizeof(subcommands[0]); i++) {
        if (strcmp(subcommand, subcommands[i].name) != 0)
            continue;
        // The subcommand sees "termios NAME" as its own name in messages.
        char name[64];
        snprintf(name, sizeof(name), "termios %s", subcommands[i].name);
        char *saved = argv[1];
        argv[1] = name;
        int status = subcommands[i].handler(argc - 1, argv + 1, stdin_fd, stdout_fd, stderr_fd);
        argv[1] = saved;
        return status;
    }
    if (subcommand[0] != '\0')
        dprintf(stderr_fd, "termios: unknown subcommand '%s'\n", subcommand);
    termios_usage(stderr_fd);
    return GUEST_EXIT_USAGE;
}

// --- Registration ---

struct guest_command {
    const char *name;
    native_handler_func handler;
};

static const struct guest_command guest_commands[] = {
    {"termios", termios_main},
    {"termios-version", version_main},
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
    {"termios-install-ipa", guest_install_ipa_main},
};

static int guest_command_main(void *context, const char *guest_file, int argc, char **argv,
        int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) guest_file;
    const struct guest_command *command = context;
    // Handlers keep an array of argc pointers on the guest thread's stack.
    if (argc > GUEST_ARGUMENT_LIMIT) {
        dprintf(stderr_fd, "%s: more than %d arguments\n", command->name, GUEST_ARGUMENT_LIMIT);
        return GUEST_EXIT_USAGE;
    }
    return guest_run_cancellable(command->handler, argc, argv, stdin_fd, stdout_fd, stderr_fd);
}

// Output is forwarded byte for byte (JSON and files written to stdout stay
// intact), only /usr/local/bin/NAME runs the command, so a guest program of
// the same name elsewhere is never shadowed, and argv arrives exactly as the
// guest gave it, without host-path rewriting or a process-wide chdir.
// "termios selftest" and "termios doctor" run the self-test script in the
// guest: the native dispatcher declines them, so the exec falls back to the
// guest file /usr/local/bin/termios, which the app installs as a small
// dispatcher script.
static bool termios_accept(void *context, const char *first) {
    (void) context;
    return first == NULL || (strcmp(first, "selftest") != 0 && strcmp(first, "doctor") != 0);
}

static const char termios_script[] =
    "#!/bin/sh\n"
    "# TermiOS-managed: the termios command. The app runs every subcommand itself\n"
    "# except the self-test; TermiOS rewrites this file at startup.\n"
    "case \"$1\" in\n"
    "selftest|doctor) shift; exec /bin/sh /usr/local/share/termios/selftest.sh \"$@\" ;;\n"
    "esac\n"
    "echo 'termios: the command provided by the app is unavailable' >&2\n"
    "exit 127\n";

// The Termux:API compatibility commands (docs/TERMUX_COMPAT.md): one shared
// script and a small termux-NAME launcher for each. termux-clipboard-get/-set
// and the wake-lock commands come from elsewhere and are not listed here.
static const char *const termux_commands[] = {
    "notification", "notification-remove", "toast", "open", "open-url", "share", "dialog", "battery-status",
    "brightness", "vibrate", "torch", "tts-engines", "tts-speak", "speech-to-text", "location", "sensor",
    "camera-photo", "microphone-record", "download", "fingerprint", "storage-get", "setup-storage", "info",
    "reload-settings", "change-repo", "wifi-connectioninfo", "wifi-scaninfo", "wifi-enable", "telephony-call",
    "telephony-cellinfo", "telephony-deviceinfo", "sms-list", "sms-send", "sms-inbox", "contact-list",
    "call-log", "media-player", "infrared-frequencies", "infrared-transmit", "nfc", "usb", "wake-lock",
    "wake-unlock",
};

static void install_launcher(const char *path, const char *command) {
    char script[512];
    int length = snprintf(script, sizeof(script), "#!/bin/sh\n"
            "# TermiOS-managed: %s, from the Termux:API compatibility commands.\n"
            "exec /bin/sh /usr/local/share/termios/termux-compat.sh %s \"$@\"\n", path, command);
    if (length > 0 && (size_t) length < sizeof(script))
        native_command_install_managed(path, script, (size_t) length, true);
}

static void install_guest_files(void) {
    native_command_install_managed("/usr/local/bin/termios", termios_script, sizeof(termios_script) - 1, true);
    NSString *path = [NSBundle.mainBundle pathForResource:@"termios-selftest" ofType:@"sh"];
    NSData *script = path != nil ? [NSData dataWithContentsOfFile:path] : nil;
    if (script != nil)
        native_command_install_managed("/usr/local/share/termios/selftest.sh", script.bytes, script.length, true);
    path = [NSBundle.mainBundle pathForResource:@"termux-compat" ofType:@"sh"];
    script = path != nil ? [NSData dataWithContentsOfFile:path] : nil;
    if (script == nil)
        return;
    native_command_install_managed("/usr/local/share/termios/termux-compat.sh", script.bytes, script.length, true);
    for (size_t i = 0; i < sizeof(termux_commands) / sizeof(termux_commands[0]); i++) {
        char launcher[128];
        snprintf(launcher, sizeof(launcher), "/usr/local/bin/termux-%s", termux_commands[i]);
        install_launcher(launcher, termux_commands[i]);
    }
    install_launcher("/usr/local/bin/pkg", "pkg");
}

void guest_commands_init(void) {
    // Copies made for share, open-in and install-ipa by a session that ended
    // before it could remove them.
    NSString *temporary = NSTemporaryDirectory();
    for (NSString *entry in [NSFileManager.defaultManager contentsOfDirectoryAtPath:temporary error:nil]) {
        if ([entry hasPrefix:@"termios-"])
            [NSFileManager.defaultManager removeItemAtPath:[temporary stringByAppendingPathComponent:entry] error:nil];
    }
    for (size_t i = 0; i < sizeof(guest_commands) / sizeof(guest_commands[0]); i++) {
        if (native_offload_add_context_handler(guest_commands[i].name, guest_command_main,
                (void *) &guest_commands[i],
                NATIVE_HANDLER_EXACT_OUTPUT | NATIVE_HANDLER_LOCAL_BIN | NATIVE_HANDLER_GUEST_ARGS) != 0) {
            NSLog(@"guest command: cannot register %s", guest_commands[i].name);
            continue;
        }
        native_command_install_stub(guest_commands[i].name);
    }
    guest_web_prepare();
    native_offload_set_context_accept("termios", termios_accept);
    install_guest_files();
}

#endif
