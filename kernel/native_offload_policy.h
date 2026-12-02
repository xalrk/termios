// Adapted from OpenMinis 72dd6aaa. Header-only so Meson and Xcode use the
// same policy without adding a platform-specific compilation unit.
#ifndef NATIVE_OFFLOAD_POLICY_H
#define NATIVE_OFFLOAD_POLICY_H
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

static inline bool native_offload_name_is_generic(const char *name) {
    return name != NULL && (!strcmp(name, "ffmpeg") || !strcmp(name, "ffprobe"));
}

// Do not replace arbitrary user binaries by basename. Exact paths only:
// relative paths, dot components and duplicate slashes safely fall through.
// Apple-only synthetic commands retain their existing path behaviour.
static inline bool native_offload_path_allowed(const char *name, const char *path) {
    if (name == NULL || path == NULL)
        return false;
    if (!native_offload_name_is_generic(name))
        return true;
    const char *const dirs[] = {"/bin/", "/usr/bin/", "/usr/local/bin/"};
    for (size_t i = 0; i < sizeof(dirs) / sizeof(*dirs); i++) {
        size_t n = strlen(dirs[i]);
        if (strlen(path) == n + strlen(name) && !strncmp(path, dirs[i], n) &&
                !strcmp(path + n, name))
            return true;
    }
    return false;
}

// Packed, double-NUL-terminated exec environment. Keep upstream's override
// for compatibility, and expose the neutral NO_OFFLOAD spelling as well.
static inline bool native_offload_env_disabled(const char *name, const char *envp) {
    if (!native_offload_name_is_generic(name) || envp == NULL)
        return false;
    for (const char *p = envp; *p; p += strlen(p) + 1)
        if (!strcmp(p, "MINIS_NO_FFMPEG_OFFLOAD=1") || !strcmp(p, "NO_OFFLOAD=1"))
            return true;
    return false;
}

// --- Guest paths handed to native programs ---
//
// A native program runs on the host with the app's rights and opens the
// paths in its arguments itself, following host links and "..". Every
// argument that is a guest path is therefore resolved by the guest walk and
// then by a host walk that follows no link (native_offload_host_path in
// native_offload.c); these are the pure rules around that walk.

enum native_arg_kind {
    NATIVE_ARG_KEEP,     // an option, a URL or empty: passed as it is
    NATIVE_ARG_ABSOLUTE, // replaced by its host path, or the run is refused
    NATIVE_ARG_RELATIVE, // checked against the working directory
};

static inline enum native_arg_kind native_offload_arg_kind(const char *arg) {
    if (arg == NULL || arg[0] == '\0' || arg[0] == '-' || strstr(arg, "://") != NULL)
        return NATIVE_ARG_KEEP;
    return arg[0] == '/' ? NATIVE_ARG_ABSOLUTE : NATIVE_ARG_RELATIVE;
}

// Whether a path has a ".." component.
static inline bool native_offload_has_dot_dot(const char *path) {
    for (const char *p = path; (p = strstr(p, "..")) != NULL; p += 2)
        if ((p == path || p[-1] == '/') && (p[2] == '\0' || p[2] == '/'))
            return true;
    return false;
}

// What to do with a relative argument once it has been resolved (error is
// 0 or the resolver's negative errno): pass it as it is (it names the same
// file from the host working directory, which is the guest's), pass the host
// path instead (it goes up with ".."), or refuse the run (it crosses a host
// link, leaves the tree, or is a path the walk could not follow; a single
// name that does not exist yet, such as an output file, is fine).
enum native_arg_action { NATIVE_ARG_PASS, NATIVE_ARG_HOST_PATH, NATIVE_ARG_REFUSE };

static inline enum native_arg_action native_offload_relative_action(const char *arg, int error, int enoent) {
    if (error == 0)
        return native_offload_has_dot_dot(arg) ? NATIVE_ARG_HOST_PATH : NATIVE_ARG_PASS;
    if (error == enoent && strchr(arg, '/') == NULL && strcmp(arg, ".") != 0 && strcmp(arg, "..") != 0)
        return NATIVE_ARG_PASS;
    return NATIVE_ARG_REFUSE;
}

// Splits an absolute guest path into its directory and last name. False for
// a path whose last name is empty, "." or "..", or a directory too long.
static inline bool native_offload_split_leaf(const char *path, char *parent, size_t size, const char **leaf) {
    const char *slash = path != NULL ? strrchr(path, '/') : NULL;
    if (slash == NULL)
        return false;
    const char *name = slash + 1;
    if (name[0] == '\0' || !strcmp(name, ".") || !strcmp(name, ".."))
        return false;
    size_t length = slash == path ? 1 : (size_t) (slash - path);
    if (length >= size)
        return false;
    memcpy(parent, path, length);
    parent[length] = '\0';
    *leaf = name;
    return true;
}

// dir + "/" + leaf into out. False when it does not fit.
static inline bool native_offload_join(char *out, size_t size, const char *dir, const char *leaf) {
    size_t d = strlen(dir), l = strlen(leaf);
    bool slash = d == 0 || dir[d - 1] != '/';
    if (d + slash + l + 1 > size)
        return false;
    memmove(out, dir, d);
    if (slash)
        out[d++] = '/';
    memcpy(out + d, leaf, l + 1);
    return true;
}
#endif
