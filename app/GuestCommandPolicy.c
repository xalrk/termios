// Which capability each guest command needs (see GuestCommandPolicy.h).

#include <string.h>
#include <stdio.h>
#include "GuestCommandPolicy.h"

#define NONE(name) {name, GUEST_CHECK_NONE, GUEST_CAP_COUNT}
#define DISPATCH(name, capability) {name, GUEST_CHECK_DISPATCH, capability}
#define HANDLER(name) {name, GUEST_CHECK_HANDLER, GUEST_CAP_COUNT}

static const struct guest_command_rule rules[] = {
    NONE("termios"),
    NONE("version"),
    NONE("help"),
    NONE("permissions"),
    DISPATCH("info", GUEST_CAP_INFO),
    HANDLER("open"),
    DISPATCH("notify", GUEST_CAP_NOTIFY),
    DISPATCH("keepalive", GUEST_CAP_KEEPALIVE),
    DISPATCH("busy", GUEST_CAP_BUSY),
    DISPATCH("share", GUEST_CAP_SHARE),
    DISPATCH("open-in", GUEST_CAP_OPEN_IN),
    HANDLER("dialog"),
    DISPATCH("say", GUEST_CAP_SAY),
    DISPATCH("voices", GUEST_CAP_SAY),
    DISPATCH("haptic", GUEST_CAP_HAPTIC),
    HANDLER("shortcut"),
    HANDLER("preview"),
    HANDLER("install-ipa"),
    DISPATCH("web", GUEST_CAP_WEB),
    DISPATCH("pick", GUEST_CAP_PHOTOS),
    DISPATCH("camera", GUEST_CAP_CAMERA),
    DISPATCH("scan", GUEST_CAP_CAMERA),
    DISPATCH("contacts", GUEST_CAP_CONTACTS),
    DISPATCH("ocr", GUEST_CAP_VISION),
    DISPATCH("barcode", GUEST_CAP_VISION),
    DISPATCH("record", GUEST_CAP_RECORD),
    DISPATCH("listen", GUEST_CAP_SPEECH),
    DISPATCH("torch", GUEST_CAP_TORCH),
    DISPATCH("brightness", GUEST_CAP_BRIGHTNESS),
    DISPATCH("audio", GUEST_CAP_AUDIO),
    DISPATCH("sensor", GUEST_CAP_SENSOR),
    DISPATCH("network", GUEST_CAP_NETWORK),
    DISPATCH("auth", GUEST_CAP_AUTH),
    DISPATCH("secret", GUEST_CAP_SECRET),
    DISPATCH("download", GUEST_CAP_DOWNLOAD),
    DISPATCH("files", GUEST_CAP_FILES_PICK),
    DISPATCH("mounts", GUEST_CAP_FILES_MOUNT),
    DISPATCH("export", GUEST_CAP_FILES_EXPORT),
    DISPATCH("quicklook", GUEST_CAP_QUICKLOOK),
    {NULL, GUEST_CHECK_NONE, GUEST_CAP_COUNT},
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

static bool has_argument(int argc, char **argv, const char *argument) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0)
            return false;
        if (strcmp(argv[i], argument) == 0)
            return true;
    }
    return false;
}

bool guest_command_wants_help(int argc, char **argv) {
    return has_argument(argc, argv, "-h") || has_argument(argc, argv, "--help");
}

enum guest_capability guest_command_capability(const struct guest_command_rule *rule, int argc, char **argv) {
    if (rule == NULL || rule->check != GUEST_CHECK_DISPATCH)
        return GUEST_CAP_COUNT;
    switch (rule->capability) {
        case GUEST_CAP_NOTIFY:
            return has_argument(argc, argv, "--ask") ? GUEST_CAP_NOTIFY_ASK : GUEST_CAP_NOTIFY;
        case GUEST_CAP_KEEPALIVE:
            // Only turning it on needs the capability; off and status do not.
            return argc >= 2 && strcmp(argv[1], "on") == 0 ? GUEST_CAP_KEEPALIVE : GUEST_CAP_COUNT;
        case GUEST_CAP_FILES_PICK:
            return has_argument(argc, argv, "--in-place") ? GUEST_CAP_FILES_MOUNT : GUEST_CAP_FILES_PICK;
        default:
            return rule->capability;
    }
}
