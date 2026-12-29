// Device nodes on a file system mounted with MS_NODEV do not open (EACCES,
// as on Linux); O_PATH still names them, and the same node on a mount
// without the flag opens. The emulator stored the flag and ignored it. Run
// as root (the guest's default user).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#ifndef O_PATH
#define O_PATH 010000000
#endif

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

// Mount a tmpfs at dir with flags, make /dev/null's node in it, open it.
static void null_node(const char *dir, unsigned long flags, int want_err) {
    char path[128], what[200];
    mkdir(dir, 0700);
    if (mount("none", dir, "tmpfs", flags, NULL) != 0) {
        snprintf(what, sizeof(what), "mount tmpfs at %s (%s)", dir, strerror(errno));
        check(0, what);
        rmdir(dir);
        return;
    }
    snprintf(path, sizeof(path), "%s/null", dir);
    if (mknod(path, S_IFCHR | 0666, makedev(1, 3)) != 0) {
        snprintf(what, sizeof(what), "mknod %s (%s)", path, strerror(errno));
        check(0, what);
    } else {
        errno = 0;
        int fd = open(path, O_RDWR);
        int err = fd < 0 ? errno : 0;
        snprintf(what, sizeof(what), "open %s on a%s mount: %s (got %s)", path, flags & MS_NODEV ? " nodev" : "",
            want_err ? strerror(want_err) : "success", fd < 0 ? strerror(err) : "success");
        check(err == want_err, what);
        if (fd >= 0) {
            check(write(fd, "x", 1) == 1, "the node is /dev/null");
            close(fd);
        }
        fd = open(path, O_PATH);
        snprintf(what, sizeof(what), "O_PATH open %s: success (got %s)", path, fd < 0 ? strerror(errno) : "success");
        check(fd >= 0, what);
        if (fd >= 0)
            close(fd);
        unlink(path);
    }
    umount(dir);
    rmdir(dir);
}

int main(void) {
    if (geteuid() != 0) {
        printf("mount-nodev: not root, skipped\n");
        printf("mount-nodev: 0 failure(s)\n");
        return 0;
    }
    null_node("/tmp/regress_mount_nodev", MS_NODEV, EACCES);
    null_node("/tmp/regress_mount_dev", 0, 0);
    printf("mount-nodev: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
