// What a program learns about symbolic links and other special files from
// getdents64, lstat, stat, statx, open and read. Directory walkers such as
// ripgrep take the type from getdents64 and open whatever it calls a regular
// file, so a link to a directory reported as a regular file ends the walk with
// EISDIR. The output is compared with the same program run natively.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static const char *errname(int e) {
    switch (e) {
    case 0: return "ok";
    case ENOENT: return "ENOENT";
    case EISDIR: return "EISDIR";
    case ENOTDIR: return "ENOTDIR";
    case ELOOP: return "ELOOP";
    case EINVAL: return "EINVAL";
    case EBADF: return "EBADF";
    case ENXIO: return "ENXIO";
    default: return "other";
    }
}

static char mode_letter(mode_t m) {
    switch (m & S_IFMT) {
    case S_IFREG: return 'f';
    case S_IFDIR: return 'd';
    case S_IFLNK: return 'l';
    case S_IFIFO: return 'p';
    case S_IFSOCK: return 's';
    case S_IFCHR: return 'c';
    case S_IFBLK: return 'b';
    default: return '?';
    }
}

static char dtype_letter(unsigned char t) {
    switch (t) {
    case DT_REG: return 'f';
    case DT_DIR: return 'd';
    case DT_LNK: return 'l';
    case DT_FIFO: return 'p';
    case DT_SOCK: return 's';
    case DT_CHR: return 'c';
    case DT_BLK: return 'b';
    case DT_UNKNOWN: return 'u';
    default: return '?';
    }
}

struct linux_dirent64 {
    unsigned long long d_ino;
    long long d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[];
};

static int compare(const void *a, const void *b) {
    return strcmp(*(char *const *) a, *(char *const *) b);
}

// Entries of one directory with their getdents64 types, sorted by name.
static void list(int dirfd, const char *label) {
    int fd = openat(dirfd, label, O_RDONLY | O_DIRECTORY);
    if (fd < 0) {
        printf("list %s: %s\n", label, errname(errno));
        return;
    }
    char buf[4096];
    char *lines[64];
    int n = 0;
    long got;
    while ((got = syscall(SYS_getdents64, fd, buf, sizeof buf)) > 0) {
        for (long off = 0; off < got;) {
            struct linux_dirent64 *d = (void *) (buf + off);
            off += d->d_reclen;
            if (strcmp(d->d_name, ".") == 0 || strcmp(d->d_name, "..") == 0 || n == 64)
                continue;
            char *line;
            if (asprintf(&line, "  %s %c", d->d_name, dtype_letter(d->d_type)) < 0)
                exit(2);
            lines[n++] = line;
        }
    }
    close(fd);
    qsort(lines, n, sizeof lines[0], compare);
    printf("list %s:\n", label);
    for (int i = 0; i < n; i++) {
        printf("%s\n", lines[i]);
        free(lines[i]);
    }
}

static void probe(int dirfd, const char *name) {
    struct stat st;
    printf("%s:", name);
    printf(" lstat=%c", fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 ? mode_letter(st.st_mode) : '-');
    if (fstatat(dirfd, name, &st, 0) == 0)
        printf(" stat=%c", mode_letter(st.st_mode));
    else
        printf(" stat=%s", errname(errno));
#ifdef SYS_statx
    struct statx sx;
    if (statx(dirfd, name, AT_SYMLINK_NOFOLLOW, STATX_TYPE, &sx) == 0)
        printf(" statx-nofollow=%c", mode_letter(sx.stx_mode));
    else
        printf(" statx-nofollow=%s", errname(errno));
    if (statx(dirfd, name, 0, STATX_TYPE, &sx) == 0)
        printf(" statx=%c", mode_letter(sx.stx_mode));
    else
        printf(" statx=%s", errname(errno));
#endif
    // The read a walker does after open: EISDIR is right only for a directory.
    int fd = openat(dirfd, name, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        printf(" open=%s", errname(errno));
    } else {
        char c;
        ssize_t r = read(fd, &c, 1);
        printf(" open=ok read=%s", r >= 0 ? "ok" : errname(errno));
        close(fd);
    }
    fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    printf(" nofollow=%s", fd >= 0 ? "ok" : errname(errno));
    if (fd >= 0)
        close(fd);
    fd = openat(dirfd, name, O_RDONLY | O_DIRECTORY);
    printf(" directory=%s", fd >= 0 ? "ok" : errname(errno));
    if (fd >= 0)
        close(fd);
    char target[256];
    ssize_t len = readlinkat(dirfd, name, target, sizeof target - 1);
    if (len >= 0) {
        target[len] = '\0';
        // Absolute targets name the scratch directory, which differs between
        // runs: print only that the target is absolute.
        printf(" readlink=%s", target[0] == '/' ? "(absolute)" : target);
    } else {
        printf(" readlink=%s", errname(errno));
    }
    printf("\n");
}

int main(int argc, char **argv) {
    const char *base = argc > 1 ? argv[1] : "/tmp";
    char dir[512];
    snprintf(dir, sizeof dir, "%s/symlink-types.XXXXXX", base);
    if (mkdtemp(dir) == NULL) {
        perror("mkdtemp");
        return 2;
    }
    int dirfd = open(dir, O_RDONLY | O_DIRECTORY);
    char abs_dir[600];
    snprintf(abs_dir, sizeof abs_dir, "%s/d", dir);
    int fails = 0;
    fails |= mkdirat(dirfd, "d", 0755);
    fails |= mkdirat(dirfd, "d/sub", 0755);
    int f = openat(dirfd, "f", O_WRONLY | O_CREAT, 0644);
    fails |= f < 0 || write(f, "x", 1) != 1;
    close(f);
    fails |= mkfifoat(dirfd, "p", 0644);
    fails |= symlinkat("f", dirfd, "to-file");
    fails |= symlinkat("d", dirfd, "to-dir");
    fails |= symlinkat(abs_dir, dirfd, "to-dir-absolute");
    fails |= symlinkat("missing", dirfd, "dangling");
    fails |= symlinkat("to-dir", dirfd, "to-link-to-dir");
    fails |= symlinkat("../f", dirfd, "d/up-to-file");
    fails |= symlinkat("../d/sub", dirfd, "d/up-to-dir");
    if (fails) {
        printf("setup failed: %s\n", errname(errno));
        return 2;
    }
    list(dirfd, ".");
    list(dirfd, "d");
    list(dirfd, "to-dir");
    static const char *const names[] = {
        "f", "d", "p", "to-file", "to-dir", "to-dir-absolute", "dangling", "to-link-to-dir",
        "d/up-to-file", "d/up-to-dir", "to-dir/up-to-dir",
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        probe(dirfd, names[i]);
    printf("symlink-types-done\n");
    return 0;
}
