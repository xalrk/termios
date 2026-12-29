// Native unit test of the inotify core in kernel/fsnotify.c, linked against
// the real libish archive: queue format, masks, coalescing, overflow, limits,
// watch lifetime and concurrent delivery. Guest behaviour is covered by
// guest-watch.c.
#include <assert.h>
#include <stdint.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/fsnotify.h"

// Watches are keyed by mount pointer and inode number; these mounts are
// never used for anything else.
static struct mount mnt = {.refcount = 1000}, mnt2 = {.refcount = 1000};

struct ev {
    int32_t wd;
    uint32_t mask, cookie, len;
    char name[256];
};

// Reads every queued record and returns how many were decoded into out.
static int read_all(struct fsnotify_group *g, struct ev *out, int max) {
    static char buf[1 << 20];
    int n = 0;
    for (;;) {
        ssize_t r = fsnotify_group_read(g, buf, sizeof(buf), true);
        if (r == _EAGAIN)
            return n;
        assert(r > 0);
        for (ssize_t off = 0; off < r;) {
            struct ev e = {0};
            memcpy(&e, buf + off, 16);
            assert(e.len % 16 == 0);
            if (e.len) {
                assert(e.len <= sizeof(e.name));
                memcpy(e.name, buf + off + 16, e.len);
            }
            if (n < max)
                out[n] = e;
            n++;
            off += 16 + e.len;
        }
    }
}

static void expect(struct ev *e, int wd, uint32_t mask, const char *name) {
    if (e->wd != wd || e->mask != mask || strcmp(e->name, name ? name : "") != 0) {
        fprintf(stderr, "expected wd=%d mask=%#x name=%s, got wd=%d mask=%#x name=%s\n",
                wd, mask, name ? name : "", e->wd, e->mask, e->name);
        abort();
    }
}

static int add(struct fsnotify_group *g, struct mount *m, ino_t ino, bool dir, uint32_t mask) {
    mount_retain(m); // consumed by the call
    return fsnotify_group_add_watch(g, m, ino, dir, mask, NULL);
}

static void test_format_and_coalescing(void) {
    struct fsnotify_group *g = fsnotify_group_new();
    assert(!IS_ERR(g));
    int wd = add(g, &mnt, 10, true, IN_ALL_EVENTS_);
    assert(wd == 1);
    // Child events with names go to the directory watch.
    fsnotify_deliver(&mnt, true, 10, "abc", false, 0, IN_CREATE_, 0);
    fsnotify_deliver(&mnt, true, 10, "abc", false, 0, IN_MODIFY_, 0);
    fsnotify_deliver(&mnt, true, 10, "abc", false, 0, IN_MODIFY_, 0); // merged
    fsnotify_deliver(&mnt, true, 10, "abd", false, 0, IN_MODIFY_, 0);
    fsnotify_deliver(&mnt, true, 10, "abc", false, 0, IN_MODIFY_, 0); // not merged
    assert(fsnotify_group_pending_events(g) == 4);
    assert(fsnotify_group_pending_bytes(g) == 4 * 32);

    char buf[64];
    assert(fsnotify_group_read(g, buf, 31, true) == _EINVAL);
    assert(fsnotify_group_read(g, buf, 16, true) == _EINVAL);
    assert(fsnotify_group_read(g, buf, 40, true) == 32);
    uint32_t len;
    memcpy(&len, buf + 12, 4);
    assert(len == 16 && strcmp(buf + 16, "abc") == 0);
    for (int i = 3; i < 16; i++)
        assert(buf[16 + i] == 0);

    struct ev ev[8];
    assert(read_all(g, ev, 8) == 3);
    expect(&ev[0], 1, IN_MODIFY_, "abc");
    expect(&ev[1], 1, IN_MODIFY_, "abd");
    expect(&ev[2], 1, IN_MODIFY_, "abc");

    // Names of 15 and 16 bytes pad to 16 and 32.
    fsnotify_deliver(&mnt, true, 10, "123456789012345", false, 0, IN_CREATE_, 0);
    fsnotify_deliver(&mnt, true, 10, "1234567890123456", false, 0, IN_CREATE_, 0);
    assert(fsnotify_group_pending_bytes(g) == 32 + 48);
    assert(read_all(g, ev, 8) == 2);
    assert(ev[0].len == 16 && ev[1].len == 32);
    fsnotify_group_close(g);
    printf("format and coalescing ok\n");
}

static void test_masks(void) {
    struct fsnotify_group *g = fsnotify_group_new();
    int wd = add(g, &mnt, 20, false, IN_MODIFY_);
    // One watch per (group, inode): a second add updates it.
    assert(add(g, &mnt, 20, false, IN_ATTRIB_ | IN_MASK_ADD_) == wd);
    assert(add(g, &mnt, 20, false, IN_ATTRIB_ | IN_MASK_CREATE_) == _EEXIST);
    fsnotify_deliver(&mnt, false, 0, NULL, true, 20, IN_MODIFY_, 0);
    fsnotify_deliver(&mnt, false, 0, NULL, true, 20, IN_ATTRIB_, 0);
    fsnotify_deliver(&mnt, false, 0, NULL, true, 20, IN_ACCESS_, 0); // not watched
    struct ev ev[8];
    assert(read_all(g, ev, 8) == 2);
    expect(&ev[0], wd, IN_MODIFY_, NULL);
    expect(&ev[1], wd, IN_ATTRIB_, NULL);
    // Without IN_MASK_ADD the mask is replaced.
    assert(add(g, &mnt, 20, false, IN_ACCESS_) == wd);
    fsnotify_deliver(&mnt, false, 0, NULL, true, 20, IN_MODIFY_, 0);
    fsnotify_deliver(&mnt, false, 0, NULL, true, 20, IN_ACCESS_, 0);
    assert(read_all(g, ev, 8) == 1);
    expect(&ev[0], wd, IN_ACCESS_, NULL);
    // Same inode number on another mount is another inode.
    int wd2 = add(g, &mnt2, 20, false, IN_ACCESS_);
    assert(wd2 == wd + 1);
    fsnotify_deliver(&mnt2, false, 0, NULL, true, 20, IN_ACCESS_, 0);
    assert(read_all(g, ev, 8) == 1);
    expect(&ev[0], wd2, IN_ACCESS_, NULL);

    // One-shot: one event, then IN_IGNORED, and the wd is gone.
    int wd3 = add(g, &mnt, 21, false, IN_MODIFY_ | IN_ONESHOT_);
    fsnotify_deliver(&mnt, false, 0, NULL, true, 21, IN_MODIFY_, 0);
    fsnotify_deliver(&mnt, false, 0, NULL, true, 21, IN_MODIFY_, 0);
    assert(read_all(g, ev, 8) == 2);
    expect(&ev[0], wd3, IN_MODIFY_, NULL);
    expect(&ev[1], wd3, IN_IGNORED_, NULL);
    assert(fsnotify_group_rm_watch(g, wd3) == _EINVAL);

    // rm_watch keeps queued events and appends IN_IGNORED; wds are not reused.
    fsnotify_deliver(&mnt, false, 0, NULL, true, 20, IN_ACCESS_, 0);
    assert(fsnotify_group_rm_watch(g, wd) == 0);
    assert(read_all(g, ev, 8) == 2);
    expect(&ev[0], wd, IN_ACCESS_, NULL);
    expect(&ev[1], wd, IN_IGNORED_, NULL);
    int wd4 = add(g, &mnt, 22, false, IN_MODIFY_);
    assert(wd4 == wd3 + 1);

    // Two groups on one inode each get the event under their own wd.
    struct fsnotify_group *g2 = fsnotify_group_new();
    assert(add(g2, &mnt, 22, false, IN_MODIFY_) == 1);
    fsnotify_deliver(&mnt, true, 99, "x", true, 22, IN_MODIFY_, 0);
    assert(read_all(g, ev, 8) == 1);
    expect(&ev[0], wd4, IN_MODIFY_, NULL);
    assert(read_all(g2, ev, 8) == 1);
    expect(&ev[0], 1, IN_MODIFY_, NULL);
    fsnotify_group_close(g2);
    fsnotify_group_close(g);
    assert(atomic_load(&fsnotify_watch_count) == 0);
    printf("masks ok\n");
}

static void test_delete_self(void) {
    struct fsnotify_group *g = fsnotify_group_new();
    int wdir = add(g, &mnt, 30, true, IN_ALL_EVENTS_);
    int wfile = add(g, &mnt, 31, false, IN_ALL_EVENTS_);
    struct fsnotify_obj obj = {.mount = &mnt, .dir = 30, .ino = 31, .has_dir = true,
            .has_ino = true, .nlink = 1, .name = "f"};
    fsnotify_unlinked(&obj);
    struct ev ev[8];
    assert(read_all(g, ev, 8) == 4);
    expect(&ev[0], wfile, IN_ATTRIB_, NULL);
    expect(&ev[1], wfile, IN_DELETE_SELF_, NULL);
    expect(&ev[2], wfile, IN_IGNORED_, NULL);
    expect(&ev[3], wdir, IN_DELETE_, "f");
    assert(atomic_load(&fsnotify_watch_count) == 1);
    // A directory: IN_DELETE|IN_ISDIR in the parent, no IN_ISDIR on DELETE_SELF.
    int wsub = add(g, &mnt, 32, true, IN_ALL_EVENTS_);
    struct fsnotify_obj sub = {.mount = &mnt, .dir = 30, .ino = 32, .has_dir = true,
            .has_ino = true, .isdir = true, .nlink = 2, .name = "sub"};
    fsnotify_unlinked(&sub);
    assert(read_all(g, ev, 8) == 3);
    expect(&ev[0], wsub, IN_DELETE_SELF_, NULL);
    expect(&ev[1], wsub, IN_IGNORED_, NULL);
    expect(&ev[2], wdir, IN_DELETE_ | IN_ISDIR_, "sub");
    fsnotify_group_close(g);
    printf("delete self ok\n");
}

static void test_overflow_and_limits(void) {
    unsigned saved = atomic_load(&fsnotify_max_queued_events);
    atomic_store(&fsnotify_max_queued_events, 8);
    struct fsnotify_group *g = fsnotify_group_new();
    atomic_store(&fsnotify_max_queued_events, saved);
    int wd = add(g, &mnt, 40, true, IN_CREATE_);
    char name[16];
    for (int i = 0; i < 20; i++) {
        snprintf(name, sizeof(name), "n%d", i);
        fsnotify_deliver(&mnt, true, 40, name, false, 0, IN_CREATE_, 0);
    }
    assert(fsnotify_group_pending_events(g) == 9);
    struct ev ev[16];
    assert(read_all(g, ev, 16) == 9);
    for (int i = 0; i < 8; i++) {
        snprintf(name, sizeof(name), "n%d", i);
        expect(&ev[i], wd, IN_CREATE_, name);
    }
    expect(&ev[8], -1, IN_Q_OVERFLOW_, NULL);
    // After draining, events are accepted again.
    fsnotify_deliver(&mnt, true, 40, "again", false, 0, IN_CREATE_, 0);
    assert(read_all(g, ev, 16) == 1);
    expect(&ev[0], wd, IN_CREATE_, "again");
    fsnotify_group_close(g);

    // Watch and instance limits.
    saved = atomic_load(&fsnotify_max_user_watches);
    atomic_store(&fsnotify_max_user_watches, 2);
    g = fsnotify_group_new();
    assert(add(g, &mnt, 41, false, IN_MODIFY_) > 0);
    assert(add(g, &mnt, 42, false, IN_MODIFY_) > 0);
    assert(add(g, &mnt, 43, false, IN_MODIFY_) == _ENOSPC);
    assert(add(g, &mnt, 41, false, IN_ATTRIB_) > 0); // updating is not a new watch
    fsnotify_group_close(g);
    atomic_store(&fsnotify_max_user_watches, saved);

    saved = atomic_load(&fsnotify_max_user_instances);
    atomic_store(&fsnotify_max_user_instances, 2);
    struct fsnotify_group *a = fsnotify_group_new(), *b = fsnotify_group_new();
    assert(!IS_ERR(a) && !IS_ERR(b));
    assert(PTR_ERR(fsnotify_group_new()) == _EMFILE);
    fsnotify_group_close(a);
    struct fsnotify_group *c = fsnotify_group_new();
    assert(!IS_ERR(c));
    fsnotify_group_close(b);
    fsnotify_group_close(c);
    atomic_store(&fsnotify_max_user_instances, saved);
    printf("overflow and limits ok\n");
}

// Concurrency: delivering threads, a thread that keeps removing and adding
// watches, and a reader. Checks that nothing is lost while a watch exists,
// that memory stays bounded and that teardown leaves no watch behind.
#define DELIVERERS 4
#define ROUNDS 20000
static struct fsnotify_group *cg;
static atomic_bool stop_churn;
static atomic_ulong read_events;

static void *deliverer(void *arg) {
    long id = (long) arg;
    char name[32];
    for (int i = 0; i < ROUNDS; i++) {
        snprintf(name, sizeof(name), "t%ld-%d", id, i);
        fsnotify_deliver(&mnt, true, 50, name, true, 51 + id, IN_MODIFY_, 0);
    }
    return NULL;
}

static void *churn(void *arg) {
    (void) arg;
    while (!atomic_load(&stop_churn)) {
        int wd = add(cg, &mnt, 60, false, IN_MODIFY_);
        assert(wd > 0);
        fsnotify_deliver(&mnt, false, 0, NULL, true, 60, IN_MODIFY_, 0);
        assert(fsnotify_group_rm_watch(cg, wd) == 0);
    }
    return NULL;
}

static void *reader(void *arg) {
    (void) arg;
    static char buf[65536];
    for (;;) {
        ssize_t r = fsnotify_group_read(cg, buf, sizeof(buf), false);
        if (r <= 0)
            return NULL;
        for (ssize_t off = 0; off < r;) {
            uint32_t len, mask;
            memcpy(&mask, buf + off + 4, 4);
            memcpy(&len, buf + off + 12, 4);
            if (mask == IN_Q_OVERFLOW_)
                abort();
            if (mask & IN_MODIFY_)
                atomic_fetch_add(&read_events, 1);
            off += 16 + len;
        }
        if (atomic_load(&stop_churn) && fsnotify_group_pending_events(cg) == 0)
            return NULL;
    }
}

static void test_concurrency(void) {
    unsigned saved = atomic_load(&fsnotify_max_queued_events);
    atomic_store(&fsnotify_max_queued_events, 1u << 20);
    cg = fsnotify_group_new();
    atomic_store(&fsnotify_max_queued_events, saved);
    add(cg, &mnt, 50, true, IN_MODIFY_);
    for (long i = 0; i < DELIVERERS; i++)
        add(cg, &mnt, 51 + i, false, IN_MODIFY_);
    pthread_t t[DELIVERERS], c, r;
    pthread_create(&c, NULL, churn, NULL);
    pthread_create(&r, NULL, reader, NULL);
    for (long i = 0; i < DELIVERERS; i++)
        pthread_create(&t[i], NULL, deliverer, (void *) i);
    for (int i = 0; i < DELIVERERS; i++)
        pthread_join(t[i], NULL);
    atomic_store(&stop_churn, true);
    pthread_join(c, NULL);
    // Wake the reader if it is waiting on an empty queue.
    fsnotify_deliver(&mnt, true, 50, "last", false, 0, IN_MODIFY_, 0);
    pthread_join(r, NULL);
    unsigned long got = atomic_load(&read_events);
    // Each round gives one named event and one self event; churn adds more.
    unsigned long expected_min = 2ul * DELIVERERS * ROUNDS;
    printf("concurrency: %lu events read (at least %lu expected)\n", got, expected_min);
    assert(got >= expected_min);
    fsnotify_group_close(cg);
    assert(atomic_load(&fsnotify_watch_count) == 0);
    printf("concurrency ok\n");
}

// A reader blocked in the queue while another thread closes the group: the
// reader must wake and return EBADF, and nothing may be freed under it.
static struct fsnotify_group *closing;
static atomic_bool reader_waiting;
static void *blocked_reader(void *arg) {
    (void) arg;
    char buf[64];
    atomic_store(&reader_waiting, true);
    ssize_t r = fsnotify_group_read(closing, buf, sizeof(buf), false);
    return (void *) (intptr_t) r;
}

static void test_close_under_reader(void) {
    closing = fsnotify_group_new();
    add(closing, &mnt, 70, false, IN_MODIFY_);
    pthread_t t;
    pthread_create(&t, NULL, blocked_reader, NULL);
    while (!atomic_load(&reader_waiting))
        usleep(1000);
    usleep(50000); // let it block in the wait
    fsnotify_group_close(closing);
    void *r;
    pthread_join(t, &r);
    assert((intptr_t) r == _EBADF);
    assert(atomic_load(&fsnotify_watch_count) == 0);
    printf("close under a blocked reader ok\n");
}

// Unmounting a bind mount ends the watches added under it.
static void test_bind_unmount(void) {
    struct fsnotify_group *g = fsnotify_group_new();
    int w1 = add(g, &mnt, 80, true, IN_CREATE_);
    int w2 = add(g, &mnt, 81, false, IN_MODIFY_);
    int w3 = add(g, &mnt, 82, true, IN_CREATE_);
    fsnotify_note_bind_path(&mnt, 80, "/mnt/work");
    fsnotify_note_bind_path(&mnt, 81, "/mnt/work/src/a.js");
    fsnotify_note_bind_path(&mnt, 82, "/mnt/workshop");
    fsnotify_bind_unmounted("/mnt/work");
    struct ev ev[8];
    assert(read_all(g, ev, 8) == 4);
    // Per watch: IN_UNMOUNT, then IN_IGNORED (watches in any order).
    for (int i = 0; i < 4; i += 2) {
        assert(ev[i].wd == w1 || ev[i].wd == w2);
        expect(&ev[i], ev[i].wd, IN_UNMOUNT_, NULL);
        expect(&ev[i + 1], ev[i].wd, IN_IGNORED_, NULL);
    }
    assert(ev[0].wd != ev[2].wd);
    // A different mount whose name only starts the same stays watched.
    fsnotify_deliver(&mnt, true, 82, "x", false, 0, IN_CREATE_, 0);
    assert(read_all(g, ev, 8) == 1);
    expect(&ev[0], w3, IN_CREATE_, "x");
    assert(atomic_load(&fsnotify_watch_count) == 1);
    fsnotify_group_close(g);
    printf("bind unmount ok\n");
}

static void test_closed_group(void) {
    // Closing a group with queued events and live watches frees everything.
    struct fsnotify_group *g = fsnotify_group_new();
    for (ino_t i = 0; i < 100; i++)
        add(g, &mnt, 100 + i, false, IN_MODIFY_);
    for (ino_t i = 0; i < 100; i++)
        fsnotify_deliver(&mnt, false, 0, NULL, true, 100 + i, IN_MODIFY_, 0);
    assert(fsnotify_group_pending_events(g) == 100);
    fsnotify_group_close(g);
    assert(atomic_load(&fsnotify_watch_count) == 0);
    assert(!fsnotify_active());
    printf("close ok\n");
}

int main(void) {
    alarm(120);
    assert(!fsnotify_active());
    test_format_and_coalescing();
    test_masks();
    test_delete_self();
    test_overflow_and_limits();
    test_closed_group();
    test_close_under_reader();
    test_bind_unmount();
    test_concurrency();
    printf("fsnotify-queue-ok\n");
    return 0;
}
