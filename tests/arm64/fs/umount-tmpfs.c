// Unmounting a tmpfs: idle, with a file open on it, with the working
// directory in it, with a mount below it, and lazily (MNT_DETACH). Each case
// checks the result Linux gives, then that the mount is gone or still there.
// Needs root; run natively under sudo and in the guest.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static int failures;
static char base[256], a[300], sub[320], file[320];

#define CHECK(cond, ...) do { \
    if (!(cond)) { \
        printf("FAIL line %d: ", __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
        failures++; \
    } \
} while (0)

static const char *errname(int r) {
    if (r == 0)
        return "ok";
    switch (errno) {
    case EBUSY: return "EBUSY";
    case EINVAL: return "EINVAL";
    case ENOENT: return "ENOENT";
    case EPERM: return "EPERM";
    default: return strerror(errno);
    }
}

// Whether /proc/self/mountinfo lists a tmpfs mounted on path.
static bool listed(const char *path) {
    FILE *f = fopen("/proc/self/mountinfo", "r");
    if (f == NULL)
        return false;
    char line[2048], point[1024], type[64];
    bool found = false;
    while (fgets(line, sizeof line, f)) {
        const char *sep = strstr(line, " - ");
        if (sscanf(line, "%*d %*d %*u:%*u %*s %1023s", point) == 1 && sep &&
                sscanf(sep, " - %63s", type) == 1 && strcmp(point, path) == 0 && strcmp(type, "tmpfs") == 0)
            found = true;
    }
    fclose(f);
    return found;
}

static int do_mount(const char *path) {
    return mount("none", path, "tmpfs", 0, NULL);
}

static void fill(const char *dir) {
    char path[400];
    snprintf(path, sizeof path, "%s/file", dir);
    int fd = open(path, O_WRONLY | O_CREAT, 0644);
    CHECK(fd >= 0 && write(fd, "data", 4) == 4, "fill %s", path);
    if (fd >= 0)
        close(fd);
    snprintf(path, sizeof path, "%s/dir", dir);
    CHECK(mkdir(path, 0755) == 0, "mkdir %s", path);
    snprintf(path, sizeof path, "%s/dir/inner", dir);
    fd = open(path, O_WRONLY | O_CREAT, 0644);
    CHECK(fd >= 0, "fill %s", path);
    if (fd >= 0)
        close(fd);
}

// umount2 with the expected result, then whether the mount is listed.
static void expect(const char *what, const char *path, int flags, const char *want, bool still_listed) {
    int r = umount2(path, flags);
    const char *got = errname(r);
    printf("%s: %s\n", what, got);
    CHECK(strcmp(got, want) == 0, "%s: %s, Linux gives %s", what, got, want);
    CHECK(listed(path) == still_listed, "%s: mount %s listed", what, still_listed ? "not" : "still");
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    snprintf(base, sizeof base, "%s/umount-tmpfs.%d", argc > 1 ? argv[1] : "/tmp", getpid());
    snprintf(a, sizeof a, "%s/a", base);
    snprintf(sub, sizeof sub, "%s/a/sub", base);
    snprintf(file, sizeof file, "%s/a/file", base);
    if (mkdir(base, 0755) < 0 || mkdir(a, 0755) < 0) {
        perror("mkdir");
        return 2;
    }
    struct stat st;

    // Idle, with files and a directory in it.
    CHECK(do_mount(a) == 0, "mount: %s", errname(-1));
    CHECK(listed(a), "new tmpfs not in mountinfo");
    fill(a);
    expect("plain", a, 0, "ok", false);
    CHECK(stat(file, &st) < 0 && errno == ENOENT, "file still visible after unmount");

    // A file open on it.
    CHECK(do_mount(a) == 0, "mount");
    fill(a);
    int fd = open(file, O_RDONLY);
    CHECK(fd >= 0, "open");
    expect("open file", a, 0, "EBUSY", true);
    close(fd);
    expect("open file closed", a, 0, "ok", false);

    // A directory open on it, with a position in it.
    CHECK(do_mount(a) == 0, "mount");
    fill(a);
    fd = open(a, O_RDONLY | O_DIRECTORY);
    char dirbuf[1024];
    CHECK(fd >= 0 && syscall(SYS_getdents64, fd, dirbuf, 64) > 0, "getdents");
    expect("open directory", a, 0, "EBUSY", true);
    close(fd);
    expect("open directory closed", a, 0, "ok", false);

    // The working directory in it.
    CHECK(do_mount(a) == 0, "mount");
    fill(a);
    CHECK(chdir(a) == 0 && chdir("dir") == 0, "chdir");
    expect("working directory", a, 0, "EBUSY", true);
    CHECK(chdir("/") == 0, "chdir /");
    expect("working directory left", a, 0, "ok", false);

    // A mount below it.
    CHECK(do_mount(a) == 0, "mount");
    CHECK(mkdir(sub, 0755) == 0 && do_mount(sub) == 0, "mount below");
    fill(sub);
    expect("mount below", a, 0, "EBUSY", true);
    expect("the mount below", sub, 0, "ok", false);
    expect("mount below gone", a, 0, "ok", false);

    // Lazy, with a file open: the mount goes at once, the file stays usable.
    CHECK(do_mount(a) == 0, "mount");
    fill(a);
    fd = open(file, O_RDWR);
    CHECK(fd >= 0, "open");
    expect("lazy with an open file", a, MNT_DETACH, "ok", false);
    CHECK(stat(file, &st) < 0 && errno == ENOENT, "file visible after a lazy unmount");
    char data[8] = {0};
    CHECK(fd >= 0 && pread(fd, data, 4, 0) == 4 && memcmp(data, "data", 4) == 0, "read after a lazy unmount");
    CHECK(fd >= 0 && pwrite(fd, "more", 4, 4) == 4, "write after a lazy unmount");
    CHECK(fd >= 0 && fstat(fd, &st) == 0 && st.st_size == 8, "fstat after a lazy unmount");
    close(fd);

    // Lazy, with a mount below it: both go.
    CHECK(do_mount(a) == 0, "mount");
    CHECK(mkdir(sub, 0755) == 0 && do_mount(sub) == 0, "mount below");
    expect("lazy with a mount below", a, MNT_DETACH, "ok", false);
    CHECK(!listed(sub), "mount below a lazy unmount still listed");

    // Lazy with the working directory in it.
    CHECK(do_mount(a) == 0, "mount");
    fill(a);
    CHECK(chdir(a) == 0, "chdir");
    expect("lazy with the working directory", a, MNT_DETACH, "ok", false);
    // A file made relative to that working directory goes into the detached
    // tmpfs on Linux, or fails; it must not land in the directory below.
    int made = open("after-detach", O_WRONLY | O_CREAT, 0644);
    if (made >= 0)
        close(made);
    char below[400];
    snprintf(below, sizeof below, "%s/after-detach", a);
    CHECK(stat(below, &st) < 0 && errno == ENOENT, "a file made in a detached working directory is in %s", a);
    unlink(below);
    CHECK(chdir("/") == 0, "chdir /");

    // MNT_FORCE on an idle tmpfs is a plain unmount.
    CHECK(do_mount(a) == 0, "mount");
    expect("force", a, MNT_FORCE, "ok", false);

    // Errors.
    expect("not a mount point", a, 0, "EINVAL", false);
    char missing[400];
    snprintf(missing, sizeof missing, "%s/missing", base);
    expect("missing path", missing, 0, "ENOENT", false);
    CHECK(do_mount(a) == 0, "mount");
    expect("unknown flag", a, 0x100, "EINVAL", true);
    expect("after the unknown flag", a, 0, "ok", false);

    // Many cycles with files in each.
    int cycles = 0;
    for (int i = 0; i < 200; i++) {
        if (do_mount(a) != 0)
            break;
        fill(a);
        if (umount2(a, i % 2 ? MNT_DETACH : 0) != 0)
            break;
        cycles++;
    }
    printf("cycles: %d\n", cycles);
    CHECK(cycles == 200, "only %d mount and unmount cycles", cycles);

    // After a failure, mounts may be left: take them all down.
    if (chdir("/") < 0)
        perror("chdir");
    for (int i = 0; i < 8; i++) {
        umount2(sub, MNT_DETACH);
        umount2(a, MNT_DETACH);
    }
    rmdir(a);
    rmdir(base);
    if (failures) {
        printf("umount-tmpfs: %d failure(s)\n", failures);
        return 1;
    }
    printf("umount-tmpfs-ok\n");
    return 0;
}
