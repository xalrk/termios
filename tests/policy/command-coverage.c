// Every guest command must have a row in the command policy table
// (app/GuestCommandPolicy.c); the dispatcher refuses commands without one.
// This test reads the command tables in app/GuestCommands.m and every
// literal command name registered with native_offload_add_context_handler
// in app/, or listed in a {"termios-NAME", handler} table row in app/, and
// fails for a command the table does not cover.
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app/GuestCommandPolicy.h"

static unsigned checks, failures;

static char *read_file(const char *path) {
    FILE *file = fopen(path, "rb");
    if (file == NULL)
        return NULL;
    fseek(file, 0, SEEK_END);
    long length = ftell(file);
    fseek(file, 0, SEEK_SET);
    char *text = malloc((size_t) length + 1);
    if (text == NULL || fread(text, 1, (size_t) length, file) != (size_t) length) {
        fclose(file);
        free(text);
        return NULL;
    }
    text[length] = '\0';
    fclose(file);
    return text;
}

static void expect_covered(const char *command, const char *where) {
    char buffer[128];
    const char *subcommand = guest_command_subcommand(command, buffer, sizeof(buffer));
    checks++;
    if (guest_command_rule_find(subcommand) == NULL) {
        fprintf(stderr, "%s: command '%s' has no row in app/GuestCommandPolicy.c\n", where, command);
        failures++;
    }
}

// Calls expect_covered for each {"name", ...} row of the array that starts
// at marker; returns the number of rows.
static unsigned scan_table(const char *text, const char *marker, const char *where) {
    const char *start = strstr(text, marker);
    if (start == NULL) {
        fprintf(stderr, "%s: table '%s' not found\n", where, marker);
        failures++;
        return 0;
    }
    const char *end = strstr(start, "\n};");
    unsigned rows = 0;
    for (const char *p = strstr(start, "{\""); p != NULL && p < end; p = strstr(p + 2, "{\"")) {
        const char *close = strchr(p + 2, '"');
        if (close == NULL || close > end)
            break;
        char name[128];
        snprintf(name, sizeof(name), "%.*s", (int) (close - p - 2), p + 2);
        expect_covered(name, where);
        rows++;
    }
    return rows;
}

// Every action word that termios info lists as a feature of a command with
// actions (guest_command_features in GuestCommands.m) must be in its rule.
static void check_features(const char *text, const char *where) {
    const char *features = strstr(text, "guest_command_features(void) {");
    if (features == NULL) {
        fprintf(stderr, "%s: guest_command_features not found\n", where);
        failures++;
        return;
    }
    for (const struct guest_command_rule *rule = guest_command_rules(); rule->name != NULL; rule++) {
        if (rule->actions == NULL)
            continue;
        char key[96];
        snprintf(key, sizeof(key), "@\"%s\": @[", rule->name);
        const char *list = strstr(features, key);
        if (list == NULL) {
            fprintf(stderr, "%s: no features listed for %s\n", where, rule->name);
            failures++;
            continue;
        }
        const char *end = strchr(list + strlen(key), ']');
        for (const char *p = strstr(list + strlen(key), "@\""); p != NULL && p < end; p = strstr(p + 2, "@\"")) {
            const char *close = strchr(p + 2, '"');
            char word[64];
            snprintf(word, sizeof(word), "%.*s", (int) (close - p - 2), p + 2);
            p = close;
            if (word[0] == '-' || strcmp(word, "stdin") == 0 || strcmp(word, "LEVEL") == 0)
                continue;
            bool known = false;
            for (const char *const *action = rule->actions; *action != NULL; action++)
                known = known || strcmp(*action, word) == 0;
            checks++;
            if (!known) {
                fprintf(stderr, "%s: action '%s %s' has no permission rule\n", where, rule->name, word);
                failures++;
            }
        }
    }
}

// Mounts the app makes itself bypass the guest mount policy, so each one is
// listed here with what the app reads back from it (see "Host folders and
// preferences" in docs/GUEST_POLICY.md). A new mount in app/ fails until it
// is reviewed and added.
static const struct {
    const char *file, *call;
} mount_sites[] = {
    {"AppDelegate.m", "mount_root(&fakefs,"},     // the root filesystem
    {"AppDelegate.m", "do_mount(&procfs,"},       // virtual
    {"AppDelegate.m", "do_mount(&devptsfs,"},     // virtual
    {"iOSFS.m", "do_mount(&iosfs,"},              // folders the user picked
    {"iOSFS.m", "fakefs_bind_mount(point."},      // folders the user picked
    {"iOSFS.m", "fakefs_bind_mount(mountPoint."}, // folders the user picked
    {"SessionJournal.m", "do_mount(&realfs,"},    // /run/termios, being made export-only
    {"LinuxPTY.c", "do_mount(\"devpts\","},       // Linux-kernel variant
    {"LinuxRoot.c", "do_mount(fakefs_path,"},     // Linux-kernel variant
    {"LinuxRoot.c", "do_mount(\"proc\","},        // Linux-kernel variant
    {"LinuxRoot.c", "do_mount(\".\","},           // Linux-kernel variant
};

static void check_mount_sites(const char *file, const char *text, const char *path) {
    static const char *const calls[] = {"do_mount(", "mount_root(", "fakefs_bind_mount(", NULL};
    for (const char *const *call = calls; *call != NULL; call++) {
        for (const char *p = strstr(text, *call); p != NULL; p = strstr(p + 1, *call)) {
            char previous = p > text ? p[-1] : ' ';
            if (previous == '_' || (previous >= 'a' && previous <= 'z'))
                continue; // a longer name, such as sys_mount or fakefs_bind_mount_resolve
            const char *line = p;
            while (line > text && line[-1] != '\n')
                line--;
            if (strncmp(line, "int ", 4) == 0 || strncmp(line, "//", 2) == 0)
                continue; // a declaration or a comment
            char site[64];
            snprintf(site, sizeof(site), "%.*s", (int) strcspn(p, " \n"), p);
            bool listed = false;
            for (size_t i = 0; i < sizeof(mount_sites) / sizeof(mount_sites[0]); i++)
                listed = listed || (strcmp(file, mount_sites[i].file) == 0 && strncmp(p, mount_sites[i].call,
                        strlen(mount_sites[i].call)) == 0);
            checks++;
            if (!listed) {
                fprintf(stderr, "%s: mount %s is not in the reviewed list of app mounts\n", path, site);
                failures++;
            }
        }
    }
}

static void scan_registrations(const char *directory) {
    DIR *dir = opendir(directory);
    if (dir == NULL) {
        fprintf(stderr, "cannot read %s\n", directory);
        failures++;
        return;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        size_t length = strlen(entry->d_name);
        bool objc = length > 2 && strcmp(entry->d_name + length - 2, ".m") == 0;
        if (!objc && !(length > 2 && strcmp(entry->d_name + length - 2, ".c") == 0))
            continue;
        char path[2048];
        if (snprintf(path, sizeof(path), "%s/%s", directory, entry->d_name) >= (int) sizeof(path))
            continue;
        char *text = read_file(path);
        if (text == NULL)
            continue;
        check_mount_sites(entry->d_name, text, path);
        if (!objc) {
            free(text);
            continue;
        }
        // Rows of command tables, such as {"termios-notify", notify_command_main}.
        for (const char *p = strstr(text, "{\"termios-"); p != NULL; p = strstr(p + 1, "{\"termios-")) {
            const char *close = strchr(p + 2, '"');
            if (close == NULL)
                break;
            char command[128];
            snprintf(command, sizeof(command), "%.*s", (int) (close - p - 2), p + 2);
            expect_covered(command, path);
        }
        // Every "Permission check point" left in a handler is a place nobody
        // has wired to the broker yet.
        for (const char *p = strstr(text, "// Permission check point:"); p != NULL;
                p = strstr(p + 1, "// Permission check point:")) {
            int line = 1;
            for (const char *q = text; q < p; q++)
                line += *q == '\n';
            fprintf(stderr, "%s:%d: permission check point not wired to the broker\n", path, line);
            failures++;
        }
        const char *call = "native_offload_add_context_handler(\"";
        for (const char *p = strstr(text, call); p != NULL; p = strstr(p + 1, call)) {
            const char *name = p + strlen(call);
            const char *close = strchr(name, '"');
            if (close == NULL)
                break;
            char command[128];
            snprintf(command, sizeof(command), "%.*s", (int) (close - name), name);
            expect_covered(command, path);
        }
        free(text);
    }
    closedir(dir);
}

int main(int argc, char **argv) {
    const char *project = argc > 1 ? argv[1] : ".";
    char path[1024];
    snprintf(path, sizeof(path), "%s/app/GuestCommands.m", project);
    char *commands = read_file(path);
    if (commands == NULL) {
        fprintf(stderr, "cannot read %s\n", path);
        return 1;
    }
    unsigned subcommands = scan_table(commands, "subcommands[] = {", path);
    unsigned registered = scan_table(commands, "guest_commands[] = {", path);
    check_features(commands, path);
    free(commands);
    snprintf(path, sizeof(path), "%s/app", project);
    scan_registrations(path);
    if (subcommands < 10 || registered < 5) {
        fprintf(stderr, "found only %u subcommands and %u registered commands; did the tables move?\n",
                subcommands, registered);
        failures++;
    }

    // Rows are well formed, and dispatcher-checked rows name a capability.
    for (const struct guest_command_rule *rule = guest_command_rules(); rule->name != NULL; rule++) {
        checks++;
        bool asks = rule->capability < GUEST_CAP_COUNT, has_actions = rule->actions != NULL;
        if ((rule->check == GUEST_CHECK_DISPATCH ? asks == has_actions : asks || has_actions) ||
                guest_command_rule_find(rule->name) != rule) {
            fprintf(stderr, "rule '%s' is malformed or duplicated\n", rule->name);
            failures++;
        }
    }

    // termios permissions and termios info work by default and in safe mode.
    struct guest_policy *policy = malloc(sizeof(*policy));
    struct guest_session *session = malloc(sizeof(*session));
    struct guest_command_plan *plan = malloc(sizeof(*plan));
    if (policy == NULL || session == NULL || plan == NULL)
        return 1;
    for (int safe = 0; safe < 2; safe++) {
        guest_policy_defaults(policy);
        policy->safe_mode = safe;
        guest_session_reset(session);
        char *permissions_argv[] = {"termios permissions", NULL}, *info_argv[] = {"termios info", NULL};
        guest_command_plan(guest_command_rule_find("permissions"), 1, permissions_argv, plan);
        checks += 2;
        if (!plan->mapped || plan->capability != GUEST_CAP_COUNT) {
            fprintf(stderr, "termios permissions must not need a capability\n");
            failures++;
        }
        guest_command_plan(guest_command_rule_find("info"), 1, info_argv, plan);
        if (!plan->mapped || guest_policy_decide(policy, session, plan->capability, plan->target, 0).verdict !=
                GUEST_VERDICT_ALLOW) {
            fprintf(stderr, "termios info must be allowed%s\n", safe ? " in safe mode" : "");
            failures++;
        }
    }

    // What each invocation asks for, including actions and their default-deny.
    static const struct {
        const char *command;
        const char *args[6];
        bool mapped;
        enum guest_capability capability;
        const char *target;
    } cases[] = {
        {"notify", {"--ask", "Deploy?"}, true, GUEST_CAP_NOTIFY_ASK, ""},
        {"notify", {"done"}, true, GUEST_CAP_NOTIFY, ""},
        {"notify", {"--", "--ask"}, true, GUEST_CAP_NOTIFY, ""},
        {"files", {"--in-place"}, true, GUEST_CAP_FILES_MOUNT, ""},
        {"files", {"--to", "x"}, true, GUEST_CAP_FILES_PICK, ""},
        {"files", {"--git"}, true, GUEST_CAP_FILES_MOUNT, ""},
        {"files", {"-h"}, true, GUEST_CAP_COUNT, ""},
        {"download", {"--list"}, true, GUEST_CAP_DOWNLOAD, ""},
        {"download", {"--collect"}, true, GUEST_CAP_DOWNLOAD, ""},
        {"download", {"--forget", "id"}, true, GUEST_CAP_DOWNLOAD, ""},
        {"keepalive", {}, true, GUEST_CAP_COUNT, ""},
        {"keepalive", {"on"}, true, GUEST_CAP_KEEPALIVE, ""},
        {"keepalive", {"off"}, true, GUEST_CAP_COUNT, ""},
        {"keepalive", {"status", "--json"}, true, GUEST_CAP_COUNT, ""},
        {"keepalive", {"mode", "audio"}, true, GUEST_CAP_KEEPALIVE, ""},
        {"keepalive", {"set", "persist", "on"}, true, GUEST_CAP_KEEPALIVE, ""},
        {"keepalive", {"job", "begin", "--label", "x"}, true, GUEST_CAP_BUSY, ""},
        {"keepalive", {"job", "end", "1"}, true, GUEST_CAP_COUNT, ""},
        {"keepalive", {"schedule"}, true, GUEST_CAP_COUNT, ""},
        {"keepalive", {"schedule", "refresh", "30"}, true, GUEST_CAP_KEEPALIVE, ""},
        {"keepalive", {"location-data", "on"}, true, GUEST_CAP_LOCATION, ""},
        {"keepalive", {"location-data"}, true, GUEST_CAP_COUNT, ""},
        {"keepalive", {"new-action"}, false, GUEST_CAP_COUNT, ""},
        {"web", {"open", "--session", "a", "https://Example.COM/x"}, true, GUEST_CAP_WEB_REMOTE, "example.com"},
        {"web", {"goto", "http://127.0.0.1:8000/"}, true, GUEST_CAP_WEB_LOCAL, ""},
        {"web", {"goto", "https://evil.example/"}, true, GUEST_CAP_WEB_REMOTE, "evil.example"},
        {"web", {"goto", "example.com"}, false, GUEST_CAP_COUNT, ""},
        {"web", {"goto", "javascript://x"}, false, GUEST_CAP_COUNT, ""},
        {"web", {"click", "#go"}, true, GUEST_CAP_WEB, ""},
        {"web", {"sessions"}, true, GUEST_CAP_WEB, ""},
        {"web", {"teleport"}, false, GUEST_CAP_COUNT, ""},
        {"web", {"--help"}, true, GUEST_CAP_COUNT, ""},
        {"version", {}, true, GUEST_CAP_COUNT, ""},
        {"clipboard", {"get"}, true, GUEST_CAP_CLIPBOARD_READ, ""},
        {"clipboard", {"set"}, true, GUEST_CAP_CLIPBOARD_WRITE, ""},
        {"clipboard", {"wipe"}, false, GUEST_CAP_COUNT, ""},
        {"facts", {}, true, GUEST_CAP_INFO, ""},
        {"serve", {"-a", "."}, true, GUEST_CAP_SERVE, ""},
        {"open", {"https://example.com"}, true, GUEST_CAP_COUNT, ""},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char *args[8] = {(char *) cases[i].command};
        int count = 1;
        for (; count < 7 && cases[i].args[count - 1] != NULL; count++)
            args[count] = (char *) cases[i].args[count - 1];
        guest_command_plan(guest_command_rule_find(cases[i].command), count, args, plan);
        checks++;
        if (plan->mapped != cases[i].mapped || (plan->mapped && (plan->capability != cases[i].capability ||
                strcmp(plan->target, cases[i].target) != 0))) {
            fprintf(stderr, "plan for %s case %zu: mapped=%d capability=%d target=%s\n", cases[i].command, i,
                    plan->mapped, plan->capability, plan->target);
            failures++;
        }
    }
    guest_command_plan(NULL, 1, (char *[]) {"nope", NULL}, plan);
    checks++;
    if (plan->mapped) {
        fprintf(stderr, "a command without a rule must not be mapped\n");
        failures++;
    }
    char buffer[64];
    checks += 3;
    if (strcmp(guest_command_subcommand("termios-open", buffer, sizeof(buffer)), "open") != 0 ||
            strcmp(guest_command_subcommand("xdg-open", buffer, sizeof(buffer)), "open") != 0 ||
            strcmp(guest_command_subcommand("termios", buffer, sizeof(buffer)), "termios") != 0) {
        fprintf(stderr, "command names map to the wrong subcommands\n");
        failures++;
    }
    free(policy);
    free(session);
    free(plan);
    if (failures > 0) {
        fprintf(stderr, "%u of %u checks failed\n", failures, checks);
        return 1;
    }
    printf("command-coverage-ok %u checks, %u subcommands, %u registered commands\n", checks, subcommands,
            registered);
    return 0;
}
