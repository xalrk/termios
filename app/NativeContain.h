// File system calls of a native program, kept inside the guest's files.
//
// A native program runs in the app process and opens host files itself. The
// loader rebinds the program's path-taking imports to the functions below,
// which refuse any path that resolves outside the trees the app allows (the
// guest's root file system and its mounted folders): the program sees such a
// path as missing (ENOENT), whether or not it exists. Errors that say nothing
// about where a name leads (out of descriptors or memory, an interrupted call,
// an I/O error) are passed through as themselves. The decision is made on
// the file actually reached: a file is opened (non-blocking, never as a
// controlling terminal) and its descriptor's path is checked, so a host link,
// "..", a relative name or another thread's rename cannot lead elsewhere. A
// name that cannot be opened is judged by its directory, opened the same way,
// and a final component that is a host link to somewhere else reports ENOENT.
// Writes are opened through the checked directory without following a final
// link, so nothing outside is created or truncated.
//
// A folder the user mounted read-only stays as it is: whatever would change it
// or a file in it fails with EROFS. That is asked of the path the system gives
// for the directory or the open file, before anything is changed.
//
// Header-only and portable (Darwin and Linux), so that the Linux and macOS
// policy tests (tests/policy/native-contain.c) run the same code as the app.
// The caller sets native_contain_allowed and native_contain_writable before the
// first call.

#ifndef NATIVE_CONTAIN_H
#define NATIVE_CONTAIN_H

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE // O_PATH
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/param.h> // MAXPATHLEN
#endif

// Whether a resolved absolute host path lies in an allowed tree.
static bool (*native_contain_allowed)(const char *resolved_host_path);
// Whether what is at such a path may be changed.
static bool (*native_contain_writable)(const char *resolved_host_path);

#ifdef __APPLE__
#define NATIVE_CONTAIN_PATH_MAX MAXPATHLEN
// Opens the link itself rather than its target.
#define NATIVE_CONTAIN_O_LINK O_SYMLINK
// To stat or check a name: readable files and directories, without waiting.
#define NATIVE_CONTAIN_O_LOOK (O_RDONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC)
#define NATIVE_CONTAIN_O_DIR (O_RDONLY | O_DIRECTORY | O_CLOEXEC)
#else
#define NATIVE_CONTAIN_PATH_MAX PATH_MAX
#define NATIVE_CONTAIN_O_LINK (O_PATH | O_NOFOLLOW)
#define NATIVE_CONTAIN_O_LOOK (O_PATH | O_CLOEXEC)
#define NATIVE_CONTAIN_O_DIR (O_PATH | O_DIRECTORY | O_CLOEXEC)
#endif

static bool native_contain_path_allowed(const char *resolved) {
    return resolved != NULL && resolved[0] == '/' && native_contain_allowed != NULL &&
        native_contain_allowed(resolved);
}

// The path of the file an open descriptor refers to.
static bool native_contain_fd_path(int fd, char out[NATIVE_CONTAIN_PATH_MAX]) {
#ifdef __APPLE__
    return fcntl(fd, F_GETPATH, out) == 0;
#else
    char link[64];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, out, NATIVE_CONTAIN_PATH_MAX - 1);
    if (n <= 0)
        return false;
    out[n] = '\0';
    return true;
#endif
}

static bool native_contain_fd_allowed(int fd) {
    char path[NATIVE_CONTAIN_PATH_MAX];
    return fd >= 0 && native_contain_fd_path(fd, path) && native_contain_path_allowed(path);
}

static bool native_contain_path_writable(const char *resolved) {
    return native_contain_writable != NULL && native_contain_writable(resolved);
}

// Whether the open file or directory is one that may not be changed. What has
// no path (a pipe, a socket) is not.
static bool native_contain_fd_read_only(int fd) {
    char path[NATIVE_CONTAIN_PATH_MAX];
    return fd >= 0 && native_contain_fd_path(fd, path) && !native_contain_path_writable(path);
}

// The same for the name leaf in the open directory parent ("." for the
// directory itself), whether or not it exists.
static bool native_contain_leaf_read_only(int parent, const char *leaf) {
    char path[NATIVE_CONTAIN_PATH_MAX + NAME_MAX + 2];
    if (!native_contain_fd_path(parent, path))
        return true;
    size_t n = strlen(path);
    if (strcmp(leaf, ".") != 0)
        snprintf(path + n, sizeof(path) - n, "%s%s", n > 0 && path[n - 1] == '/' ? "" : "/", leaf);
    return !native_contain_path_writable(path);
}

// Errors of the process or the system, not of the name: passed through at
// once, as they tell nothing about where the name leads.
static bool native_contain_resource_error(int error) {
    return error == EMFILE || error == ENFILE || error == ENOMEM || error == EAGAIN || error == EINTR ||
        error == ENOBUFS;
}

// Errors of the directory open that are kept rather than reported as ENOENT.
static bool native_contain_kept_error(int error) {
    return native_contain_resource_error(error) || error == EIO || error == ENAMETOOLONG;
}

static void native_contain_close(int fd) {
    int error = errno;
    close(fd);
    errno = error;
}

// Opens the directory that holds path's last component, relative to dirfd,
// and returns it when it is allowed, with the component in leaf ("." when
// the path ends in "." or ".." or names "/", so the path itself is opened).
// Otherwise -1 with errno ENOENT (ENAMETOOLONG for an overlong path, ENOTDIR
// when the directory named is an allowed file, and a resource or I/O error as
// itself).
static int native_contain_parent(int dirfd, const char *path, char *leaf, size_t leaf_size) {
    char dir[NATIVE_CONTAIN_PATH_MAX];
    size_t n = strlen(path);
    if (n == 0) {
        errno = ENOENT;
        return -1;
    }
    if (n >= sizeof(dir)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    memcpy(dir, path, n + 1);
    while (n > 1 && dir[n - 1] == '/')
        dir[--n] = '\0';
    char *slash = strrchr(dir, '/');
    const char *last = slash != NULL ? slash + 1 : dir;
    if (strcmp(last, ".") == 0 || strcmp(last, "..") == 0 || strcmp(dir, "/") == 0) {
        snprintf(leaf, leaf_size, ".");
    } else {
        if (strlen(last) >= leaf_size) {
            errno = ENAMETOOLONG;
            return -1;
        }
        snprintf(leaf, leaf_size, "%s", last);
        if (slash == NULL)
            snprintf(dir, sizeof(dir), ".");
        else if (slash == dir)
            dir[1] = '\0';
        else
            *slash = '\0';
    }
    int fd = openat(dirfd, dir, NATIVE_CONTAIN_O_DIR);
    if (fd >= 0 && !native_contain_fd_allowed(fd)) {
        close(fd);
        fd = -1;
    } else if (fd < 0 && errno == ENOTDIR) {
        // An allowed file where a directory was named is reported as such.
        int file = openat(dirfd, dir, NATIVE_CONTAIN_O_LOOK);
        if (file < 0 && native_contain_resource_error(errno))
            return -1;
        bool inside = native_contain_fd_allowed(file);
        if (file >= 0)
            close(file);
        errno = inside ? ENOTDIR : ENOENT;
        return -1;
    }
    if (fd < 0 && !native_contain_kept_error(errno))
        errno = ENOENT;
    return fd;
}

// The errno to report for a name that could not be opened: the system's
// when its directory is allowed and the name is no host link, else ENOENT.
static int native_contain_failure(int dirfd, const char *path, int error) {
    if (native_contain_resource_error(error)) {
        errno = error;
        return -1;
    }
    char leaf[NAME_MAX + 1];
    int parent = native_contain_parent(dirfd, path, leaf, sizeof(leaf));
    if (parent < 0) {
        if (!native_contain_kept_error(errno) || errno == ENAMETOOLONG)
            errno = error == ENAMETOOLONG || (error == ENOTDIR && errno == ENOTDIR) ? error : ENOENT;
        return -1;
    }
    struct stat st;
    if (error != ENOENT && fstatat(parent, leaf, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode))
        error = ENOENT;
    close(parent);
    errno = error;
    return -1;
}

static bool native_contain_writes(int flags) {
    return (flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC | O_APPEND)) != 0;
}

// The directory of a name that is to be made or removed, as
// native_contain_parent gives it, or -1 with errno EROFS when it is read-only.
static int native_contain_change(int dirfd, const char *path, char *leaf, size_t leaf_size) {
    int parent = native_contain_parent(dirfd, path, leaf, leaf_size);
    if (parent >= 0 && native_contain_leaf_read_only(parent, leaf)) {
        close(parent);
        errno = EROFS;
        return -1;
    }
    return parent;
}

// An open that could change something, of a name in a read-only folder: the
// flags left for one that changes nothing after all (O_CREAT of a file that is
// there), or -1 with errno set as Linux sets it.
static int native_contain_read_only_flags(int parent, const char *leaf, int flags) {
    struct stat st;
    if (fstatat(parent, leaf, &st, AT_SYMLINK_NOFOLLOW) < 0) {
        if (errno == ENOENT && (flags & O_CREAT))
            errno = EROFS;
        return -1;
    }
    if ((flags & O_CREAT) && (flags & O_EXCL))
        errno = EEXIST;
    else if (S_ISLNK(st.st_mode))
        errno = ELOOP;
    else if ((flags & O_ACCMODE) == O_RDONLY && !(flags & O_TRUNC))
        return flags & ~O_CREAT;
    else
        errno = S_ISDIR(st.st_mode) ? EISDIR : EROFS;
    return -1;
}

static int native_contain_openat(int dirfd, const char *path, int flags, mode_t mode) {
    if (path == NULL) {
        errno = EFAULT;
        return -1;
    }
    if (native_contain_writes(flags)) {
        char leaf[NAME_MAX + 1];
        int parent = native_contain_parent(dirfd, path, leaf, sizeof(leaf));
        if (parent < 0)
            return -1;
        if (native_contain_leaf_read_only(parent, leaf)) {
            flags = native_contain_read_only_flags(parent, leaf, flags);
            if (flags < 0) {
                native_contain_close(parent);
                return -1;
            }
        }
        // Truncated once the file itself is checked: its name may be spelled
        // in another way than the folder table has it.
        bool writes = (flags & O_ACCMODE) != O_RDONLY, truncates = writes && (flags & O_TRUNC);
        int fd = openat(parent, leaf, (truncates ? flags & ~O_TRUNC : flags) | O_NOFOLLOW | O_NOCTTY, mode);
        native_contain_close(parent);
        if (fd < 0)
            return -1;
        struct stat st;
        int error = !native_contain_fd_allowed(fd) ? ENOENT : writes && native_contain_fd_read_only(fd) ? EROFS : 0;
        if (error == 0 && truncates && (fstat(fd, &st) < 0 || (S_ISREG(st.st_mode) && ftruncate(fd, 0) < 0)))
            error = errno;
        if (error != 0) {
            close(fd);
            errno = error;
            return -1;
        }
        return fd;
    }
    // Non-blocking, so that a FIFO elsewhere cannot hold the call before the
    // check; the caller's blocking mode is put back after it.
    int fd = openat(dirfd, path, flags | O_NONBLOCK | O_NOCTTY, mode);
    if (fd < 0)
        return native_contain_failure(dirfd, path, errno);
    if (!native_contain_fd_allowed(fd)) {
        close(fd);
        errno = ENOENT;
        return -1;
    }
    if (!(flags & O_NONBLOCK)) {
        int status = fcntl(fd, F_GETFL);
        if (status >= 0)
            fcntl(fd, F_SETFL, status & ~O_NONBLOCK);
    }
    return fd;
}

static int native_contain_fstatat(int dirfd, const char *path, struct stat *st, int flag) {
    if (path == NULL) {
        errno = EFAULT;
        return -1;
    }
    bool nofollow = (flag & AT_SYMLINK_NOFOLLOW) != 0;
    int fd = openat(dirfd, path, NATIVE_CONTAIN_O_LOOK | (nofollow ? NATIVE_CONTAIN_O_LINK : 0));
    if (fd >= 0) {
        int result = -1;
        if (native_contain_fd_allowed(fd))
            result = fstat(fd, st);
        else
            errno = ENOENT;
        native_contain_close(fd);
        return result;
    }
    int error = errno;
    if (error == ENOENT || error == ENOTDIR || error == ELOOP || error == ENAMETOOLONG ||
        native_contain_resource_error(error))
        return native_contain_failure(dirfd, path, error);
    // Present but not openable (no read permission, a socket, a protected
    // file while the phone is locked): stat the name in its checked
    // directory without following it. A link that could not be opened is
    // reported as missing.
    char leaf[NAME_MAX + 1];
    int parent = native_contain_parent(dirfd, path, leaf, sizeof(leaf));
    if (parent < 0)
        return -1;
    int result = fstatat(parent, leaf, st, AT_SYMLINK_NOFOLLOW);
    if (result == 0 && S_ISLNK(st->st_mode) && !nofollow) {
        result = -1;
        errno = ENOENT;
    }
    native_contain_close(parent);
    return result;
}

static char *native_contain_realpath(const char *path, char *resolved) {
    if (path == NULL) {
        errno = EINVAL;
        return NULL;
    }
    char *result = realpath(path, resolved);
    if (result == NULL) {
        native_contain_failure(AT_FDCWD, path, errno);
        return NULL;
    }
    if (!native_contain_path_allowed(result)) {
        if (resolved == NULL)
            free(result);
        errno = ENOENT;
        return NULL;
    }
    return result;
}

// A link's own text, from a link in an allowed directory.
static ssize_t native_contain_readlinkat(int dirfd, const char *path, char *buffer, size_t size) {
    if (path == NULL) {
        errno = EFAULT;
        return -1;
    }
    char leaf[NAME_MAX + 1];
    int parent = native_contain_parent(dirfd, path, leaf, sizeof(leaf));
    if (parent < 0)
        return -1;
    ssize_t n = readlinkat(parent, leaf, buffer, size);
    native_contain_close(parent);
    return n;
}

// Whether the name leads to a file, a folder or a link that may not be changed.
// The caller has found it allowed.
static bool native_contain_name_read_only(int dirfd, const char *path, bool nofollow) {
    int fd = openat(dirfd, path, NATIVE_CONTAIN_O_LOOK | (nofollow ? NATIVE_CONTAIN_O_LINK : 0));
    bool read_only;
    if (fd >= 0) {
        read_only = native_contain_fd_read_only(fd);
    } else {
        char leaf[NAME_MAX + 1];
        fd = native_contain_parent(dirfd, path, leaf, sizeof(leaf));
        read_only = fd < 0 || native_contain_leaf_read_only(fd, leaf);
    }
    if (fd >= 0)
        close(fd);
    return read_only;
}

// Access checks answer only for names the program could stat.
static int native_contain_faccessat(int dirfd, const char *path, int mode, int flag) {
    struct stat st;
    if (native_contain_fstatat(dirfd, path, &st, flag & AT_SYMLINK_NOFOLLOW) < 0)
        return -1;
    if ((mode & W_OK) && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) &&
            native_contain_name_read_only(dirfd, path, flag & AT_SYMLINK_NOFOLLOW)) {
        errno = EROFS;
        return -1;
    }
    return faccessat(dirfd, path, mode, flag);
}

static int native_contain_unlinkat(int dirfd, const char *path, int flag) {
    if (path == NULL) {
        errno = EFAULT;
        return -1;
    }
    char leaf[NAME_MAX + 1];
    int parent = native_contain_change(dirfd, path, leaf, sizeof(leaf));
    if (parent < 0)
        return -1;
    int result = unlinkat(parent, leaf, flag);
    native_contain_close(parent);
    return result;
}

// --- Git's global excludes file, found as the guest's rg would find it ---
//
// ripgrep (crates/ignore/src/gitignore.rs, gitconfig_excludes_path) reads
// core.excludesFile from $HOME/.gitconfig, then from
// ${XDG_CONFIG_HOME:-$HOME/.config}/git/config, and otherwise uses
// ${XDG_CONFIG_HOME:-$HOME/.config}/git/ignore; "~" in the value becomes
// $HOME. The app works this out in guest paths and gives the program only
// the resulting file, so no text the guest wrote is turned into a host path.

static bool native_git_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

static bool native_git_utf8(const unsigned char *s, size_t n) {
    for (size_t i = 0; i < n;) {
        unsigned char c = s[i];
        size_t extra = c < 0x80 ? 0 : (c & 0xe0) == 0xc0 ? 1 : (c & 0xf0) == 0xe0 ? 2 : (c & 0xf8) == 0xf0 ? 3 : 4;
        if (extra == 4 || i + extra >= n)
            return false;
        unsigned long code = extra == 0 ? c : (unsigned long) (c & (0x3f >> extra));
        for (size_t k = 1; k <= extra; k++) {
            if ((s[i + k] & 0xc0) != 0x80)
                return false;
            code = (code << 6) | (s[i + k] & 0x3f);
        }
        static const unsigned long least[] = {0, 0x80, 0x800, 0x10000};
        if (code < least[extra] || code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff))
            return false;
        i += extra + 1;
    }
    return true;
}

// Whether text from pos matches \s*$ (allow_quote: \s*"?\s*$) with $ at a
// line end, as the expression's tail after the value.
static bool native_git_tail(const unsigned char *s, size_t length, size_t pos, bool allow_quote) {
    for (;;) {
        while (pos < length && s[pos] != '\n' && native_git_space(s[pos]))
            pos++;
        if (pos == length || s[pos] == '\n')
            return true;
        if (!allow_quote || s[pos] != '"')
            return false;
        allow_quote = false;
        pos++;
    }
}

// The capture for a value starting at start, if the rest of the expression
// matches: the shortest run of non-spaces (\S+?) the tail accepts.
static bool native_git_capture(const unsigned char *s, size_t length, size_t start, size_t *end_out) {
    size_t end = start;
    while (end < length && !native_git_space(s[end]))
        end++;
    if (end == start)
        return false;
    if (end - start > 1 && s[end - 1] == '"' && native_git_tail(s, length, end, false)) {
        *end_out = end - 1;
        return true;
    }
    if (native_git_tail(s, length, end, true)) {
        *end_out = end;
        return true;
    }
    return false;
}

// The value of the first line matching ripgrep's expression
// (?im-u)^\s*excludesfile\s*=\s*"?\s*(\S+?)\s*"?\s*$ into out. False when
// no line matches, the value is not UTF-8 or does not fit.
static bool native_git_excludes_value(const char *text, size_t length, char *out, size_t out_size) {
    const unsigned char *s = (const unsigned char *) text;
    static const char keyword[] = "excludesfile";
    for (size_t line = 0; line < length;) {
        size_t next = line;
        while (next < length && s[next] != '\n')
            next++;
        size_t i = line;
        while (i < length && native_git_space(s[i]))
            i++;
        bool match = i + sizeof(keyword) - 1 <= length;
        for (size_t k = 0; match && k < sizeof(keyword) - 1; k++) {
            unsigned char c = s[i + k];
            if (c >= 'A' && c <= 'Z')
                c = (unsigned char) (c - 'A' + 'a');
            match = c == (unsigned char) keyword[k];
        }
        if (match) {
            i += sizeof(keyword) - 1;
            while (i < length && native_git_space(s[i]))
                i++;
            match = i < length && s[i] == '=';
        }
        size_t start = 0, end = 0;
        if (match) {
            i++;
            while (i < length && native_git_space(s[i]))
                i++;
            // "? is greedy: first with an opening quote taken, then without.
            match = false;
            if (i < length && s[i] == '"') {
                size_t after = i + 1;
                while (after < length && native_git_space(s[after]))
                    after++;
                match = native_git_capture(s, length, after, &end);
                start = after;
            }
            if (!match) {
                match = native_git_capture(s, length, i, &end);
                start = i;
            }
        }
        if (match) {
            size_t n = end - start;
            if (!native_git_utf8(s + start, n) || n >= out_size)
                return false;
            memcpy(out, s + start, n);
            out[n] = '\0';
            return true;
        }
        line = next + 1;
    }
    return false;
}

// Reads a guest file's start into buffer; returns its length or -1.
typedef long (*native_git_reader)(void *context, const char *guest_path, char *buffer, size_t size);

#define NATIVE_GIT_CONFIG_MAX ((size_t) 1 << 20)

static bool native_git_join(char *out, size_t size, const char *dir, const char *name) {
    // As PathBuf::join: a name added to a directory with one slash.
    size_t n = strlen(dir);
    int written = snprintf(out, size, "%s%s%s", dir, n > 0 && dir[n - 1] != '/' ? "/" : "", name);
    return written >= 0 && (size_t) written < size;
}

// "~" replaced by home everywhere, as ripgrep's expand_tilde does.
static bool native_git_expand_tilde(char *out, size_t size, const char *value, const char *home) {
    size_t used = 0;
    for (const char *p = value; *p != '\0'; p++) {
        const char *piece = *p == '~' && home != NULL ? home : NULL;
        size_t n = piece != NULL ? strlen(piece) : 1;
        if (used + n >= size)
            return false;
        memcpy(out + used, piece != NULL ? piece : p, n);
        used += n;
    }
    out[used] = '\0';
    return true;
}

// The guest path of the global excludes file the guest's rg would read, in
// out, or false when it reads none. home and xdg are the guest's HOME and
// XDG_CONFIG_HOME (NULL or empty when unset).
static bool native_git_global_excludes(const char *home, const char *xdg, native_git_reader reader,
        void *context, char *out, size_t out_size) {
    if (home != NULL && home[0] == '\0')
        home = NULL;
    if (xdg != NULL && xdg[0] == '\0')
        xdg = NULL;
    char *buffer = malloc(NATIVE_GIT_CONFIG_MAX);
    if (buffer == NULL)
        return false;
    char path[NATIVE_CONTAIN_PATH_MAX * 2], value[NATIVE_CONTAIN_PATH_MAX];
    bool found = false;
    char config_dir[NATIVE_CONTAIN_PATH_MAX * 2];
    bool have_dir = xdg != NULL ? snprintf(config_dir, sizeof(config_dir), "%s", xdg) < (int) sizeof(config_dir) :
        home != NULL && native_git_join(config_dir, sizeof(config_dir), home, ".config");
    for (int source = 0; source < 2 && !found; source++) {
        bool named = source == 0 ? home != NULL && native_git_join(path, sizeof(path), home, ".gitconfig") :
            have_dir && native_git_join(path, sizeof(path), config_dir, "git/config");
        long n = named ? reader(context, path, buffer, NATIVE_GIT_CONFIG_MAX) : -1;
        if (n >= 0 && native_git_excludes_value(buffer, (size_t) n, value, sizeof(value)))
            found = native_git_expand_tilde(out, out_size, value, home);
    }
    free(buffer);
    if (found)
        return true;
    return have_dir && native_git_join(out, out_size, config_dir, "git/ignore");
}

#endif
