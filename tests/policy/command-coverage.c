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
#include <strings.h>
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
    {"iOSFS.m", "fakefs_bind_mount(SHARED_MOUNT_POINT."}, // the app's Documents folder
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
        // has wired to the broker yet (any spelling or case).
        const char *mark = "permission check point";
        for (const char *p = text; *p != '\0'; p++) {
            if (strncasecmp(p, mark, strlen(mark)) != 0)
                continue;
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
        // Dispatcher rows name a capability; actions belong to handler rows.
        bool asks = rule->capability < GUEST_CAP_COUNT, has_actions = rule->actions != NULL;
        if ((rule->check == GUEST_CHECK_DISPATCH ? !asks || has_actions : asks) ||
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
        if (!plan->mapped || guest_policy_decide(policy, session, plan->capability, "", 0).verdict !=
                GUEST_VERDICT_ALLOW) {
            fprintf(stderr, "termios info must be allowed%s\n", safe ? " in safe mode" : "");
            failures++;
        }
    }

    // What the dispatcher asks. Its only reading of the arguments is the
    // usage test, which is the handlers' own: -h or --help first. Anything
    // else (an option value of "--help", a URL in an option) never switches
    // the check off (review finding 1).
    static const struct {
        const char *command;
        const char *args[6];
        enum guest_capability capability;
    } cases[] = {
        {"download", {"-o", "--help", "https://evil.example/x"}, GUEST_CAP_COUNT}, // handler-checked
        {"notify", {"-t", "--help", "text"}, GUEST_CAP_NOTIFY},
        {"notify", {"-t", "-h", "x"}, GUEST_CAP_NOTIFY},
        {"notify", {"--ask", "Deploy?"}, GUEST_CAP_NOTIFY},
        {"notify", {"--help"}, GUEST_CAP_COUNT},
        {"camera", {"-T", "--help"}, GUEST_CAP_CAMERA},
        {"secret", {"get", "--help"}, GUEST_CAP_COUNT},                            // handler-checked
        {"files", {"--in-place"}, GUEST_CAP_FILES_PICK},
        {"files", {"-h"}, GUEST_CAP_COUNT},
        {"info", {}, GUEST_CAP_INFO},
        {"web", {"open", "https://evil.example/", "--session", "--help"}, GUEST_CAP_COUNT}, // handler-checked
        {"web", {"--session", "s", "open", "http://localhost:8000/"}, GUEST_CAP_COUNT},
        {"version", {}, GUEST_CAP_COUNT},
        {"open", {"https://example.com"}, GUEST_CAP_COUNT},
        {"clipboard", {"get"}, GUEST_CAP_COUNT},
        {"facts", {}, GUEST_CAP_INFO},
        {"serve", {"-a", "."}, GUEST_CAP_SERVE},
        // Decodes guest images in the app, as ocr does: vision, so safe mode
        // and the Vision setting stop it.
        {"convert-image", {"--png", "in.heic", "out.png"}, GUEST_CAP_VISION},
        {"diff", {"-"}, GUEST_CAP_PREVIEW_LOOPBACK},
        {"ssh-key", {"create", "github"}, GUEST_CAP_COUNT},                          // handler-checked
        {"ssh-key", {"list"}, GUEST_CAP_COUNT},
        // Recording asks for record in the handler once its arguments are
        // read, so a usage error says so while record is off; --status and
        // --stop ask nothing.
        {"record", {"-d", "5", "out.m4a"}, GUEST_CAP_COUNT},
        {"record", {"--stop"}, GUEST_CAP_COUNT},
        // camera and contacts stay dispatcher-checked; --capture and --all
        // ask for camera.capture and contacts.list in the handler as well.
        {"camera", {"--capture", "photo.jpg"}, GUEST_CAP_CAMERA},
        {"contacts", {"--all"}, GUEST_CAP_CONTACTS},
        {"toast", {"-g", "top", "hello"}, GUEST_CAP_DIALOG},
        {"sms", {"-n", "5550100", "hello"}, GUEST_CAP_COUNT},                       // handler-checked
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char *args[8] = {(char *) cases[i].command};
        int count = 1;
        for (; count < 7 && cases[i].args[count - 1] != NULL; count++)
            args[count] = (char *) cases[i].args[count - 1];
        const struct guest_command_rule *rule = guest_command_rule_find(cases[i].command);
        guest_command_plan(rule, count, args, plan);
        checks++;
        if (!plan->mapped || plan->capability != cases[i].capability) {
            fprintf(stderr, "plan for %s case %zu: mapped=%d capability=%d\n", cases[i].command, i, plan->mapped,
                    plan->capability);
            failures++;
        }
        // A command the dispatcher does not check must be checked by its handler.
        checks++;
        if (rule->check == GUEST_CHECK_DISPATCH && plan->capability == GUEST_CAP_COUNT &&
                !guest_command_wants_help(count, args)) {
            fprintf(stderr, "%s case %zu: dispatcher-checked command asked nothing\n", cases[i].command, i);
            failures++;
        }
    }
    // The usage test is exactly the handlers' guest_wants_help: argv[1] only.
    char *help_first[] = {"x", "--help", NULL}, *help_later[] = {"x", "-o", "--help", NULL};
    char *alone[] = {"x", NULL};
    checks += 3;
    if (!guest_command_wants_help(2, help_first) || guest_command_wants_help(3, help_later) ||
            guest_command_wants_help(1, alone)) {
        fprintf(stderr, "the usage test differs from the handlers'\n");
        failures++;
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
    // The realfs mount policy runs with mounts_lock held: it must not reach
    // pids_lock (fs/real.h), so it names no process and asks nothing.
    snprintf(path, sizeof(path), "%s/app/GuestPolicy.m", project);
    char *broker = read_file(path);
    const char *hook = broker != NULL ? strstr(broker, "static int realfs_mount_policy(") : NULL;
    const char *hook_end = hook != NULL ? strstr(hook, "\n}\n") : NULL;
    static const char *const forbidden[] = {
        "claimed_process", "pids_lock", "guest_policy_request", "guest_policy_check", "request(", "dispatch_sync",
        "current->", NULL,
    };
    checks++;
    if (hook == NULL || hook_end == NULL) {
        fprintf(stderr, "%s: realfs_mount_policy not found\n", path);
        failures++;
    }
    for (int i = 0; hook != NULL && hook_end != NULL && forbidden[i] != NULL; i++) {
        const char *found = strstr(hook, forbidden[i]);
        checks++;
        if (found != NULL && found < hook_end) {
            fprintf(stderr, "%s: realfs_mount_policy uses %s while mounts_lock is held\n", path, forbidden[i]);
            failures++;
        }
    }
    free(broker);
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
