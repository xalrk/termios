// Waits in poll, select and epoll that something else ends: none may sleep on.
//
// Pairs of threads and pairs of processes send each other messages through
// pipes, sockets, eventfds and signals, at moments that fall before, during
// and after the start of the other's wait, and wait for the answer in every
// way there is. Then several threads wait on one epoll, members come and go
// under a waiting thread, descriptors are closed, and processes end while
// their threads wait. What counts is the longest time from the event to the
// end of the wait: a kernel that looks again once a second would hide a lost
// wake-up from any test that only asks whether the wait ended.
//
//   edges_poll [SECONDS]   how long the pairs play (default 4)
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(ok, what) do { if (!(ok)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)
#define MUST(ok) do { if (!(ok)) { printf("FAIL line %d: %s (errno %d)\n", __LINE__, #ok, errno); fflush(NULL); _exit(1); } } while (0)

// A wake-up that took longer was not one. A busy machine keeps a thread
// waiting for a good part of a second, too, but the second look is after one.
#define TOO_LONG_MS 800
// No message at all for so long: a wait that does not end.
#define STUCK_MS 6000

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000ull + t.tv_nsec;
}
static void nap_us(long us) {
    struct timespec t = {us / 1000000, us % 1000000 * 1000};
    nanosleep(&t, NULL);
}
static unsigned dice(unsigned *state, unsigned sides) {
    unsigned x = *state;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    *state = x;
    return x % sides;
}
// Mostly no time at all, sometimes some microseconds: around the start of the
// other's sleep.
static void dither(unsigned *state) {
    unsigned us = dice(state, 4) ? dice(state, 12) : dice(state, 120);
    uint64_t end = now_ns() + us * 1000ull;
    while (now_ns() < end)
        ;
}
static void nonblock(int fd) { MUST(fcntl(fd, F_SETFL, O_NONBLOCK) == 0); }

static __thread volatile sig_atomic_t signals;
static void on_signal(int sig) { (void) sig; signals++; }

// ---- Pairs ----

enum { BY_PIPE, BY_EVENTFD, BY_SOCKET, BY_SIGNAL };
static const char *const by_names[] = {"pipe", "eventfd", "socket", "signal"};
enum { POLL, SELECT, LEVEL, EDGE, ONESHOT, NESTED, NESTED_EDGE, WAYS,
    PPOLL = WAYS, PSELECT, PWAIT, PWAIT_EDGE, WAYS_WITH_MASK };
static const char *const way_names[] = {"poll", "select", "epoll", "edge-triggered epoll", "one-shot epoll",
    "nested epoll", "edge-triggered nested epoll", "ppoll", "pselect", "epoll_pwait", "edge-triggered epoll_pwait"};

// One of the two, in memory the processes share.
struct player {
    // made before the two part
    int pipe[2], sock[2], event, idle[2];
    bool with_socket, with_signals;
    unsigned random;
    struct player *other;
    // made by the player itself
    int level, edge, oneshot, inner, outer, outer_edge;
    _Atomic int tid, pid;
    // the message
    _Atomic uint64_t sent;
    atomic_int by;
    atomic_bool bye;
    // what came of it
    _Atomic uint64_t messages, longest;
    atomic_int way, longest_way, longest_by;
    atomic_bool waits, done;
};

static void add(int ep, int fd, unsigned events) {
    struct epoll_event e = {.events = events, .data.fd = fd};
    MUST(epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e) == 0);
}
static int watch(struct player *p, unsigned flags) {
    int ep = epoll_create1(0);
    MUST(ep >= 0);
    add(ep, p->idle[0], EPOLLIN);
    add(ep, p->pipe[0], EPOLLIN | flags);
    add(ep, p->event, EPOLLIN | flags);
    if (p->with_socket)
        add(ep, p->sock[0], EPOLLIN | flags);
    return ep;
}

static void send_message(struct player *to, unsigned *random) {
    int by = dice(random, 2);
    if (to->with_socket && dice(random, 3) == 0)
        by = BY_SOCKET;
    if (to->with_signals && dice(random, 2) == 0)
        by = BY_SIGNAL;
    to->by = by;
    to->sent = now_ns();
    uint64_t one = 1;
    switch (by) {
        case BY_PIPE: MUST(write(to->pipe[1], "", 1) == 1); break;
        case BY_SOCKET: MUST(write(to->sock[1], "", 1) == 1); break;
        case BY_EVENTFD: MUST(write(to->event, &one, sizeof(one)) == sizeof(one)); break;
        case BY_SIGNAL: MUST(syscall(SYS_tgkill, to->pid, to->tid, SIGUSR2) == 0); break;
    }
}

static bool take_message(struct player *p, int *seen_signals) {
    char bytes[16];
    uint64_t count;
    bool got = false;
    while (read(p->pipe[0], bytes, sizeof(bytes)) > 0)
        got = true;
    if (read(p->event, &count, sizeof(count)) == sizeof(count))
        got = true;
    if (p->with_socket)
        while (read(p->sock[0], bytes, sizeof(bytes)) > 0)
            got = true;
    if (signals != *seen_signals) {
        *seen_signals = signals;
        got = true;
    }
    return got;
}

static void wait_once(struct player *p, int way) {
    // Mostly without an end; else a few milliseconds, or none.
    int ms = -1;
    if (dice(&p->random, 4) == 0)
        ms = dice(&p->random, 4);
    struct timespec ts = {.tv_nsec = ms * 1000000L}, *timeout = ms < 0 ? NULL : &ts;
    struct timeval tv = {.tv_usec = ms * 1000};
    struct epoll_event e[4];
    struct pollfd fds[4] = {{.fd = p->idle[0], .events = POLLIN}, {.fd = p->pipe[0], .events = POLLIN},
        {.fd = p->event, .events = POLLIN}, {.fd = p->sock[0], .events = POLLIN}};
    int count = p->with_socket ? 4 : 3;
    fd_set set;
    FD_ZERO(&set);
    int top = 0;
    for (int i = 0; i < count; i++) {
        FD_SET(fds[i].fd, &set);
        if (fds[i].fd >= top)
            top = fds[i].fd + 1;
    }
    int max = 1 + dice(&p->random, 4);
    sigset_t open;
    sigemptyset(&open);
    int res = 0;
    switch (way) {
        case POLL: res = poll(fds, count, ms); break;
        case SELECT: res = select(top, &set, NULL, NULL, ms < 0 ? NULL : &tv); break;
        case LEVEL: res = epoll_wait(p->level, e, max, ms); break;
        case EDGE: res = epoll_wait(p->edge, e, max, ms); break;
        case ONESHOT:
            res = epoll_wait(p->oneshot, e, max, ms);
            for (int i = 0; i < res; i++) {
                struct epoll_event again = {.events = EPOLLIN | EPOLLONESHOT, .data = e[i].data};
                if (e[i].data.fd != p->idle[0])
                    MUST(epoll_ctl(p->oneshot, EPOLL_CTL_MOD, e[i].data.fd, &again) == 0);
            }
            break;
        case NESTED: res = epoll_wait(p->outer, e, max, ms); break;
        case NESTED_EDGE: res = epoll_wait(p->outer_edge, e, max, ms); break;
        case PPOLL: res = ppoll(fds, count, timeout, &open); break;
        case PSELECT: res = pselect(top, &set, NULL, NULL, timeout, &open); break;
        case PWAIT: res = epoll_pwait(p->level, e, max, ms, &open); break;
        case PWAIT_EDGE: res = epoll_pwait(p->edge, e, max, ms, &open); break;
    }
    MUST(res >= 0 || errno == EINTR);
}

static void receive_message(struct player *p, int *seen_signals) {
    int way = p->with_signals ? WAYS + (int) dice(&p->random, WAYS_WITH_MASK - WAYS) : (int) dice(&p->random, WAYS);
    p->way = way;
    p->waits = true;
    do
        wait_once(p, way);
    while (!take_message(p, seen_signals));
    uint64_t took = now_ns() - p->sent;
    p->waits = false;
    if (took > p->longest) {
        p->longest = took;
        p->longest_way = way;
        p->longest_by = p->by;
    }
    p->messages++;
}

static void enter(struct player *p) {
    p->level = watch(p, 0);
    p->edge = watch(p, EPOLLET);
    p->oneshot = watch(p, EPOLLONESHOT);
    p->inner = watch(p, 0);
    p->outer = epoll_create1(0);
    p->outer_edge = epoll_create1(0);
    MUST(p->outer >= 0 && p->outer_edge >= 0);
    add(p->outer, p->inner, EPOLLIN);
    add(p->outer_edge, p->inner, EPOLLIN | EPOLLET);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    MUST(pthread_sigmask(SIG_BLOCK, &set, NULL) == 0);
    p->tid = (int) syscall(SYS_gettid);
    p->pid = getpid();
    while (p->other->pid == 0)
        nap_us(100);
}
static void leave(struct player *p) {
    int all[] = {p->level, p->edge, p->oneshot, p->outer, p->outer_edge, p->inner};
    for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++)
        close(all[i]);
    p->done = true;
}

static atomic_bool *stop_play;
static void *lead(void *arg) {
    struct player *p = arg;
    enter(p);
    int seen = signals;
    for (;;) {
        bool last = *stop_play;
        p->other->bye = last;
        dither(&p->random);
        send_message(p->other, &p->random);
        if (last)
            break;
        receive_message(p, &seen);
    }
    leave(p);
    return NULL;
}
static void *follow(void *arg) {
    struct player *p = arg;
    enter(p);
    int seen = signals;
    for (;;) {
        receive_message(p, &seen);
        if (p->bye)
            break;
        dither(&p->random);
        send_message(p->other, &p->random);
    }
    leave(p);
    return NULL;
}

#ifndef PAIRS
#define PAIRS 8
#endif
static void pairs(double seconds) {
    struct player (*all)[2] = mmap(NULL, sizeof(*all) * PAIRS + sizeof(*stop_play), PROT_READ | PROT_WRITE,
            MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    MUST(all != MAP_FAILED);
    stop_play = (void *) (all + PAIRS);
    pthread_t threads[PAIRS][2];
    pid_t children[PAIRS] = {0};
    for (int i = 0; i < PAIRS; i++) {
        for (int side = 0; side < 2; side++) {
            struct player *p = &all[i][side];
            p->other = &all[i][!side];
            p->with_socket = i & 1;
            p->with_signals = i & 2;
            p->random = 7919 * (i * 2 + side + 1);
            MUST(pipe(p->pipe) == 0 && pipe(p->idle) == 0 && (p->event = eventfd(0, 0)) >= 0);
            MUST(socketpair(AF_UNIX, SOCK_STREAM, 0, p->sock) == 0);
            nonblock(p->pipe[0]); nonblock(p->event); nonblock(p->sock[0]);
        }
    }
    // Half of them, of every kind, are two processes, made before any thread.
    for (int i = 0; i < PAIRS; i++) {
#ifndef NO_PROCESSES
        if (i < PAIRS / 2)
            continue;
        fflush(NULL);
        children[i] = fork();
        MUST(children[i] >= 0);
        if (children[i] == 0) {
            follow(&all[i][1]);
            _exit(0);
        }
#endif
    }
    for (int i = 0; i < PAIRS; i++) {
        MUST(pthread_create(&threads[i][0], NULL, lead, &all[i][0]) == 0);
        if (children[i] == 0)
            MUST(pthread_create(&threads[i][1], NULL, follow, &all[i][1]) == 0);
    }
    uint64_t end = now_ns() + seconds * 1e9, moved[PAIRS], had[PAIRS] = {0};
    for (int i = 0; i < PAIRS; i++)
        moved[i] = now_ns();
    int left = 1;
    while (left > 0) {
        nap_us(20000);
        if (now_ns() >= end)
            *stop_play = true;
        left = 0;
        for (int i = 0; i < PAIRS; i++)
            left += !all[i][0].done + !all[i][1].done;
        for (int i = 0; i < PAIRS; i++) {
            uint64_t messages = all[i][0].messages + all[i][1].messages;
            if (messages != had[i] || (all[i][0].done && all[i][1].done)) {
                had[i] = messages;
                moved[i] = now_ns();
            } else if (now_ns() - moved[i] > STUCK_MS * 1000000ull) {
                for (int side = 0; side < 2; side++) {
                    struct player *p = &all[i][side];
                    printf("FAIL pair %d, player %d %s in %s, the last message came by %s\n", i, side,
                            p->waits ? "waits" : "was last", way_names[p->way], by_names[p->by]);
                }
                for (int j = 0; j < PAIRS; j++)
                    if (children[j] > 0)
                        kill(children[j], SIGKILL);
                fflush(NULL);
                _exit(1);
            }
        }
    }
    uint64_t messages = 0, longest = 0;
    for (int i = 0; i < PAIRS; i++) {
        pthread_join(threads[i][0], NULL);
        if (children[i] == 0) {
            pthread_join(threads[i][1], NULL);
        } else {
            int status;
            MUST(waitpid(children[i], &status, 0) == children[i]);
            CHECK(status == 0, "a player's process ends well");
        }
        for (int side = 0; side < 2; side++) {
            struct player *p = &all[i][side];
            messages += p->messages;
            if (p->longest > longest)
                longest = p->longest;
            if (p->longest > TOO_LONG_MS * 1000000ull) {
                printf("FAIL pair %d: %s took %llu ms to tell of a message by %s\n", i, way_names[p->longest_way],
                        (unsigned long long) p->longest / 1000000, by_names[p->longest_by]);
                failures++;
            }
            close(p->pipe[0]); close(p->pipe[1]); close(p->idle[0]); close(p->idle[1]);
            close(p->sock[0]); close(p->sock[1]); close(p->event);
        }
    }
    printf("pairs: %llu messages, the longest wake-up took %.2f ms\n", (unsigned long long) messages, longest / 1e6);
    munmap(all, sizeof(*all) * PAIRS + sizeof(*stop_play));
}

// ---- Several threads on one epoll ----

#define CROWD 6
struct crowd {
    int ep, fds[3];
    bool oneshot;
    atomic_int left;
    atomic_bool over;
};
static void *crowd_member(void *arg) {
    struct crowd *c = arg;
    while (!c->over) {
        struct epoll_event e;
        int n = epoll_wait(c->ep, &e, 1, -1);
        MUST(n >= 0 || errno == EINTR);
        if (n != 1 || c->over)
            continue;
        char byte;
        // One only: the rest is for the others, who have to be told.
        if (read(e.data.fd, &byte, 1) == 1)
            c->left--;
        if (c->oneshot) {
            struct epoll_event again = {.events = EPOLLIN | EPOLLONESHOT, .data = e.data};
            MUST(epoll_ctl(c->ep, EPOLL_CTL_MOD, e.data.fd, &again) == 0);
        }
    }
    return NULL;
}
static void crowd(bool with_socket, bool oneshot, int rounds) {
    struct crowd c = {.ep = epoll_create1(0), .oneshot = oneshot};
    int ends[3][2], quit[2];
    unsigned random = 4711;
    for (int i = 0; i < 3; i++) {
        if (i == 1 && with_socket)
            MUST(socketpair(AF_UNIX, SOCK_STREAM, 0, ends[i]) == 0);
        else
            MUST(pipe(ends[i]) == 0);
        nonblock(ends[i][0]);
        add(c.ep, ends[i][0], EPOLLIN | (oneshot ? EPOLLONESHOT : 0));
    }
    pthread_t threads[CROWD];
    for (int i = 0; i < CROWD; i++)
        MUST(pthread_create(&threads[i], NULL, crowd_member, &c) == 0);
    uint64_t longest = 0;
    for (int round = 0; round < rounds; round++) {
        int count = 1 + dice(&random, 8);
        c.left = count;
        uint64_t start = now_ns();
        for (int i = 0; i < count; i++)
            MUST(write(ends[dice(&random, 3)][1], "", 1) == 1);
        while (c.left > 0) {
            if (now_ns() - start > STUCK_MS * 1000000ull) {
                printf("FAIL %d bytes are left and nobody was told (%s, %s)\n", (int) c.left,
                        with_socket ? "a socket among pipes" : "pipes", oneshot ? "one-shot" : "level");
                fflush(NULL);
                _exit(1);
            }
            sched_yield();
        }
        if (now_ns() - start > longest)
            longest = now_ns() - start;
        dither(&random);
    }
    c.over = true;
    // Never read: everyone is told.
    MUST(pipe(quit) == 0 && write(quit[1], "", 1) == 1);
    uint64_t start = now_ns();
    add(c.ep, quit[0], EPOLLIN);
    for (int i = 0; i < CROWD; i++)
        pthread_join(threads[i], NULL);
    if (now_ns() - start > longest)
        longest = now_ns() - start;
    CHECK(longest < TOO_LONG_MS * 1000000ull, "several threads on one epoll");
    printf("crowd%s%s: the longest round took %.2f ms\n", with_socket ? " with a socket" : "",
            oneshot ? ", one-shot" : "", longest / 1e6);
    for (int i = 0; i < 3; i++) {
        close(ends[i][0]);
        close(ends[i][1]);
    }
    close(quit[0]); close(quit[1]); close(c.ep);
}

// ---- What happens under a waiting thread ----

struct sleeper {
    int ep, fd, events;
    _Atomic uint64_t woke;
    atomic_int result, revents, turn, done;
};
static void *sleep_in_epoll(void *arg) {
    struct sleeper *s = arg;
    for (int turn = 1; ; turn++) {
        while (s->turn < turn)
            sched_yield();
        if (s->turn == INT32_MAX)
            return NULL;
        struct epoll_event e = {0};
        struct pollfd p = {.fd = s->fd, .events = s->events};
        int n = s->fd >= 0 ? poll(&p, 1, -1) : epoll_wait(s->ep, &e, 1, -1);
        s->woke = now_ns();
        s->result = n;
        s->revents = s->fd >= 0 ? p.revents : (int) e.events;
        s->done = turn;
    }
}
// How long after start the sleeper woke; it must have.
static uint64_t woken(struct sleeper *s, int turn, uint64_t start, const char *what) {
    while (s->done < turn) {
        if (now_ns() - start > STUCK_MS * 1000000ull) {
            printf("FAIL a waiting thread does not notice %s\n", what);
            fflush(NULL);
            _exit(1);
        }
        sched_yield();
    }
    return s->woke > start ? s->woke - start : 0;
}
static void changes(int rounds) {
    static const char *const names[] = {"a ready pipe that is added", "a ready socket that is added",
        "a member changed to what is ready", "a member added and then ready", "a closed member and another added",
        "a ready epoll that is added", "a closed write end", "a closed read end", "a closed socket"};
    struct sleeper s = {.ep = epoll_create1(0), .fd = -1};
    int idle[2], full[2], pair[2], inner = epoll_create1(0);
    MUST(pipe(idle) == 0 && pipe(full) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    MUST(write(full[1], "", 1) == 1 && write(pair[1], "", 1) == 1);
    add(s.ep, idle[0], EPOLLIN);
    add(inner, full[0], EPOLLIN);
    pthread_t thread;
    MUST(pthread_create(&thread, NULL, sleep_in_epoll, &s) == 0);
    unsigned random = 99;
    uint64_t longest = 0;
    int turn = 0;
    for (int round = 0; round < rounds; round++) {
        for (int what = 0; what < 9; what++) {
            int p[2] = {-1, -1}, q[2] = {-1, -1}, expect = EPOLLIN;
            MUST(what == 8 ? socketpair(AF_UNIX, SOCK_STREAM, 0, p) == 0 : pipe(p) == 0);
            s.fd = -1;
            if (what == 2)
                add(s.ep, full[0], 0);
            if (what == 4)
                add(s.ep, p[0], EPOLLIN);
            if (what == 6 || what == 8) {
                s.fd = p[0];
                s.events = POLLIN;
            }
            if (what == 7) {
                nonblock(p[1]);
                static char page[4096];
                while (write(p[1], page, sizeof(page)) > 0)
                    ;
                s.fd = p[1];
                s.events = POLLOUT;
            }
            s.turn = ++turn;
            dither(&random);
            if (dice(&random, 4) == 0)
                nap_us(200);
            struct epoll_event e = {.events = EPOLLIN};
            uint64_t start = now_ns();
            switch (what) {
                case 0: add(s.ep, full[0], EPOLLIN); break;
                case 1: add(s.ep, pair[0], EPOLLIN); break;
                case 2: MUST(epoll_ctl(s.ep, EPOLL_CTL_MOD, full[0], &e) == 0); break;
                case 3:
                    add(s.ep, p[0], EPOLLIN | EPOLLET);
                    dither(&random);
                    start = now_ns();
                    MUST(write(p[1], "", 1) == 1);
                    break;
                case 4:
                    close(p[0]); close(p[1]);
                    p[0] = p[1] = -1;
                    MUST(pipe(q) == 0 && write(q[1], "", 1) == 1);
                    start = now_ns();
                    add(s.ep, q[0], EPOLLIN);
                    break;
                case 5: add(s.ep, inner, EPOLLIN); break;
                case 6: case 8: close(p[1]); p[1] = -1; expect = what == 6 ? POLLHUP : POLLIN; break;
                case 7: close(p[0]); p[0] = -1; expect = POLLERR; break;
            }
            uint64_t took = woken(&s, turn, start, names[what]);
            if (took > longest)
                longest = took;
            if (took > TOO_LONG_MS * 1000000ull || s.result != 1 || !(s.revents & expect)) {
                printf("FAIL %s: %llu ms, result %d, events %#x\n", names[what], (unsigned long long) took / 1000000,
                        (int) s.result, (int) s.revents);
                failures++;
            }
            if (what == 0 || what == 2)
                MUST(epoll_ctl(s.ep, EPOLL_CTL_DEL, full[0], NULL) == 0);
            if (what == 1)
                MUST(epoll_ctl(s.ep, EPOLL_CTL_DEL, pair[0], NULL) == 0);
            if (what == 5)
                MUST(epoll_ctl(s.ep, EPOLL_CTL_DEL, inner, NULL) == 0);
            int left[] = {p[0], p[1], q[0], q[1]};
            for (int i = 0; i < 4; i++) {
                if (left[i] >= 0)
                    close(left[i]);
            }
        }
    }
    s.turn = INT32_MAX;
    pthread_join(thread, NULL);
    printf("changes under a waiting thread: the longest took %.2f ms\n", longest / 1e6);
    close(s.ep); close(inner); close(idle[0]); close(idle[1]); close(full[0]); close(full[1]); close(pair[0]); close(pair[1]);
}

// ---- Timeouts ----

static void timeouts(void) {
    int p[2], s[2], v[2] = {epoll_create1(0), epoll_create1(0)};
    MUST(pipe(p) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0 && v[0] >= 0 && v[1] >= 0);
    add(v[0], p[0], EPOLLIN | EPOLLET);
    add(v[1], p[0], EPOLLIN);
    add(v[1], s[0], EPOLLIN | EPOLLET);
    static const int all[] = {0, 1, 7, 40};
    for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        for (int way = 0; way < 5; way++) {
            struct pollfd fds[2] = {{.fd = p[0], .events = POLLIN}, {.fd = s[0], .events = POLLIN}};
            struct epoll_event e;
            struct timeval tv = {.tv_usec = all[i] * 1000};
            fd_set set;
            FD_ZERO(&set);
            FD_SET(p[0], &set);
            uint64_t start = now_ns();
            int n = way < 2 ? poll(fds, way + 1, all[i]) : way < 4 ? epoll_wait(v[way - 2], &e, 1, all[i]) :
                select(p[0] + 1, &set, NULL, NULL, &tv);
            uint64_t took = now_ns() - start;
            CHECK(n == 0, "a wait that nothing ends");
            CHECK(took >= all[i] * 1000000ull, "not before its time");
            CHECK(took < (all[i] + TOO_LONG_MS) * 1000000ull, "nor long after");
        }
    }
    close(v[0]); close(v[1]); close(p[0]); close(p[1]); close(s[0]); close(s[1]);
}

// ---- The end of a process whose threads wait ----

#ifndef NO_PROCESSES
struct end_wait { int way, fd, sock, ep; };
static void *wait_for_end(void *arg) {
    struct end_wait *w = arg;
    struct pollfd fds[2] = {{.fd = w->fd, .events = POLLIN}, {.fd = w->sock, .events = POLLIN}};
    struct epoll_event e;
    for (;;) {
        if (w->way < 2)
            poll(fds, w->way + 1, -1);
        else
            epoll_wait(w->ep, &e, 1, -1);
    }
    return NULL;
}
static void ends(int rounds) {
    uint64_t longest = 0;
    unsigned random = 31337;
    for (int round = 0; round < rounds; round++) {
        dice(&random, 2); // the child's is a copy
        int told[2];
        MUST(pipe(told) == 0);
        fflush(NULL);
        pid_t child = fork();
        MUST(child >= 0);
        if (child == 0) {
            struct end_wait w[4];
            int p[2], s[2];
            MUST(pipe(p) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0);
            for (int i = 0; i < 4; i++) {
                w[i] = (struct end_wait) {i, p[0], s[0], epoll_create1(0)};
                add(w[i].ep, p[0], EPOLLIN);
                if (i == 3)
                    add(w[i].ep, s[0], EPOLLIN);
                pthread_t thread;
                MUST(pthread_create(&thread, NULL, wait_for_end, &w[i]) == 0);
            }
            dither(&random);
            uint64_t now = now_ns();
            MUST(write(told[1], &now, sizeof(now)) == sizeof(now));
            if (round & 1)
                _exit(0);
            kill(getpid(), SIGKILL);
        }
        uint64_t start = 0;
        int status;
        MUST(read(told[0], &start, sizeof(start)) == sizeof(start));
        MUST(waitpid(child, &status, 0) == child);
        uint64_t took = now_ns() - start;
        if (took > longest)
            longest = took;
        close(told[0]); close(told[1]);
    }
    CHECK(longest < TOO_LONG_MS * 1000000ull, "a process ends at once though its threads wait");
    printf("ends: the longest took %.2f ms\n", longest / 1e6);
}
#endif

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct sigaction action = {.sa_handler = on_signal};
    sigaction(SIGUSR2, &action, NULL);
    signal(SIGPIPE, SIG_IGN);
    timeouts();
    pairs(argc > 1 ? atof(argv[1]) : 4);
    for (int i = 0; i < 4; i++)
        crowd(i & 1, i & 2, 1500);
    changes(250);
#ifndef NO_PROCESSES
    ends(60);
#endif
    if (failures == 0)
        printf("edges_poll: ok\n");
    return failures != 0;
}
