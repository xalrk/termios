// Guest code that changes code it runs: the interpreter must drop translated
// blocks whenever the bytes under them change, also while other threads are
// executing them, and never drop the wrong ones.
//
//   concurrent  a patcher rewrites the immediate of `movz w0, #N; ret` at two
//               sites on one page and flushes; it must see each patch itself at
//               once, and EXECUTORS threads calling the code through function
//               pointers must see it soon. A second patcher rewrites a third
//               site on the same page in a loop and checks its own patches, so
//               invalidations of that page often overlap.
//   boundary    a function that starts on one page and ends on the next,
//               patched with one unaligned store across the page boundary.
//   neighbour   two pages whose page numbers share the interpreter's page hash
//               bucket and filter slot: patching one must update it and leave
//               the other's code as it is.
//   known empty a data page sharing both filter slots with code elsewhere,
//               found empty under the lock, then given code that is patched.
//   remap       code replaced by munmap and mmap(MAP_FIXED) of new code from
//               a file, called with no flush (the kernel's job on Linux).
//   read        code read() from a file into an executed page, then flushed.
//   alias       one memfd mapped twice: written through the writable mapping,
//               flushed and executed through the executable one.
//   tagged      a patch stored through a pointer with a top-byte tag, flushed
//               through the untagged address (skipped if tagged stores fault).
//   after read  in gadget builds, an unflushed patch written through a TLB
//               entry that a read made is seen (the native backend only
//               reports it).
//   unflushed   a patch with no cache flush at all. The architecture requires
//               the flush (CTR_EL0.DIC is 0), so either result is allowed; the
//               interpreter only guarantees that a flushed patch is seen. The
//               result is printed, not checked.
//
// Usage: code-patch [ITERATIONS [EXECUTORS]] [--native] [--host]. Prints
// code-patch-ok on success.
#define _GNU_SOURCE
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/syscall.h>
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

// --native: the runtime was built with the native backend, whose stores do
// not track written pages, so cases that rely on that only report.
static int native_backend;
// --host: running natively as the oracle, where an unflushed patch may or
// may not be seen (CTR_EL0.DIC is 0 on the runners).
static int on_host;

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
#define MAX_EXECUTORS 8
static int executors = 2;
static uint32_t *sites[3];
static _Atomic int seen[MAX_EXECUTORS][2];
static _Atomic int stop;
static _Atomic int own_stale;

static int call(uint32_t *code) {
    return ((fn_t volatile) (fn_t) (void *) code)();
}

static void *executor(void *arg) {
    int me = (int) (intptr_t) arg;
    while (!atomic_load(&stop)) {
        atomic_store(&seen[me][0], call(sites[0]));
        atomic_store(&seen[me][1], call(sites[1]));
        call(sites[2]);
    }
    return NULL;
}

// Patches the third site on the same page in a loop; each patch must be
// visible to this thread as soon as its flush returns.
static void *second_patcher(void *arg) {
    (void) arg;
    for (int i = 0; !atomic_load(&stop); i++) {
        int value = 1 + (i % 60000);
        __atomic_store_n(&sites[2][0], MOVZ_W0(value), __ATOMIC_RELEASE);
        __builtin___clear_cache((char *) sites[2], (char *) (sites[2] + 1));
        if (call(sites[2]) != value) {
            atomic_store(&own_stale, 1);
            break;
        }
    }
    return NULL;
}

static void concurrent(int iterations) {
    uint32_t *page = map_code(PAGE);
    // Three functions on one page, 256 bytes apart.
    for (int s = 0; s < 3; s++) {
        sites[s] = page + 64 * s;
        sites[s][0] = MOVZ_W0(1);
        sites[s][1] = RET;
        __builtin___clear_cache((char *) sites[s], (char *) (sites[s] + 2));
    }
    pthread_t t[MAX_EXECUTORS], p2;
    for (int i = 0; i < executors; i++)
        pthread_create(&t[i], NULL, executor, (void *) (intptr_t) i);
    pthread_create(&p2, NULL, second_patcher, NULL);
    int stale = 0, own = 0;
    double worst = 0;
    for (int i = 0; i < iterations && !stale && !own; i++) {
        int s = i & 1;
        int value = 2 + (i % 60000);
        put(&sites[s][0], MOVZ_W0(value));
        if (call(sites[s]) != value) {
            fprintf(stderr, "iteration %d: the patching thread ran the old code at site %d\n", i, s);
            own = 1;
            break;
        }
        double start = now();
        for (;;) {
            int all = 1;
            for (int e = 0; e < executors; e++)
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
    for (int i = 0; i < executors; i++)
        pthread_join(t[i], NULL);
    pthread_join(p2, NULL);
    printf("  (concurrent: %d patches, %d executors, slowest seen after %.3f s)\n", iterations, executors, worst);
    check(!own && !atomic_load(&own_stale), "a patching thread sees its own flushed patch at once");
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
// The interpreter's page filter slot (asbestos/asbestos.h FIBER_PAGE_FILTER);
// the page hash bucket is a prefix of the same product, so pages with equal
// slots also share a bucket at every table size.
static uint32_t filter_slot(uintptr_t addr) {
    uint64_t page = (addr >> 12) & ((1ull << 36) - 1);
    return (uint32_t) ((page * 0x9e3779b97f4a7c15ull) >> (64 - 15));
}

static void neighbour(void) {
    // Consecutive pages never share a slot (the hash spreads them evenly), so
    // look for a page number with the same slot further away and ask for a
    // mapping there.
    uint32_t *a = map_code(PAGE), *b = NULL;
    uintptr_t pa = (uintptr_t) a >> 12;
    int tries = 0;
    for (uintptr_t k = 1; k < ((uintptr_t) 1 << 24) && b == NULL && tries < 64; k++) {
        uintptr_t q = pa + k;
        if (filter_slot(q << 12) != filter_slot((uintptr_t) a))
            continue;
        tries++;
        void *got = mmap((void *) (q << 12), PAGE, PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (got == (void *) (q << 12))
            b = got;
        else if (got != MAP_FAILED)
            munmap(got, PAGE);
    }
    if (b == NULL) {
        printf("  SKIP  no mapping was placed at a page that shares the hash bucket\n");
        munmap(a, PAGE);
        return;
    }
    a[0] = MOVZ_W0(7); a[1] = RET;
    b[0] = MOVZ_W0(9); b[1] = RET;
    __builtin___clear_cache((char *) a, (char *) (a + 2));
    __builtin___clear_cache((char *) b, (char *) (b + 2));
    int ra = call(a), rb = call(b);
    // Patch each in turn: the page that was not patched keeps its code and
    // the patched one runs the new code, although both share a bucket.
    put(&a[0], MOVZ_W0(70));
    int ra2 = call(a), rb2 = call(b);
    put(&b[0], MOVZ_W0(90));
    int ra3 = call(a), rb3 = call(b);
    check(ra == 7 && rb == 9 && ra2 == 70 && rb2 == 9 && ra3 == 70 && rb3 == 90,
          "patching one of two pages that share a hash bucket");
    munmap(a, PAGE);
    munmap(b, PAGE);
}

// --- known empty
// The second filter slot (FIBER_PAGE_FILTER2 without its table offset).
static uint32_t filter_slot2(uintptr_t addr) {
    uint64_t page = (addr >> 12) & ((1ull << 36) - 1);
    return (uint32_t) ((page * 0xc2b2ae3d27d4eb4full) >> (64 - 15));
}

// A page near `near` whose slot (by `slot`) equals want, mapped RWX, or NULL.
static uint32_t *map_same_slot(uintptr_t near, uint32_t (*slot)(uintptr_t), uint32_t want) {
    int tries = 0;
    for (uintptr_t k = 1; k < ((uintptr_t) 1 << 24) && tries < 64; k++) {
        uintptr_t q = (near >> 12) + k;
        if (slot(q << 12) != want)
            continue;
        tries++;
        void *got = mmap((void *) (q << 12), PAGE, PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (got == (void *) (q << 12))
            return got;
        if (got != MAP_FAILED)
            munmap(got, PAGE);
    }
    return NULL;
}

// A data page whose two filter slots are both taken by code on other pages
// takes the locked path when written; finding no block there, the thread
// remembers the page as empty. Code then placed on that page, run and
// patched must still be seen: the memory must notice the new block.
static void known_empty(void) {
    uint32_t *p = map_code(PAGE);
    uint32_t *q1 = map_same_slot((uintptr_t) p, filter_slot, filter_slot((uintptr_t) p));
    uint32_t *q2 = map_same_slot((uintptr_t) p, filter_slot2, filter_slot2((uintptr_t) p));
    if (q1 == NULL || q2 == NULL) {
        printf("  SKIP  no mappings were placed at pages that share the filter slots\n");
        munmap(p, PAGE);
        return;
    }
    q1[0] = MOVZ_W0(1); q1[1] = RET;
    q2[0] = MOVZ_W0(2); q2[1] = RET;
    __builtin___clear_cache((char *) q1, (char *) (q1 + 2));
    __builtin___clear_cache((char *) q2, (char *) (q2 + 2));
    int ok = call(q1) == 1 && call(q2) == 2;
    // Data on p, then a system call: the dispatcher handles the written page
    // before the call and finds it empty.
    ((volatile uint32_t *) p)[512] = 1;
    syscall(SYS_getpid);
    p[0] = MOVZ_W0(3); p[1] = RET;
    __builtin___clear_cache((char *) p, (char *) (p + 2));
    ok = ok && call(p) == 3;
    put(&p[0], MOVZ_W0(4));
    ok = ok && call(p) == 4;
    check(ok, "a page remembered as empty, then given code and patched");
    munmap(p, PAGE);
    munmap(q1, PAGE);
    munmap(q2, PAGE);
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

// --- read
static void read_into(void) {
    char path[] = "/tmp/code-patch-read-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) {
        perror("mkstemp");
        exit(2);
    }
    unlink(path);
    uint32_t code[2] = { MOVZ_W0(77), RET };
    if (write(fd, code, sizeof(code)) != (ssize_t) sizeof(code)) {
        perror("write");
        exit(2);
    }
    uint32_t *p = map_code(PAGE);
    p[0] = MOVZ_W0(33);
    p[1] = RET;
    __builtin___clear_cache((char *) p, (char *) (p + 2));
    int before = call(p);
    ssize_t got = pread(fd, p, sizeof(code), 0);
    __builtin___clear_cache((char *) p, (char *) (p + 2));
    int after = call(p);
    check(got == (ssize_t) sizeof(code) && before == 33 && after == 77, "code read() into an executed page");
    munmap(p, PAGE);
    close(fd);
}

// --- alias
static void alias(void) {
    int fd = (int) syscall(SYS_memfd_create, "code-patch", 0);
    if (fd < 0 || ftruncate(fd, PAGE) != 0) {
        printf("  SKIP  memfd_create is not available\n");
        if (fd >= 0)
            close(fd);
        return;
    }
    uint32_t *w = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    uint32_t *x = mmap(NULL, PAGE, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
    if (w == MAP_FAILED || x == MAP_FAILED) {
        check(0, "map one memfd writable and executable");
        close(fd);
        return;
    }
    w[0] = MOVZ_W0(11);
    w[1] = RET;
    __builtin___clear_cache((char *) x, (char *) (x + 2));
    int first = call(x);
    __atomic_store_n(&w[0], MOVZ_W0(12), __ATOMIC_RELEASE);
    __builtin___clear_cache((char *) x, (char *) (x + 2));
    int second = call(x);
    check(first == 11 && second == 12, "code written through one mapping and run through another");
    munmap(w, PAGE);
    munmap(x, PAGE);
    close(fd);
}

// --- tagged
static sigjmp_buf tag_jump;
static void tag_fault(int sig) {
    (void) sig;
    siglongjmp(tag_jump, 1);
}

static void tagged(void) {
    uint32_t *p = map_code(PAGE);
    p[0] = MOVZ_W0(21);
    p[1] = RET;
    __builtin___clear_cache((char *) p, (char *) (p + 2));
    int before = call(p);
    volatile uint32_t *tp = (uint32_t *) ((uintptr_t) p | (0x5aull << 56));
    struct sigaction sa = {0}, old_segv, old_bus;
    sa.sa_handler = tag_fault;
    sigaction(SIGSEGV, &sa, &old_segv);
    sigaction(SIGBUS, &sa, &old_bus);
    int faulted = 1;
    if (sigsetjmp(tag_jump, 1) == 0) {
        tp[0] = MOVZ_W0(22);
        faulted = 0;
    }
    sigaction(SIGSEGV, &old_segv, NULL);
    sigaction(SIGBUS, &old_bus, NULL);
    if (faulted) {
        printf("  SKIP  stores through tagged pointers fault here\n");
        munmap(p, PAGE);
        return;
    }
    __builtin___clear_cache((char *) p, (char *) (p + 2));
    int after = call(p);
    check(before == 21 && after == 22, "a patch stored through a tagged pointer");
    munmap(p, PAGE);
}

// --- after a read
// The interpreter drops a page's translations after a block that wrote to it.
// Here another thread writes the code, so this thread's first access to the
// page is the translator's fetch, a read that enters the page in its TLB
// (writable too, since the page is). The patch then goes through that entry
// without a flush. Gadget builds must still see the new code; the native
// backend does not track such writes (reported).
#define AFTER_READ_PAGES 64
static uint32_t *after_read_code;

static void *after_read_writer(void *arg) {
    (void) arg;
    after_read_code = map_code(AFTER_READ_PAGES * PAGE);
    for (int i = 0; i < AFTER_READ_PAGES; i++) {
        uint32_t *p = after_read_code + i * (PAGE / 4);
        p[0] = MOVZ_W0(41);
        p[1] = RET;
    }
    __builtin___clear_cache((char *) after_read_code, (char *) after_read_code + AFTER_READ_PAGES * PAGE);
    return NULL;
}

static void write_after_read(void) {
    pthread_t t;
    pthread_create(&t, NULL, after_read_writer, NULL);
    pthread_join(t, NULL);
    int stale = 0, first_wrong = 0;
    for (int i = 0; i < AFTER_READ_PAGES; i++) {
        uint32_t *p = after_read_code + i * (PAGE / 4);
        if (call(p) != 41)
            first_wrong++;
        ((volatile uint32_t *) p)[0] = MOVZ_W0(42 + i);
        if (call(p) != 42 + i)
            stale++;
    }
    if (native_backend || on_host)
        printf("  INFO  a write through a TLB entry made by a read, not flushed: %d of %d stale "
               "(not required %s)\n", stale, AFTER_READ_PAGES, on_host ? "natively" : "of the native backend");
    else
        check(first_wrong == 0 && stale == 0, "a write through a TLB entry made by a read, not flushed, is seen");
    munmap(after_read_code, AFTER_READ_PAGES * PAGE);
}

// --- unflushed
static void unflushed(void) {
    uint32_t *p = map_code(PAGE);
    p[0] = MOVZ_W0(31);
    p[1] = RET;
    __builtin___clear_cache((char *) p, (char *) (p + 2));
    int before = call(p);
    __atomic_store_n(&p[0], MOVZ_W0(32), __ATOMIC_RELEASE);
    int after = call(p);
    printf("  INFO  an unflushed patch %s (either is allowed)\n",
           before != 31 ? "broke the first call" : after == 32 ? "was seen" : "was not seen");
    munmap(p, PAGE);
}

int main(int argc, char **argv) {
    for (; argc > 1 && strncmp(argv[argc - 1], "--", 2) == 0; argc--) {
        if (strcmp(argv[argc - 1], "--native") == 0)
            native_backend = 1;
        else if (strcmp(argv[argc - 1], "--host") == 0)
            on_host = 1;
    }
    int iterations = argc > 1 ? atoi(argv[1]) : 20000;
    if (argc > 2)
        executors = atoi(argv[2]);
    if (executors < 1 || executors > MAX_EXECUTORS)
        executors = 2;
    setvbuf(stdout, NULL, _IONBF, 0);
    concurrent(iterations);
    boundary();
    neighbour();
    known_empty();
    remap();
    read_into();
    alias();
    tagged();
    write_after_read();
    unflushed();
    if (failures) {
        printf("code-patch: %d failure(s)\n", failures);
        return 1;
    }
    printf("code-patch-ok\n");
    return 0;
}
