// Which capability each guest command needs (see GuestCommandPolicy.h).

#include <stdio.h>
#include <string.h>
#include "GuestCommandPolicy.h"

#define NONE(name) {name, GUEST_CHECK_NONE, GUEST_CAP_COUNT, false, NULL}
#define DISPATCH(name, capability) {name, GUEST_CHECK_DISPATCH, capability, false, NULL}
// Handlers that ask on every successful run.
#define HANDLER(name, list) {name, GUEST_CHECK_HANDLER, GUEST_CAP_COUNT, true, list}
// Handlers whose reporting actions need nothing.
#define ACTIONS(name, list) {name, GUEST_CHECK_HANDLER, GUEST_CAP_COUNT, false, list}

static const char *const keepalive_actions[] = {
    "on", "off", "mode", "status", "doctor", "set", "job", "gaps", "last-exit", "wait-event", "memory",
    "schedule", "location-data", NULL,
};
static const char *const web_actions[] = {
    "open", "goto", "back", "forward", "reload", "wait", "click", "type", "fill", "select", "scroll", "press",
    "eval", "text", "html", "query", "snapshot", "console", "network", "viewport", "cookies", "storage", "show",
    "hide", "close", "sessions", NULL,
};

static const char *const clipboard_actions[] = {"get", "set", "types", NULL};
static const char *const download_actions[] = {"--list", "--collect", "--forget", NULL};
// create, policy, delete and forget-host ask for ssh.key; list and public
// print public keys.
// Each asks for midi unless only the self-test's loopback is involved;
// loopback works only in a self-test launch.
static const char *const midi_actions[] = {"list", "monitor", "send", "loopback", NULL};
static const char *const ssh_key_actions[] = {"create", "list", "public", "policy", "delete", "forget-host", NULL};
// Each asks for bluetooth once its arguments are read.
static const char *const ble_actions[] = {"scan", "info", "read", "write", "notify", "uart", NULL};

static const struct guest_command_rule rules[] = {
    NONE("termios"),
    NONE("version"),
    NONE("help"),
    NONE("permissions"),
    // Developer mode is the gate: with it off every action answers "off".
    NONE("dev"),
    // Read-only, and nothing a guest program cannot learn by itself.
    NONE("sessions"),
    DISPATCH("info", GUEST_CAP_INFO),
    DISPATCH("facts", GUEST_CAP_INFO),
    HANDLER("clipboard", clipboard_actions),
    DISPATCH("serve", GUEST_CAP_SERVE),
    HANDLER("open", NULL),
    DISPATCH("notify", GUEST_CAP_NOTIFY),
    // A short banner inside the app, marked as coming from Linux, like a dialog.
    DISPATCH("toast", GUEST_CAP_DIALOG),
    // The Messages sheet: open.scheme for sms, as an sms: link, once the
    // numbers and text are read.
    HANDLER("sms", NULL),
    ACTIONS("keepalive", keepalive_actions),
    DISPATCH("share", GUEST_CAP_SHARE),
    DISPATCH("open-in", GUEST_CAP_OPEN_IN),
    HANDLER("dialog", NULL),
    DISPATCH("say", GUEST_CAP_SAY),
    DISPATCH("voices", GUEST_CAP_SAY),
    // Sound from the program's own file, like speech.
    DISPATCH("media", GUEST_CAP_SAY),
    ACTIONS("midi", midi_actions),
    DISPATCH("haptic", GUEST_CAP_HAPTIC),
    HANDLER("shortcut", NULL),
    HANDLER("preview", NULL),
    // A sheet of the diff text the command was given, like a local preview.
    DISPATCH("diff", GUEST_CAP_PREVIEW_LOOPBACK),
    HANDLER("install-ipa", NULL),
    // sudo asks for admin itself, after resolving the command it shows.
    HANDLER("sudo", NULL),
    ACTIONS("web", web_actions),
    DISPATCH("pick", GUEST_CAP_PHOTOS),
    DISPATCH("camera", GUEST_CAP_CAMERA),
    DISPATCH("scan", GUEST_CAP_CAMERA),
    DISPATCH("contacts", GUEST_CAP_CONTACTS),
    DISPATCH("ocr", GUEST_CAP_VISION),
    DISPATCH("barcode", GUEST_CAP_VISION),
    // The program's own files, decoded in the app like ocr and barcode.
    DISPATCH("convert-image", GUEST_CAP_VISION),
    // Recording asks for record once its arguments are read; --status and
    // --stop report on, or end, a recording already allowed.
    ACTIONS("record", NULL),
    DISPATCH("listen", GUEST_CAP_SPEECH),
    DISPATCH("torch", GUEST_CAP_TORCH),
    DISPATCH("brightness", GUEST_CAP_BRIGHTNESS),
    DISPATCH("audio", GUEST_CAP_AUDIO),
    DISPATCH("sensor", GUEST_CAP_SENSOR),
    // The same permission as /dev/location, off by default.
    DISPATCH("location", GUEST_CAP_LOCATION),
    ACTIONS("ble", ble_actions),
    DISPATCH("network", GUEST_CAP_NETWORK),
    HANDLER("auth", NULL),
    HANDLER("secret", NULL),
    ACTIONS("download", download_actions),
    DISPATCH("files", GUEST_CAP_FILES_PICK),
    DISPATCH("mounts", GUEST_CAP_FILES_MOUNT),
    DISPATCH("export", GUEST_CAP_FILES_EXPORT),
    DISPATCH("quicklook", GUEST_CAP_QUICKLOOK),
    ACTIONS("ssh-key", ssh_key_actions),
    // Asks for jit with the tool, arguments and directory read from the job.
    HANDLER("jit-exec", NULL),
    {NULL, GUEST_CHECK_NONE, GUEST_CAP_COUNT, false, NULL},
};

const struct guest_command_rule *guest_command_rules(void) {
    return rules;
}

const char *guest_command_subcommand(const char *command, char *buffer, size_t size) {
    if (command == NULL)
        return "";
    if (strcmp(command, "xdg-open") == 0)
        return "open";
    if (strncmp(command, "termios-", 8) == 0 && command[8] != '\0') {
        snprintf(buffer, size, "%s", command + 8);
        return buffer;
    }
    return command;
}

const struct guest_command_rule *guest_command_rule_find(const char *subcommand) {
    for (const struct guest_command_rule *rule = rules; subcommand != NULL && rule->name != NULL; rule++) {
        if (strcmp(rule->name, subcommand) == 0)
            return rule;
    }
    return NULL;
}

bool guest_command_wants_help(int argc, char **argv) {
    return argc >= 2 && argv[1] != NULL && (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0);
}

void guest_command_plan(const struct guest_command_rule *rule, int argc, char **argv,
        struct guest_command_plan *plan) {
    plan->mapped = rule != NULL;
    plan->capability = GUEST_CAP_COUNT;
    if (rule != NULL && rule->check == GUEST_CHECK_DISPATCH && !guest_command_wants_help(argc, argv))
        plan->capability = rule->capability;
}
