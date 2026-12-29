// Built-in guest commands that reach iOS services, and their registration.
// Each runs as a native offload handler on the calling guest thread, with the
// guest's argv unchanged.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "GuestCommands.h"
#include "TermiosDispatch.h"
#import "GuestCommandsSupport.h"
#import "KeepAlive.h"
#import "GuestFiles.h"
#import "GuestPolicy.h"
#import "GuestJit.h"
#include "NativeProgram.h"
#import "GuestImage.h"
#import "DevMode.h"
#import "SessionsDashboard.h"
#include "kernel/native_offload.h"

#define OPEN_TIMEOUT_SECONDS 10

// --- termios open, xdg-open ---

static int open_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        guest_printf(stdout_fd, "usage: %s [-a] URL\nOpens an http or https URL in the system browser;\n"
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
        guest_printf(stderr_fd, "usage: %s [-a] URL\n", name);
        return GUEST_EXIT_USAGE;
    }
    const char *address = positional[0];
    @autoreleasepool {
        NSURL *url = [NSURL URLWithString:guest_string(address)];
        NSString *refusal = guest_url_refusal(url, any_scheme);
        if (refusal != nil) {
            guest_printf(stderr_fd, "%s: %s: %s\n", name, refusal.UTF8String, address);
            return GUEST_EXIT_USAGE;
        }
        int denied = guest_policy_check_open_url(stderr_fd, name, address, any_scheme, &url);
        if (denied)
            return denied;
        if (!guest_foreground(3)) {
            guest_printf(stderr_fd, "%s: Termios is not in the foreground\n", name);
            return GUEST_EXIT_BACKGROUND;
        }
        int status = guest_open_url(url, OPEN_TIMEOUT_SECONDS);
        if (status == GUEST_EXIT_TIMEOUT) {
            if (guest_cancelled())
                return 1;
            guest_printf(stderr_fd, "%s: no answer from the system; the link may still open\n", name);
            return 0;
        }
        if (status != 0) {
            guest_printf(stderr_fd, "%s: the system did not open %s\n", name, address);
            return 1;
        }
    }
    return 0;
}

// --- termios: one command with subcommands ---

// Interface versions of the commands, reported by termios info. A version
// changes when options, output or exit statuses change incompatibly or gain
// a feature a caller may need to detect.
NSDictionary<NSString *, NSNumber *> *guest_command_versions(void) {
    return @{
        @"termios": @2, @"version": @1, @"info": @3, @"open": @2, @"notify": @2, @"keepalive": @2,
        @"share": @2, @"open-in": @2, @"dialog": @2, @"say": @2, @"haptic": @1, @"shortcut": @2,
        @"preview": @2, @"install-ipa": @2, @"web": @1, @"pick": @2, @"camera": @1, @"contacts": @1,
        @"scan": @1, @"ocr": @2, @"barcode": @1, @"record": @2, @"listen": @2, @"voices": @1, @"torch": @1,
        @"brightness": @1, @"audio": @1, @"sensor": @1, @"network": @1, @"auth": @2, @"secret": @2, @"download": @1,
        @"serve": @1, @"facts": @1, @"selftest": @1, @"clipboard": @2, @"files": @1, @"mounts": @1, @"export": @1,
        @"quicklook": @1, @"permissions": @1, @"convert-image": @1, @"diff": @1, @"ssh-key": @1, @"jit-exec": @1,
        @"media": @1, @"midi": @1, @"dev": @1, @"sessions": @1, @"location": @1, @"ble": @1,
        @"toast": @1, @"sms": @1,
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
        @"notify": @[@"-t", @"--title", @"--subtitle", @"--id", @"--group", @"--sound", @"--silent", @"--level",
                @"--badge", @"--progress", @"--ask", @"--option", @"--reply", @"--reply-label", @"--placeholder",
                @"--no-auth", @"--wait", @"--collect", @"--json", @"--list", @"--remove", @"--clear", @"--",
                @"--tap", @"--image"],
        @"keepalive": @[@"on", @"off", @"status", @"doctor", @"mode", @"set", @"job", @"gaps", @"wait-event",
                @"memory", @"last-exit", @"schedule", @"location-data", @"--for", @"--while-busy", @"--json"],
        @"share": @[@"-t", @"-T", @"--", @"stdin"],
        @"open-in": @[@"-T", @"--"],
        @"dialog": @[@"confirm", @"input", @"choose", @"checkbox", @"date", @"time", @"counter", @"-T", @"-d", @"-r",
                @"--"],
        @"say": @[@"-n", @"-r", @"-l", @"--", @"stdin", @"-p", @"-v", @"--stop"],
        @"haptic": @[@"light", @"medium", @"heavy", @"success", @"warning", @"error", @"--", @"-d", @"--duration"],
        @"shortcut": @[@"-i", @"-f", @"-p", @"-w", @"--"],
        @"preview": @[@"-s", @"-e", @"-w", @"-T", @"-c", @"-k", @"-p", @"--"],
        @"install-ipa": @[@"--via", @"share", @"livecontainer", @"sidestore", @"--launch"],
        @"web": @[@"open", @"goto", @"back", @"forward", @"reload", @"wait", @"click", @"type", @"fill", @"select",
                @"scroll", @"press", @"eval", @"text", @"html", @"query", @"snapshot", @"console", @"network",
                @"viewport", @"cookies", @"storage", @"show", @"hide", @"close", @"sessions", @"--session",
                @"--headless", @"--persistent", @"--viewport", @"--user-agent", @"-T"],
        @"pick": @[@"-v", @"-a", @"-n", @"-T", @"--jpeg", @"--png", @"--max-edge", @"--strip-location", @"--"],
        @"convert-image": @[@"--jpeg", @"--png", @"--max-edge", @"--strip-location", @"--"],
        @"diff": @[@"-", @"stdin"],
        @"camera": @[@"-c", @"-T", @"--", @"-f", @"--front", @"--list", @"--capture", @"--device"],
        @"contacts": @[@"-m", @"-T", @"--", @"--all"],
        @"scan": @[@"-T", @"--"],
        @"ocr": @[@"-f", @"-l", @"--fast", @"--lang", @"--json", @"stdin", @"--"],
        @"barcode": @[@"stdin", @"--"],
        @"record": @[@"-d", @"--", @"--banner", @"--bitrate", @"--rate", @"--channels", @"--status", @"--stop"],
        @"listen": @[@"-d", @"-l", @"-o", @"-n", @"--partial", @"--"],
        @"voices": @[@"-l", @"--"],
        @"media": @[@"play", @"pause", @"resume", @"stop", @"info"],
        @"midi": @[@"list", @"monitor", @"send", @"--json", @"--note", @"--velocity", @"--channel", @"--ms", @"--"],
        @"torch": @[@"on", @"off", @"status", @"LEVEL"],
        @"brightness": @[@"LEVEL"],
        @"audio": @[],
        @"sensor": @[@"-p", @"--", @"-s", @"--steps"],
        @"toast": @[@"-s", @"-b", @"-c", @"-g", @"--"],
        @"sms": @[@"-n", @"-T", @"--", @"stdin"],
        @"location": @[@"--last", @"--watch", @"-T", @"--"],
        @"ble": @[@"scan", @"info", @"read", @"write", @"notify", @"uart", @"-d", @"-T", @"--service", @"--json",
                @"--raw", @"--no-response", @"--hex", @"--text", @"--count", @"--rx", @"--tx", @"stdin", @"--"],
        @"network": @[],
        @"auth": @[@"-b", @"--"],
        @"secret": @[@"get", @"set", @"delete", @"list", @"-p", @"stdin"],
        @"download": @[@"-o", @"-T", @"--list", @"--collect", @"--forget", @"--"],
        @"serve": @[@"-p", @"-a", @"--"],
        @"selftest": @[@"--interactive", @"--resume", @"--no-memory", @"--quick"],
        @"clipboard": @[@"get", @"set", @"types", @"-t", @"-o", @"--", @"stdin"],
        @"files": @[@"-m", @"-t", @"--to", @"--in-place", @"--ro", @"-d", @"--at", @"--git", @"-T"],
        @"mounts": @[@"list", @"remove", @"refresh"],
        @"export": @[@"--to-files", @"-T", @"--"],
        @"quicklook": @[@"-T", @"--"],
        @"permissions": @[@"show", @"open", @"test"],
        @"ssh-key": @[@"create", @"list", @"public", @"policy", @"delete", @"forget-host", @"--biometry-only", @"--json"],
        @"jit-exec": @[@"-T", @"--"],
        @"dev": @[@"status", @"diff", @"reset", @"export", @"bundled", @"frontend", @"--all"],
        @"sessions": @[@"--json", @"--timeout"],
    };
}

static int version_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        guest_printf(stdout_fd, "usage: %s\nPrints the Termios version and build.\n", name);
        return 0;
    }
    if (argc != 1) {
        guest_printf(stderr_fd, "usage: %s\n", name);
        return GUEST_EXIT_USAGE;
    }
    NSDictionary *bundle = NSBundle.mainBundle.infoDictionary;
    guest_printf(stdout_fd, "Termios %s (%s)\n", [bundle[@"CFBundleShortVersionString"] UTF8String] ?: "?",
            [bundle[@"CFBundleVersion"] UTF8String] ?: "?");
    return 0;
}


static const struct {
    const char *name;
    native_handler_func handler;
    const char *summary;
} subcommands[] = {
    {"version", version_main, "print the Termios version and build"},
    {"info", guest_info_main, "print device and app facts as JSON"},
    {"open", open_main, "open a URL in the browser or, with -a, in another app"},
    {"notify", notify_command_main, "post a notification or ask a question"},
    {"toast", guest_toast_main, "show a short message in a banner inside Termios"},
    {"sms", guest_sms_main, "open a text message, filled in, for the user to send"},
    {"keepalive", keepalive_command_main, "keep Termios running in the background"},
    {"share", guest_share_main, "share files or stdin with the share sheet"},
    {"open-in", guest_open_in_main, "offer a file to another app"},
    {"dialog", guest_dialog_main, "ask with an alert or sheet (confirm|input|choose|checkbox|date|time|counter)"},
    {"say", guest_say_main, "speak text"},
    {"haptic", guest_haptic_main, "play a haptic pattern"},
    {"shortcut", guest_shortcut_main, "run a Shortcut and print its result"},
    {"preview", guest_preview_main, "show a web page, with snapshot, script and console capture"},
    {"diff", guest_diff_main, "show git diff, or a diff on stdin, in a view made for the phone"},
    {"install-ipa", guest_install_ipa_main, "hand an app package to an installer app"},
    {"serve", guest_serve_main, "serve a guest directory over HTTP on 127.0.0.1"},
    {"clipboard", guest_clipboard_main, "print or replace the clipboard's text or image (get|set|types)"},
    {"facts", guest_facts_main, "print the app's signature, entitlements, memory and permission states"},
    {"web", guest_web_main, "drive a web page for testing: open, click, type, wait, query, snapshot"},
    {"pick", guest_pick_main, "copy photos or videos the user picks into a directory"},
    {"camera", guest_camera_main, "take a photo; -c also reads barcodes and QR codes; --list the cameras"},
    {"contacts", guest_contacts_main, "print the contacts the user picks, or with --all every contact's number"},
    {"scan", guest_scan_main, "scan a document with the camera into a PDF"},
    {"ocr", guest_ocr_main, "recognise text in an image file, on the device"},
    {"barcode", guest_barcode_main, "read barcodes and QR codes in an image file"},
    {"convert-image", guest_convert_image_main, "convert an image to JPEG or PNG, scale it down or remove its location"},
    {"record", guest_record_main, "record from the microphone to a file (--status, --stop)"},
    {"listen", guest_listen_main, "transcribe speech from the microphone or an audio file"},
    {"voices", guest_voices_main, "list the speech voices"},
    {"media", guest_media_main, "play an audio file (play|pause|resume|stop|info)"},
    {"midi", guest_midi_main, "list, monitor or send to MIDI instruments (list|monitor|send)"},
    {"torch", guest_torch_main, "switch the torch on or off"},
    {"brightness", guest_brightness_main, "print or set the screen brightness"},
    {"audio", guest_audio_main, "print the output volume and audio route"},
    {"sensor", guest_sensor_main, "print a motion, attitude, pressure, proximity and step reading"},
    {"location", guest_location_main, "print the device position with altitude, speed and course (JSON)"},
    {"ble", guest_ble_main, "find, read, write and follow Bluetooth LE devices (scan|info|read|write|notify|uart)"},
    {"network", guest_network_main, "print network interfaces and the current path"},
    {"auth", guest_auth_main, "ask the device owner to authenticate"},
    {"secret", guest_secret_main, "store and read secrets in the Keychain"},
    {"download", guest_download_main, "download a URL in the background, even while suspended"},
    {"files", guest_files_main, "copy in files the user picks in Files, or mount a folder"},
    {"mounts", guest_mounts_main, "list, refresh or remove folders mounted from Files"},
    {"export", guest_export_main, "save copies of files to a place the user picks in Files"},
    {"quicklook", guest_quicklook_main, "preview files with Quick Look"},
    {"permissions", guest_permissions_main, "print what programs may do, or open the permission settings"},
    {"ssh-key", guest_ssh_key_main, "create, list or delete SSH keys kept in the Secure Enclave"},
    {"jit-exec", guest_jit_exec_main, "run a JIT lane job file for termios jit (TypeScript, esbuild)"},
    {"dev", dev_mode_command_main, "list, compare, reset or export edits to the app's guest files (developer mode)"},
    {"sessions", guest_sessions_main, "list terminal sessions, kept programs, jobs and busy work (--json)"},
};

// Reached only for the app's own subcommands: termios_accept declines every
// other invocation, which then runs the guest script from TermiosDispatch.h.
static int termios_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    const char *subcommand = argc >= 2 ? argv[1] : "";
    for (size_t i = 0; i < sizeof(subcommands) / sizeof(subcommands[0]); i++) {
        if (strcmp(subcommand, subcommands[i].name) != 0)
            continue;
        // The subcommand sees "termios NAME" as its own name in messages.
        char name[64];
        snprintf(name, sizeof(name), "termios %s", subcommands[i].name);
        char *saved = argv[1];
        argv[1] = name;
        int status = guest_policy_command_gate(subcommands[i].name, argc - 1, argv + 1, stderr_fd);
        if (status == 0)
            status = guest_policy_command_done(subcommands[i].name,
                    subcommands[i].handler(argc - 1, argv + 1, stdin_fd, stdout_fd, stderr_fd));
        argv[1] = saved;
        return status;
    }
    guest_printf(stderr_fd, "termios: unknown subcommand '%s'; termios help lists them\n", subcommand);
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
    {"termios-info", guest_info_main},
    {"termios-share", guest_share_main},
    {"termios-open-in", guest_open_in_main},
    {"termios-dialog", guest_dialog_main},
    {"termios-say", guest_say_main},
    {"termios-haptic", guest_haptic_main},
    {"termios-shortcut", guest_shortcut_main},
    {"termios-preview", guest_preview_main},
    {"termios-diff", guest_diff_main},
    {"termios-install-ipa", guest_install_ipa_main},
    {"termios-dev", dev_mode_command_main},
    {"termios-sessions", guest_sessions_main},
};

static int guest_command_main(void *context, const char *guest_file, int argc, char **argv,
        int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) guest_file;
    const struct guest_command *command = context;
    // Handlers keep an array of argc pointers on the guest thread's stack.
    if (argc > GUEST_ARGUMENT_LIMIT) {
        guest_printf(stderr_fd, "%s: more than %d arguments\n", command->name, GUEST_ARGUMENT_LIMIT);
        return GUEST_EXIT_USAGE;
    }
    // termios-NAME is the same command as "termios NAME" and says so in its
    // messages; xdg-open keeps its own name.
    char name[64];
    char *saved = argv[0];
    if (strncmp(command->name, "termios-", 8) == 0) {
        snprintf(name, sizeof(name), "termios %s", command->name + 8);
        argv[0] = name;
    }
    int status = guest_policy_command_gate(command->name, argc, argv, stderr_fd);
    if (status == 0)
        status = guest_policy_command_done(command->name,
                guest_run_cancellable(command->handler, argc, argv, stdin_fd, stdout_fd, stderr_fd));
    argv[0] = saved;
    return status;
}

// Output is forwarded byte for byte (JSON and files written to stdout stay
// intact), only /usr/local/bin/NAME runs the command, so a guest program of
// the same name elsewhere is never shadowed, and argv arrives exactly as the
// guest gave it, without host-path rewriting or a process-wide chdir.
// The native termios takes only its own subcommands. Everything else (no
// subcommand, help, selftest and doctor, and any other name) is declined, so
// the exec falls back to the guest file /usr/local/bin/termios, the script
// from TermiosDispatch.h, which runs as an ordinary guest process.
static bool termios_accept(void *context, const char *first) {
    (void) context;
    // termios diff runs git in the guest first; the script hands the output
    // to termios-diff. termios dev runs in the script too (its diff uses the
    // guest's diff), which hands the rest to termios-dev. termios sessions
    // runs termios keep and termios job in the script, then termios-sessions.
    if (first == NULL || strcmp(first, "diff") == 0 || strcmp(first, "dev") == 0 || strcmp(first, "sessions") == 0)
        return false;
    for (size_t i = 0; i < sizeof(subcommands) / sizeof(subcommands[0]); i++) {
        if (strcmp(first, subcommands[i].name) == 0)
            return true;
    }
    return false;
}

static NSData *termios_script(void) {
    struct termios_dispatch_entry entries[sizeof(subcommands) / sizeof(subcommands[0])];
    size_t count = sizeof(entries) / sizeof(entries[0]);
    for (size_t i = 0; i < count; i++)
        entries[i] = (struct termios_dispatch_entry) {subcommands[i].name, subcommands[i].summary};
    size_t length = 0;
    char *script = termios_dispatch_script(entries, count, &length);
    return script != NULL ? [NSData dataWithBytesNoCopy:script length:length freeWhenDone:YES] : nil;
}

static void install_termios_script(void) {
    NSData *script = termios_script();
    if (script != nil)
        dev_mode_install_managed("/usr/local/bin/termios", script.bytes, script.length, true);
}

static NSData *bundled_script(NSString *name) {
    NSString *path = [NSBundle.mainBundle pathForResource:name ofType:@"sh"];
    return path != nil ? [NSData dataWithContentsOfFile:path] : nil;
}

// The files developer mode compares with their guest copies (app/DevMode.m).
NSData *guest_commands_managed_file(const char *path) {
    if (strcmp(path, "/usr/local/bin/termios") == 0)
        return termios_script();
    if (strcmp(path, "/usr/local/share/termios/selftest.sh") == 0)
        return bundled_script(@"termios-selftest");
    if (strcmp(path, "/usr/local/share/termios/termux-compat.sh") == 0)
        return bundled_script(@"termux-compat");
    if (strcmp(path, "/usr/local/share/termios/clipboard.sh") == 0)
        return bundled_script(@"termios-clipboard");
    return nil;
}

// The Termux:API compatibility commands (docs/TERMUX_COMPAT.md): one shared
// script and a small termux-NAME launcher for each. termux-clipboard-get/-set
// come with the clipboard commands below and are not listed here; the
// wake-lock launchers hand over to termios-wake-lock and -unlock where the
// app installs them (app/KeepAlive.m).
static const char *const termux_commands[] = {
    "notification", "notification-remove", "toast", "open", "open-url", "share", "dialog", "battery-status",
    "brightness", "vibrate", "torch", "tts-engines", "tts-speak", "speech-to-text", "location", "sensor",
    "camera-info", "camera-photo", "microphone-record", "download", "fingerprint", "storage-get", "setup-storage", "info",
    "job-scheduler",
    "reload-settings", "change-repo", "wifi-connectioninfo", "wifi-scaninfo", "wifi-enable", "telephony-call",
    "telephony-cellinfo", "telephony-deviceinfo", "sms-list", "sms-send", "sms-inbox", "contact-list",
    "call-log", "media-player", "infrared-frequencies", "infrared-transmit", "nfc", "usb", "wake-lock",
    "wake-unlock", "api-start", "api-stop", "audio-info", "volume", "keystore", "media-scan",
    "notification-channel", "notification-list", "wallpaper", "saf-create", "saf-dirs", "saf-ls", "saf-managedir",
    "saf-mkdir", "saf-read", "saf-rm", "saf-stat", "saf-write",
};

static void install_launcher(const char *path, const char *command) {
    char script[512];
    int length = snprintf(script, sizeof(script), "#!/bin/sh\n"
            "# Termios-managed: %s, from the Termux:API compatibility commands.\n"
            "exec /bin/sh /usr/local/share/termios/termux-compat.sh %s \"$@\"\n", path, command);
    if (length > 0 && (size_t) length < sizeof(script))
        native_command_install_managed(path, script, (size_t) length, true);
}

// The clipboard commands of other systems (app/termios-clipboard.sh): one
// shared script and a launcher for each name. A program of the same name
// from the package manager keeps the name: no launcher is created beside it,
// and a launcher made earlier hands over to it.
static const char *const clipboard_commands[] = {
    "pbcopy", "pbpaste", "xclip", "xsel", "wl-copy", "wl-paste", "termux-clipboard-get", "termux-clipboard-set",
};

static void install_clipboard_commands(void) {
    NSString *path = [NSBundle.mainBundle pathForResource:@"termios-clipboard" ofType:@"sh"];
    NSData *script = path != nil ? [NSData dataWithContentsOfFile:path] : nil;
    if (script == nil)
        return;
    dev_mode_install_managed("/usr/local/share/termios/clipboard.sh", script.bytes, script.length, true);
    static const char *const system_dirs[] = {"/usr/bin", "/bin", "/usr/sbin", "/sbin"};
    for (size_t i = 0; i < sizeof(clipboard_commands) / sizeof(clipboard_commands[0]); i++) {
        char launcher[128], other[128];
        snprintf(launcher, sizeof(launcher), "/usr/local/bin/%s", clipboard_commands[i]);
        bool installed = false;
        for (size_t d = 0; d < sizeof(system_dirs) / sizeof(system_dirs[0]) && !installed; d++) {
            snprintf(other, sizeof(other), "%s/%s", system_dirs[d], clipboard_commands[i]);
            installed = native_command_exists(other);
        }
        if (installed && !native_command_exists(launcher))
            continue;
        char text[512];
        int length = snprintf(text, sizeof(text), "#!/bin/sh\n"
                "# Termios-managed: %s, one of the clipboard commands of other systems.\n"
                "exec /bin/sh /usr/local/share/termios/clipboard.sh %s \"$@\"\n", launcher, clipboard_commands[i]);
        if (length > 0 && (size_t) length < sizeof(text))
            native_command_install_managed(launcher, text, (size_t) length, true);
    }
}

static void install_guest_files(void) {
    install_termios_script();
    install_clipboard_commands();
    NSString *path = [NSBundle.mainBundle pathForResource:@"termios-selftest" ofType:@"sh"];
    NSData *script = path != nil ? [NSData dataWithContentsOfFile:path] : nil;
    if (script != nil)
        dev_mode_install_managed("/usr/local/share/termios/selftest.sh", script.bytes, script.length, true);
    path = [NSBundle.mainBundle pathForResource:@"termux-compat" ofType:@"sh"];
    script = path != nil ? [NSData dataWithContentsOfFile:path] : nil;
    if (script == nil)
        return;
    dev_mode_install_managed("/usr/local/share/termios/termux-compat.sh", script.bytes, script.length, true);
    for (size_t i = 0; i < sizeof(termux_commands) / sizeof(termux_commands[0]); i++) {
        char launcher[128];
        snprintf(launcher, sizeof(launcher), "/usr/local/bin/termux-%s", termux_commands[i]);
        install_launcher(launcher, termux_commands[i]);
    }
    install_launcher("/usr/local/bin/pkg", "pkg");
}

void guest_commands_init(void) {
    // A command waiting for the image decoder stops when it is cancelled.
    guest_image_set_cancel_check(guest_cancelled);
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
