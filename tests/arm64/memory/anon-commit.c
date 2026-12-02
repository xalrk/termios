// Anonymous memory is charged against the emulator's anonymous page cap when
// a page is first written, not when it is mapped. Each case reads the
// counter back from /proc/meminfo (MemTotal - MemFree is the cap minus the
// counter) and checks the exact change.
//
// Usage: anon-commit accounting       per-case counter checks
//        anon-commit reserve          map far more than the cap, touch little
//        anon-commit beyond-cap       touch more than the cap: SIGBUS, then
//                                     recovery; a child without a handler
//                                     dies of SIGBUS
//        anon-commit stress [secs]    threads first-touching the same and
//                                     neighbouring pages, faults racing
//                                     munmap/mprotect/madvise, fork meanwhile
//        anon-commit noop             exits at once (exec target)
// With ANON_COMMIT_NATIVE=1 the counter checks are skipped, so the same
// binary checks the memory contents and signals against Linux.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PG 4096UL
#define GIB (1UL << 30)
#define CAP_PAGES 1048576L // ANON_MMAP_LIMIT_PAGES

static int native, failures;
static char outbuf[1 << 14];

#define FAIL(...) do { \
        printf("anon-commit-fail %s:%d: ", __func__, __LINE__); \
        printf(__VA_ARGS__); printf("\n"); failures++; } while (0)
#define CHECK(cond) do { if (!(cond)) FAIL("%s", #cond); } while (0)

// Charged pages of all guest processes, from /proc/meminfo.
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

static void *map(size_t len, int prot, int flags) {
    void *p = mmap(NULL, len, prot, flags | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { FAIL("mmap %zu flags %#x: errno %d", len, flags, errno); return NULL; }
    return p;
}

// Write every page the case could reach in advance (stack, .data, .bss,
// this buffer), so that only the case's own pages move the counter. Written
// pages of the program's own file mapping (.data) are charged too.
extern char __data_start[], _end[];
static void __attribute__((noinline)) pretouch_stack(void) {
    volatile char area[768 << 10];
    for (size_t i = sizeof(area); i > 0; i -= PG) area[i - 1] = 0;
}
static void pretouch(void) {
    pretouch_stack();
    for (volatile char *p = __data_start; p < _end; p += PG) *p = *p;
    anon();
}

static void case_plain(void) {
    long b = anon();
    char *p = map(64 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    if (!p) return;
    expect(b, 0, "mmap of 64 pages");
    for (int i = 0; i < 10; i++) p[i * 3 * PG] = 1;
    expect(b, 10, "first writes to 10 pages");
    for (int i = 0; i < 10; i++) p[i * 3 * PG + 5] = 2;
    expect(b, 10, "second writes");
    long sum = 0;
    for (int i = 1; i < 64; i += 3) sum += ((volatile char *)p)[i * PG];
    CHECK(sum == 0);
    expect(b, 10, "reads of unwritten pages");
    CHECK(munmap(p, 15 * PG) == 0); // pages 0..14 hold 5 written ones
    expect(b, 5, "munmap of a partly written part");
    CHECK(munmap(p + 15 * PG, 49 * PG) == 0);
    expect(b, 0, "munmap of the rest");
}

static void case_noreserve_small(void) {
    long b = anon();
    char *p = map(100 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_NORESERVE);
    if (!p) return;
    expect(b, 0, "small MAP_NORESERVE mapping");
    for (int i = 0; i < 7; i++) p[i * 13 * PG] = 1;
    expect(b, 7, "7 writes into it");
    CHECK(munmap(p, 100 * PG) == 0);
    expect(b, 0, "munmap");
}

static void case_protect(void) {
    long b = anon();
    char *p = map(16 * PG, PROT_NONE, MAP_PRIVATE);
    if (!p) return;
    expect(b, 0, "PROT_NONE mapping");
    CHECK(mprotect(p, 16 * PG, PROT_READ | PROT_WRITE) == 0);
    expect(b, 0, "made accessible");
    for (int i = 0; i < 4; i++) p[i * PG] = (char)(i + 1);
    expect(b, 4, "4 writes");
    CHECK(mprotect(p, 16 * PG, PROT_NONE) == 0);
    expect(b, 4, "PROT_NONE again (contents kept)");
    CHECK(mprotect(p, 16 * PG, PROT_READ) == 0);
    CHECK(p[3 * PG] == 4 && p[5 * PG] == 0);
    expect(b, 4, "read-only");
    CHECK(munmap(p, 16 * PG) == 0);
    expect(b, 0, "munmap");
}

static void case_mremap(void) {
    long b = anon();
    char *p = map(32 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    if (!p) return;
    CHECK(munmap(p + 16 * PG, 16 * PG) == 0);
    char *block = mmap(p + 16 * PG, PG, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    CHECK(block == p + 16 * PG);
    p[0] = 1; p[5 * PG] = 2; p[15 * PG] = 3;
    expect(b, 3, "3 writes before mremap");
    char *q = mremap(p, 16 * PG, 32 * PG, MREMAP_MAYMOVE);
    if (q == MAP_FAILED) { FAIL("mremap grow: errno %d", errno); return; }
    CHECK(q != p);
    CHECK(q[0] == 1 && q[5 * PG] == 2 && q[15 * PG] == 3 && ((volatile char *)q)[20 * PG] == 0);
    expect(b, 3, "moving mremap of a partly written mapping");
    q[20 * PG] = 4;
    expect(b, 4, "write into the grown part");
    CHECK(mremap(q, 32 * PG, 8 * PG, 0) == q);
    expect(b, 2, "shrinking mremap");
    CHECK(munmap(q, 8 * PG) == 0 && munmap(block, PG) == 0);
    expect(b, 0, "munmap");
}

static void case_fixed_over_reservation(void) {
    long b = anon();
    size_t len = GIB;
    char *r = map(len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_NORESERVE);
    if (!r) return;
    expect(b, 0, "1 GiB MAP_NORESERVE reservation");
    for (int i = 0; i < 20; i++) r[i * 37 * PG + 3] = (char)(i + 1);
    expect(b, 20, "20 writes");
    long sum = 0;
    for (int i = 0; i < 20; i++) sum += ((volatile char *)r)[(i * 37 + 1) * PG] + ((volatile char *)r)[i * 37 * PG];
    CHECK(sum == 0);
    expect(b, 20, "reads of neighbours");
    CHECK(mmap(r, 64 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == r);
    expect(b, 18, "MAP_FIXED over 2 written pages");
    CHECK(r[3] == 0 && r[37 * PG + 3] == 0 && r[74 * PG + 3] == 3);
    CHECK(mmap(r, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == r);
    expect(b, 0, "MAP_FIXED reservation over the whole reservation");
    CHECK(((volatile char *)r)[74 * PG + 3] == 0);
    CHECK(munmap(r, len) == 0);
    expect(b, 0, "munmap");
}

static void case_madvise(void) {
    long b = anon();
    char *p = map(32 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    if (!p) return;
    for (int i = 0; i < 32; i++) p[i * PG + 9] = (char)(i + 1);
    expect(b, 32, "32 writes");
    CHECK(madvise(p, 16 * PG, MADV_FREE) == 0);
    expect(b, 32, "MADV_FREE");
    CHECK(madvise(p + 16 * PG, 16 * PG, MADV_DONTNEED) == 0);
    expect(b, 16, "MADV_DONTNEED of 16 written pages");
    long sum = 0;
    for (int i = 16; i < 32; i++) sum += p[i * PG + 9];
    CHECK(sum == 0);
    p[16 * PG] = 1;
    expect(b, 17, "write after MADV_DONTNEED");
    CHECK(munmap(p, 32 * PG) == 0);
    expect(b, 0, "munmap");
}

static void send_byte(int fd) { char c = 1; CHECK(write(fd, &c, 1) == 1); }
static void wait_byte(int fd) { char c; CHECK(read(fd, &c, 1) == 1); }

static void case_fork(void) {
    long b = anon();
    char *p = map(32 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    char *r = map(GIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_NORESERVE);
    if (!p || !r) return;
    for (int i = 0; i < 8; i++) p[i * PG] = (char)(i + 1);
    for (int i = 0; i < 4; i++) r[i * 100 * PG] = (char)(i + 1);
    expect(b, 12, "12 writes before fork");
    int go[2], done[2];
    CHECK(pipe(go) == 0 && pipe(done) == 0);
    // Fork duplicates every written page of the process (stack, .bss and
    // the 12 above): measure that with a child that writes nothing.
    long before = anon();
    pid_t probe = fork();
    if (probe == 0) { wait_byte(go[0]); _exit(0); }
    long dup = anon() - before;
    send_byte(go[1]);
    int status;
    CHECK(waitpid(probe, &status, 0) == probe);
    expect(b, 12, "probe child exit");
    pid_t pid = fork();
    if (pid == 0) {
        wait_byte(go[0]);
        // Copy-on-write of a written page, first writes of new pages, and
        // first writes into the inherited reservation.
        p[0] = 9; p[8 * PG] = 1; p[9 * PG] = 1; p[10 * PG] = 1;
        r[400 * PG] = 1; r[500 * PG] = 1;
        int ok = p[0] == 9 && p[7 * PG] == 8 && r[300 * PG] == 4;
        send_byte(done[1]);
        wait_byte(go[0]);
        _exit(ok ? 0 : 1);
    }
    CHECK(pid > 0);
    expect(b, 12 + dup, "fork duplicates the written pages only");
    if (!native && dup < 12) FAIL("fork duplicated %ld pages, fewer than the 12 written", dup);
    send_byte(go[1]);
    wait_byte(done[0]);
    expect(b, 12 + dup + 5, "child's copy-on-write and 5 first writes");
    CHECK(p[0] == 1 && ((volatile char *)p)[8 * PG] == 0);
    send_byte(go[1]);
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    expect(b, 12, "child exit");
    close(go[0]); close(go[1]); close(done[0]); close(done[1]);
    CHECK(munmap(p, 32 * PG) == 0 && munmap(r, GIB) == 0);
    expect(b, 0, "munmap");
}

static void case_shared(void) {
    long b = anon();
    char *s = map(16 * PG, PROT_READ | PROT_WRITE, MAP_SHARED);
    if (!s) return;
    expect(b, 16, "MAP_SHARED|MAP_ANONYMOUS (charged when mapped)");
    s[0] = 1;
    expect(b, 16, "write into it");
    pid_t pid = fork();
    if (pid == 0) { s[PG] = 7; _exit(0); }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status));
    CHECK(s[PG] == 7);
    expect(b, 16, "after a child wrote it and exited");
    // MADV_DONTNEED drops nothing of shared memory.
    CHECK(madvise(s, 16 * PG, MADV_DONTNEED) == 0);
    CHECK(s[0] == 1 && s[PG] == 7);
    expect(b, 16, "MADV_DONTNEED of shared memory");
    CHECK(munmap(s, 16 * PG) == 0);
    expect(b, 0, "munmap");
}

// Shared memory mapped PROT_NONE, made accessible, inherited and written:
// its charge stays with every mapper until the last one goes.
static void case_shared_none(void) {
    long b = anon();
    char *s = map(16 * PG, PROT_NONE, MAP_SHARED);
    if (!s) return;
    expect(b, 16, "MAP_SHARED|MAP_ANONYMOUS PROT_NONE (charged when mapped)");
    CHECK(mprotect(s, 16 * PG, PROT_READ | PROT_WRITE) == 0);
    expect(b, 16, "made accessible");
    int go[2], done[2];
    CHECK(pipe(go) == 0 && pipe(done) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        for (int i = 0; i < 16; i++) s[i * PG] = 1;
        send_byte(done[1]);
        wait_byte(go[0]);
        _exit(s[3 * PG + 1] == 2 ? 0 : 1);
    }
    CHECK(pid > 0);
    wait_byte(done[0]);
    long with = anon();
    for (int i = 0; i < 16; i++) s[i * PG + 1] = 2;
    CHECK(s[5 * PG] == 1);
    CHECK(munmap(s, 16 * PG) == 0);
    if (!native && anon() != with - 16)
        FAIL("munmap in one of two mappers released %ld pages, want 16", with - anon());
    send_byte(go[1]);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    expect(b, 0, "the other mapper exited");
    close(go[0]); close(go[1]); close(done[0]); close(done[1]);
}

// A system call writing into a fresh page charges it.
static void case_syscall_write(void) {
    long b = anon();
    char *p = map(4 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    if (!p) return;
    int fds[2];
    CHECK(pipe(fds) == 0);
    CHECK(write(fds[1], "x", 1) == 1);
    expect(b, 0, "mmap of 4 pages");
    CHECK(read(fds[0], p + PG, 1) == 1 && p[PG] == 'x');
    expect(b, 1, "read() into a fresh page");
    close(fds[0]); close(fds[1]);
    CHECK(munmap(p, 4 * PG) == 0);
    expect(b, 0, "munmap");
}

static void case_exit_exec(const char *self) {
    long b = anon();
    pid_t pid = fork();
    if (pid == 0) {
        char *p = mmap(NULL, 50 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        char *r = mmap(NULL, GIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (p == MAP_FAILED || r == MAP_FAILED) _exit(2);
        for (int i = 0; i < 50; i++) p[i * PG] = 1;
        for (int i = 0; i < 10; i++) r[i * 1000 * PG] = 1;
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    expect(b, 0, "exit without munmap");
    pid = fork();
    if (pid == 0) {
        char *p = mmap(NULL, 50 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) _exit(2);
        for (int i = 0; i < 50; i++) p[i * PG] = 1;
        execl(self, self, "noop", (char *)NULL);
        _exit(3);
    }
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    expect(b, 0, "exec, then exit");
}

static void case_brk(void) {
    char *cur = sbrk(0);
    if (cur == (char *)-1) { FAIL("sbrk: errno %d", errno); return; }
    if ((uintptr_t)cur % PG) {
        sbrk(PG - (uintptr_t)cur % PG);
        cur = sbrk(0);
    }
    long b = anon();
    char *p = sbrk(64 * PG);
    if (p == (char *)-1) { FAIL("sbrk grow: errno %d", errno); return; }
    CHECK(p == cur);
    expect(b, 0, "brk growth of 64 pages");
    for (int i = 0; i < 10; i++) p[i * 5 * PG] = 1;
    expect(b, 10, "10 writes");
    CHECK(sbrk(-64 * (long)PG) != (void *)-1);
    expect(b, 0, "brk shrink");
}

// Grows the main stack (MAP_GROWSDOWN) far below what pretouch wrote.
static long __attribute__((noinline)) peek(volatile char *p) { return *p; }
static long __attribute__((noinline)) grow_stack(int write_it) {
    volatile char area[2 << 20];
    long sum = 0;
    for (size_t i = sizeof(area); i > 0; i -= PG) {
        if (write_it) area[i - 1] = 1;
        else sum += peek(&area[i - 1]);
    }
    return sum;
}
static void case_stack(void) {
    long b = anon();
    grow_stack(0);
    long reads = native ? 0 : anon() - b;
    // Linux maps the zero page for reads of a stack that grew; no charge.
    if (!native && reads > 2) FAIL("reading new stack pages charged %ld pages", reads);
    b = anon();
    grow_stack(1);
    long writes = native ? 320 : anon() - b;
    // 2 MiB below the frame, of which pretouch wrote 768 KiB.
    if (writes < 300 || writes > 340) FAIL("writing 2 MiB of stack charged %ld pages", writes);
}

static int accounting(const char *self) {
    case_plain();
    case_noreserve_small();
    case_protect();
    case_mremap();
    case_fixed_over_reservation();
    case_madvise();
    case_fork();
    case_shared();
    case_shared_none();
    case_syscall_write();
    case_exit_exec(self);
    case_brk();
    case_stack();
    printf("anon-commit-accounting %s failures=%d\n", failures ? "FAIL" : "ok", failures);
    return failures ? 1 : 0;
}

// Ordinary mappings of 4.5 GiB, more than the cap, plus 64 GiB of
// MAP_NORESERVE reservations.
#define BIG_MAPS 3
#define BIG_LEN (3 * GIB / 2)
static char *big[BIG_MAPS];

static int map_big(void) {
    for (int i = 0; i < BIG_MAPS; i++)
        if (!(big[i] = map(BIG_LEN, PROT_READ | PROT_WRITE, MAP_PRIVATE))) return -1;
    return 0;
}
static void unmap_big(void) {
    for (int i = 0; i < BIG_MAPS; i++)
        if (big[i]) CHECK(munmap(big[i], BIG_LEN) == 0);
}

static int reserve(void) {
    long b = anon();
    char *res[4] = {0};
    if (map_big() == 0) {
        for (int i = 0; i < 4; i++) res[i] = map(16 * GIB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_NORESERVE);
        for (int i = 0; i < BIG_MAPS; i++) big[i][BIG_LEN / 2] = 1;
        for (int i = 0; i < 4; i++) if (res[i]) res[i][(size_t)i * GIB + 5] = 1;
        long sum = 0;
        for (int i = 0; i < BIG_MAPS; i++) sum += ((volatile char *)big[i])[BIG_LEN - 1];
        CHECK(sum == 0);
        expect(b, BIG_MAPS + 4, "68.5 GiB mapped, 7 pages written");
        for (int i = 0; i < 4; i++) if (res[i]) CHECK(munmap(res[i], 16 * GIB) == 0);
    }
    unmap_big();
    expect(b, 0, "munmap");
    printf("anon-commit-reserve %s failures=%d\n", failures ? "FAIL" : "ok", failures);
    return failures ? 1 : 0;
}

static sigjmp_buf bus_env;
static volatile void *bus_addr;
static volatile int bus_code;
static void on_bus(int sig, siginfo_t *info, void *uc) {
    (void)sig; (void)uc;
    bus_addr = info->si_addr;
    bus_code = info->si_code;
    siglongjmp(bus_env, 1);
}

// Writes one byte per page of the big mappings until something stops it.
static volatile size_t touched;
static void touch_big(void) {
    for (int i = 0; i < BIG_MAPS; i++)
        for (size_t off = 0; off < BIG_LEN; off += PG) {
            big[i][off] = 1;
            touched++;
        }
}

// A child that blocks (how 1) or ignores (how 2) SIGBUS and writes past the
// cap must still be killed by SIGBUS, not re-execute the store for ever.
static void die_at_cap(int how, long b) {
    pid_t pid = fork();
    if (pid == 0) {
        if (how == 1) {
            sigset_t set;
            sigemptyset(&set);
            sigaddset(&set, SIGBUS);
            sigprocmask(SIG_BLOCK, &set, NULL);
        } else {
            signal(SIGBUS, SIG_IGN);
        }
        if (map_big() == 0) touch_big();
        _exit(4);
    }
    int status = 0;
    pid_t got = 0;
    for (int i = 0; i < 1200 && got == 0; i++) {
        got = waitpid(pid, &status, WNOHANG);
        if (got == 0) usleep(100000);
    }
    if (got == 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        FAIL("child with SIGBUS %s still running after 120 s at the cap", how == 1 ? "blocked" : "ignored");
    } else if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGBUS) {
        FAIL("child with SIGBUS %s: status %#x, want death by SIGBUS", how == 1 ? "blocked" : "ignored", status);
    }
    expect(b, 0, "after the child's death");
}

static int beyond_cap(void) {
    if (native) { printf("anon-commit-beyond-cap skipped natively\n"); return 0; }
    long b = anon();
    die_at_cap(1, b);
    die_at_cap(2, b);
    // A child without a handler is ended by SIGBUS and its parent sees it.
    pid_t pid = fork();
    if (pid == 0) {
        if (map_big() == 0) touch_big();
        _exit(4);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGBUS)
        FAIL("child without a handler: status %#x, want death by SIGBUS", status);
    expect(b, 0, "after the child's death");
    // A handler sees SIGBUS (BUS_ADRERR) at the first refused write.
    struct sigaction sa = {0};
    sa.sa_sigaction = on_bus;
    sa.sa_flags = SA_SIGINFO;
    CHECK(sigaction(SIGBUS, &sa, NULL) == 0);
    long used = native ? 0 : anon();
    if (map_big() == 0) {
        if (sigsetjmp(bus_env, 1) == 0) {
            touch_big();
            FAIL("wrote %zu pages without SIGBUS", touched);
        } else {
            printf("anon-commit SIGBUS code=%d after %zu pages (counter was %ld)\n", bus_code, touched, used);
            CHECK(bus_code == BUS_ADRERR);
            size_t i = touched / (BIG_LEN / PG), off = touched % (BIG_LEN / PG) * PG;
            CHECK(i < BIG_MAPS && bus_addr == big[i] + off);
            if ((long)touched != CAP_PAGES - used)
                FAIL("refused after %zu pages, want %ld", touched, CAP_PAGES - used);
            expect(0, CAP_PAGES, "counter at the cap");
        }
    }
    unmap_big();
    expect(b, 0, "munmap after SIGBUS");
    // Memory is usable again.
    char *p = map(16 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    if (p) {
        for (int i = 0; i < 16; i++) p[i * PG] = 1;
        expect(b, 16, "writes after recovery");
        CHECK(munmap(p, 16 * PG) == 0);
    }
    printf("anon-commit-beyond-cap %s failures=%d\n", failures ? "FAIL" : "ok", failures);
    return failures ? 1 : 0;
}

// Stress. Writers 0 and 1 write the same pages of a reservation in the same
// order, 2 and 3 alternate pages of the next half, 4 and 5 the same pages of
// an ordinary mapping. Each writes its own word of a page. Two racers write
// into chunks that a disturber unmaps, remaps, protects and discards at the
// same time; a forker forks children that write and exit.
#define WRITERS 6
#define RACERS 2
#define THREADS (WRITERS + RACERS + 2)
#define RES_PAGES 65536UL
#define ORD_PAGES 16384UL
#define CHUNK_PAGES 64UL
#define CHUNKS 64UL
#define STACK_BYTES (256UL << 10)
static char *res_area, *ord_area, *race_area;
static atomic_int stop;
static atomic_ulong progress[WRITERS], race_faults, race_writes, disturb_ops, forks;
static char stacks[THREADS][STACK_BYTES] __attribute__((aligned(4096)));
// volatile: the stores around the protected writes must stay in order.
static __thread sigjmp_buf *volatile race_env;

// Pages [0, HALF) belong to writers 0 and 1, the even and odd pages of
// [HALF, HALF + 2 * QUARTER) to writers 2 and 3. The last 64 KiB window of
// the reservation holds only the sentinel.
#define HALF (RES_PAGES / 2)
#define QUARTER ((RES_PAGES / 2 - 16) / 2)
static size_t writer_count(int w) { return w < 2 ? HALF : w < 4 ? QUARTER : ORD_PAGES; }
static char *writer_target(int w, size_t k) {
    if (w < 2) return res_area + k * PG;
    if (w < 4) return res_area + (HALF + 2 * k + (size_t)(w - 2)) * PG;
    return ord_area + k * PG;
}
// Which index k of writer w lands on page pg (SIZE_MAX if none).
static size_t writer_index(int w, size_t pg) {
    if (w < 2) return pg < HALF ? pg : SIZE_MAX;
    if (w < 4) {
        if (pg < HALF || pg >= HALF + 2 * QUARTER || (pg - HALF) % 2 != (size_t)(w - 2)) return SIZE_MAX;
        return (pg - HALF) / 2;
    }
    return pg >= RES_PAGES ? pg - RES_PAGES : SIZE_MAX;
}

static void *writer(void *arg) {
    int w = (int)(intptr_t)arg;
    size_t n = writer_count(w);
    for (size_t k = 0; k < n && !atomic_load(&stop); k++) {
        uint64_t *word = (uint64_t *)writer_target(w, k) + w;
        *word = ((uint64_t)k << 8) | (uint64_t)(w + 1);
        atomic_store(&progress[w], k + 1);
    }
    return NULL;
}

static uint64_t rng(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return *s; }

static void on_segv(int sig, siginfo_t *info, void *uc) {
    (void)info; (void)uc;
    if (race_env) siglongjmp(*race_env, 1);
    // A fault outside the racers is a real failure.
    signal(sig, SIG_DFL);
    raise(sig);
}

static void *racer(void *arg) {
    static __thread uint64_t s;
    s = 0x9e3779b97f4a7c15ull + (uintptr_t)arg;
    sigjmp_buf env;
    while (!atomic_load(&stop)) {
        volatile char *chunk = race_area + rng(&s) % CHUNKS * CHUNK_PAGES * PG;
        if (sigsetjmp(env, 1) == 0) {
            race_env = &env;
            for (size_t i = 0; i < CHUNK_PAGES; i += 1 + rng(&s) % 4)
                chunk[i * PG + rng(&s) % PG] = 1;
            race_env = NULL;
            atomic_fetch_add(&race_writes, 1);
        } else {
            race_env = NULL;
            atomic_fetch_add(&race_faults, 1);
        }
    }
    return NULL;
}

static void *disturber(void *arg) {
    (void)arg;
    uint64_t s = 0x1234567;
    while (!atomic_load(&stop)) {
        char *chunk = race_area + rng(&s) % CHUNKS * CHUNK_PAGES * PG;
        size_t len = CHUNK_PAGES * PG;
        int ok = 1;
        switch (rng(&s) % 4) {
        case 0:
            ok = munmap(chunk, len) == 0 && mmap(chunk, len, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == chunk;
            break;
        case 1:
            ok = mprotect(chunk, len, PROT_NONE) == 0 && mprotect(chunk, len, PROT_READ | PROT_WRITE) == 0;
            break;
        case 2:
            ok = madvise(chunk, len, MADV_DONTNEED) == 0;
            break;
        default:
            ok = mmap(chunk, len, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == chunk;
            break;
        }
        if (!ok) { FAIL("disturber: errno %d", errno); atomic_store(&stop, 1); }
        atomic_fetch_add(&disturb_ops, 1);
    }
    return NULL;
}

static void *forker(void *arg) {
    (void)arg;
    while (!atomic_load(&stop)) {
        pid_t pid = fork();
        if (pid == 0) {
            // The sentinel written before the threads started is intact, and
            // the child can fault in pages of its own.
            int ok = res_area[RES_PAGES * PG - 1] == 0x5a && ord_area[0] != 0x77;
            res_area[(RES_PAGES - 2) * PG] = 1;
            ord_area[(ORD_PAGES - 1) * PG + 100] = 1;
            _exit(ok ? 0 : 1);
        }
        int status;
        if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            FAIL("fork child: pid %d status %#x", (int)pid, pid > 0 ? status : 0);
            atomic_store(&stop, 1);
        }
        atomic_fetch_add(&forks, 1);
        usleep(20000);
    }
    return NULL;
}

static void *noop_thread(void *arg) { return arg; }

static void start(pthread_t *t, int i, void *(*fn)(void *), void *arg) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    // Threads run on pre-written static stacks so that thread start-up
    // charges nothing the check below cannot account for.
    pthread_attr_setstack(&attr, stacks[i], STACK_BYTES);
    int err = pthread_create(t, &attr, fn, arg);
    if (err) FAIL("pthread_create: %d", err);
    pthread_attr_destroy(&attr);
}

static int stress(int seconds) {
    for (size_t i = 0; i < THREADS; i++)
        for (size_t off = 0; off < STACK_BYTES; off += PG) stacks[i][off] = 0;
    struct sigaction sa = {0};
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    CHECK(sigaction(SIGSEGV, &sa, NULL) == 0);
    // Thread start-up allocates once (the C library's TLS bookkeeping);
    // later threads reuse it.
    pthread_t t[THREADS];
    for (int i = 0; i < THREADS; i++) start(&t[i], i, noop_thread, NULL);
    for (int i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
    long b = anon();
    res_area = map(RES_PAGES * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_NORESERVE);
    ord_area = map(ORD_PAGES * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    race_area = map(CHUNKS * CHUNK_PAGES * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_NORESERVE);
    if (!res_area || !ord_area || !race_area) return 1;
    res_area[RES_PAGES * PG - 1] = 0x5a; // sentinel page, never written by writers
    for (int w = 0; w < WRITERS; w++) start(&t[w], w, writer, (void *)(intptr_t)w);
    for (int i = 0; i < RACERS; i++) start(&t[WRITERS + i], WRITERS + i, racer, (void *)(intptr_t)i);
    start(&t[WRITERS + RACERS], WRITERS + RACERS, disturber, NULL);
    start(&t[WRITERS + RACERS + 1], WRITERS + RACERS + 1, forker, NULL);
    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        usleep(50000);
        int done = 1;
        for (int w = 0; w < WRITERS; w++) done &= atomic_load(&progress[w]) == writer_count(w);
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - t0.tv_sec >= seconds || (done && now.tv_sec - t0.tv_sec >= 2)) break;
    }
    atomic_store(&stop, 1);
    for (int i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
    CHECK(munmap(race_area, CHUNKS * CHUNK_PAGES * PG) == 0);
    // Every word a writer wrote is there; every other word of the two areas,
    // committed alongside or never touched, is zero.
    size_t written = 1, bad = 0;
    for (size_t pg = 0; pg < RES_PAGES + ORD_PAGES; pg++) {
        uint64_t *words = (uint64_t *)(pg < RES_PAGES ? res_area + pg * PG : ord_area + (pg - RES_PAGES) * PG);
        int any = 0;
        for (int w = 0; w < WRITERS; w++) {
            uint64_t want = 0;
            size_t k = writer_index(w, pg);
            if (k != SIZE_MAX && k < atomic_load(&progress[w])) want = ((uint64_t)k << 8) | (uint64_t)(w + 1);
            if (words[w] != want) bad++;
            any |= want != 0;
        }
        for (size_t i = WRITERS; i < PG / 8; i++)
            if (words[i] != 0 && !(pg == RES_PAGES - 1 && i == PG / 8 - 1)) bad++;
        written += any;
    }
    if (bad) FAIL("%zu words differ from what the writers wrote", bad);
    // The C library may keep a page or two it allocated while the threads
    // ran, so compare around the munmap of the two areas.
    long with = anon();
    CHECK(munmap(res_area, RES_PAGES * PG) == 0 && munmap(ord_area, ORD_PAGES * PG) == 0);
    if (!native && with - anon() != (long)written)
        FAIL("munmap released %ld charged pages, want the %zu written", with - anon(), written);
    // What the C library kept while the threads ran (released at exit).
    long residual = native ? 0 : anon() - b;
    if (residual < 0 || residual > 2) FAIL("%ld pages charged outside the test areas", residual);
    printf("anon-commit-stress %s written=%zu progress=%lu/%lu/%lu/%lu/%lu/%lu races=%lu faults=%lu disturb=%lu forks=%lu failures=%d\n",
        failures ? "FAIL" : "ok", written,
        atomic_load(&progress[0]), atomic_load(&progress[1]), atomic_load(&progress[2]),
        atomic_load(&progress[3]), atomic_load(&progress[4]), atomic_load(&progress[5]),
        atomic_load(&race_writes), atomic_load(&race_faults), atomic_load(&disturb_ops),
        atomic_load(&forks), failures);
    return failures ? 1 : 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, outbuf, _IOLBF, sizeof(outbuf));
    native = getenv("ANON_COMMIT_NATIVE") != NULL;
    pretouch();
    const char *mode = argc > 1 ? argv[1] : "accounting";
    if (!strcmp(mode, "noop")) return 0;
    if (!strcmp(mode, "accounting")) return accounting(argv[0]);
    if (!strcmp(mode, "reserve")) return reserve();
    if (!strcmp(mode, "beyond-cap")) return beyond_cap();
    if (!strcmp(mode, "stress")) {
        // In a child, so that the parent can check that no race left the
        // counter off: exit releases exactly what is charged.
        long b = anon();
        pid_t pid = fork();
        if (pid == 0) _exit(stress(argc > 2 ? atoi(argv[2]) : 8));
        int status;
        CHECK(waitpid(pid, &status, 0) == pid);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        expect(b, 0, "counter after the stress process exited");
        if (failures) printf("anon-commit-stress FAIL failures=%d\n", failures);
        return failures ? 1 : 0;
    }
    fprintf(stderr, "unknown mode %s\n", mode);
    return 2;
}
