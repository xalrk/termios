// Non-blocking, link-refusing file access for app state (see SafeFile.h).

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "SafeFile.h"

// Opens a regular file without following a final link and without waiting
// for a FIFO's other end; fails for anything that is not a regular file.
static int open_regular(const char *path, int flags, mode_t mode, struct stat *st) {
    // Refuse anything that is not a regular file before opening it: opening
    // a device can have effects of its own.
    struct stat before;
    if (lstat(path, &before) == 0) {
        if (S_ISLNK(before.st_mode))
            return -ELOOP;
        if (!S_ISREG(before.st_mode))
            return -EINVAL;
    } else if (errno != ENOENT || !(flags & O_CREAT)) {
        return -errno;
    }
    // The checks are repeated on the open file, in case PATH changed between.
    int fd = open(path, flags | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC, mode);
    if (fd < 0)
        return errno == EMLINK ? -ELOOP : -errno; // some systems report a link as EMLINK
    if (fstat(fd, st) != 0) {
        int err = -errno;
        close(fd);
        return err;
    }
    if (!S_ISREG(st->st_mode)) {
        close(fd);
        return -EINVAL;
    }
    // Regular files never block; reads and writes below are plain.
    int status = fcntl(fd, F_GETFL);
    if (status >= 0)
        fcntl(fd, F_SETFL, status & ~O_NONBLOCK);
    return fd;
}

static int read_range(int fd, off_t start, size_t count, char **data, size_t *length) {
    char *buffer = malloc(count + 1);
    if (buffer == NULL)
        return -ENOMEM;
    size_t done = 0;
    while (done < count) {
        ssize_t n = pread(fd, buffer + done, count - done, start + (off_t) done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            int err = -errno;
            free(buffer);
            return err;
        }
        if (n == 0)
            break;
        done += (size_t) n;
    }
    buffer[done] = '\0';
    *data = buffer;
    *length = done;
    return 0;
}

int safe_read(const char *path, size_t limit, char **data, size_t *length) {
    struct stat st;
    int fd = open_regular(path, O_RDONLY, 0, &st);
    if (fd < 0)
        return fd;
    if (st.st_size < 0 || (uintmax_t) st.st_size > limit) {
        close(fd);
        return -EFBIG;
    }
    int err = read_range(fd, 0, (size_t) st.st_size, data, length);
    close(fd);
    return err;
}

int safe_read_tail(const char *path, size_t limit, char **data, size_t *length) {
    struct stat st;
    int fd = open_regular(path, O_RDONLY, 0, &st);
    if (fd < 0)
        return fd;
    size_t size = st.st_size > 0 ? (size_t) st.st_size : 0;
    size_t count = size < limit ? size : limit;
    int err = read_range(fd, (off_t) (size - count), count, data, length);
    close(fd);
    if (err != 0 || count == size)
        return err;
    // Drop the partial first line.
    char *newline = memchr(*data, '\n', *length);
    size_t skip = newline != NULL ? (size_t) (newline - *data) + 1 : *length;
    memmove(*data, *data + skip, *length - skip + 1);
    *length -= skip;
    return 0;
}

static bool is_real_directory(const char *dir) {
    struct stat st;
    return lstat(dir, &st) == 0 && S_ISDIR(st.st_mode);
}

int safe_write_atomic(const char *dir, const char *name, const void *data, size_t length) {
    if (strchr(name, '/') != NULL || name[0] == '\0' || name[0] == '.')
        return -EINVAL;
    if (!is_real_directory(dir))
        return -ENOTDIR;
    char temporary[1024], final[1024];
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    unsigned long salt = (unsigned long) now.tv_nsec ^ ((unsigned long) getpid() << 16) ^ (unsigned long) rand();
    if (snprintf(temporary, sizeof(temporary), "%s/.%s.%lx.tmp", dir, name, salt) >= (int) sizeof(temporary) ||
            snprintf(final, sizeof(final), "%s/%s", dir, name) >= (int) sizeof(final))
        return -ENAMETOOLONG;
    int fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0)
        return -errno;
    const char *bytes = data;
    size_t remaining = length;
    int err = 0;
    while (remaining > 0) {
        ssize_t n = write(fd, bytes, remaining);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            err = n < 0 ? -errno : -EIO;
            break;
        }
        bytes += n;
        remaining -= (size_t) n;
    }
    if (err == 0 && fsync(fd) != 0)
        err = -errno;
    close(fd);
    if (err == 0 && rename(temporary, final) != 0)
        err = -errno;
    if (err != 0)
        unlink(temporary);
    return err;
}

int safe_append(const char *path, const void *data, size_t length, size_t rotate_limit) {
    struct stat st;
    if (lstat(path, &st) == 0 && S_ISREG(st.st_mode) && (size_t) st.st_size > rotate_limit) {
        char rotated[1024];
        if (snprintf(rotated, sizeof(rotated), "%s.1", path) < (int) sizeof(rotated))
            rename(path, rotated);
    }
    int fd = open_regular(path, O_WRONLY | O_APPEND | O_CREAT, 0644, &st);
    if (fd < 0)
        return fd;
    // One write, so concurrent appends do not interleave within a record.
    ssize_t written = write(fd, data, length);
    int err = written < 0 ? -errno : (size_t) written != length ? -EIO : 0;
    close(fd);
    return err;
}

int safe_clear_special(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0)
        return errno == ENOENT ? 0 : -errno;
    if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))
        return 0;
    return unlink(path) == 0 ? 1 : -errno;
}

bool safe_json_depth_ok(const char *data, size_t length, int max_depth) {
    int depth = 0;
    bool in_string = false;
    for (size_t i = 0; i < length; i++) {
        char c = data[i];
        if (in_string) {
            if (c == '\\')
                i++;
            else if (c == '"')
                in_string = false;
            continue;
        }
        if (c == '"') {
            in_string = true;
        } else if (c == '[' || c == '{') {
            if (++depth > max_depth)
                return false;
        } else if (c == ']' || c == '}') {
            if (--depth < 0)
                return false;
        }
    }
    return true;
}

int launch_count_increment(const char *dir, const char *name) {
    char path[1024];
    if (snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int) sizeof(path))
        return -ENAMETOOLONG;
    long count = 0;
    char *data = NULL;
    size_t length = 0;
    if (safe_read(path, 64, &data, &length) == 0) {
        char *end = NULL;
        count = strtol(data, &end, 10);
        if (end == data || count < 0 || count > 1000)
            count = 0;
        free(data);
    } else {
        safe_clear_special(path);
    }
    count++;
    char text[32];
    int n = snprintf(text, sizeof(text), "%ld\n", count);
    int err = safe_write_atomic(dir, name, text, (size_t) n);
    return err != 0 ? err : (int) count;
}

int launch_count_reset(const char *dir, const char *name) {
    return safe_write_atomic(dir, name, "0\n", 2);
}
