// Code patching with many threads. The interpreter keeps per-thread caches of
// translated blocks (block cache, return cache, chained jumps) and frees
// retired blocks later, in batches. These cases check that no thread runs an
// old translation once it has seen that a patch is complete, on every way of
// reaching the code, and that nothing reaches a freed block.
//
// Every check is a property that must hold at once, so no case waits for a
// deadline: an executing thread first reads a sequence number (acquire) that
// the patching thread publishes after its patch and flush have returned, then
// calls the code; a result older than that sequence number is a failure.
//
//   paths    EXECUTORS threads call eight sites while the main thread
//            rewrites all of them: through a function pointer (blr), an
//            indirect jump (br), a chained direct branch from another page, a
//            return into a patched return site whose caller is on another,
//            unpatched page (return cache, callee retired), a call whose
//            caller is patched and whose return site is on another page
//            (return cache, caller retired), the instruction after a system
//            call (entered from the C dispatcher's block cache), a block that
//            starts on one page and is patched on the next, and a block built
//            by following a branch, patched at the branch's target. The
//            patching thread must see each of its patches at once.
//   fork     during `paths`, the process forks; the child must run the
//            parent's latest code, see its own patch at once and leave the
//            parent's copy unchanged.
//   remap    two pages take turns: the idle one is unmapped and mapped again
//            with new code (MAP_FIXED), then the executors switch to it, so
//            each executor's caches still hold translations of the old page.
//   mprotect the same with mprotect(RW), write, flush, mprotect(RX).
//   batch    a thread caches a function and blocks in read(); the function
//            is patched and several MiB of other translated code is unmapped,
//            which makes the interpreter free retired blocks while that
//            thread sleeps. Woken, it must run the new code (under
//            AddressSanitizer: without touching freed memory).
//   lookup   in several fresh processes, four threads each run 4096 new
//            functions twice while the block table grows; every call must
//            reach its own function.
//   memo     a page D shares both filter slots with code on other pages. A
//            patcher writes a function that starts on the page before D and
//            ends on D through read() (a kernel write) and flushes it; after
//            each patch it writes a data word on D through read() while D has
//            no block, so the interpreter remembers D as empty. Executors
//            translate and run the function meanwhile, inserting its block
//            after that memo; the next patch must still be seen by everyone.
//   reserve  one thread jumps into never-written pages of a large
//            MAP_NORESERVE mapping (zeros: an undefined instruction, so
//            SIGILL) while another thread patches and runs code; translating
//            such a page commits it, which must not wait for the other thread
//            while holding what that thread needs. A hang fails the run.
//
// Usage: code-patch-mt [ITERATIONS [EXECUTORS]] [--native] [--host]. Prints
// code-patch-mt-ok. --native and --host (native oracle run) are accepted for
// symmetry with code-patch; no case depends on them.
#define _GNU_SOURCE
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
#include <unistd.h>

#define PAGE 4096
#define MOVZ_W0(imm) (0x52800000u | ((uint32_t) (imm) << 5))
#define MOVZ_W1(imm) (0x52800001u | ((uint32_t) (imm) << 5))
#define MOV_W0_W1 0x2a0103e0u       // mov w0, w1
#define NOP 0xd503201fu
#define UDF 0x00000000u
#define RET 0xd65f03c0u
#define BR_X0 0xd61f0000u
#define STP_FP_LR 0xa9bf7bfdu       // stp x29, x30, [sp, #-16]!
#define LDP_FP_LR 0xa8c17bfdu       // ldp x29, x30, [sp], #16
#define MOV_X8_GETPID 0xd2801588u   // mov x8, #172 (getpid)
#define SVC0 0xd4000001u
#define OP_B 0x14000000u
#define OP_BL 0x94000000u
#define MAX_EXECUTORS 16
#define CHILD_VALUE 60000

typedef int (*fn_t)(void);
typedef int (*tramp_t)(void *);

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static void flush(void *at, size_t len) {
    __builtin___clear_cache((char *) at, (char *) at + len);
}

static void put(uint32_t *at, uint32_t insn) {
    __atomic_store_n(at, insn, __ATOMIC_RELEASE);
    flush(at, 4);
}

static uint32_t branch(uint32_t op, uint32_t *from, uint32_t *to) {
    return op | ((uint32_t) (to - from) & 0x3ffffff);
}

static void *map_code(void *at, size_t len) {
    void *p = mmap(at, len, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS | (at ? MAP_FIXED : 0), -1, 0);
    if (p == MAP_FAILED || (at && p != at)) {
        perror("mmap");
        exit(2);
    }
    return p;
}

static int call(void *code) {
    return ((fn_t volatile) (fn_t) code)();
}

static void isb(void) {
    __asm__ volatile("isb" ::: "memory");
}

static int executors = 6;
static _Atomic int stop;
static _Atomic int stale;
static char stale_what[200];

static void report_stale(const char *fmt, int a, int b, int c) {
    int expected = 0;
    if (atomic_compare_exchange_strong(&stale, &expected, 1))
        snprintf(stale_what, sizeof(stale_what), fmt, a, b, c);
}

// --- paths and fork
enum { P_BLR, P_BR, P_CHAIN, P_RETSITE, P_RETCALLER, P_SVC, P_SPAN, P_FOLLOW, NPATHS };
static const char *const path_name[NPATHS] = {"blr", "br", "chained b", "return site", "patched caller",
                                              "after svc", "block across pages", "followed branch"};
static uint32_t *patch_at[NPATHS];
static void *entry[NPATHS];
static void *br_target;
static _Atomic int seq;

static int native_backend;   // --native: built with the native backend
static int on_host;          // --host: running natively as the oracle

static int call_path(int p) {
    if (p == P_BR)
        return ((tramp_t volatile) (tramp_t) entry[P_BR])(br_target);
    return call(entry[p]);
}

// Four pages q, p, r, s. Patched: p (most sites), p's caller code, and s.
static void setup_paths(void) {
    uint32_t *q = map_code(NULL, 4 * PAGE), *p = q + PAGE / 4, *r = p + PAGE / 4, *s = r + PAGE / 4;
    for (uint32_t *w = q; w < q + PAGE; w++)
        *w = UDF;
    q[0] = RET;                                     // callee of both call paths
    q[16] = BR_X0;                                  // br trampoline
    q[32] = branch(OP_B, &q[32], &p[32]);           // chained branch into p
    // Caller on q, its last word a BL, so the return site is p[0].
    q[1022] = STP_FP_LR; q[1023] = branch(OP_BL, &q[1023], &q[0]);
    p[0] = MOVZ_W0(1); p[1] = LDP_FP_LR; p[2] = RET;
    p[8] = MOVZ_W0(1); p[9] = RET;                  // blr target
    p[16] = MOVZ_W0(1); p[17] = RET;                // br target
    p[32] = MOVZ_W0(1); p[33] = RET;                // chained-branch target
    p[48] = MOV_X8_GETPID; p[49] = SVC0; p[50] = MOVZ_W0(1); p[51] = RET;
    // A forward branch on the same page, which the translator follows.
    p[64] = branch(OP_B, &p[64], &p[66]); p[65] = UDF; p[66] = MOVZ_W0(1); p[67] = RET;
    // Caller on p (patched), its last word a BL, so the return site is r[0].
    p[1020] = STP_FP_LR; p[1021] = MOVZ_W1(1); p[1022] = NOP; p[1023] = branch(OP_BL, &p[1023], &q[0]);
    r[0] = MOV_W0_W1; r[1] = LDP_FP_LR; r[2] = RET;
    // A block that starts on r and ends on s, patched on s.
    r[1023] = NOP; s[0] = MOVZ_W0(1); s[1] = RET;
    flush(q, 4 * PAGE);
    patch_at[P_BLR] = &p[8];       entry[P_BLR] = &p[8];
    patch_at[P_BR] = &p[16];       entry[P_BR] = &q[16]; br_target = &p[16];
    patch_at[P_CHAIN] = &p[32];    entry[P_CHAIN] = &q[32];
    patch_at[P_RETSITE] = &p[0];   entry[P_RETSITE] = &q[1022];
    patch_at[P_RETCALLER] = &p[1021]; entry[P_RETCALLER] = &p[1020];
    patch_at[P_SVC] = &p[50];      entry[P_SVC] = &p[48];
    patch_at[P_SPAN] = &s[0];      entry[P_SPAN] = &r[1023];
    patch_at[P_FOLLOW] = &p[66];   entry[P_FOLLOW] = &p[64];
}

static void *path_executor(void *arg) {
    (void) arg;
    while (!atomic_load(&stop) && !atomic_load(&stale)) {
        int k = atomic_load_explicit(&seq, memory_order_acquire);
        isb();
        for (int p = 0; p < NPATHS; p++) {
            int r = call_path(p);
            if (r < k + 1 || r >= CHILD_VALUE) {
                report_stale("path %d returned %d after patch %d was published", p, r, k);
                return NULL;
            }
        }
    }
    return NULL;
}

static void paths_and_fork(int iterations, int forks) {
    setup_paths();
    pthread_t t[MAX_EXECUTORS];
    for (int i = 0; i < executors; i++)
        pthread_create(&t[i], NULL, path_executor, NULL);
    int own = -1, own_value = 0, fork_failed = 0, forks_done = 0, parent_changed = 0;
    int fork_every = forks ? iterations / forks : 0;
    for (int k = 1; k <= iterations && !atomic_load(&stale) && own < 0; k++) {
        int v = k + 1;
        for (int p = 0; p < NPATHS; p++)
            put(patch_at[p], p == P_RETCALLER ? MOVZ_W1(v) : MOVZ_W0(v));
        for (int p = 0; p < NPATHS; p++) {
            int r = call_path(p);
            if (r != v && own < 0) {
                own = p;
                own_value = r;
                fprintf(stderr, "patch %d: the patching thread got %d on path %s\n", k, r, path_name[p]);
            }
        }
        atomic_store_explicit(&seq, k, memory_order_release);
        if (fork_every && k % fork_every == 0) {
            pid_t pid = fork();
            if (pid == 0) {
                for (int p = 0; p < NPATHS; p++)
                    if (call_path(p) != v)
                        _exit(2);
                put(patch_at[P_BLR], MOVZ_W0(CHILD_VALUE + k % 1000));
                if (call_path(P_BLR) != CHILD_VALUE + k % 1000)
                    _exit(3);
                _exit(0);
            }
            int status = 0;
            if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                fprintf(stderr, "fork after patch %d: child status %#x\n", k, status);
                fork_failed = 1;
            }
            if (call_path(P_BLR) != v)
                parent_changed = 1;
            forks_done++;
        }
    }
    (void) own_value;
    atomic_store(&stop, 1);
    for (int i = 0; i < executors; i++)
        pthread_join(t[i], NULL);
    atomic_store(&stop, 0);
    if (atomic_load(&stale))
        fprintf(stderr, "paths: %s\n", stale_what);
    printf("  (paths: %d patches of %d sites, %d executors, %d forks)\n", iterations, NPATHS, executors, forks_done);
    check(own < 0, "paths: the patching thread sees each patch at once on every path");
    check(!atomic_load(&stale), "paths: no executor runs a site older than the last published patch");
    if (forks) {
        check(!fork_failed && forks_done > 0, "fork: the child runs the latest code and sees its own patch at once");
        check(!parent_changed, "fork: a patch in the child leaves the parent's code unchanged");
    }
    atomic_store(&stale, 0);
}

// --- remap and mprotect
static uint32_t *region[2];
static uint32_t *_Atomic current;
static _Atomic int rseq;
static _Atomic int ack[MAX_EXECUTORS];

static void *region_executor(void *arg) {
    int me = (int) (intptr_t) arg;
    while (!atomic_load(&stop) && !atomic_load(&stale)) {
        int k = atomic_load_explicit(&rseq, memory_order_acquire);
        uint32_t *f = atomic_load_explicit(&current, memory_order_acquire);
        isb();
        int r = call(f);
        if (r < k + 1) {
            report_stale("executor %d got %d after change %d was published", me, r, k);
            return NULL;
        }
        atomic_store_explicit(&ack[me], k, memory_order_release);
    }
    return NULL;
}

static void regions(int iterations, int use_mprotect) {
    region[0] = map_code(NULL, PAGE);
    region[1] = map_code(NULL, PAGE);
    for (int i = 0; i < 2; i++) {
        region[i][0] = MOVZ_W0(1);
        region[i][1] = RET;
        flush(region[i], 8);
    }
    atomic_store(&current, region[0]);
    atomic_store(&rseq, 0);
    pthread_t t[MAX_EXECUTORS];
    for (int i = 0; i < executors; i++) {
        atomic_store(&ack[i], -1);
        pthread_create(&t[i], NULL, region_executor, (void *) (intptr_t) i);
    }
    int own = 0;
    for (int k = 1; k <= iterations && !atomic_load(&stale) && !own; k++) {
        // Wait until every executor has called the page published at k - 1,
        // after which none calls the other page until it is published again.
        for (int i = 0; i < executors; i++)
            while (atomic_load_explicit(&ack[i], memory_order_acquire) < k - 1 && !atomic_load(&stale))
                sched_yield();
        uint32_t *x = region[k & 1];
        if (use_mprotect) {
            if (mprotect(x, PAGE, PROT_READ | PROT_WRITE) != 0) {
                perror("mprotect");
                exit(2);
            }
        } else {
            munmap(x, PAGE);
            map_code(x, PAGE);
        }
        x[0] = MOVZ_W0(k + 1);
        x[1] = RET;
        flush(x, 8);
        if (use_mprotect && mprotect(x, PAGE, PROT_READ | PROT_EXEC) != 0) {
            perror("mprotect");
            exit(2);
        }
        if (call(x) != k + 1) {
            fprintf(stderr, "change %d: the changing thread ran the old code\n", k);
            own = 1;
        }
        atomic_store_explicit(&current, x, memory_order_release);
        atomic_store_explicit(&rseq, k, memory_order_release);
    }
    atomic_store(&stop, 1);
    for (int i = 0; i < executors; i++)
        pthread_join(t[i], NULL);
    atomic_store(&stop, 0);
    if (atomic_load(&stale))
        fprintf(stderr, "%s: %s\n", use_mprotect ? "mprotect" : "remap", stale_what);
    check(!own && !atomic_load(&stale), use_mprotect ?
          "mprotect: code rewritten between mprotect(RW) and mprotect(RX) is run by every thread" :
          "remap: code mapped again over an executed page is run by every thread");
    atomic_store(&stale, 0);
    munmap(region[0], PAGE);
    munmap(region[1], PAGE);
}

// --- batch
// Fills pages with `movz w0, #id; ret` functions 16 bytes apart; ids start at
// first_id and stay below 65536.
#define FUNCS_PER_PAGE (PAGE / 16)
static uint32_t *function_pages(int pages, int first_id) {
    uint32_t *code = map_code(NULL, (size_t) pages * PAGE);
    for (int i = 0; i < pages * FUNCS_PER_PAGE; i++) {
        code[4 * i] = MOVZ_W0(first_id + i);
        code[4 * i + 1] = RET;
    }
    flush(code, (size_t) pages * PAGE);
    return code;
}

static int to_sleeper[2], from_sleeper[2];
static uint32_t *batch_page;

static void *sleeper(void *arg) {
    (void) arg;
    int *results = calloc(2, sizeof(int));
    for (int i = 0; i < 200; i++) {
        call(batch_page);
        call(batch_page + 64);
    }
    char c = 0;
    if (write(from_sleeper[1], &c, 1) != 1 || read(to_sleeper[0], &c, 1) != 1)
        exit(2);
    results[0] = call(batch_page);
    results[1] = call(batch_page + 64);
    return results;
}

static void batch(int rounds) {
    int ok = 1;
    for (int round = 0; round < rounds; round++) {
        if (pipe(to_sleeper) != 0 || pipe(from_sleeper) != 0)
            exit(2);
        batch_page = map_code(NULL, PAGE);
        batch_page[0] = MOVZ_W0(1); batch_page[1] = RET;
        batch_page[64] = MOV_X8_GETPID; batch_page[65] = SVC0; batch_page[66] = MOVZ_W0(1); batch_page[67] = RET;
        flush(batch_page, PAGE);
        pthread_t t;
        pthread_create(&t, NULL, sleeper, NULL);
        char c = 0;
        if (read(from_sleeper[0], &c, 1) != 1)
            exit(2);
        put(&batch_page[0], MOVZ_W0(2));
        put(&batch_page[66], MOVZ_W0(2));
        // 16384 translated functions, several MiB of blocks, then retired.
        int pages = 64;
        uint32_t *code = function_pages(pages, 1);
        for (int i = 0; i < pages * FUNCS_PER_PAGE; i++)
            if (call(code + 4 * i) != i + 1)
                ok = 0;
        munmap(code, (size_t) pages * PAGE);
        if (write(to_sleeper[1], &c, 1) != 1)
            exit(2);
        int *results;
        pthread_join(t, (void **) &results);
        if (results[0] != 2 || results[1] != 2) {
            fprintf(stderr, "batch round %d: the woken thread got %d and %d\n", round, results[0], results[1]);
            ok = 0;
        }
        free(results);
        munmap(batch_page, PAGE);
        close(to_sleeper[0]); close(to_sleeper[1]); close(from_sleeper[0]); close(from_sleeper[1]);
    }
    check(ok, "batch: a thread that slept while retired blocks were freed runs the new code");
}

// --- lookup
#define LOOKUP_THREADS 4
#define LOOKUP_PAGES 16
static uint32_t *lookup_code[LOOKUP_THREADS];
static _Atomic int lookup_go;

static void *lookup_worker(void *arg) {
    int me = (int) (intptr_t) arg;
    int n = LOOKUP_PAGES * FUNCS_PER_PAGE, bad = 0;
    while (!atomic_load(&lookup_go))
        ;
    for (int pass = 0; pass < 3; pass++) {
        // Different orders per pass and thread, so that the threads' misses
        // interleave with each other's table growth.
        for (int j = 0; j < n; j++) {
            int i = (j * 1031 + pass * 7 + me * 131) % n;
            if (call(lookup_code[me] + 4 * i) != me * n + i + 1)
                bad++;
        }
    }
    return (void *) (intptr_t) bad;
}

static int lookup_child(void) {
    int n = LOOKUP_PAGES * FUNCS_PER_PAGE;
    for (int i = 0; i < LOOKUP_THREADS; i++)
        lookup_code[i] = function_pages(LOOKUP_PAGES, i * n + 1);
    pthread_t t[LOOKUP_THREADS];
    for (int i = 0; i < LOOKUP_THREADS; i++)
        pthread_create(&t[i], NULL, lookup_worker, (void *) (intptr_t) i);
    atomic_store(&lookup_go, 1);
    int bad = 0;
    for (int i = 0; i < LOOKUP_THREADS; i++) {
        void *r;
        pthread_join(t[i], &r);
        bad += (int) (intptr_t) r;
    }
    return bad;
}

static void lookup(int processes) {
    int ok = 1;
    for (int i = 0; i < processes; i++) {
        pid_t pid = fork();
        if (pid == 0)
            _exit(lookup_child() == 0 ? 0 : 1);
        int status = 0;
        if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            fprintf(stderr, "lookup process %d: status %#x\n", i, status);
            ok = 0;
        }
    }
    check(ok, "lookup: calls reach their own function while the block table grows");
}

// --- memo
static uint32_t filter_slot1(uintptr_t addr) {
    uint64_t page = (addr >> 12) & ((1ull << 36) - 1);
    return (uint32_t) ((page * 0x9e3779b97f4a7c15ull) >> (64 - 15));
}

static uint32_t filter_slot2(uintptr_t addr) {
    uint64_t page = (addr >> 12) & ((1ull << 36) - 1);
    return (uint32_t) ((page * 0xc2b2ae3d27d4eb4full) >> (64 - 15));
}

// Maps n pages near `near` so that the last one's first filter slot (or
// second, by `slot`) equals want; returns the first page, or NULL.
static uint32_t *map_slot_run(uintptr_t near, int n, uint32_t (*slot)(uintptr_t), uint32_t want) {
    int tries = 0;
    for (uintptr_t k = 16; k < ((uintptr_t) 1 << 24) && tries < 64; k++) {
        uintptr_t last = (near >> 12) + k;
        if (slot(last << 12) != want)
            continue;
        tries++;
        void *at = (void *) ((last - (uintptr_t) (n - 1)) << 12);
        void *got = mmap(at, (size_t) n * PAGE, PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (got == at)
            return got;
        if (got != MAP_FAILED)
            munmap(got, (size_t) n * PAGE);
    }
    return NULL;
}

static uint32_t *memo_fn;          // starts on the page before D, ends on D
static _Atomic int memo_seq;

static void *memo_executor(void *arg) {
    (void) arg;
    while (!atomic_load(&stop) && !atomic_load(&stale)) {
        int k = atomic_load_explicit(&memo_seq, memory_order_acquire);
        isb();
        int r = call(memo_fn);
        if (r < k + 1) {
            report_stale("memo: executor got %d after patch %d (of %d)", r, k, k);
            return NULL;
        }
    }
    return NULL;
}

// Writes word w at p through read() from a pipe, so the kernel writes it.
static void kernel_put(int fds[2], uint32_t *p, uint32_t w) {
    if (write(fds[1], &w, 4) != 4 || read(fds[0], p, 4) != 4)
        exit(2);
}

static void memo_case(int iterations) {
    // Two pages: code starts on the first and ends on the second, D. Code
    // on q1 and q2 takes D's first and second filter slots.
    uint32_t *two = map_code(NULL, 2 * PAGE);
    uintptr_t dp = (uintptr_t) two + PAGE;
    uint32_t *q1 = map_slot_run(dp, 1, filter_slot1, filter_slot1(dp));
    uint32_t *q2 = map_slot_run(dp, 1, filter_slot2, filter_slot2(dp));
    if (q1 == NULL || q2 == NULL) {
        printf("  SKIP  memo: no mappings were placed at pages that share the filter slots\n");
        munmap(two, 2 * PAGE);
        return;
    }
    uint32_t *d = two + PAGE / 4;
    q1[0] = MOVZ_W0(1); q1[1] = RET;
    q2[0] = MOVZ_W0(2); q2[1] = RET;
    flush(q1, 8);
    flush(q2, 8);
    call(q1);
    call(q2);   // D's two filter counts are now non-zero
    memo_fn = &two[PAGE / 4 - 1];
    memo_fn[0] = NOP;           // last word of the first page
    d[0] = MOVZ_W0(1);
    d[1] = RET;
    flush(memo_fn, 12);
    int fds[2];
    if (pipe(fds) != 0)
        exit(2);
    atomic_store(&memo_seq, 0);
    pthread_t t[MAX_EXECUTORS];
    int n = executors < 4 ? executors : 4;
    for (int i = 0; i < n; i++)
        pthread_create(&t[i], NULL, memo_executor, NULL);
    int own = 0;
    for (int k = 1; k <= iterations && !own && !atomic_load(&stale); k++) {
        kernel_put(fds, &d[0], MOVZ_W0(k + 1));
        flush(&d[0], 4);
        if (call(memo_fn) != k + 1) {
            fprintf(stderr, "memo: patch %d not seen by the patching thread\n", k);
            own = 1;
        }
        atomic_store_explicit(&memo_seq, k, memory_order_release);
        // A data word on D while D may hold no block: the page is remembered
        // as empty until an executor's translation inserts a block on it.
        kernel_put(fds, &d[512], (uint32_t) k);
    }
    atomic_store(&stop, 1);
    for (int i = 0; i < n; i++)
        pthread_join(t[i], NULL);
    atomic_store(&stop, 0);
    if (atomic_load(&stale))
        fprintf(stderr, "memo: %s\n", stale_what);
    check(!own && !atomic_load(&stale), "memo: a page remembered as empty, then given a block by another thread, is patched");
    atomic_store(&stale, 0);
    close(fds[0]);
    close(fds[1]);
    munmap(two, 2 * PAGE);
    munmap(q1, PAGE);
    munmap(q2, PAGE);
}

// --- reserve
static _Atomic int reserve_stop;
static sigjmp_buf reserve_jump;

static void reserve_fault(int sig) {
    (void) sig;
    siglongjmp(reserve_jump, 1);
}

static void *reserve_patcher(void *arg) {
    (void) arg;
    uint32_t *f = map_code(NULL, PAGE);
    f[0] = MOVZ_W0(1);
    f[1] = RET;
    flush(f, 8);
    for (int i = 0; !atomic_load(&reserve_stop); i++) {
        put(&f[0], MOVZ_W0(1 + i % 1000));
        call(f);
    }
    munmap(f, PAGE);
    return NULL;
}

static void reserve(int jumps) {
    size_t len = (size_t) 256 << 20;   // large enough to be a lazy reservation
    char *r = mmap(NULL, len, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (r == MAP_FAILED) {
        printf("  SKIP  no 256 MiB MAP_NORESERVE mapping\n");
        return;
    }
    struct sigaction sa = {0}, old_ill, old_segv;
    sa.sa_handler = reserve_fault;
    sigaction(SIGILL, &sa, &old_ill);
    sigaction(SIGSEGV, &sa, &old_segv);
    atomic_store(&reserve_stop, 0);
    pthread_t t;
    pthread_create(&t, NULL, reserve_patcher, NULL);
    int faults = 0;
    for (int i = 0; i < jumps; i++) {
        // 1 MiB apart: each jump lands on a page no commit has reached.
        void *target = r + (size_t) i * (1 << 20) % len;
        if (sigsetjmp(reserve_jump, 1) == 0)
            call(target);
        else
            faults++;
    }
    atomic_store(&reserve_stop, 1);
    pthread_join(t, NULL);
    sigaction(SIGILL, &old_ill, NULL);
    sigaction(SIGSEGV, &old_segv, NULL);
    munmap(r, len);
    check(faults == jumps, "reserve: jumps into never-written reserved pages fault while another thread patches code");
}

int main(int argc, char **argv) {
    for (; argc > 1 && strncmp(argv[argc - 1], "--", 2) == 0; argc--) {
        if (strcmp(argv[argc - 1], "--native") == 0)
            native_backend = 1;
        else if (strcmp(argv[argc - 1], "--host") == 0)
            on_host = 1;
    }
    int iterations = argc > 1 ? atoi(argv[1]) : 3000;
    if (argc > 2)
        executors = atoi(argv[2]);
    if (executors < 1 || executors > MAX_EXECUTORS)
        executors = 6;
    if (iterations < 20 || iterations > 50000)
        iterations = 3000;
    setvbuf(stdout, NULL, _IONBF, 0);
    paths_and_fork(iterations, 20);
    regions(iterations / 10, 0);
    regions(iterations / 10, 1);
    batch(3);
    lookup(4);
    memo_case(iterations / 3);
    reserve(200);
    if (failures) {
        printf("code-patch-mt: %d failure(s)\n", failures);
        return 1;
    }
    printf("code-patch-mt-ok\n");
    return 0;
}
