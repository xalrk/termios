// Tests the developer mode decisions (app/DevModeCore.h): which guest files a
// launch writes, keeps or restores, which terminal page loads, which page
// paths and navigations are allowed, and where files go in the repository.
// With the project directory as argument it also checks the tables against
// the tree: every source the export names exists and matches its bundle copy,
// one rule (app/CurrentRoot.m) records the overlay version,
// and every bundled front-end file exists in app/terminal.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app/DevModeCore.h"

static unsigned checks;
#define CHECK(condition) do { checks++; if (!(condition)) { \
    fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition); exit(1); } } while (0)

static void test_switches(void) {
    struct dev_mode_state state = {0};
    CHECK(!dev_mode_active(&state));
    state.setting = true;
    CHECK(dev_mode_active(&state));
    state.safe_mode = true;
    CHECK(!dev_mode_active(&state));
    state.safe_mode = false;
    state.self_test = true;
    CHECK(!dev_mode_active(&state));
    // The page switch alone does nothing.
    struct dev_mode_state page_only = {.frontend_setting = true};
    CHECK(!dev_mode_active(&page_only));

    // Edits: kept while the setting is on, whatever turns the mode off for
    // the run; restored once after the setting goes off; untouched otherwise.
    struct dev_mode_state off = {0}, on = {.setting = true}, on_safe = {.setting = true, .safe_mode = true},
            on_test = {.setting = true, .self_test = true}, off_safe = {.safe_mode = true};
    CHECK(dev_edits_policy(&off, false) == DEV_EDITS_TODAY);
    CHECK(dev_edits_policy(&off, true) == DEV_EDITS_RESTORE);
    CHECK(dev_edits_policy(&off_safe, true) == DEV_EDITS_RESTORE);
    CHECK(dev_edits_policy(&on, false) == DEV_EDITS_KEEP);
    CHECK(dev_edits_policy(&on, true) == DEV_EDITS_KEEP);
    CHECK(dev_edits_policy(&on_safe, true) == DEV_EDITS_KEEP);
    CHECK(dev_edits_policy(&on_test, false) == DEV_EDITS_KEEP);
}

static void test_files(void) {
    static const enum dev_file_state states[] = {DEV_FILE_SAME, DEV_FILE_DIFFERENT, DEV_FILE_MISSING, DEV_FILE_OTHER,
            DEV_FILE_STALE};
    // Off, never on: exactly as without developer mode, whatever the file.
    for (size_t i = 0; i < 5; i++) {
        CHECK(dev_file_decide(DEV_EDITS_TODAY, states[i], true, true) == DEV_ACTION_WRITE);
        CHECK(dev_file_decide(DEV_EDITS_TODAY, states[i], false, true) == DEV_ACTION_NONE);
        // Untracked files too, under every policy.
        CHECK(dev_file_decide(DEV_EDITS_KEEP, states[i], true, false) == DEV_ACTION_WRITE);
        CHECK(dev_file_decide(DEV_EDITS_RESTORE, states[i], false, false) == DEV_ACTION_NONE);
    }
    // On: an edited file survives a newer manifest and any launch.
    CHECK(dev_file_decide(DEV_EDITS_KEEP, DEV_FILE_DIFFERENT, true, true) == DEV_ACTION_KEEP);
    CHECK(dev_file_decide(DEV_EDITS_KEEP, DEV_FILE_DIFFERENT, false, true) == DEV_ACTION_KEEP);
    CHECK(dev_file_decide(DEV_EDITS_KEEP, DEV_FILE_OTHER, true, true) == DEV_ACTION_KEEP);
    CHECK(dev_file_decide(DEV_EDITS_KEEP, DEV_FILE_SAME, true, true) == DEV_ACTION_WRITE);
    CHECK(dev_file_decide(DEV_EDITS_KEEP, DEV_FILE_SAME, false, true) == DEV_ACTION_NONE);
    // What the app itself installed last time is updated, not kept: an
    // update of the app with developer mode on still updates unedited files.
    CHECK(dev_file_decide(DEV_EDITS_KEEP, DEV_FILE_STALE, true, true) == DEV_ACTION_WRITE);
    CHECK(dev_file_decide(DEV_EDITS_KEEP, DEV_FILE_STALE, false, true) == DEV_ACTION_NONE);
    CHECK(dev_file_decide(DEV_EDITS_RESTORE, DEV_FILE_STALE, true, true) == DEV_ACTION_WRITE);
    CHECK(dev_file_decide(DEV_EDITS_RESTORE, DEV_FILE_STALE, false, true) == DEV_ACTION_NONE);
    CHECK(dev_file_classify(DEV_FILE_DIFFERENT, true) == DEV_FILE_STALE);
    CHECK(dev_file_classify(DEV_FILE_DIFFERENT, false) == DEV_FILE_DIFFERENT);
    CHECK(dev_file_classify(DEV_FILE_SAME, true) == DEV_FILE_SAME);
    CHECK(dev_file_classify(DEV_FILE_MISSING, true) == DEV_FILE_MISSING);
    CHECK(dev_file_classify(DEV_FILE_OTHER, true) == DEV_FILE_OTHER);
    CHECK(dev_file_edited(DEV_FILE_DIFFERENT) && dev_file_edited(DEV_FILE_MISSING) && dev_file_edited(DEV_FILE_OTHER));
    CHECK(!dev_file_edited(DEV_FILE_SAME) && !dev_file_edited(DEV_FILE_STALE));
    // A new root, or a file new in this version, is installed.
    CHECK(dev_file_decide(DEV_EDITS_KEEP, DEV_FILE_MISSING, true, true) == DEV_ACTION_WRITE);
    CHECK(dev_file_decide(DEV_EDITS_KEEP, DEV_FILE_MISSING, false, true) == DEV_ACTION_NONE);
    // Turned off: every edit is put back at the next launch, deletions too.
    for (int newer = 0; newer < 2; newer++) {
        CHECK(dev_file_decide(DEV_EDITS_RESTORE, DEV_FILE_DIFFERENT, newer, true) == DEV_ACTION_RESTORE);
        CHECK(dev_file_decide(DEV_EDITS_RESTORE, DEV_FILE_MISSING, newer, true) == DEV_ACTION_RESTORE);
        CHECK(dev_file_decide(DEV_EDITS_RESTORE, DEV_FILE_OTHER, newer, true) == DEV_ACTION_RESTORE);
    }
    CHECK(dev_file_decide(DEV_EDITS_RESTORE, DEV_FILE_SAME, true, true) == DEV_ACTION_WRITE);
    CHECK(dev_file_decide(DEV_EDITS_RESTORE, DEV_FILE_SAME, false, true) == DEV_ACTION_NONE);

    // Launch passes: none without a newer manifest unless edits are restored.
    CHECK(!dev_launch_needs_pass(DEV_EDITS_TODAY, false));
    CHECK(dev_launch_needs_pass(DEV_EDITS_KEEP, false));
    CHECK(dev_launch_needs_pass(DEV_EDITS_RESTORE, false));
    CHECK(dev_launch_needs_pass(DEV_EDITS_TODAY, true));
    CHECK(dev_launch_clears_was_on(DEV_EDITS_RESTORE, 0));
    CHECK(!dev_launch_clears_was_on(DEV_EDITS_RESTORE, 1));
    CHECK(!dev_launch_clears_was_on(DEV_EDITS_KEEP, 0));
    CHECK(!dev_launch_clears_was_on(DEV_EDITS_TODAY, 0));

    CHECK(!dev_file_tracked("/etc/resolv.conf"));
    CHECK(dev_file_tracked("/etc/motd"));
    CHECK(!dev_file_tracked(NULL));
}

static void test_page(void) {
    CHECK(dev_page_choice(false, true, DEV_SNAPSHOT_READY, false) == DEV_PAGE_BUNDLED);
    CHECK(dev_page_choice(true, false, DEV_SNAPSHOT_READY, false) == DEV_PAGE_BUNDLED);
    CHECK(dev_page_choice(true, true, DEV_SNAPSHOT_READY, false) == DEV_PAGE_GUEST);
    // Before the guest has booted the page is asked for; the server answers
    // once the folder has been read.
    CHECK(dev_page_choice(true, true, DEV_SNAPSHOT_NOT_YET, false) == DEV_PAGE_GUEST);
    CHECK(dev_page_choice(true, true, DEV_SNAPSHOT_MISSING, false) == DEV_PAGE_FALLBACK);
    CHECK(dev_page_choice(true, true, DEV_SNAPSHOT_READY, true) == DEV_PAGE_FALLBACK);
    // Off wins over a failure: no message when the page was not asked for.
    CHECK(dev_page_choice(false, true, DEV_SNAPSHOT_MISSING, true) == DEV_PAGE_BUNDLED);
}

static void test_names(void) {
    char out[DEV_PATH_LIMIT + 1];
    CHECK(dev_frontend_name("/", "xterm-term.html", out, sizeof(out)) && strcmp(out, "xterm-term.html") == 0);
    CHECK(dev_frontend_name("/term.css", "x", out, sizeof(out)) && strcmp(out, "term.css") == 0);
    CHECK(dev_frontend_name("/xterm-vendor/xterm.css", "x", out, sizeof(out)) &&
            strcmp(out, "xterm-vendor/xterm.css") == 0);
    static const char *const refused[] = {
        NULL, "", "term.css", "//term.css", "/../term.css", "/a/../b", "/.hidden", "/a/.b", "/a/", "/a//b",
        "/a b", "/a%2fb", "/a\\b", "/a?b", "/caf\xc3\xa9.css", "/a/b/c/d/e/f/g",
        "/a\x01", "/..", "/.",
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++)
        CHECK(!dev_frontend_name(refused[i], "x", out, sizeof(out)));
    CHECK(dev_frontend_name("/a/b/c/d/e/f", "x", out, sizeof(out)));
    char longer[DEV_PATH_LIMIT + 3];
    memset(longer, 'a', sizeof(longer) - 1);
    longer[0] = '/';
    longer[sizeof(longer) - 1] = '\0';
    CHECK(!dev_frontend_name(longer, "x", out, sizeof(out)));
    longer[DEV_PATH_LIMIT + 1] = '\0';
    CHECK(dev_frontend_name(longer, "x", out, sizeof(out)));
    char tiny[4];
    CHECK(!dev_frontend_name("/term.css", "x", tiny, sizeof(tiny)));
    // A missing entry page name is refused, not read as "".
    CHECK(!dev_frontend_name("/", NULL, out, sizeof(out)));

    CHECK(strncmp(dev_frontend_type("a.html"), "text/html", 9) == 0);
    CHECK(strncmp(dev_frontend_type("xterm-vendor/x.mjs"), "text/javascript", 15) == 0);
    CHECK(strcmp(dev_frontend_type("ghostty-vt.wasm"), "application/wasm") == 0);
    CHECK(dev_frontend_type("noextension") == NULL);
    CHECK(dev_frontend_type("a.sh") == NULL);
    CHECK(dev_frontend_type("a.plist") == NULL);
    CHECK(dev_frontend_type("dir.html/file") == NULL);
    CHECK(dev_frontend_type(NULL) == NULL);

    CHECK(dev_frontend_bundled("xterm-term.html", true));
    CHECK(dev_frontend_bundled("xterm-vendor/xterm-classic.js", true));
    CHECK(dev_frontend_bundled("FiraCodeNerdFontMono-Bold.ttf", false));
    CHECK(!dev_frontend_bundled("xterm-vendor/a/b.js", true));
    CHECK(!dev_frontend_bundled("xterm-vendor/", true));
    CHECK(!dev_frontend_bundled("xterm-vendor/xterm.css", false));
    CHECK(!dev_frontend_bundled("ghostty-web.js", true));
    CHECK(dev_frontend_bundled("ghostty-web.js", false));
    // Other app files are never served.
    CHECK(!dev_frontend_bundled("Info.plist", true));
    CHECK(!dev_frontend_bundled("termios-selftest.sh", true));
    CHECK(!dev_frontend_bundled("RootfsPatch.bundle/manifest.plist", true));
    CHECK(strcmp(dev_frontend_entry(true), "xterm-term.html") == 0);
    CHECK(strcmp(dev_frontend_entry(false), "term.html") == 0);
}

static void test_navigation(void) {
    // The app's own loads, in either direction.
    CHECK(dev_navigation_allowed(true, DEV_SCHEME, "file", ""));
    CHECK(dev_navigation_allowed(true, "file", DEV_SCHEME, DEV_SCHEME_HOST));
    // A bundled page is left alone.
    CHECK(dev_navigation_allowed(false, "file", "https", "example.com"));
    CHECK(dev_navigation_allowed(false, NULL, "https", "example.com"));
    // The page from the guest stays in its folder.
    CHECK(dev_navigation_allowed(false, DEV_SCHEME, DEV_SCHEME, DEV_SCHEME_HOST));
    CHECK(dev_navigation_allowed(false, DEV_SCHEME, "about", ""));
    CHECK(!dev_navigation_allowed(false, DEV_SCHEME, DEV_SCHEME, "other"));
    CHECK(!dev_navigation_allowed(false, DEV_SCHEME, DEV_SCHEME, NULL));
    CHECK(!dev_navigation_allowed(false, DEV_SCHEME, "file", ""));
    CHECK(!dev_navigation_allowed(false, DEV_SCHEME, "https", "example.com"));
    CHECK(!dev_navigation_allowed(false, DEV_SCHEME, "http", "127.0.0.1"));
    CHECK(!dev_navigation_allowed(false, DEV_SCHEME, "data", ""));
    CHECK(!dev_navigation_allowed(false, DEV_SCHEME, "blob", ""));
    CHECK(!dev_navigation_allowed(false, DEV_SCHEME, "termios", ""));
    CHECK(!dev_navigation_allowed(false, DEV_SCHEME, NULL, NULL));
}

static void test_match(void) {
    static const char *const names[] = {
        "/usr/local/bin/termios-keep", "/etc/motd", "/usr/local/src/termios-bus/termios_bus.h",
        "/usr/local/include/termios_bus.h", "/usr/local/bin/termios",
    };
    size_t n = sizeof(names) / sizeof(names[0]);
    CHECK(dev_match_file("/etc/motd", names, n) == 1);
    CHECK(dev_match_file("motd", names, n) == 1);
    CHECK(dev_match_file("termios-keep", names, n) == 0);
    CHECK(dev_match_file("termios", names, n) == 4);
    CHECK(dev_match_file("termios_bus.h", names, n) == -2);
    CHECK(dev_match_file("/usr/local/include/termios_bus.h", names, n) == 3);
    CHECK(dev_match_file("bin/termios-keep", names, n) == -1);
    CHECK(dev_match_file("/etc/passwd", names, n) == -1);
    CHECK(dev_match_file("", names, n) == -1);
    CHECK(dev_match_file(NULL, names, n) == -1);
}

static void test_repo(void) {
    char out[512];
    CHECK(dev_repo_source("/usr/local/bin/termios-setup", out, sizeof(out)) &&
            strcmp(out, "tools/setup/termios-setup") == 0);
    CHECK(dev_repo_source("/usr/local/share/termios/setup/profiles/base.sh", out, sizeof(out)) &&
            strcmp(out, "tools/setup/profiles/base.sh") == 0);
    CHECK(dev_repo_source("/usr/local/src/termios-bus/termios-bus.c", out, sizeof(out)) &&
            strcmp(out, "tools/guest/termios-bus/termios-bus.c") == 0);
    CHECK(dev_repo_source("/usr/local/share/termios/selftest.sh", out, sizeof(out)) &&
            strcmp(out, "app/termios-selftest.sh") == 0);
    CHECK(!dev_repo_source("/usr/local/bin/termios", out, sizeof(out)));
    CHECK(!dev_repo_source("/etc/motd", out, sizeof(out)));
    CHECK(!dev_repo_source("/usr/local/share/termios/setup/", out, sizeof(out)));
    CHECK(!dev_repo_source("/usr/local/share/termios/setup/../../../etc/x", out, sizeof(out)));
    CHECK(!dev_repo_source(NULL, out, sizeof(out)));
    char tiny[8];
    CHECK(!dev_repo_source("/usr/local/bin/termios-setup", tiny, sizeof(tiny)));
}

// --- Against the tree ---

static char *slurp(const char *path, size_t *length) {
    FILE *file = fopen(path, "rb");
    if (file == NULL)
        return NULL;
    char *data = NULL;
    long size = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    if (size >= 0 && fseek(file, 0, SEEK_SET) == 0 && (data = malloc((size_t) size + 1)) != NULL) {
        if (fread(data, 1, (size_t) size, file) != (size_t) size) {
            free(data);
            data = NULL;
        } else {
            data[size] = '\0';
            *length = (size_t) size;
        }
    }
    fclose(file);
    return data;
}

static bool same_file(const char *a, const char *b) {
    size_t la = 0, lb = 0;
    char *da = slurp(a, &la), *db = slurp(b, &lb);
    bool same = da != NULL && db != NULL && la == lb && memcmp(da, db, la) == 0;
    free(da);
    free(db);
    return same;
}

// Every manifest entry with a repository source: the source exists and the
// bundle copy is identical to it, so an exported pair is consistent.
static void test_tree(const char *project) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/app/RootfsPatch.bundle/manifest.plist", project);
    size_t length = 0;
    char *manifest = slurp(path, &length);
    CHECK(manifest != NULL);
    unsigned sources = 0;
    for (char *p = strstr(manifest, "<key>dst</key>"); p != NULL; p = strstr(p + 1, "<key>dst</key>")) {
        char dst[512], src[512];
        if (sscanf(p, "<key>dst</key> <string>%511[^<]</string> <key>src</key> <string>%511[^<]</string>",
                dst, src) != 2) {
            fprintf(stderr, "cannot read the manifest entry at %.60s\n", p);
            exit(1);
        }
        char repo[512];
        if (!dev_repo_source(dst, repo, sizeof(repo)))
            continue;
        char a[1024], b[1024];
        snprintf(a, sizeof(a), "%s/%s", project, repo);
        snprintf(b, sizeof(b), "%s/app/RootfsPatch.bundle/%s", project, src);
        if (!same_file(a, b)) {
            fprintf(stderr, "%s: %s and the bundle copy %s differ or are missing\n", dst, repo, src);
            exit(1);
        }
        checks++;
        sources++;
    }
    free(manifest);
    CHECK(sources >= 20);
    // The sources of the files the app installs itself.
    static const char *const managed[] = {
        "/usr/local/share/termios/selftest.sh", "/usr/local/share/termios/termux-compat.sh",
        "/usr/local/share/termios/clipboard.sh",
    };
    for (size_t i = 0; i < sizeof(managed) / sizeof(managed[0]); i++) {
        char repo[512], full[1024];
        CHECK(dev_repo_source(managed[i], repo, sizeof(repo)));
        snprintf(full, sizeof(full), "%s/%s", project, repo);
        FILE *file = fopen(full, "rb");
        CHECK(file != NULL);
        fclose(file);
    }
    // One rule records the overlay version, with or without developer mode:
    // app/DevMode.m leaves it to FsRecordOverlayResult (app/CurrentRoot.m),
    // the only writer of the version, which skips it when a file failed.
    snprintf(path, sizeof(path), "%s/app/DevMode.m", project);
    char *devmode = slurp(path, &length);
    CHECK(devmode != NULL);
    CHECK(strstr(devmode, "FsRecordOverlayResult(version, ") != NULL);
    // It only reads the version, with the reader that never waits on a
    // FIFO or follows a link (app/GuestRegularFile.h).
    for (char *name = strstr(devmode, "\"/ish/overlay-"); name != NULL; name = strstr(name + 1, "\"/ish/overlay-"))
        CHECK(strncmp(name - 19, "guest_regular_read(\"/ish/overlay-version\", ", 43) == 0);
    CHECK(strstr(devmode, "generic_open(\"/ish/") == NULL);
    free(devmode);
    snprintf(path, sizeof(path), "%s/app/CurrentRoot.m", project);
    char *current_root = slurp(path, &length);
    CHECK(current_root != NULL);
    char *rule = strstr(current_root, "void FsRecordOverlayResult(");
    // The iPhone build records through guest_overlay_record, which
    // tests/imports/file_replace_test.c runs; the other build does it here.
    CHECK(rule != NULL && strstr(rule, "guest_overlay_record(version, pending.UTF8String)") != NULL);
    char *write = strstr(current_root, "\"/ish/overlay-version\", [NSString");
    CHECK(rule != NULL && write != NULL && write > rule && strstr(write + 1, "\"/ish/overlay-version\", [NSString") == NULL);
    char *skip = strstr(rule, "if (pending != nil) {");
    CHECK(skip != NULL && skip < write && strstr(skip, "return;") < write);
    // The overlay opens guest files only through that header and
    // app/GuestFileReplace.h.
    CHECK(strstr(current_root, "generic_open(") == NULL);
    CHECK(strstr(current_root, "return guest_regular_read(path, buf, size);") != NULL);
    CHECK(strstr(current_root, "return guest_update_file_whole(path, buf, size, mode);") != NULL);
    CHECK(strstr(current_root, "guest_regular_write(") == NULL);
    free(current_root);
    // The bundled front end is what app/terminal has.
    const char *const *lists[] = {dev_frontend_xterm_files, dev_frontend_ghostty_files, dev_frontend_fonts};
    for (size_t l = 0; l < 3; l++) {
        for (const char *const *file = lists[l]; *file != NULL; file++) {
            snprintf(path, sizeof(path), "%s/app/terminal/%s", project, *file);
            FILE *handle = fopen(path, "rb");
            if (handle == NULL) {
                fprintf(stderr, "%s is listed as a front-end file but missing\n", path);
                exit(1);
            }
            fclose(handle);
            checks++;
        }
    }
}

int main(int argc, char **argv) {
    test_switches();
    test_files();
    test_page();
    test_names();
    test_navigation();
    test_match();
    test_repo();
    if (argc > 1)
        test_tree(argv[1]);
    printf("devmode-core-ok %u checks\n", checks);
    return 0;
}
