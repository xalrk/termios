// mprotect, madvise and munmap over large, mostly untouched ranges: the
// charge of the few written pages (at the start, in the middle and at the
// end) must stay exact, and the cost must follow the pages in use, not the
// size of the range. Two shapes: a glibc thread stack (128 MiB PROT_NONE
// mapping made read-write) and a lazy MAP_NORESERVE reservation (1 GiB).
//
// Usage: range-cost check      counter, contents and error checks, then the
//                              timing check (exit 1 on any failure)
//        range-cost threads N  time N thread creations (create and join)
// With RANGE_COST_NATIVE=1 the counter checks are skipped, so the same
// binary checks contents and errors against Linux.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#define PG 4096UL
#define MIB (1UL << 20)

static int native, failures;

#define FAIL(...) do { \
        printf("range-cost-fail %s:%d: ", __func__, __LINE__); \
        printf(__VA_ARGS__); printf("\n"); failures++; } while (0)
#define CHECK(cond) do { if (!(cond)) FAIL("%s (errno %d)", #cond, errno); } while (0)

// Charged pages of all guest processes: MemTotal - MemFree in /proc/meminfo.
static char meminfo[8192];
static long field_kb(const char *name) {
    char *p = strstr(meminfo, name);
    return p ? strtol(p + strlen(name), NULL, 10) : -1;
}
static long anon(void) {
    int fd = open("/proc/meminfo", O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, meminfo, sizeof(meminfo) - 1);
    close(fd);
    if (n <= 0) return -1;
    meminfo[n] = 0;
    return (field_kb("MemTotal:") - field_kb("MemFree:")) / 4;
}
static void expect(long base, long delta, const char *what) {
    if (native) return;
    long got = anon() - base;
    if (got != delta) FAIL("%s: counter changed by %ld pages, want %ld", what, got, delta);
}

static double now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

// CPU time this process has used (one thread while timing): unlike the wall
// clock, it does not grow while a busy runner gives the CPU to others. In
// the guest this is the host thread's own time, emulator work included.
static double cpu_us(void) {
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    return (ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1e6 + ru.ru_utime.tv_usec + ru.ru_stime.tv_usec;
}

// Pages at the start, in the middle and at the end of [p, p + len).
static char *spot(char *p, size_t len, int which) {
    size_t pages = len / PG;
    size_t page = which == 0 ? 0 : which == 1 ? pages / 2 + 7 : pages - 1;
    return p + page * PG + 123;
}

static void write_spots(char *p, size_t len, char value) {
    for (int i = 0; i < 3; i++)
        *spot(p, len, i) = (char) (value + i);
}

static int spots_are(char *p, size_t len, char value) {
    for (int i = 0; i < 3; i++)
        if (*spot(p, len, i) != (char) (value ? value + i : 0))
            return 0;
    return 1;
}

static void run_shape(const char *name, size_t len, int flags) {
    long b = anon();
    char *p = mmap(NULL, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | flags, -1, 0);
    if (p == MAP_FAILED) {
        FAIL("%s: mmap: errno %d", name, errno);
        return;
    }
    expect(b, 0, "mapping");
    // As glibc does for a thread stack: everything but a guard page.
    CHECK(mprotect(p + PG, len - PG, PROT_READ | PROT_WRITE) == 0);
    expect(b, 0, "made accessible");
    char *q = p + PG;
    size_t qlen = len - PG;
    write_spots(q, qlen, 10);
    expect(b, 3, "three written pages");
    CHECK(mprotect(q, qlen, PROT_READ) == 0);
    expect(b, 3, "read-only keeps the charge");
    CHECK(spots_are(q, qlen, 10));
    CHECK(mprotect(q, qlen, PROT_NONE) == 0);
    expect(b, 3, "PROT_NONE keeps the charge");
    CHECK(mprotect(q, qlen, PROT_READ | PROT_WRITE) == 0);
    CHECK(spots_are(q, qlen, 10));
    // A part in the middle only.
    char *mid = spot(q, qlen, 1) - 123;
    CHECK(mprotect(mid, PG, PROT_READ) == 0);
    CHECK(*spot(q, qlen, 1) == 11);
    CHECK(mprotect(mid, PG, PROT_READ | PROT_WRITE) == 0);
    *spot(q, qlen, 1) = 11;
    expect(b, 3, "middle page reprotected");
    CHECK(madvise(q, qlen, MADV_DONTNEED) == 0);
    expect(b, 0, "MADV_DONTNEED of the whole range");
    CHECK(spots_are(q, qlen, 0));
    write_spots(q, qlen, 20);
    expect(b, 3, "written again");
    // A range starting at an unmapped page: mprotect fails with ENOMEM and
    // changes nothing; madvise fails with ENOMEM but still advises the
    // mapped part, as on Linux.
    CHECK(munmap(p, PG) == 0);
    errno = 0;
    CHECK(mprotect(p, 2 * PG, PROT_READ) == -1 && errno == ENOMEM);
    CHECK(spots_are(q, qlen, 20));
    expect(b, 3, "refused mprotect changes nothing");
    errno = 0;
    CHECK(madvise(p, 2 * PG, MADV_DONTNEED) == -1 && errno == ENOMEM);
    CHECK(*spot(q, qlen, 0) == 0 && *spot(q, qlen, 1) == 21 && *spot(q, qlen, 2) == 22);
    expect(b, 2, "madvise with a hole drops the mapped page");
    // Unmap the first half (the start page), then the rest.
    size_t half = (qlen / 2) & ~(PG - 1);
    CHECK(munmap(q, half) == 0);
    expect(b, 2, "munmap of the first half");
    CHECK(spot(q, qlen, 1) >= q + half && spot(q, qlen, 2) >= q + half);
    CHECK(*spot(q, qlen, 1) == 21 && *spot(q, qlen, 2) == 22);
    CHECK(munmap(q + half, qlen - half) == 0);
    expect(b, 0, "munmap of the rest");
    printf("%s: ok\n", name);
}

// Least CPU time of a few repetitions of one call over a fresh mapping.
static double time_call(const char *what, size_t len) {
    double best = 1e18;
    for (int rep = 0; rep < 9; rep++) {
        char *p = mmap(NULL, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            FAIL("mmap %zu: errno %d", len, errno);
            return 0;
        }
        double t0 = cpu_us(), t1 = t0;
        if (!strcmp(what, "mmap")) {
            munmap(p, len);
            t0 = cpu_us();
            p = mmap(NULL, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            t1 = cpu_us();
            CHECK(p != MAP_FAILED);
        } else if (!strcmp(what, "mprotect")) {
            CHECK(mprotect(p, len, PROT_READ | PROT_WRITE) == 0);
            t1 = cpu_us();
        } else {
            CHECK(mprotect(p, len, PROT_READ | PROT_WRITE) == 0);
            p[0] = 1; p[len / 2] = 1; p[len - 1] = 1;
            t0 = cpu_us();
            if (!strcmp(what, "madvise"))
                CHECK(madvise(p, len, MADV_DONTNEED) == 0);
            else
                CHECK(munmap(p, len) == 0);
            t1 = cpu_us();
        }
        if (strcmp(what, "munmap"))
            munmap(p, len);
        if (t1 - t0 < best)
            best = t1 - t0;
    }
    return best;
}

static void timing(void) {
    static const char *calls[] = {"mprotect", "madvise", "munmap", "mmap"};
    for (int i = 0; i < 4; i++) {
        double small = time_call(calls[i], 1 * MIB), large = time_call(calls[i], 128 * MIB);
        printf("time %-8s 1 MiB %8.0f us, 128 MiB %8.0f us\n", calls[i], small, large);
        // mprotect of a mostly untouched range must not cost per page: 128
        // times the range costs 128 times as much if it does. The bound is
        // a quarter of that, plus 10 ms of CPU time, far from both.
        if (i == 0 && large > 32 * small + 10000)
            FAIL("mprotect of 128 MiB took %.0f us, 1 MiB %.0f us", large, small);
    }
}

// Write every page the checks could reach in advance (stack, .bss), so that
// only their own pages move the counter.
extern char __bss_start[], _end[];
static void __attribute__((noinline)) pretouch_stack(void) {
    volatile char area[256 << 10];
    for (size_t i = sizeof(area); i > 0; i -= PG) area[i - 1] = 0;
}

static void *thread_main(void *arg) {
    return arg;
}

static void threads(int n) {
    double t0 = now_us();
    for (int i = 0; i < n; i++) {
        pthread_t t;
        if (pthread_create(&t, NULL, thread_main, NULL) != 0) {
            FAIL("pthread_create %d", i);
            return;
        }
        pthread_join(t, NULL);
    }
    double t = now_us() - t0;
    printf("threads: %d created and joined, %.1f us each\n", n, t / n);
}

int main(int argc, char **argv) {
    native = getenv("RANGE_COST_NATIVE") != NULL;
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc >= 2 && !strcmp(argv[1], "threads")) {
        threads(argc >= 3 ? atoi(argv[2]) : 50);
        return failures ? 1 : 0;
    }
    if (argc < 2 || strcmp(argv[1], "check")) {
        fprintf(stderr, "usage: range-cost check | threads N\n");
        return 2;
    }
    pretouch_stack();
    for (volatile char *p = __bss_start; p < _end; p += PG) *p = *p;
    printf("range-cost: start\n");
    anon();
    run_shape("thread-stack shape (128 MiB)", 128 * MIB, 0);
    run_shape("lazy reservation (1 GiB)", 1024 * MIB, MAP_NORESERVE);
    timing();
    if (failures) {
        printf("range-cost-failed %d\n", failures);
        return 1;
    }
    printf("range-cost-ok\n");
    return 0;
}
