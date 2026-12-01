// The dispatch-source backend (app/FsnotifyBackend.m) against a real
// directory on macOS, through the real inotify core: every change below is
// made with ordinary file calls and only the backend reports it.
//
//   macos-backend events     create, modify, rename, delete, a burst of 5,000
//                            files, a directory replaced by another, the
//                            watched directory deleted and recreated,
//                            background suspension, the descriptor cap
//   macos-backend wakeups    process wake-ups per second with 1, 50 and 300
//                            watched directories, idle and during a burst
#include <assert.h>
#include <fcntl.h>
#include <libproc.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/fsnotify.h"
#include "app/FsnotifyBackend.h"

int coordinated_append(const char *path, const char *text); // macos-coordinate.m

static struct mount mnt = {.refcount = 1000};
static char root[512];
static int failures;

#define CHECK(cond, ...) do { \
    if (!(cond)) { \
        printf("FAIL line %d: %s: ", __LINE__, #cond); \
        printf(__VA_ARGS__); \
        printf("\n"); \
        failures++; \
    } \
} while (0)

static void msleep(int ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static const char *P(const char *rel) {
    static char buf[8][1024];
    static int n;
    char *b = buf[n++ % 8];
    snprintf(b, 1024, "%s/%s", root, rel);
    return b;
}

static void touch(const char *p, const char *data) {
    int fd = open(p, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) {
        perror(p);
        exit(2);
    }
    if (data != NULL && write(fd, data, strlen(data)) < 0)
        perror("write");
    close(fd);
}

static ino_t ino_of(const char *p) {
    struct stat st;
    if (stat(p, &st) != 0)
        return 0;
    return st.st_ino;
}

struct ev { int32_t wd; uint32_t mask, cookie; char name[256]; };
static struct ev evs[20000];

// Reads events until `want` arrived and then nothing more for `quiet_ms`,
// or until `timeout_ms` passed; returns the count. A quiet period keeps
// late events of a burst from spilling into the next check.
static int collect_quiet(struct fsnotify_group *g, int want, int quiet_ms, int timeout_ms) {
    static char buf[1 << 20];
    int n = 0;
    double end = now_s() + timeout_ms / 1000.0;
    double last = now_s();
    for (;;) {
        ssize_t r = fsnotify_group_read(g, buf, sizeof(buf), true);
        if (r == _EAGAIN) {
            if ((n >= want && now_s() - last >= quiet_ms / 1000.0) || now_s() > end)
                return n;
            msleep(10);
            continue;
        }
        last = now_s();
        for (ssize_t off = 0; r > 0 && off < r;) {
            struct ev e = {0};
            uint32_t len;
            memcpy(&e.wd, buf + off, 4);
            memcpy(&e.mask, buf + off + 4, 4);
            memcpy(&e.cookie, buf + off + 8, 4);
            memcpy(&len, buf + off + 12, 4);
            if (len)
                memcpy(e.name, buf + off + 16, len < 255 ? len : 255);
            if (n < (int) (sizeof(evs) / sizeof(evs[0])))
                evs[n] = e;
            n++;
            off += 16 + len;
        }
    }
}

// Reads events until `want` arrived or `timeout_ms` passed; returns the count.
static int collect(struct fsnotify_group *g, int want, int timeout_ms) {
    return collect_quiet(g, want, 0, timeout_ms);
}

static const char *mask_name(uint32_t m) {
    static char b[128];
    snprintf(b, sizeof(b), "%s%s",
            m & IN_CREATE_ ? "CREATE" : m & IN_DELETE_ ? "DELETE" : m & IN_MODIFY_ ? "MODIFY" :
            m & IN_ATTRIB_ ? "ATTRIB" : m & IN_MOVED_FROM_ ? "MOVED_FROM" : m & IN_MOVED_TO_ ? "MOVED_TO" :
            m & IN_DELETE_SELF_ ? "DELETE_SELF" : m & IN_IGNORED_ ? "IGNORED" :
            m & IN_Q_OVERFLOW_ ? "Q_OVERFLOW" : "OTHER", m & IN_ISDIR_ ? "|ISDIR" : "");
    return b;
}

static void show(int n) {
    for (int i = 0; i < n && i < 12; i++)
        printf("  %s %s\n", mask_name(evs[i].mask), evs[i].name);
}

// Prints the events of the last collect that do not have `mask`, at most 12.
static void show_other(int n, uint32_t mask) {
    int shown = 0;
    for (int i = 0; i < n && i < 20000 && shown < 12; i++)
        if (evs[i].mask != mask) {
            printf("  unexpected %s %s\n", mask_name(evs[i].mask), evs[i].name);
            shown++;
        }
}

static bool has(int n, uint32_t mask, const char *name) {
    for (int i = 0; i < n; i++)
        if (evs[i].mask == mask && strcmp(evs[i].name, name ? name : "") == 0)
            return true;
    return false;
}

static int watch_dir(struct fsnotify_group *g, const char *p) {
    mount_retain(&mnt);
    return fsnotify_group_add_watch(g, &mnt, ino_of(p), true, IN_ALL_EVENTS_, p);
}

static void test_events(void) {
    struct fsnotify_group *g = fsnotify_group_new();
    mkdir(P("w"), 0755);
    CHECK(watch_dir(g, P("w")) > 0, "watch");
    msleep(200);

    double t = now_s();
    touch(P("w/f"), "one");
    int m = collect(g, 1, 3000);
    printf("create: %d event(s) in %.0f ms\n", m, (now_s() - t) * 1000);
    show(m);
    CHECK(m == 1 && has(m, IN_CREATE_, "f"), "CREATE f");

    // An atomic save: a new file renamed over the old one. The temporary
    // name is gone before the comparison; the old and new inodes differ.
    touch(P("w/.f.tmp"), "two");
    CHECK(rename(P("w/.f.tmp"), P("w/f")) == 0, "atomic save");
    m = collect(g, 2, 3000);
    printf("atomic save: %d event(s)\n", m);
    show(m);
    CHECK(m == 2 && has(m, IN_DELETE_, "f") && has(m, IN_CREATE_, "f"), "DELETE f, CREATE f");

    // In place, uncoordinated, to a file that is watched itself.
    mount_retain(&mnt);
    int wf = fsnotify_group_add_watch(g, &mnt, ino_of(P("w/f")), false, IN_ALL_EVENTS_, P("w/f"));
    CHECK(wf > 0, "file watch");
    msleep(200);
    touch(P("w/f"), "three");
    m = collect(g, 1, 3000);
    printf("in-place write to a watched file: %d event(s)\n", m);
    show(m);
    CHECK(m >= 1 && evs[0].wd == wf && evs[0].mask == IN_MODIFY_, "MODIFY on the file watch");

    // In place, coordinated, in the watched folder: the presenter hears it.
    CHECK(coordinated_append(P("w/f"), "four") == 0, "coordinated write");
    m = collect(g, 2, 3000);
    printf("coordinated in-place write: %d event(s)\n", m);
    show(m);
    CHECK(has(m, IN_MODIFY_, "f"), "MODIFY f in the folder");

    CHECK(rename(P("w/f"), P("w/g")) == 0, "rename");
    m = collect(g, 2, 3000);
    printf("rename: %d event(s)\n", m);
    show(m);
    CHECK(m == 2 && evs[0].mask == IN_MOVED_FROM_ && strcmp(evs[0].name, "f") == 0 &&
            evs[1].mask == IN_MOVED_TO_ && strcmp(evs[1].name, "g") == 0 &&
            evs[0].cookie == evs[1].cookie && evs[0].cookie != 0, "rename pair");

    CHECK(unlink(P("w/g")) == 0, "unlink");
    m = collect(g, 3, 3000);
    printf("delete: %d event(s)\n", m);
    show(m);
    CHECK(has(m, IN_DELETE_, "g") && has(m, IN_DELETE_SELF_, NULL) && has(m, IN_IGNORED_, NULL),
            "DELETE g, and the file watch ends");

    // A burst of 5,000 files, then their removal.
    unsigned long cmp0 = atomic_load(&fsnotify_stats.host_comparisons);
    double t0 = now_s();
    char name[64];
    for (int i = 0; i < 5000; i++) {
        snprintf(name, sizeof(name), "w/b%05d", i);
        touch(P(name), NULL);
    }
    m = collect_quiet(g, 5000, 500, 20000);
    int creates = 0;
    for (int i = 0; i < m && i < 20000; i++)
        creates += evs[i].mask == IN_CREATE_;
    printf("burst: 5000 files -> %d events (%d CREATE) in %.0f ms, %lu comparisons\n", m, creates,
            (now_s() - t0) * 1000, atomic_load(&fsnotify_stats.host_comparisons) - cmp0);
    show_other(m, IN_CREATE_);
    CHECK(m == 5000 && creates == 5000, "5000 CREATE");
    for (int i = 0; i < 5000; i++) {
        snprintf(name, sizeof(name), "w/b%05d", i);
        unlink(P(name));
    }
    m = collect_quiet(g, 5000, 500, 20000);
    int deletes = 0;
    for (int i = 0; i < m && i < 20000; i++)
        deletes += evs[i].mask == IN_DELETE_;
    printf("burst removal: %d events (%d DELETE)\n", m, deletes);
    show_other(m, IN_DELETE_);
    CHECK(m == 5000 && deletes == 5000, "5000 DELETE");

    // A directory replaced by another one.
    mkdir(P("w/d"), 0755);
    mkdir(P("w/e"), 0755);
    m = collect(g, 2, 3000);
    CHECK(m == 2 && has(m, IN_CREATE_ | IN_ISDIR_, "d") && has(m, IN_CREATE_ | IN_ISDIR_, "e"), "two mkdirs");
    CHECK(rmdir(P("w/d")) == 0 && rename(P("w/e"), P("w/d")) == 0, "replace");
    m = collect(g, 3, 3000);
    printf("directory replaced: %d event(s)\n", m);
    show(m);
    CHECK(m == 3 && has(m, IN_MOVED_FROM_ | IN_ISDIR_, "e") && has(m, IN_MOVED_TO_ | IN_ISDIR_, "d") &&
            has(m, IN_DELETE_ | IN_ISDIR_, "d"), "replacement events");
    rmdir(P("w/d"));
    collect(g, 1, 3000);

    // Background without a keep-alive: nothing until the app returns.
    fsnotify_backend_set_background(true, false);
    msleep(100);
    touch(P("w/bg"), NULL);
    m = collect(g, 1, 1000);
    printf("while suspended: %d event(s)\n", m);
    CHECK(m == 0, "no events while suspended");
    fsnotify_backend_set_background(false, true);
    m = collect(g, 1, 3000);
    printf("after resume: %d event(s)\n", m);
    show(m);
    CHECK(m == 1 && has(m, IN_CREATE_, "bg"), "resync on resume");
    // With a keep-alive, reporting continues in the background.
    fsnotify_backend_set_background(true, true);
    touch(P("w/bg2"), NULL);
    m = collect(g, 1, 3000);
    CHECK(m == 1 && has(m, IN_CREATE_, "bg2"), "keep-alive keeps reporting");
    fsnotify_backend_set_background(false, true);

    // The watched directory itself deleted and recreated.
    unlink(P("w/bg"));
    unlink(P("w/bg2"));
    collect(g, 2, 3000);
    touch(P("w/last"), NULL);
    collect(g, 1, 3000);
    CHECK(unlink(P("w/last")) == 0 && rmdir(P("w")) == 0, "remove w");
    m = collect(g, 3, 3000);
    printf("watched directory deleted: %d event(s)\n", m);
    show(m);
    CHECK(m == 3 && evs[0].mask == IN_DELETE_ && evs[1].mask == IN_DELETE_SELF_ &&
            evs[2].mask == IN_IGNORED_, "DELETE, DELETE_SELF, IGNORED");
    mkdir(P("w"), 0755);
    CHECK(watch_dir(g, P("w")) > 0, "rewatch");
    msleep(100);
    touch(P("w/again"), NULL);
    m = collect(g, 1, 3000);
    CHECK(m == 1 && has(m, IN_CREATE_, "again"), "recreated directory reports");

    // Past the cap: compared on the timer, and the watcher is told to rescan.
    unsigned saved = atomic_load(&fsnotify_max_host_watches);
    unsigned saved_poll = atomic_load(&fsnotify_host_poll_ms);
    atomic_store(&fsnotify_max_host_watches, 0);
    atomic_store(&fsnotify_host_poll_ms, 1000);
    mkdir(P("capped"), 0755);
    CHECK(watch_dir(g, P("capped")) > 0, "capped watch");
    m = collect(g, 1, 1000);
    CHECK(m == 1 && evs[0].mask == IN_Q_OVERFLOW_ && evs[0].wd == -1, "overflow on fallback");
    touch(P("capped/k"), NULL);
    m = collect(g, 1, 5000);
    CHECK(m == 1 && has(m, IN_CREATE_, "k"), "timer comparison finds the change");
    atomic_store(&fsnotify_max_host_watches, saved);
    atomic_store(&fsnotify_host_poll_ms, saved_poll);
    fsnotify_group_close(g);
}

// --- wake-ups ---------------------------------------------------------------
static uint64_t process_wakeups(void) {
    struct rusage_info_v4 ri;
    if (proc_pid_rusage(getpid(), RUSAGE_INFO_V4, (rusage_info_t *) &ri) != 0)
        return 0;
    return ri.ri_interrupt_wkups + ri.ri_pkg_idle_wkups;
}

static void measure(int dirs, unsigned cap) {
    static int run;
    run++;
    atomic_store(&fsnotify_max_host_watches, cap);
    struct fsnotify_group *g = fsnotify_group_new();
    char name[64];
    for (int i = 0; i < dirs; i++) {
        snprintf(name, sizeof(name), "m%d-%d", run, i);
        mkdir(P(name), 0755);
        watch_dir(g, P(name));
    }
    msleep(1500);
    collect(g, 0, 0);
    struct fsnotify_stats *s = &fsnotify_stats;
    uint64_t w0 = process_wakeups();
    unsigned long h0 = atomic_load(&s->host_wakeups);
    double t0 = now_s();
    msleep(10000);
    double idle = now_s() - t0;
    uint64_t w1 = process_wakeups();
    unsigned long h1 = atomic_load(&s->host_wakeups), r1 = atomic_load(&s->host_reports);
    // Burst: 2,000 files spread over the directories in about two seconds.
    t0 = now_s();
    for (int i = 0; i < 2000; i++) {
        snprintf(name, sizeof(name), "m%d-%d/x%d", run, i % dirs, i);
        touch(P(name), NULL);
        if (i % 100 == 99)
            msleep(100);
    }
    int got = collect(g, 2000, atomic_load(&fsnotify_host_poll_ms) + 5000);
    double burst = now_s() - t0;
    uint64_t w2 = process_wakeups();
    unsigned long h2 = atomic_load(&s->host_wakeups), r2 = atomic_load(&s->host_reports);
    printf("| %3d | %4lu | %4lu | %6.2f | %6.2f | %7.1f | %6.1f | %6.1f | %4d |\n",
            dirs, atomic_load(&s->host_watched), atomic_load(&s->host_polled),
            (w1 - w0) / idle, (h1 - h0) / idle,
            (w2 - w1) / burst, (h2 - h1) / burst, (r2 - r1) / burst, got);
    fsnotify_group_close(g);
    msleep(500);
}

static void test_wakeups(void) {
    // Enough descriptors for 300 sources in this process.
    struct rlimit lim;
    getrlimit(RLIMIT_NOFILE, &lim);
    lim.rlim_cur = lim.rlim_max < 4096 ? lim.rlim_max : 4096;
    setrlimit(RLIMIT_NOFILE, &lim);
    uint64_t w0 = process_wakeups();
    msleep(5000);
    printf("baseline without watches: %.2f process wake-ups/s\n", (process_wakeups() - w0) / 5.0);
    printf("| dirs | sources | timer | idle wake/s | idle worker/s | burst wake/s | burst worker/s | burst reports/s | events |\n");
    printf("|---|---|---|---|---|---|---|---|---|\n");
    measure(1, 1024);
    measure(50, 1024);
    measure(300, 1024);
    measure(300, 64); // the cap with a 256-descriptor soft limit
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *tmp = getenv("TMPDIR");
    snprintf(root, sizeof(root), "%s/fsn-macos-XXXXXX", tmp ? tmp : "/tmp");
    if (mkdtemp(root) == NULL)
        return 2;
    // Resolve /var -> /private/var so host paths match what the system reports.
    char real[512];
    if (realpath(root, real) != NULL)
        snprintf(root, sizeof(root), "%s", real);
    fsnotify_backend_install();
    printf("host watch cap from the descriptor limit: %u\n", atomic_load(&fsnotify_max_host_watches));
    bool wake = argc > 1 && strcmp(argv[1], "wakeups") == 0;
    if (wake)
        test_wakeups();
    else
        test_events();
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
    if (system(cmd) != 0)
        failures++;
    if (!wake)
        printf(failures ? "macos-backend-FAILED: %d\n" : "macos-backend-events-ok\n", failures);
    else
        printf("macos-backend-wakeups-done\n");
    return failures ? 1 : 0;
}
