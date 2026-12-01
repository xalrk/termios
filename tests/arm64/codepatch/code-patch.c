// Guest code that changes code it runs: the interpreter must drop translated
// blocks whenever the bytes under them change, also while other threads are
// executing them, and never drop the wrong ones.
//
//   concurrent  one thread patches the immediate of `movz w0, #N; ret` and
//               flushes it; two threads call the code through a function
//               pointer and must see every new value. The page holds two
//               such functions patched in turn, so the page often has no
//               blocks left at the moment of a patch.
//   boundary    a function that starts on one page and ends on the next,
//               patched with one unaligned store across the page boundary.
//   neighbour   pages 1024 pages apart: patching one keeps the other intact.
//   remap       code replaced by munmap and mmap(MAP_FIXED) of new code from
//               a file, called with no flush (the kernel's job on Linux).
//
// Prints code-patch-ok on success.
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096
#define MOVZ_W0(imm) (0x52800000u | ((uint32_t) (imm) << 5))
#define MOVZ_W1(imm) (0x52800001u | ((uint32_t) (imm) << 5))
#define ADD_W0_W0_W1 0x0b010000u
#define RET 0xd65f03c0u
#define NOP 0xd503201fu

typedef int (*fn_t)(void);

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void *map_code(size_t len) {
    void *p = mmap(NULL, len, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        perror("mmap");
        exit(2);
    }
    return p;
}

static void put(uint32_t *at, uint32_t insn) {
    __atomic_store_n(at, insn, __ATOMIC_RELEASE);
    __builtin___clear_cache((char *) at, (char *) (at + 1));
}

// --- concurrent
#define EXECUTORS 2
static uint32_t *sites[2];
static _Atomic int seen[EXECUTORS][2];
static _Atomic int stop;

static void *executor(void *arg) {
    int me = (int) (intptr_t) arg;
    fn_t f0 = (fn_t) (void *) sites[0], f1 = (fn_t) (void *) sites[1];
    while (!atomic_load(&stop)) {
        atomic_store(&seen[me][0], ((fn_t volatile) f0)());
        atomic_store(&seen[me][1], ((fn_t volatile) f1)());
    }
    return NULL;
}

static void concurrent(int iterations) {
    uint32_t *page = map_code(PAGE);
    // Two functions on one page, the second 256 bytes into it.
    sites[0] = page;
    sites[1] = page + 64;
    for (int s = 0; s < 2; s++) {
        sites[s][0] = MOVZ_W0(1);
        sites[s][1] = RET;
        __builtin___clear_cache((char *) sites[s], (char *) (sites[s] + 2));
    }
    pthread_t t[EXECUTORS];
    for (int i = 0; i < EXECUTORS; i++)
        pthread_create(&t[i], NULL, executor, (void *) (intptr_t) i);
    int stale = 0;
    double worst = 0;
    for (int i = 0; i < iterations && !stale; i++) {
        int s = i & 1;
        int value = 2 + (i % 60000);
        put(&sites[s][0], MOVZ_W0(value));
        double start = now();
        for (;;) {
            int all = 1;
            for (int e = 0; e < EXECUTORS; e++)
                all &= atomic_load(&seen[e][s]) == value;
            if (all)
                break;
            if (now() - start > 5.0) {
                fprintf(stderr, "iteration %d: site %d still runs the old code after 5 s\n", i, s);
                stale = 1;
                break;
            }
            sched_yield();
        }
        if (now() - start > worst)
            worst = now() - start;
    }
    atomic_store(&stop, 1);
    for (int i = 0; i < EXECUTORS; i++)
        pthread_join(t[i], NULL);
    printf("  (concurrent: %d patches, slowest seen after %.3f s)\n", iterations, worst);
    check(!stale, "concurrent patches are seen by every executing thread");
}

// --- boundary
static void boundary(void) {
    char *two = map_code(2 * PAGE);
    uint32_t *f = (uint32_t *) (two + PAGE - 4);
    f[0] = MOVZ_W0(100);        // last word of the first page
    f[1] = MOVZ_W1(20);         // first words of the second page
    f[2] = ADD_W0_W0_W1;
    f[3] = RET;
    __builtin___clear_cache((char *) f, (char *) (f + 4));
    int before = ((fn_t) (void *) f)();
    // One unaligned 8-byte store across the boundary changes both pages.
    uint64_t both = (uint64_t) MOVZ_W0(300) | (uint64_t) MOVZ_W1(40) << 32;
    char *at = (char *) f;
    memcpy(at, &both, 8);
    __builtin___clear_cache(at, at + 8);
    int after = ((fn_t) (void *) f)();
    check(before == 120 && after == 340, "a block across a page boundary, patched with one store");
    // Patch only the second page and flush only that word.
    put(&f[1], MOVZ_W1(5));
    after = ((fn_t) (void *) f)();
    check(after == 305, "a block across a page boundary, patched on its second page only");
    munmap(two, 2 * PAGE);
}

// --- neighbour
static void neighbour(void) {
    char *area = map_code(1025 * PAGE);
    uint32_t *a = (uint32_t *) area, *b = (uint32_t *) (area + 1024 * PAGE);
    a[0] = MOVZ_W0(7); a[1] = RET;
    b[0] = MOVZ_W0(9); b[1] = RET;
    __builtin___clear_cache((char *) a, (char *) (a + 2));
    __builtin___clear_cache((char *) b, (char *) (b + 2));
    int ra = ((fn_t) (void *) a)(), rb = ((fn_t) (void *) b)();
    put(&a[0], MOVZ_W0(70));
    int ra2 = ((fn_t) (void *) a)(), rb2 = ((fn_t) (void *) b)();
    check(ra == 7 && rb == 9 && ra2 == 70 && rb2 == 9, "patching a page leaves a page 1024 pages away intact");
    munmap(area, 1025 * PAGE);
}

// --- remap
static void remap(void) {
    char path[] = "/tmp/code-patch-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) {
        perror("mkstemp");
        exit(2);
    }
    unlink(path);
    uint32_t code[PAGE / 4];
    for (size_t i = 0; i < PAGE / 4; i++)
        code[i] = NOP;
    code[0] = MOVZ_W0(55);
    code[1] = RET;
    if (write(fd, code, sizeof(code)) != (ssize_t) sizeof(code)) {
        perror("write");
        exit(2);
    }
    uint32_t *p = map_code(PAGE);
    p[0] = MOVZ_W0(44);
    p[1] = RET;
    __builtin___clear_cache((char *) p, (char *) (p + 2));
    int before = ((fn_t) (void *) p)();
    munmap(p, PAGE);
    void *q = mmap(p, PAGE, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, fd, 0);
    int after = q == (void *) p ? ((fn_t) (void *) p)() : -1;
    check(before == 44 && after == 55, "code mapped from a file over executed code at the same address");
    // MAP_FIXED straight over the mapping, without munmap first.
    p = map_code(PAGE);
    p[0] = MOVZ_W0(66);
    p[1] = RET;
    __builtin___clear_cache((char *) p, (char *) (p + 2));
    before = ((fn_t) (void *) p)();
    q = mmap(p, PAGE, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, fd, 0);
    after = q == (void *) p ? ((fn_t) (void *) p)() : -1;
    check(before == 66 && after == 55, "code mapped with MAP_FIXED over executed code");
    close(fd);
}

int main(int argc, char **argv) {
    int iterations = argc > 1 ? atoi(argv[1]) : 20000;
    setvbuf(stdout, NULL, _IONBF, 0);
    concurrent(iterations);
    boundary();
    neighbour();
    remap();
    if (failures) {
        printf("code-patch: %d failure(s)\n", failures);
        return 1;
    }
    printf("code-patch-ok\n");
    return 0;
}
