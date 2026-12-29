// Native unit test of the backend-independent host-change logic in
// kernel/fsnotify.c (coalescing, cap and timer fallback, suspension, echo
// suppression), driven by a fake backend whose reports are dropped, delayed,
// duplicated and reordered on purpose. Changes are made to a real temporary
// directory; the events are read from the real queues.
#include <assert.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/fsnotify.h"

static struct mount mnt = {.refcount = 1000};

// --- fake backend ---------------------------------------------------------
#define MAX_TARGETS 16
static struct fsnotify_host_target *targets[MAX_TARGETS];
static int ntargets;
static bool refuse;
static atomic_int unwatched;

static void *fake_watch(int fd, bool is_dir, struct fsnotify_host_target *t) {
    (void) fd;
    (void) is_dir;
    if (refuse || ntargets == MAX_TARGETS)
        return NULL;
    fsnotify_host_target_retain(t);
    targets[ntargets] = t;
    return &targets[ntargets++];
}

static void fake_unwatch(void *handle) {
    struct fsnotify_host_target **slot = handle;
    fsnotify_host_target_release(*slot);
    *slot = NULL;
    atomic_fetch_add(&unwatched, 1);
}

static const struct fsnotify_host_backend fake = {
    .name = "fake", .watch = fake_watch, .unwatch = fake_unwatch,
};

// --- helpers ----------------------------------------------------------------
static char root[256];

static void msleep(int ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

static const char *path(const char *fmt, const char *a) {
    static char buf[4][512];
    static int n;
    char *b = buf[n++ % 4];
    char rel[256];
    snprintf(rel, sizeof(rel), fmt, a);
    snprintf(b, 512, "%s/%s", root, rel);
    return b;
}

static void touch(const char *p, const char *data) {
    int fd = open(p, O_WRONLY | O_CREAT | O_APPEND, 0644);
    assert(fd >= 0);
    if (data)
        assert(write(fd, data, strlen(data)) == (ssize_t) strlen(data));
    close(fd);
}

static ino_t ino_of(const char *p) {
    struct stat st;
    assert(stat(p, &st) == 0);
    return st.st_ino;
}

struct ev { int32_t wd; uint32_t mask, cookie; char name[256]; };

// Waits until at least `want` events are queued (or the time is up), then
// reads everything.
static int wait_read(struct fsnotify_group *g, struct ev *out, int max, unsigned want, int timeout_ms) {
    for (int waited = 0; fsnotify_group_pending_events(g) < want && waited < timeout_ms; waited += 5)
        msleep(5);
    static char buf[1 << 20];
    int n = 0;
    for (;;) {
        ssize_t r = fsnotify_group_read(g, buf, sizeof(buf), true);
        if (r == _EAGAIN)
            return n;
        assert(r > 0);
        for (ssize_t off = 0; off < r;) {
            struct ev e = {0};
            uint32_t len;
            memcpy(&e.wd, buf + off, 4);
            memcpy(&e.mask, buf + off + 4, 4);
            memcpy(&e.cookie, buf + off + 8, 4);
            memcpy(&len, buf + off + 12, 4);
            if (len)
                memcpy(e.name, buf + off + 16, len);
            if (n < max)
                out[n] = e;
            n++;
            off += 16 + len;
        }
    }
}

static void expect(struct ev *e, uint32_t mask, const char *name) {
    if (e->mask != mask || strcmp(e->name, name ? name : "") != 0) {
        fprintf(stderr, "expected mask=%#x name=%s, got mask=%#x name=%s\n",
                mask, name ? name : "", e->mask, e->name);
        abort();
    }
}

static int watch_dir(struct fsnotify_group *g, const char *p) {
    mount_retain(&mnt);
    int wd = fsnotify_group_add_watch(g, &mnt, ino_of(p), true, IN_ALL_EVENTS_, p);
    assert(wd > 0);
    return wd;
}

static struct fsnotify_host_target *last_target(void) {
    assert(ntargets > 0);
    return targets[ntargets - 1];
}

static unsigned long stat_of(atomic_ulong *v) {
    return atomic_load(v);
}

// --- tests ------------------------------------------------------------------
static void test_reports(void) {
    struct ev ev[16];
    mkdir(path("a", NULL), 0755);
    struct fsnotify_group *g = fsnotify_group_new();
    watch_dir(g, path("a", NULL));
    struct fsnotify_host_target *t = last_target();

    // One report, one change.
    touch(path("a/f", NULL), "1");
    fsnotify_host_event(t, "f");
    assert(wait_read(g, ev, 16, 1, 2000) == 1);
    expect(&ev[0], IN_CREATE_, "f");

    // Duplicated reports: one comparison's worth of events. The delays are the
    // app's here: with those of the other tests a report is due at once, as it
    // is within the worker's slack (HOST_SLACK_MS, 25), and is not gathered.
    atomic_store(&fsnotify_host_settle_ms, FSNOTIFY_DEFAULT_HOST_SETTLE_MS);
    atomic_store(&fsnotify_host_max_delay_ms, FSNOTIFY_DEFAULT_HOST_MAX_DELAY_MS);
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    unsigned long before = stat_of(&fsnotify_stats.host_comparisons);
    touch(path("a/f", NULL), "22");
    for (int i = 0; i < 50; i++)
        fsnotify_host_event(t, "f");
    clock_gettime(CLOCK_MONOTONIC, &end);
    assert(wait_read(g, ev, 16, 1, 2000) == 1);
    expect(&ev[0], IN_MODIFY_, "f");
    msleep(100);
    assert(wait_read(g, ev, 16, 0, 0) == 0);
    unsigned long used = stat_of(&fsnotify_stats.host_comparisons) - before;
    // Comparisons are 25 ms apart at least, on a machine that is busy with
    // something else between two reports too.
    unsigned long took = (end.tv_sec - start.tv_sec) * 1000 + (end.tv_nsec - start.tv_nsec) / 1000000;
    printf("50 duplicate reports in %lu ms -> %lu comparison(s)\n", took, used);
    assert(used >= 1 && used <= 2 + took / 25);
    atomic_store(&fsnotify_host_settle_ms, 20);
    atomic_store(&fsnotify_host_max_delay_ms, 100);

    // A dropped report: the change shows up with the next report.
    touch(path("a/g", NULL), NULL);    // reported nowhere
    touch(path("a/h", NULL), NULL);
    fsnotify_host_event(t, "h");
    assert(wait_read(g, ev, 16, 2, 2000) == 2);
    expect(&ev[0], IN_CREATE_, "g");
    expect(&ev[1], IN_CREATE_, "h");

    // A late report: nothing until it arrives.
    touch(path("a/i", NULL), NULL);
    msleep(300);
    assert(wait_read(g, ev, 16, 0, 0) == 0);
    fsnotify_host_event(t, NULL);
    assert(wait_read(g, ev, 16, 1, 2000) == 1);
    expect(&ev[0], IN_CREATE_, "i");

    // Rename and delete.
    assert(rename(path("a/f", NULL), path("a/f2", NULL)) == 0);
    unlink(path("a/g", NULL));
    fsnotify_host_event(t, NULL);
    assert(wait_read(g, ev, 16, 3, 2000) == 3);
    expect(&ev[0], IN_MOVED_FROM_, "f");
    expect(&ev[1], IN_MOVED_TO_, "f2");
    assert(ev[0].cookie != 0 && ev[0].cookie == ev[1].cookie);
    expect(&ev[2], IN_DELETE_, "g");

    // A directory replaced by another one.
    mkdir(path("a/d", NULL), 0755);
    mkdir(path("a/e", NULL), 0755);
    fsnotify_host_event(t, NULL);
    assert(wait_read(g, ev, 16, 2, 2000) == 2);
    assert(rmdir(path("a/d", NULL)) == 0);
    assert(rename(path("a/e", NULL), path("a/d", NULL)) == 0);
    fsnotify_host_event(t, NULL);
    assert(wait_read(g, ev, 16, 3, 2000) == 3);
    expect(&ev[0], IN_MOVED_FROM_ | IN_ISDIR_, "e");
    expect(&ev[1], IN_MOVED_TO_ | IN_ISDIR_, "d");
    expect(&ev[2], IN_DELETE_ | IN_ISDIR_, "d");
    fsnotify_group_close(g);
    printf("reports ok\n");
}

static void test_reorder(void) {
    struct ev ev[8];
    mkdir(path("b1", NULL), 0755);
    mkdir(path("b2", NULL), 0755);
    struct fsnotify_group *g1 = fsnotify_group_new(), *g2 = fsnotify_group_new();
    watch_dir(g1, path("b1", NULL));
    struct fsnotify_host_target *t1 = last_target();
    watch_dir(g2, path("b2", NULL));
    struct fsnotify_host_target *t2 = last_target();
    touch(path("b1/x", NULL), NULL);
    touch(path("b2/y", NULL), NULL);
    fsnotify_host_event(t2, NULL); // reports in the opposite order
    fsnotify_host_event(t1, NULL);
    assert(wait_read(g1, ev, 8, 1, 2000) == 1);
    expect(&ev[0], IN_CREATE_, "x");
    assert(wait_read(g2, ev, 8, 1, 2000) == 1);
    expect(&ev[0], IN_CREATE_, "y");
    fsnotify_group_close(g1);
    fsnotify_group_close(g2);
    printf("reorder ok\n");
}

static void test_burst(void) {
    unsigned saved = atomic_load(&fsnotify_max_queued_events);
    atomic_store(&fsnotify_max_queued_events, 1u << 16);
    struct fsnotify_group *g = fsnotify_group_new();
    atomic_store(&fsnotify_max_queued_events, saved);
    mkdir(path("burst", NULL), 0755);
    watch_dir(g, path("burst", NULL));
    struct fsnotify_host_target *t = last_target();
    unsigned long before = stat_of(&fsnotify_stats.host_comparisons);
    char name[64];
    for (int i = 0; i < 5000; i++) {
        snprintf(name, sizeof(name), "burst/n%05d", i);
        touch(path("%s", name), NULL);
        fsnotify_host_event(t, name);
    }
    static struct ev ev[5000];
    int n = wait_read(g, ev, 5000, 5000, 10000);
    unsigned long used = stat_of(&fsnotify_stats.host_comparisons) - before;
    printf("burst: 5000 files, 5000 reports -> %d events, %lu comparisons\n", n, used);
    assert(n == 5000);
    for (int i = 0; i < 5000; i++)
        assert(ev[i].mask == IN_CREATE_);
    assert(used < 200);
    fsnotify_group_close(g);
    printf("burst ok\n");
}

static void test_cap_and_refusal(void) {
    struct ev ev[8];
    mkdir(path("c1", NULL), 0755);
    mkdir(path("c2", NULL), 0755);
    unsigned saved = atomic_load(&fsnotify_max_host_watches);
    atomic_store(&fsnotify_max_host_watches, (unsigned) atomic_load(&fsnotify_stats.host_watched));
    struct fsnotify_group *g = fsnotify_group_new();
    int before = ntargets;
    watch_dir(g, path("c1", NULL));
    assert(ntargets == before); // over the cap: not given to the backend
    assert(atomic_load(&fsnotify_stats.host_polled) >= 1);
    // Watchers learn that precision was lost.
    assert(wait_read(g, ev, 8, 1, 1000) == 1);
    expect(&ev[0], IN_Q_OVERFLOW_, NULL);
    assert(ev[0].wd == -1);
    // The timer finds changes without any report.
    touch(path("c1/k", NULL), NULL);
    assert(wait_read(g, ev, 8, 1, 3000) == 1);
    expect(&ev[0], IN_CREATE_, "k");
    atomic_store(&fsnotify_max_host_watches, saved);

    refuse = true;
    struct fsnotify_group *g2 = fsnotify_group_new();
    watch_dir(g2, path("c2", NULL));
    refuse = false;
    assert(wait_read(g2, ev, 8, 1, 1000) == 1);
    expect(&ev[0], IN_Q_OVERFLOW_, NULL);
    touch(path("c2/m", NULL), NULL);
    assert(wait_read(g2, ev, 8, 1, 3000) == 1);
    expect(&ev[0], IN_CREATE_, "m");
    fsnotify_group_close(g);
    fsnotify_group_close(g2);
    printf("cap and refusal ok\n");
}

// Past the cap with timed comparisons off (the default): no descriptor, no
// rescans, and one IN_Q_OVERFLOW per instance however many watches it adds.
static void test_cap_without_polling(void) {
    struct ev ev[8];
    unsigned saved = atomic_load(&fsnotify_max_host_watches);
    unsigned saved_poll = atomic_load(&fsnotify_host_poll_ms);
    atomic_store(&fsnotify_host_poll_ms, 0);
    atomic_store(&fsnotify_max_host_watches, (unsigned) atomic_load(&fsnotify_stats.host_watched));
    unsigned long polled = stat_of(&fsnotify_stats.host_polled);
    unsigned long comparisons = stat_of(&fsnotify_stats.host_comparisons);
    struct fsnotify_group *g = fsnotify_group_new();
    char name[32];
    for (int i = 0; i < 5; i++) {
        snprintf(name, sizeof(name), "np%d", i);
        mkdir(path("%s", name), 0755);
        watch_dir(g, path("%s", name));
    }
    assert(wait_read(g, ev, 8, 1, 500) == 1);
    expect(&ev[0], IN_Q_OVERFLOW_, NULL);
    assert(stat_of(&fsnotify_stats.host_polled) == polled);
    touch(path("np0/x", NULL), NULL);
    msleep(800);
    assert(wait_read(g, ev, 8, 0, 0) == 0);
    assert(stat_of(&fsnotify_stats.host_comparisons) == comparisons);
    // Guest changes are still reported.
    fsnotify_deliver(&mnt, true, ino_of(path("np0", NULL)), "x", false, 0, IN_CREATE_, 0);
    assert(wait_read(g, ev, 8, 1, 500) == 1);
    expect(&ev[0], IN_CREATE_, "x");
    fsnotify_group_close(g);
    atomic_store(&fsnotify_max_host_watches, saved);
    atomic_store(&fsnotify_host_poll_ms, saved_poll);
    printf("cap without polling ok\n");
}

static void test_suspend(void) {
    struct ev ev[8];
    mkdir(path("s", NULL), 0755);
    struct fsnotify_group *g = fsnotify_group_new();
    watch_dir(g, path("s", NULL));
    struct fsnotify_host_target *t = last_target();
    fsnotify_host_set_suspended(true);
    touch(path("s/while-suspended", NULL), NULL);
    fsnotify_host_event(t, NULL);
    msleep(400);
    assert(wait_read(g, ev, 8, 0, 0) == 0);
    unsigned long resyncs = stat_of(&fsnotify_stats.resyncs);
    fsnotify_host_set_suspended(false); // no report needed: resume compares
    assert(wait_read(g, ev, 8, 1, 2000) == 1);
    expect(&ev[0], IN_CREATE_, "while-suspended");
    assert(stat_of(&fsnotify_stats.resyncs) == resyncs + 1);
    fsnotify_group_close(g);
    printf("suspend ok\n");
}

static void test_guest_echo_and_death(void) {
    struct ev ev[8];
    mkdir(path("e", NULL), 0755);
    struct fsnotify_group *g = fsnotify_group_new();
    int wd = watch_dir(g, path("e", NULL));
    struct fsnotify_host_target *t = last_target();
    // The guest creates a file: its own event, then the backend's echo.
    touch(path("e/guest", NULL), NULL);
    fsnotify_deliver(&mnt, true, ino_of(path("e", NULL)), "guest", false, 0, IN_CREATE_, 0);
    fsnotify_host_event(t, "guest");
    msleep(400);
    assert(wait_read(g, ev, 8, 1, 0) == 1);
    expect(&ev[0], IN_CREATE_, "guest");

    // The watched directory itself goes away.
    unlink(path("e/guest", NULL));
    int unwatched_before = atomic_load(&unwatched);
    assert(rmdir(path("e", NULL)) == 0);
    fsnotify_host_event(t, NULL);
    assert(wait_read(g, ev, 8, 3, 2000) == 3);
    expect(&ev[0], IN_DELETE_, "guest");
    expect(&ev[1], IN_DELETE_SELF_, NULL);
    expect(&ev[2], IN_IGNORED_, NULL);
    assert(ev[2].wd == wd);
    assert(atomic_load(&unwatched) == unwatched_before + 1); // backend released
    // Recreated: a new watch works again.
    mkdir(path("e", NULL), 0755);
    watch_dir(g, path("e", NULL));
    touch(path("e/again", NULL), NULL);
    fsnotify_host_event(last_target(), NULL);
    assert(wait_read(g, ev, 8, 1, 2000) == 1);
    expect(&ev[0], IN_CREATE_, "again");
    fsnotify_group_close(g);
    printf("guest echo and directory death ok\n");
}

int main(void) {
    alarm(120);
    snprintf(root, sizeof(root), "/tmp/fsn-host-core-XXXXXX");
    assert(mkdtemp(root) != NULL);
    atomic_store(&fsnotify_host_settle_ms, 20);
    atomic_store(&fsnotify_host_max_delay_ms, 100);
    atomic_store(&fsnotify_host_poll_ms, 300);
    fsnotify_set_host_backend(&fake);
    test_reports();
    test_reorder();
    test_burst();
    test_cap_and_refusal();
    test_cap_without_polling();
    test_suspend();
    test_guest_echo_and_death();
    assert(atomic_load(&fsnotify_watch_count) == 0);
    char cmd[300];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    if (system(cmd) != 0)
        return 1;
    printf("fsnotify-host-core-ok\n");
    return 0;
}
