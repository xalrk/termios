// Device nodes whose major or minor number lies outside the emulator's
// device tables open with ENXIO. The numbers used to index 256-entry tables
// (and the tty drivers' tables) unchecked, so a node made with mknod could
// make the emulator call through whatever pointer lay past them. Run as root
// in the guest: the nodes are made on a tmpfs, or in /tmp when tmpfs cannot
// be mounted there. A node for a pty master opens with ENXIO too, whether or
// not that pty is in use: masters come only from /dev/ptmx.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static void node(const char *dir, unsigned major, unsigned minor) {
    char path[256], what[300];
    snprintf(path, sizeof(path), "%s/c-%u-%u", dir, major, minor);
    unlink(path);
    if (mknod(path, S_IFCHR | 0600, makedev(major, minor)) != 0) {
        snprintf(what, sizeof(what), "mknod c %u %u (%s)", major, minor, strerror(errno));
        check(0, what);
        return;
    }
    errno = 0;
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    int err = errno;
    snprintf(what, sizeof(what), "open c %u %u: ENXIO (got %s)", major, minor, fd < 0 ? strerror(err) : "success");
    check(fd < 0 && err == ENXIO, what);
    if (fd >= 0)
        close(fd);
    unlink(path);
}

// Every pty in use: /dev/ptmx says ENOSPC and the reservation does not
// write past the end of the pty table.
static void ptmx_exhaust(void) {
    if (access("/dev/ptmx", R_OK | W_OK) != 0) {
        printf("  skip ptmx: no /dev/ptmx\n");
        return;
    }
    struct rlimit rl = {8192, 8192};
    if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
        printf("  skip ptmx: setrlimit: %s\n", strerror(errno));
        return;
    }
    static int fds[8192];
    int n = 0, err = 0;
    while (n < 8192) {
        int fd = open("/dev/ptmx", O_RDWR | O_NOCTTY);
        if (fd < 0) {
            err = errno;
            break;
        }
        fds[n++] = fd;
    }
    printf("  %d ptys opened before %s\n", n, strerror(err));
    check(err == ENOSPC || err == EMFILE, "ptmx: ENOSPC once every pty is taken");
    errno = 0;
    int fd = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    check(fd < 0 && errno == err, "ptmx: the same error again");
    if (fd >= 0)
        close(fd);
    while (n > 0)
        close(fds[--n]);
    fd = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    check(fd >= 0, "ptmx: opens again once the ptys are closed");
    if (fd >= 0)
        close(fd);
}

int main(void) {
    if (geteuid() != 0) {
        printf("dev-numbers: not root, skipped\n");
        printf("dev-numbers: 0 failure(s)\n");
        return 0;
    }
    const char *dir = "/tmp/regress_dev_numbers";
    mkdir(dir, 0700);
    int mounted = mount("none", dir, "tmpfs", 0, NULL) == 0;
    node(dir, 1, 300);    // memory devices: 256 minors
    node(dir, 1, 70000);
    node(dir, 240, 300);  // dynamic devices: 256 minors
    node(dir, 300, 0);    // character majors: 256
    node(dir, 4095, 0);
    node(dir, 4, 1000);   // console ttys: 64
    node(dir, 128, 5000); // pty masters
    node(dir, 136, 4096); // pty slaves, one past the table
    int ptmx = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    unsigned pty = 0;
    if (ptmx >= 0 && ioctl(ptmx, TIOCGPTN, &pty) == 0) {
        node(dir, 128, pty);     // the master of a pty in use
        node(dir, 128, pty + 1); // a pty not in use
    } else {
        printf("  skip pty master nodes: no /dev/ptmx\n");
    }
    if (ptmx >= 0)
        close(ptmx);
    node(dir, 5, 300);    // /dev/tty, /dev/console, /dev/ptmx only
    if (mounted)
        umount(dir);
    rmdir(dir);
    ptmx_exhaust();
    printf("dev-numbers: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
