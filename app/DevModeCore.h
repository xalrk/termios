// The decisions behind developer mode (app/DevMode.m, docs/DEVELOPER_MODE.md):
// which guest files the app writes at launch, which terminal page it loads,
// which URL paths the page from the guest may fetch and where it may
// navigate, and where an edited file goes in the repository.
//
// Plain C with no app dependencies, so tests/devmode builds and checks it on
// Linux.

#ifndef DEV_MODE_CORE_H
#define DEV_MODE_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

// The folder a terminal page from the guest is loaded from.
#define DEV_FRONTEND_DIR "/usr/local/share/termios/terminal"
// The page from the guest is served as DEV_SCHEME://DEV_SCHEME_HOST/NAME.
#define DEV_SCHEME "termios-dev"
#define DEV_SCHEME_HOST "terminal"
// Request paths longer than this, or deeper than DEV_PATH_DEPTH, are refused.
#define DEV_PATH_LIMIT 255
#define DEV_PATH_DEPTH 6

// --- Switches ---

struct dev_mode_state {
    bool setting;          // Developer Mode is on in the settings
    bool frontend_setting; // Terminal Page from the Guest is on in the settings
    bool safe_mode;        // the permission policy is in safe mode
    bool self_test;        // an unattended self-test launch (app/SelfTest.m)
};

// Whether developer mode is in effect: the commands work and the page from
// the guest may load. Safe mode and a self-test launch turn it off.
static inline bool dev_mode_active(const struct dev_mode_state *state) {
    return state->setting && !state->safe_mode && !state->self_test;
}

// --- Guest files at launch ---

// What the app does with the guest copies of its own files at a launch.
enum dev_edits_policy {
    DEV_EDITS_TODAY,   // as without developer mode: write every file on a newer manifest
    DEV_EDITS_KEEP,    // leave files that differ from the bundled copy alone
    DEV_EDITS_RESTORE, // put the bundled copy back over every file that differs
};

// was_on: developer mode was on at some launch since edits were last
// restored. While the setting is on, edits are kept, in safe mode and a
// self-test launch too (neither may destroy work; neither runs the commands).
static inline enum dev_edits_policy dev_edits_policy(const struct dev_mode_state *state, bool was_on) {
    if (state->setting)
        return DEV_EDITS_KEEP;
    return was_on ? DEV_EDITS_RESTORE : DEV_EDITS_TODAY;
}

// The guest copy of one file, compared with the bundled copy.
enum dev_file_state {
    DEV_FILE_SAME,
    DEV_FILE_DIFFERENT, // edited
    DEV_FILE_MISSING,
    DEV_FILE_OTHER, // a link, a directory, too large or unreadable
    DEV_FILE_STALE, // differs, but is exactly what the app last installed there: an older version, not an edit
};

// A file that differs from the bundled copy is an edit unless it is what
// the app itself last wrote there (matches_record), as after an update of
// the app: then it is updated like an unedited file.
static inline enum dev_file_state dev_file_classify(enum dev_file_state state, bool matches_record) {
    return state == DEV_FILE_DIFFERENT && matches_record ? DEV_FILE_STALE : state;
}

// Whether a file in this state counts as edited (listed, kept, restored).
static inline bool dev_file_edited(enum dev_file_state state) {
    return state == DEV_FILE_DIFFERENT || state == DEV_FILE_MISSING || state == DEV_FILE_OTHER;
}

enum dev_file_action {
    DEV_ACTION_NONE,    // nothing to write
    DEV_ACTION_WRITE,   // write the bundled copy, as without developer mode
    DEV_ACTION_KEEP,    // an edit developer mode keeps
    DEV_ACTION_RESTORE, // an edit put back to the bundled copy, and counted
};

// newer: the bundled manifest is newer than the one installed. tracked:
// developer mode looks after the file (not one the app rewrites at every
// launch anyway, such as /etc/resolv.conf). Under DEV_EDITS_TODAY the state
// is not read and may be anything.
static inline enum dev_file_action dev_file_decide(enum dev_edits_policy policy, enum dev_file_state state,
        bool newer, bool tracked) {
    if (!tracked || policy == DEV_EDITS_TODAY || !dev_file_edited(state))
        return newer ? DEV_ACTION_WRITE : DEV_ACTION_NONE;
    if (policy == DEV_EDITS_RESTORE)
        return DEV_ACTION_RESTORE;
    // A missing file is installed on a newer manifest: a new root, or a file
    // new in this version, cannot be told from one deleted on purpose.
    if (state == DEV_FILE_MISSING)
        return newer ? DEV_ACTION_WRITE : DEV_ACTION_NONE;
    return DEV_ACTION_KEEP;
}

// Whether the launch has to look at the guest files at all: today's
// behaviour reads none unless the manifest is newer. While edits are kept
// every launch looks, to note what the app installed.
static inline bool dev_launch_needs_pass(enum dev_edits_policy policy, bool newer) {
    return newer || policy != DEV_EDITS_TODAY;
}

// Whether the record that developer mode was on may be cleared after a
// launch: every edit was put back.
static inline bool dev_launch_clears_was_on(enum dev_edits_policy policy, unsigned failed) {
    return policy == DEV_EDITS_RESTORE && failed == 0;
}

// Files the app rewrites at every launch whatever their content, so they are
// never reported as edited.
static inline bool dev_file_tracked(const char *dst) {
    return dst != NULL && strcmp(dst, "/etc/resolv.conf") != 0;
}

// --- Terminal page ---

enum dev_snapshot {
    DEV_SNAPSHOT_NOT_YET, // not read yet (the guest has not booted)
    DEV_SNAPSHOT_READY,
    DEV_SNAPSHOT_MISSING, // the folder or its page is missing, or could not be read
};

enum dev_page {
    DEV_PAGE_BUNDLED,
    DEV_PAGE_GUEST,
    DEV_PAGE_FALLBACK, // the page from the guest was asked for but cannot be used: bundled, and say so
};

// failed: the page from the guest failed to load in this run (it is not tried
// again until termios dev frontend reload or the setting changes).
static inline enum dev_page dev_page_choice(bool active, bool frontend_setting, enum dev_snapshot snapshot,
        bool failed) {
    if (!active || !frontend_setting)
        return DEV_PAGE_BUNDLED;
    if (failed || snapshot == DEV_SNAPSHOT_MISSING)
        return DEV_PAGE_FALLBACK;
    return DEV_PAGE_GUEST;
}

// The file name in the front-end folder for the path of a page URL, written
// to out. "/" is the entry page. Refused (false): anything but letters,
// digits, '.', '_', '-' and '/', an empty segment, a segment starting with
// '.' (so no "..", no hidden file), a trailing '/', more than DEV_PATH_DEPTH
// segments or DEV_PATH_LIMIT bytes.
static inline bool dev_frontend_name(const char *path, const char *entry, char *out, size_t size) {
    if (path == NULL || path[0] != '/' || out == NULL || size == 0)
        return false;
    if (strcmp(path, "/") == 0)
        path = entry != NULL ? entry : "";
    else
        path++;
    size_t length = strlen(path);
    if (length == 0 || length > DEV_PATH_LIMIT || length >= size)
        return false;
    int depth = 1;
    bool segment_start = true;
    for (size_t i = 0; i < length; i++) {
        char c = path[i];
        bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (c == '/') {
            if (segment_start || ++depth > DEV_PATH_DEPTH)
                return false;
            segment_start = true;
            continue;
        }
        if (!letter && c != '.' && c != '_' && c != '-')
            return false;
        if (segment_start && c == '.')
            return false;
        segment_start = false;
    }
    if (segment_start)
        return false;
    memcpy(out, path, length + 1);
    return true;
}

// The content type a front-end file is served with, or NULL for a type the
// page never needs (refused).
static inline const char *dev_frontend_type(const char *name) {
    static const struct {
        const char *extension, *type;
    } types[] = {
        {"html", "text/html; charset=utf-8"}, {"css", "text/css; charset=utf-8"},
        {"js", "text/javascript; charset=utf-8"}, {"mjs", "text/javascript; charset=utf-8"},
        {"json", "application/json"}, {"wasm", "application/wasm"}, {"ttf", "font/ttf"}, {"otf", "font/otf"},
        {"woff", "font/woff"}, {"woff2", "font/woff2"}, {"svg", "image/svg+xml"}, {"png", "image/png"},
        {"txt", "text/plain; charset=utf-8"}, {"md", "text/plain; charset=utf-8"},
    };
    const char *dot = name != NULL ? strrchr(name, '.') : NULL;
    if (dot == NULL || strchr(dot, '/') != NULL)
        return NULL;
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
        if (strcmp(dot + 1, types[i].extension) == 0)
            return types[i].type;
    }
    return NULL;
}

// The entry page of each renderer, and the bundled files that make up the
// terminal front end: the page from the guest may use these by name when the
// folder does not have its own copy (the fonts, for one), and no other file
// of the app. xterm.js also uses every file in xterm-vendor/.
static const char *const dev_frontend_xterm_files[] = {
    "xterm-term.html", "term.css", "xterm-term-bridge.js", NULL,
};
static const char *const dev_frontend_ghostty_files[] = {
    "term.html", "term.css", "term.js", "ghostty-web.js", "ghostty-vt.wasm", NULL,
};
static const char *const dev_frontend_fonts[] = {
    "JetBrainsMonoNerdFontMono-Regular.ttf", "JetBrainsMonoNerdFontMono-Bold.ttf",
    "FiraCodeNerdFontMono-Regular.ttf", "FiraCodeNerdFontMono-Bold.ttf", NULL,
};
#define DEV_FRONTEND_VENDOR "xterm-vendor/"

static inline const char *dev_frontend_entry(bool xterm) {
    return xterm ? "xterm-term.html" : "term.html";
}

// Whether name (from dev_frontend_name) is a bundled front-end file of the
// renderer.
static inline bool dev_frontend_bundled(const char *name, bool xterm) {
    if (name == NULL)
        return false;
    const char *const *lists[] = {xterm ? dev_frontend_xterm_files : dev_frontend_ghostty_files, dev_frontend_fonts};
    for (size_t l = 0; l < 2; l++) {
        for (const char *const *file = lists[l]; *file != NULL; file++) {
            if (strcmp(name, *file) == 0)
                return true;
        }
    }
    size_t prefix = strlen(DEV_FRONTEND_VENDOR);
    return xterm && strncmp(name, DEV_FRONTEND_VENDOR, prefix) == 0 && name[prefix] != '\0' &&
            strchr(name + prefix, '/') == NULL;
}

// Whether a navigation in a terminal page may go ahead. app_load: the app
// itself asked for exactly this URL (its own page load). A page from the
// guest (source DEV_SCHEME) may only go to other pages of its own folder and
// to about:blank; a bundled page is left as without developer mode.
static inline bool dev_navigation_allowed(bool app_load, const char *source_scheme, const char *target_scheme,
        const char *target_host) {
    if (app_load)
        return true;
    if (source_scheme == NULL || strcmp(source_scheme, DEV_SCHEME) != 0)
        return true;
    if (target_scheme == NULL)
        return false;
    if (strcmp(target_scheme, "about") == 0)
        return true;
    return strcmp(target_scheme, DEV_SCHEME) == 0 && target_host != NULL &&
            strcmp(target_host, DEV_SCHEME_HOST) == 0;
}

// --- Files and the repository ---

// Which of names (count of them, guest paths) the argument of termios dev
// diff or reset means: an exact path, or a file name that only one of them
// has. -1: none, -2: more than one.
static inline int dev_match_file(const char *argument, const char *const *names, size_t count) {
    if (argument == NULL || argument[0] == '\0')
        return -1;
    for (size_t i = 0; i < count; i++) {
        if (strcmp(argument, names[i]) == 0)
            return (int) i;
    }
    if (strchr(argument, '/') != NULL)
        return -1;
    int found = -1;
    for (size_t i = 0; i < count; i++) {
        const char *slash = strrchr(names[i], '/');
        if (strcmp(slash != NULL ? slash + 1 : names[i], argument) == 0) {
            if (found >= 0)
                return -2;
            found = (int) i;
        }
    }
    return found;
}

// The repository file a guest file is made from, written to out, or false
// when there is none besides the bundle copy (the overlay files kept only in
// app/RootfsPatch.bundle) or the file is generated (the termios command,
// from app/TermiosDispatch.h).
static inline bool dev_repo_source(const char *dst, char *out, size_t size) {
    static const struct {
        const char *guest, *repo;
        bool prefix;
    } map[] = {
        {"/usr/local/bin/termios-setup", "tools/setup/termios-setup", false},
        {"/usr/local/share/termios/setup/", "tools/setup/", true},
        {"/etc/profile.d/termios-setup.sh", "tools/setup/overlay/termios-setup.sh", false},
        {"/usr/local/bin/termios-job", "tools/guest/termios-job", false},
        {"/usr/local/bin/termios-jobd", "tools/guest/termios-jobd", false},
        {"/usr/local/bin/termios-service", "tools/guest/termios-service", false},
        {"/usr/local/bin/termios-keep", "tools/keep/termios-keep", false},
        {"/usr/local/bin/termios-session", "tools/inbound/termios-session", false},
        {"/usr/local/bin/termios-sshd", "tools/inbound/termios-sshd", false},
        {"/usr/local/share/termios-bus/termios-bus.sh", "tools/guest/termios-bus/termios-bus.sh", false},
        {"/usr/local/src/termios-bus/", "tools/guest/termios-bus/", true},
        {"/usr/local/include/termios_bus.h", "tools/guest/termios-bus/termios_bus.h", false},
        {"/usr/local/share/termios/selftest.sh", "app/termios-selftest.sh", false},
        {"/usr/local/share/termios/termux-compat.sh", "app/termux-compat.sh", false},
        {"/usr/local/share/termios/clipboard.sh", "app/termios-clipboard.sh", false},
    };
    if (dst == NULL)
        return false;
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        size_t length = strlen(map[i].guest);
        bool match = map[i].prefix ? strncmp(dst, map[i].guest, length) == 0 && dst[length] != '\0' &&
                strstr(dst + length, "..") == NULL : strcmp(dst, map[i].guest) == 0;
        if (!match)
            continue;
        int n = snprintf(out, size, "%s%s", map[i].repo, map[i].prefix ? dst + length : "");
        return n > 0 && (size_t) n < size;
    }
    return false;
}

#endif
