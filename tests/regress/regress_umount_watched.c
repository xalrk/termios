// inotify watches inside a tmpfs do not keep it from being unmounted, as on
// Linux: umount succeeds and each watch gets IN_UNMOUNT, then IN_IGNORED.
// iSH answered EBUSY (a watch holds a mount reference), so a dev server
// watching a tmpfs kept it mounted. A mount that is busy for another reason
// (an open file) still answers EBUSY, and its watches stay. Run as root (the
// guest's default user).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define DIR_ "/tmp/regress-umount-watched"

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static char events[4096] __attribute__((aligned(8)));
static int events_len;

// Reads the queued events; returns how many there are.
static int read_events(int in) {
    ssize_t r = read(in, events, sizeof(events));
    events_len = r > 0 ? (int) r : 0;
    int total = 0;
    for (int off = 0; off < events_len; total++)
        off += sizeof(struct inotify_event) + ((struct inotify_event *) (events + off))->len;
    return total;
}

// How many of the events read have mask for wd.
static int count(int wd, uint32_t mask) {
    int n = 0;
    for (int off = 0; off < events_len;) {
        struct inotify_event *e = (void *) (events + off);
        if (e->wd == wd && (e->mask & mask))
            n++;
        off += sizeof(*e) + e->len;
    }
    return n;
}

int main(void) {
    mkdir(DIR_, 0700);
    if (mount("none", DIR_, "tmpfs", 0, NULL) != 0) {
        printf("mount tmpfs: %s\n", strerror(errno));
        return 1;
    }
    mkdir(DIR_ "/d", 0700);
    int fd = open(DIR_ "/f", O_CREAT | O_RDWR, 0600);
    int in = inotify_init1(IN_NONBLOCK);
    int wd_top = inotify_add_watch(in, DIR_, IN_CREATE);
    int wd_sub = inotify_add_watch(in, DIR_ "/d", IN_CREATE);
    check(fd >= 0 && in >= 0 && wd_top >= 0 && wd_sub >= 0, "a tmpfs with an open file and two watches");

    errno = 0;
    check(umount(DIR_) != 0 && errno == EBUSY, "umount while a file is open: EBUSY");
    check(read_events(in) == 0, "and the watches got no event");

    close(fd);
    check(umount(DIR_) == 0, "umount with only the watches left succeeds");
    int total = read_events(in);
    int unmount_top = count(wd_top, IN_UNMOUNT), ignored_top = count(wd_top, IN_IGNORED);
    int unmount_sub = count(wd_sub, IN_UNMOUNT), ignored_sub = count(wd_sub, IN_IGNORED);
    char what[160];
    snprintf(what, sizeof(what), "each watch got IN_UNMOUNT and IN_IGNORED (%d %d %d %d of %d events)",
        unmount_top, ignored_top, unmount_sub, ignored_sub, total);
    check(unmount_top == 1 && ignored_top == 1 && unmount_sub == 1 && ignored_sub == 1, what);
    struct stat st;
    check(stat(DIR_ "/d", &st) != 0, "the tmpfs is gone from the directory");
    close(in);
    rmdir(DIR_);
    printf("umount-watched: %d failure(s)\n", failures);
    return failures != 0;
}
