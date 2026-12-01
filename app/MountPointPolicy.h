#ifndef MOUNT_POINT_POLICY_H
#define MOUNT_POINT_POLICY_H

// Where a folder picked in the Files app may appear in the guest. Plain C, so
// tests/mounts/mount-point-policy.c can check it off device.
//
// A guest program chooses the mount point, so it could place a folder the
// user picks over a directory that other programs trust, such as one in PATH
// or one that cron reads. Mount points are therefore:
//   - allowed below /mnt, /media, /root and the user's home directory;
//   - never allowed at /, or at or below the system directories listed in
//     mount_point_system_dirs;
//   - allowed anywhere else only after the user has seen a warning that names
//     the exact guest path.

#include <stdbool.h>
#include <string.h>

enum mount_point_class {
    MOUNT_POINT_ALLOWED,
    MOUNT_POINT_NEEDS_WARNING,
    MOUNT_POINT_FORBIDDEN,
};

static const char *const mount_point_system_dirs[] = {
    "/etc", "/bin", "/sbin", "/usr", "/lib", "/lib64", "/proc", "/dev", "/run", "/tmp",
    "/sys", "/var", "/boot",
};

static const char *const mount_point_user_dirs[] = {"/mnt", "/media", "/root"};

// True when path is dir itself or below it.
static inline bool mount_point_within(const char *path, const char *dir) {
    size_t length = strlen(dir);
    return strncmp(path, dir, length) == 0 && (path[length] == '\0' || path[length] == '/');
}

// True when path is absolute without empty, "." or ".." components, without
// a trailing slash, and in ASCII: mount points are compared byte for byte,
// and the host may treat other spellings of a Unicode name as the same name.
static inline bool mount_point_normalized(const char *path) {
    if (path[0] != '/' || path[1] == '\0')
        return false;
    for (const char *p = path; *p != '\0';) {
        p++; // the slash
        const char *end = p;
        while (*end != '\0' && *end != '/')
            end++;
        size_t length = (size_t) (end - p);
        if (length == 0 || (length == 1 && p[0] == '.') || (length == 2 && p[0] == '.' && p[1] == '.'))
            return false;
        for (const char *c = p; c < end; c++) {
            if ((unsigned char) *c >= 0x80)
                return false;
        }
        p = end;
    }
    return true;
}

// Classifies a guest mount point. home is the user's home directory, or
// NULL when it is not known; a home of "/" or one inside a system directory
// grants nothing.
static inline enum mount_point_class mount_point_classify(const char *path, const char *home) {
    if (path == NULL || !mount_point_normalized(path))
        return MOUNT_POINT_FORBIDDEN;
    for (size_t i = 0; i < sizeof(mount_point_system_dirs) / sizeof(mount_point_system_dirs[0]); i++) {
        if (mount_point_within(path, mount_point_system_dirs[i]))
            return MOUNT_POINT_FORBIDDEN;
    }
    // Strictly below a user directory: the directory itself stays in place.
    for (size_t i = 0; i < sizeof(mount_point_user_dirs) / sizeof(mount_point_user_dirs[0]); i++) {
        const char *dir = mount_point_user_dirs[i];
        if (mount_point_within(path, dir) && strcmp(path, dir) != 0)
            return MOUNT_POINT_ALLOWED;
    }
    if (home != NULL && mount_point_normalized(home) && mount_point_classify(home, NULL) != MOUNT_POINT_FORBIDDEN &&
            mount_point_within(path, home) && strcmp(path, home) != 0)
        return MOUNT_POINT_ALLOWED;
    return MOUNT_POINT_NEEDS_WARNING;
}

#endif
