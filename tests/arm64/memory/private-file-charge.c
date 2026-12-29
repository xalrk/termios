// Pages of private file mappings cost host memory once written (the host
// copies them). They are charged against the anonymous page cap on their
// first write, like private anonymous pages, and given back when unmapped.
// Each case reads the counter back from /proc/meminfo (MemTotal - MemFree is the cap minus the
// counter) and checks the exact change.
//
// Usage: private-file-charge accounting DIR   per-case counter checks
//        private-file-charge beyond-cap DIR   write a sparse file mapped
//                                             private past the cap: SIGBUS
// DIR is a directory on a file system backed by host files (fakefs).
// With PRIVATE_FILE_NATIVE=1 the counter checks are skipped, so the same
// binary checks contents against Linux.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG 4096UL
#define CAP_PAGES 1048576L // ANON_MMAP_LIMIT_PAGES

static int native, failures;
static char outbuf[1 << 14];
static char path[4096];

#define FAIL(...) do { \
        printf("private-file-fail %s:%d: ", __func__, __LINE__); \
        printf(__VA_ARGS__); printf("\n"); failures++; } while (0)
#define CHECK(cond) do { if (!(cond)) FAIL("%s", #cond); } while (0)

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

// Write every page a case could reach besides its own (stack, .data, .bss),
// so that only the case's pages move the counter.
extern char __data_start[], _end[];
static void __attribute__((noinline)) pretouch_stack(void) {
    volatile char area[256 << 10];
    for (size_t i = sizeof(area); i > 0; i -= PG) area[i - 1] = 0;
}
static void pretouch(void) {
    pretouch_stack();
    for (volatile char *p = __data_start; p < _end; p += PG) *p = *p;
    anon();
}

// A file of `size` bytes holding 0x5a everywhere that was written (only the
// first page; the rest is a hole).
static int make_file(const char *name, off_t size) {
    snprintf(path, sizeof(path), "%s", name);
    unlink(path);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { FAIL("open %s: errno %d", path, errno); return -1; }
    char page[PG];
    memset(page, 0x5a, sizeof(page));
    size_t first = size < (off_t) PG ? (size_t) size : PG;
    if (write(fd, page, first) != (ssize_t) first) FAIL("write: errno %d", errno);
    if (ftruncate(fd, size) != 0) FAIL("ftruncate: errno %d", errno);
    return fd;
}

static char *map_file(int fd, size_t len, int prot, int flags) {
    char *p = mmap(NULL, len, prot, flags, fd, 0);
    if (p == MAP_FAILED) { FAIL("mmap %zu: errno %d", len, errno); return NULL; }
    return p;
}

static void case_private(const char *dir) {
    char name[4096];
    snprintf(name, sizeof(name), "%s/private", dir);
    int fd = make_file(name, 64 * PG);
    if (fd < 0) return;
    long b = anon();
    char *p = map_file(fd, 64 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    if (!p) return;
    expect(b, 0, "private file mapping of 64 pages");
    long sum = 0;
    for (int i = 0; i < 64; i++) sum += ((volatile char *) p)[i * PG];
    CHECK(sum == 0x5a);
    expect(b, 0, "reads of every page");
    for (int i = 0; i < 10; i++) p[i * 3 * PG] = 1;
    expect(b, 10, "first writes to 10 pages");
    for (int i = 0; i < 10; i++) p[i * 3 * PG + 5] = 2;
    expect(b, 10, "second writes");
    // The file is unchanged.
    char c = 0;
    CHECK(pread(fd, &c, 1, 0) == 1 && c == 0x5a);
    // A system call writing into the mapping charges too.
    CHECK(pread(fd, p + 40 * PG, 1, 0) == 1);
    expect(b, 11, "a read(2) into an unwritten page");
    CHECK(munmap(p, 15 * PG) == 0); // pages 0..14 hold 5 written ones
    expect(b, 6, "munmap of a partly written part");
    CHECK(munmap(p + 15 * PG, 49 * PG) == 0);
    expect(b, 0, "munmap of the rest");
    close(fd);
    unlink(name);
}

static void case_protect(const char *dir) {
    char name[4096];
    snprintf(name, sizeof(name), "%s/protect", dir);
    int fd = make_file(name, 16 * PG);
    if (fd < 0) return;
    long b = anon();
    char *p = map_file(fd, 16 * PG, PROT_READ, MAP_PRIVATE);
    if (!p) return;
    CHECK(mprotect(p, 16 * PG, PROT_READ | PROT_WRITE) == 0);
    expect(b, 0, "mprotect to read-write");
    for (int i = 0; i < 4; i++) p[i * PG] = 3;
    expect(b, 4, "4 writes after mprotect");
    CHECK(mprotect(p, 16 * PG, PROT_READ) == 0);
    expect(b, 4, "mprotect back to read-only keeps the written pages");
    CHECK(p[0] == 3 && p[PG] == 3);
    CHECK(munmap(p, 16 * PG) == 0);
    expect(b, 0, "munmap");
    close(fd);
    unlink(name);
}

static sigjmp_buf bus_env;
static volatile int bus_code;
static void *volatile bus_addr;
static volatile size_t touched;
static void on_bus(int sig, siginfo_t *info, void *uc) {
    (void) sig; (void) uc;
    bus_addr = info->si_addr;
    bus_code = info->si_code;
    siglongjmp(bus_env, 1);
}
static void catch_bus(void) {
    struct sigaction sa = {0};
    sa.sa_sigaction = on_bus;
    sa.sa_flags = SA_SIGINFO;
    CHECK(sigaction(SIGBUS, &sa, NULL) == 0);
}

// A 1-byte file mapped 64 pages long: the pages past its end cannot be
// written (those behind the file's last host page, of up to 16 KB).
static void case_past_end(const char *dir) {
    char name[4096];
    snprintf(name, sizeof(name), "%s/short", dir);
    int fd = make_file(name, 1);
    if (fd < 0) return;
    long b = anon();
    char *p = map_file(fd, 64 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    if (!p) return;
    expect(b, 0, "mapping past the end of a 1-byte file");
    CHECK(p[0] == 0x5a && p[1] == 0);
    p[0] = 1;
    expect(b, 1, "a write inside");
    catch_bus();
    for (volatile int i = 10; i < 20; i++) {
        bus_code = 0;
        if (sigsetjmp(bus_env, 1) == 0)
            p[i * PG] = 1;
        CHECK(bus_code == BUS_ADRERR && bus_addr == p + i * PG);
    }
    signal(SIGBUS, SIG_DFL);
    CHECK(munmap(p, 64 * PG) == 0);
    expect(b, 0, "munmap");
    close(fd);
    unlink(name);
}

static void case_shared(const char *dir) {
    char name[4096];
    snprintf(name, sizeof(name), "%s/shared", dir);
    int fd = make_file(name, 16 * PG);
    if (fd < 0) return;
    long b = anon();
    char *p = map_file(fd, 16 * PG, PROT_READ | PROT_WRITE, MAP_SHARED);
    if (!p) return;
    for (int i = 0; i < 16; i++) p[i * PG] = 7;
    expect(b, 0, "writes through a shared file mapping go to the file");
    CHECK(munmap(p, 16 * PG) == 0);
    char c = 0;
    CHECK(pread(fd, &c, 1, 5 * PG) == 1 && c == 7);
    expect(b, 0, "munmap");
    close(fd);
    unlink(name);
}

static void case_fork(const char *dir) {
    char name[4096];
    snprintf(name, sizeof(name), "%s/fork", dir);
    int fd = make_file(name, 32 * PG);
    if (fd < 0) return;
    long b = anon();
    char *p = map_file(fd, 32 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    if (!p) return;
    for (int i = 0; i < 8; i++) p[i * PG] = 9;
    expect(b, 8, "8 written pages before fork");
    pid_t pid = fork();
    if (pid == 0) {
        long c = anon();
        // A copy of a written page replaces the inherited charge.
        for (int i = 0; i < 3; i++) p[i * PG] = 10;
        expect(c, 0, "child writes to inherited written pages");
        p[20 * PG] = 10;
        p[21 * PG] = 10;
        expect(c, 2, "child writes to two unwritten pages");
        CHECK(p[3 * PG] == 9 && p[25 * PG] == 0);
        _exit(failures ? 1 : 0);
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        FAIL("child: status %#x", status);
    expect(b, 8, "after the child exited");
    CHECK(p[0] == 9 && p[20 * PG] == 0);
    // Writes after fork copy the page shared with the (gone) child's view.
    p[30 * PG] = 1;
    expect(b, 9, "parent write after fork");
    CHECK(munmap(p, 32 * PG) == 0);
    expect(b, 0, "munmap");
    close(fd);
    unlink(name);
}

static void case_mremap(const char *dir) {
    char name[4096];
    snprintf(name, sizeof(name), "%s/mremap", dir);
    int fd = make_file(name, 16 * PG);
    if (fd < 0) return;
    long b = anon();
    char *p = map_file(fd, 16 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    if (!p) return;
    for (int i = 0; i < 16; i++) p[i * PG] = 4;
    expect(b, 16, "16 writes");
    char *q = mremap(p, 16 * PG, 4 * PG, 0);
    CHECK(q == p);
    expect(b, 4, "mremap down to 4 pages");
    CHECK(munmap(p, 4 * PG) == 0);
    expect(b, 0, "munmap");
    close(fd);
    unlink(name);
}

static int accounting(const char *dir) {
    long start = anon();
    case_private(dir);
    case_protect(dir);
    case_past_end(dir);
    case_shared(dir);
    case_fork(dir);
    case_mremap(dir);
    expect(start, 0, "counter after every case");
    if (failures) {
        printf("private-file-accounting FAIL failures=%d\n", failures);
        return 1;
    }
    printf("private-file-accounting ok\n");
    return 0;
}

// A sparse file larger than the cap, mapped private and written page by
// page: the writes past the cap fault with SIGBUS instead of filling host
// memory.
static int beyond_cap(const char *dir) {
    if (native) { printf("private-file-beyond-cap skipped natively\n"); return 0; }
    const size_t len = (size_t) (CAP_PAGES + CAP_PAGES / 16) * PG;
    char name[4096];
    snprintf(name, sizeof(name), "%s/big", dir);
    int fd = make_file(name, (off_t) len);
    if (fd < 0) return 1;
    catch_bus();
    long b = anon();
    // More than the low mapping window holds: placed high by a hint.
    char *p = mmap((void *) (1UL << 40), len, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED) {
        FAIL("mmap %zu: errno %d", len, errno);
        p = NULL;
    }
    if (p != NULL) {
        if (sigsetjmp(bus_env, 1) == 0) {
            for (size_t off = 0; off < len; off += PG) {
                p[off] = 1;
                touched++;
            }
            FAIL("wrote %zu pages of a private file mapping without SIGBUS", touched);
        } else {
            printf("private-file SIGBUS code=%d after %zu pages (counter was %ld)\n", bus_code, touched, b);
            CHECK(bus_code == BUS_ADRERR);
            CHECK(bus_addr == p + touched * PG);
            if ((long) touched != CAP_PAGES - b)
                FAIL("refused after %zu pages, want %ld", touched, CAP_PAGES - b);
        }
        CHECK(munmap(p, len) == 0);
    }
    expect(b, 0, "munmap after SIGBUS");
    close(fd);
    unlink(name);
    if (failures) {
        printf("private-file-beyond-cap FAIL failures=%d\n", failures);
        return 1;
    }
    printf("private-file-beyond-cap ok\n");
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, outbuf, _IOLBF, sizeof(outbuf));
    native = getenv("PRIVATE_FILE_NATIVE") != NULL;
    pretouch();
    if (argc != 3) {
        fprintf(stderr, "usage: private-file-charge accounting|beyond-cap DIR\n");
        return 2;
    }
    if (!strcmp(argv[1], "accounting")) return accounting(argv[2]);
    if (!strcmp(argv[1], "beyond-cap")) return beyond_cap(argv[2]);
    fprintf(stderr, "unknown mode %s\n", argv[1]);
    return 2;
}
