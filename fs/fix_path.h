#ifndef FS_FIX_PATH_H
#define FS_FIX_PATH_H

static inline const char *fix_path(const char *path) {
    if (path[0] == '/')
        path++;
    // The root is "" or "/". The *at calls take no empty name.
    return path[0] != '\0' ? path : ".";
}

#endif
