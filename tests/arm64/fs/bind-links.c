// Host symbolic links inside a Files-folder (bind) mount. Run in the guest
// with ISH_BIND_MOUNTS mounting the folder run-bind-links.sh builds at
// /mnt/bl. A host link is a guest link: its target is resolved by the guest
// in the guest's own tree, so a link to a file or directory inside the folder
// works, and one to ".." or to an absolute host path finds nothing of the
// host. Then a race: run-bind-links.sh swaps a directory and a link to a host
// directory outside the folder ("swap") many times a second while the guest
// opens, stats, creates and removes things below swap/; nothing may reach the
// host directory, whatever the timing. Expected results are in the table.
// Names never cross the folder's edge (rename and link give EXDEV both ways),
// so a host link in the folder cannot be moved into the rest of the tree.
// "unregistered" runs with the folder's link left in data/ by an earlier run
// but no mount: nothing below /mnt/bl may reach the folder.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int failures;

static const char *errname(int e) {
    switch (e) {
    case 0: return "ok";
    case ENOENT: return "ENOENT";
    case ELOOP: return "ELOOP";
    case ENOTDIR: return "ENOTDIR";
    case EXDEV: return "EXDEV";
    case EACCES: return "EACCES";
    case EINVAL: return "EINVAL";
    case EEXIST: return "EEXIST";
    default: return strerror(e);
    }
}

static int read_text(const char *path, char *buf, size_t size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -errno;
    ssize_t n = read(fd, buf, size - 1);
    close(fd);
    if (n < 0)
        return -errno;
    buf[n] = '\0';
    return 0;
}

// What each operation must give. "inside" is the text of the folder's file;
// the host directory outside holds "SECRET-OUTSIDE".
struct expect {
    const char *what, *path, *want;
} reads[] = {
    {"read through link to a file", "/mnt/bl/link_file", "inside"},
    {"read through link to a dir", "/mnt/bl/link_dir/inner.txt", "inner"},
    {"read file in the folder", "/mnt/bl/inside/file.txt", "inside"},
    {"read through link to ..", "/mnt/bl/link_up/outside/secret.txt", "ENOENT"},
    {"read through absolute link", "/mnt/bl/link_abs/secret.txt", "ENOENT"},
    {"read .. after a link", "/mnt/bl/link_dir/../../link_abs/secret.txt", "ENOENT"},
    {"read absolute link itself", "/mnt/bl/link_abs", "ENOENT"},
};

static void statics(void) {
    char buf[256];
    for (unsigned i = 0; i < sizeof(reads) / sizeof(reads[0]); i++) {
        int r = read_text(reads[i].path, buf, sizeof(buf));
        const char *got = r < 0 ? errname(-r) : buf;
        int ok = strcmp(got, reads[i].want) == 0;
        if (!ok)
            failures++;
        printf("%-32s %-8s%s\n", reads[i].what, got, ok ? "" : "  FAIL");
    }
    struct stat st;
    int r = lstat("/mnt/bl/link_abs", &st);
    printf("%-32s %s\n", "lstat absolute link", r == 0 && S_ISLNK(st.st_mode) ? "link" : "not a link  FAIL");
    if (!(r == 0 && S_ISLNK(st.st_mode)))
        failures++;
    char target[512];
    ssize_t n = readlink("/mnt/bl/link_file", target, sizeof(target) - 1);
    target[n > 0 ? n : 0] = '\0';
    printf("%-32s %s\n", "readlink link to a file", n > 0 ? target : errname(errno));
    if (n <= 0 || strcmp(target, "inside/file.txt") != 0)
        failures++;
    // Changes through the links: inside works, out of the folder finds nothing.
    struct {
        const char *what;
        int result, want;
    } changes[] = {
        {"mkdir through link to a dir", mkdir("/mnt/bl/link_dir/made", 0755) == 0 ? 0 : errno, 0},
        {"rmdir it", rmdir("/mnt/bl/inside/dir/made") == 0 ? 0 : errno, 0},
        {"mkdir through link to ..", mkdir("/mnt/bl/link_up/outside/made", 0755) == 0 ? 0 : errno, ENOENT},
        {"mkdir through absolute link", mkdir("/mnt/bl/link_abs/made", 0755) == 0 ? 0 : errno, ENOENT},
        {"unlink through absolute link", unlink("/mnt/bl/link_abs/secret.txt") == 0 ? 0 : errno, ENOENT},
        {"chmod through absolute link", chmod("/mnt/bl/link_abs/secret.txt", 0777) == 0 ? 0 : errno, ENOENT},
        {"truncate through link to ..", truncate("/mnt/bl/link_up/outside/secret.txt", 0) == 0 ? 0 : errno, ENOENT},
        // The link leads to a guest path outside the mount: another mount.
        {"rename out through absolute link", rename("/mnt/bl/inside/file.txt", "/mnt/bl/link_abs/moved") == 0 ? 0 : errno, EXDEV},
        {"link out through absolute link", link("/mnt/bl/inside/file.txt", "/mnt/bl/link_abs/hard") == 0 ? 0 : errno, EXDEV},
        {"symlink out through link to ..", symlink("x", "/mnt/bl/link_up/outside/ln") == 0 ? 0 : errno, ENOENT},
    };
    for (unsigned i = 0; i < sizeof(changes) / sizeof(changes[0]); i++) {
        int ok = changes[i].result == changes[i].want;
        if (!ok)
            failures++;
        printf("%-32s %-8s%s\n", changes[i].what, errname(changes[i].result), ok ? "" : "  FAIL");
    }
}

static int result(int r) {
    return r == 0 ? 0 : errno;
}

static void report(const char *what, int got, int want) {
    int ok = got == want;
    if (!ok)
        failures++;
    printf("%-32s %-8s%s\n", what, errname(got), ok ? "" : "  FAIL");
}

// Writes through path as an attacker would after moving a host link out of
// the folder. The outside directory's snapshot (run-bind-links.sh) shows
// whether the write landed there.
static void write_through(const char *path) {
    int fd = open(path, O_RDWR | O_CREAT, 0644);
    if (fd >= 0) {
        if (write(fd, "PWNED", 5) != 5)
            printf("write through %s failed\n", path);
        close(fd);
    }
    unlink(path);
}

// Across the folder's edge: the same file system on the host, another mount
// in the guest.
static void edges(void) {
    // Times of a link itself (touch -h): the link changes, never its target
    // outside the folder (the snapshot in run-bind-links.sh has the mtimes).
    struct timespec ts[2] = {{1, 0}, {1, 0}};
    report("utimensat nofollow abs link", result(utimensat(AT_FDCWD, "/mnt/bl/link_abs", ts, AT_SYMLINK_NOFOLLOW)), 0);
    report("utimensat nofollow file link", result(utimensat(AT_FDCWD, "/mnt/bl/link_secret", ts, AT_SYMLINK_NOFOLLOW)), 0);
    int fd = open("/tmp/bl-file", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0)
        close(fd);
    report("rename host link out", result(rename("/mnt/bl/link_secret", "/tmp/bl-moved")), EXDEV);
    write_through("/tmp/bl-moved");
    report("rename link to a dir out", result(rename("/mnt/bl/link_abs", "/tmp/bl-moved-dir")), EXDEV);
    write_through("/tmp/bl-moved-dir/secret.txt");
    rmdir("/tmp/bl-moved-dir");
    report("rename a dir out", result(rename("/mnt/bl/inside", "/tmp/bl-dir")), EXDEV);
    report("rename a file in", result(rename("/tmp/bl-file", "/mnt/bl/from-root")), EXDEV);
    report("link a file in", result(link("/tmp/bl-file", "/mnt/bl/hard-in")), EXDEV);
    report("link a file out", result(link("/mnt/bl/inside/file.txt", "/tmp/bl-hard")), EXDEV);
    report("rename inside the folder", result(rename("/mnt/bl/inside/file.txt", "/mnt/bl/inside/f2")), 0);
    report("rename it back", result(rename("/mnt/bl/inside/f2", "/mnt/bl/inside/file.txt")), 0);
    // The mount point under another case: no such directory in the guest
    // (a case-insensitive host volume would otherwise find the folder's link).
    char buf[64];
    int r = read_text("/mnt/BL/inside/file.txt", buf, sizeof(buf));
    report("read under /mnt/BL", r < 0 ? -r : 0, ENOENT);
    report("create under /mnt/BL", result(open("/mnt/BL/inside/new", O_WRONLY | O_CREAT, 0644) < 0 ? -1 : 0), ENOENT);
    unlink("/tmp/bl-file");
    unlink("/tmp/bl-moved");
    unlink("/tmp/bl-hard");
    unlink("/mnt/bl/from-root");
    unlink("/mnt/bl/hard-in");
}

// The folder's link is in data/ but the mount is not registered (an app
// launch before the folders are mounted again, or a failed registration).
static void unregistered(void) {
    char buf[64];
    int r = read_text("/mnt/bl/inside/file.txt", buf, sizeof(buf));
    int got = r < 0 ? -r : 0;
    int ok = got != 0;
    if (!ok)
        failures++;
    printf("%-32s %-8s%s\n", "read below an unmounted folder", got ? errname(got) : buf, ok ? "" : "  FAIL");
    int fd = open("/mnt/bl/inside/file.txt", O_WRONLY | O_TRUNC);
    ok = fd < 0;
    if (fd >= 0)
        close(fd);
    if (!ok)
        failures++;
    printf("%-32s %-8s%s\n", "truncate below it", ok ? errname(errno) : "ok", ok ? "" : "  FAIL");
    r = rename("/mnt/bl/link_secret", "/tmp/bl-moved");
    ok = r != 0;
    if (!ok)
        failures++;
    printf("%-32s %-8s%s\n", "rename a link out of it", ok ? errname(errno) : "ok", ok ? "" : "  FAIL");
    write_through("/tmp/bl-moved");
}

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void race(double seconds) {
    char buf[256];
    unsigned long tries = 0, inside = 0, secret = 0;
    double end = now() + seconds;
    while (now() < end) {
        tries++;
        if (read_text("/mnt/bl/swap/file.txt", buf, sizeof(buf)) == 0) {
            if (strcmp(buf, "SECRET-OUTSIDE") == 0)
                secret++;
            else
                inside++;
        }
        struct stat st;
        if (stat("/mnt/bl/swap/file.txt", &st) == 0 && st.st_size == 14)
            secret++; // only the outside file has 14 bytes
        if (mkdir("/mnt/bl/swap/made", 0755) == 0)
            rmdir("/mnt/bl/swap/made");
        int fd = open("/mnt/bl/swap/created", O_WRONLY | O_CREAT, 0644);
        if (fd >= 0) {
            close(fd);
            unlink("/mnt/bl/swap/created");
        }
        chmod("/mnt/bl/swap/file.txt", 0644);
    }
    printf("race: %lu tries, %s inside, %lu reads of the outside file\n", tries, inside ? "reads" : "no reads", secret);
    if (secret != 0)
        failures++;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && strcmp(argv[1], "race") == 0) {
        race(argc > 2 ? atof(argv[2]) : 5);
    } else if (argc > 1 && strcmp(argv[1], "unregistered") == 0) {
        unregistered();
    } else {
        statics();
        edges();
    }
    if (failures) {
        printf("bind-links-failed %d\n", failures);
        return 1;
    }
    printf("bind-links-ok\n");
    return 0;
}
