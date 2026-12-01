// Which capability each guest command needs (see GuestCommandPolicy.h).

#include <stdio.h>
#include <string.h>
#include "GuestCommandPolicy.h"

#define NONE(name) {name, GUEST_CHECK_NONE, GUEST_CAP_COUNT, NULL}
#define DISPATCH(name, capability) {name, GUEST_CHECK_DISPATCH, capability, NULL}
#define ACTIONS(name, list) {name, GUEST_CHECK_DISPATCH, GUEST_CAP_COUNT, list}
#define HANDLER(name) {name, GUEST_CHECK_HANDLER, GUEST_CAP_COUNT, NULL}

static const char *const keepalive_actions[] = {
    "on", "off", "mode", "status", "doctor", "set", "job", "gaps", "last-exit", "wait-event", "memory",
    "schedule", "location-data", NULL,
};
static const char *const web_actions[] = {
    "open", "goto", "back", "forward", "reload", "wait", "click", "type", "fill", "select", "scroll", "press",
    "eval", "text", "html", "query", "snapshot", "console", "network", "viewport", "cookies", "storage", "show",
    "hide", "close", "sessions", NULL,
};

static const char *const clipboard_actions[] = {"get", "set", NULL};

static const struct guest_command_rule rules[] = {
    NONE("termios"),
    NONE("version"),
    NONE("help"),
    NONE("permissions"),
    DISPATCH("info", GUEST_CAP_INFO),
    DISPATCH("facts", GUEST_CAP_INFO),
    ACTIONS("clipboard", clipboard_actions),
    DISPATCH("serve", GUEST_CAP_SERVE),
    HANDLER("open"),
    DISPATCH("notify", GUEST_CAP_NOTIFY),
    ACTIONS("keepalive", keepalive_actions),
    DISPATCH("share", GUEST_CAP_SHARE),
    DISPATCH("open-in", GUEST_CAP_OPEN_IN),
    HANDLER("dialog"),
    DISPATCH("say", GUEST_CAP_SAY),
    DISPATCH("voices", GUEST_CAP_SAY),
    DISPATCH("haptic", GUEST_CAP_HAPTIC),
    HANDLER("shortcut"),
    HANDLER("preview"),
    HANDLER("install-ipa"),
    ACTIONS("web", web_actions),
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
    {NULL, GUEST_CHECK_NONE, GUEST_CAP_COUNT, NULL},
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

static bool listed(const char *const *list, const char *word) {
    for (; *list != NULL; list++) {
        if (strcmp(*list, word) == 0)
            return true;
    }
    return false;
}

static void ask(struct guest_command_plan *plan, enum guest_capability capability) {
    plan->mapped = true;
    plan->capability = capability;
}

// web open and web goto: the destination's host decides, on every navigation.
static void plan_navigation(int argc, char **argv, struct guest_command_plan *plan) {
    for (int i = 2; i < argc; i++) {
        struct guest_url url;
        if (strstr(argv[i], "://") == NULL || !guest_url_parse(argv[i], &url, NULL))
            continue;
        if (!guest_scheme_is_web(url.scheme))
            return;
        bool local = url.host_class == GUEST_HOST_LOOPBACK;
        ask(plan, local ? GUEST_CAP_WEB_LOCAL : GUEST_CAP_WEB_REMOTE);
        snprintf(plan->target, sizeof(plan->target), "%s", local ? "" : url.host);
        snprintf(plan->url, sizeof(plan->url), "%s", url.canonical);
        return;
    }
}

static void plan_keepalive(const char *action, int argc, char **argv, struct guest_command_plan *plan) {
    const char *second = argc >= 3 ? argv[2] : "";
    if (strcmp(action, "on") == 0 || strcmp(action, "mode") == 0 || strcmp(action, "set") == 0 ||
            (strcmp(action, "schedule") == 0 && argc >= 4))
        ask(plan, GUEST_CAP_KEEPALIVE);
    else if (strcmp(action, "job") == 0 && strcmp(second, "begin") == 0)
        ask(plan, GUEST_CAP_BUSY);
    else if (strcmp(action, "location-data") == 0 && strcmp(second, "on") == 0)
        ask(plan, GUEST_CAP_LOCATION);
    else
        // off, status and the other reports; memory watch signals a guest
        // process, which the guest could do itself.
        ask(plan, GUEST_CAP_COUNT);
}

void guest_command_plan(const struct guest_command_rule *rule, int argc, char **argv,
        struct guest_command_plan *plan) {
    memset(plan, 0, sizeof(*plan));
    plan->capability = GUEST_CAP_COUNT;
    if (rule == NULL)
        return;
    if (rule->check != GUEST_CHECK_DISPATCH || guest_command_wants_help(argc, argv)) {
        plan->mapped = true;
        return;
    }
    if (rule->actions == NULL) {
        enum guest_capability capability = rule->capability;
        if (capability == GUEST_CAP_NOTIFY && has_argument(argc, argv, "--ask"))
            capability = GUEST_CAP_NOTIFY_ASK;
        else if (capability == GUEST_CAP_FILES_PICK && (has_argument(argc, argv, "--in-place") ||
                has_argument(argc, argv, "--git")))
            capability = GUEST_CAP_FILES_MOUNT;
        ask(plan, capability);
        return;
    }
    const char *action = argc >= 2 ? argv[1] : "";
    if (!listed(rule->actions, action)) {
        // No action means status or a usage error; the handler decides.
        // Any other action needs a row.
        if (action[0] == '\0')
            ask(plan, GUEST_CAP_COUNT);
        return;
    }
    if (rule->actions == keepalive_actions)
        plan_keepalive(action, argc, argv, plan);
    else if (rule->actions == clipboard_actions)
        ask(plan, strcmp(action, "get") == 0 ? GUEST_CAP_CLIPBOARD_READ : GUEST_CAP_CLIPBOARD_WRITE);
    else if (strcmp(action, "open") == 0 || strcmp(action, "goto") == 0)
        plan_navigation(argc, argv, plan);
    else
        ask(plan, GUEST_CAP_WEB);
}
