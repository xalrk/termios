// Mappings changed by several threads at once: each thread must find what it
// wrote, a page that is gone or protected must fault in the thread that
// touches it, and new memory must be zero, whatever the others do to the
// pages next to it.
#define _GNU_SOURCE
#include <errno.h>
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

#define PAGE 4096L
#define THREADS 6

static atomic_int failures;
#define CHECK(ok, what) do { if (!(ok)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)

static __thread sigjmp_buf fault_back;
static __thread volatile sig_atomic_t fault_wanted;
static __thread void *volatile fault_at;
static __thread volatile int fault_code;

static void on_fault(int sig, siginfo_t *info, void *context) {
    (void) context;
    if (!fault_wanted) {
        static const char text[] = "FAIL a fault in a thread that made none\n";
        if (write(1, text, sizeof(text) - 1) < 0) {}
        _exit(1);
    }
    fault_at = info->si_addr;
    fault_code = sig == SIGSEGV ? info->si_code : -1;
    siglongjmp(fault_back, 1);
}

// The si_code of the SIGSEGV that the access gets, or 0.
static int faults(volatile char *p, int write) {
    fault_code = 0;
    fault_at = NULL;
    fault_wanted = 1;
    if (sigsetjmp(fault_back, 1) == 0) {
        if (write)
            *p = 1;
        else
            (void) *p;
    } else if (fault_at != (void *) p) {
        fault_code = -2;
    }
    fault_wanted = 0;
    return fault_code;
}

static char *map(void *at, size_t size, int prot, int flags) {
    return mmap(at, size, prot, MAP_PRIVATE | MAP_ANONYMOUS | flags, -1, 0);
}

static unsigned next(unsigned *seed) {
    *seed = *seed * 1103515245u + 12345u;
    return *seed >> 8;
}

// One mapping, changed in the middle and looked at from every side.
static void one_thread(void) {
    static const long sizes[] = {1, 5, 16, 511, 512, 513, 2048, 20000};
    for (unsigned s = 0; s < sizeof(sizes) / sizeof(*sizes); s++) {
        long n = sizes[s], size = n * PAGE;
        char *p = map(NULL, size, PROT_READ | PROT_WRITE, 0);
        CHECK(p != MAP_FAILED, "a mapping");
        CHECK(p[0] == 0 && p[size - 1] == 0, "a new mapping is zero");
        p[0] = 1, p[size - 1] = 2, p[n / 2 * PAGE] = 3;
        if (n < 5) {
            munmap(p, size);
            continue;
        }
        // Protect one page in the middle, then unmap it, then map it again.
        char *middle = p + n / 2 * PAGE;
        CHECK(mprotect(middle, PAGE, PROT_READ) == 0, "protect a page");
        CHECK(faults(middle, 1) == SEGV_ACCERR && *middle == 3, "a page without write access");
        CHECK(faults(middle - PAGE, 1) == 0 && faults(middle + PAGE, 1) == 0, "its neighbours");
        CHECK(mprotect(middle, PAGE, PROT_NONE) == 0, "take all access away");
        CHECK(faults(middle, 0) == SEGV_ACCERR || sysconf(_SC_PAGESIZE) != PAGE, "a page without access");
        CHECK(munmap(middle, PAGE) == 0, "unmap a page");
        CHECK(faults(middle, 1) == SEGV_MAPERR, "an unmapped page");
        CHECK(mprotect(p, size, PROT_READ) == -1 && errno == ENOMEM, "mprotect across a gap");
        CHECK(mprotect(p, size, PROT_READ | PROT_WRITE) == -1 && errno == ENOMEM, "and back");
        CHECK(map(middle, PAGE, PROT_READ | PROT_WRITE, MAP_FIXED) == middle && *middle == 0, "map it again");
        CHECK(p[0] == 1 && p[size - 1] == 2, "the rest is as it was");
        // A heap that grows by mprotect, as malloc's do.
        CHECK(map(p, size, PROT_NONE, MAP_FIXED) == p, "map over all of it");
        for (long done = 0; done < n; ) {
            long step = done % 2 == 0 || n < 1000 ? 7 : 500;
            if (done + step > n)
                step = n - done;
            CHECK(mprotect(p + done * PAGE, step * PAGE, PROT_READ | PROT_WRITE) == 0, "grow the heap");
            CHECK(p[done * PAGE] == 0 && p[(done + step) * PAGE - 1] == 0, "new heap is zero");
            p[done * PAGE] = 7;
            done += step;
        }
        CHECK(p[0] == 7, "the heap's first page");
        CHECK(madvise(p, size, MADV_DONTNEED) == 0 && p[0] == 0, "drop its contents");
        p[PAGE] = 9;
        char *moved = mremap(p, size, 2 * size, MREMAP_MAYMOVE);
        CHECK(moved != MAP_FAILED && moved[PAGE] == 9 && moved[0] == 0 && moved[2 * size - 1] == 0, "move it");
        munmap(moved, 2 * size);
    }
}

// Free places: neighbours, hints and gaps.
static void places(void) {
    char *all = map(NULL, 64 * PAGE, PROT_READ, 0);
    munmap(all + 8 * PAGE, 8 * PAGE);
    munmap(all + 32 * PAGE, 4 * PAGE);
    CHECK(map(all + 8 * PAGE, 8 * PAGE, PROT_READ, 0) == all + 8 * PAGE, "a hint that is free");
    char *other = map(all + 30 * PAGE, 4 * PAGE, PROT_READ, 0);
    CHECK(other != MAP_FAILED && (other == all + 32 * PAGE || other + 4 * PAGE <= all || other >= all + 64 * PAGE),
            "a hint that is taken");
    munmap(other, 4 * PAGE);
    CHECK(mmap(all + 31 * PAGE, 2 * PAGE, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | 0x100000, -1, 0) == MAP_FAILED &&
            errno == EEXIST, "MAP_FIXED_NOREPLACE on a taken page");
    munmap(all, 64 * PAGE);
    // Many small mappings with gaps between them, and none on another.
    enum { COUNT = 400 };
    static char *each[COUNT];
    for (int i = 0; i < COUNT; i++) {
        each[i] = map(NULL, (1 + i % 5) * PAGE, PROT_READ | PROT_WRITE, 0);
        CHECK(each[i] != MAP_FAILED, "a small mapping");
        *(int *) each[i] = i;
    }
    for (int i = 0; i < COUNT; i += 2)
        munmap(each[i], (1 + i % 5) * PAGE);
    for (int i = 0; i < COUNT; i += 2) {
        each[i] = map(NULL, (1 + i % 5) * PAGE, PROT_READ | PROT_WRITE, 0);
        CHECK(*(int *) each[i] == 0, "a reused place is zero");
        *(int *) each[i] = i;
    }
    int fine = 1;
    for (int i = 0; i < COUNT; i++)
        fine &= *(int *) each[i] == i;
    CHECK(fine, "small mappings apart from each other");
    for (int i = 0; i < COUNT; i++)
        munmap(each[i], (1 + i % 5) * PAGE);
}

static char *shared_pages;
#define SHARED_PAGES 1200
static atomic_int running;
static pthread_barrier_t start;

// Each thread's own mappings, and its own word on pages that all share.
static void *worker(void *arg) {
    unsigned id = (unsigned) (uintptr_t) arg, seed = id * 7919 + 17;
    pthread_barrier_wait(&start);
    for (int round = 0; round < 250 && failures == 0; round++) {
        static const long sizes[] = {1, 2, 16, 64, 700, 2100};
        long n = sizes[next(&seed) % 6];
        char *p = map(NULL, n * PAGE, next(&seed) % 4 ? PROT_READ | PROT_WRITE : PROT_NONE, 0);
        CHECK(p != MAP_FAILED, "a mapping in a thread");
        CHECK(mprotect(p, n * PAGE, PROT_READ | PROT_WRITE) == 0, "make it writable");
        for (int i = 0; i < 6; i++) {
            unsigned *word = (unsigned *) (p + next(&seed) % n * PAGE) + 2 + i;
            CHECK(*word == 0, "new memory is zero in a thread");
            *word = id + 1;
        }
        for (int i = 0; i < 4; i++) {
            long page = next(&seed) % SHARED_PAGES;
            volatile unsigned *word = (unsigned *) (shared_pages + page * PAGE) + id;
            unsigned value = next(&seed);
            *word = value;
            CHECK(*word == value, "a word on a shared page");
        }
        if (round % 5 == 0) {
            char *q = p + next(&seed) % n * PAGE;
            CHECK(mprotect(q, PAGE, PROT_READ) == 0 && faults(q, 1) == SEGV_ACCERR, "a protected page in a thread");
        }
        CHECK(munmap(p, n * PAGE) == 0, "unmap in a thread");
    }
    running--;
    return NULL;
}

// Forks meanwhile: the child has its own copy, and can write to it.
static void forks(void) {
    char *mine = map(NULL, 1500 * PAGE, PROT_READ | PROT_WRITE, 0);
    mine[0] = 1, mine[1000 * PAGE] = 2;
    for (int i = 0; i < 12 && running > 0; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            alarm(20);
            int ok = mine[0] == 1 && mine[1000 * PAGE] == 2 && mine[700 * PAGE] == 0;
            mine[0] = 3, mine[700 * PAGE] = 4;
            char *more = map(NULL, 600 * PAGE, PROT_READ | PROT_WRITE, 0);
            ok = ok && more != MAP_FAILED && more[599 * PAGE] == 0;
            munmap(mine + 100 * PAGE, 800 * PAGE);
            _exit(ok && mine[0] == 3 && mine[1000 * PAGE] == 2 ? 0 : 1);
        }
        int status = -1;
        CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && status == 0, "a child of a process with busy threads");
        CHECK(mine[0] == 1 && mine[700 * PAGE] == 0, "what its child wrote stays there");
    }
    munmap(mine, 1500 * PAGE);
}

static void many_threads(void) {
    shared_pages = map(NULL, SHARED_PAGES * PAGE, PROT_READ | PROT_WRITE, 0);
    pthread_t thread[THREADS];
    running = THREADS;
    pthread_barrier_init(&start, NULL, THREADS + 1);
    for (int i = 0; i < THREADS; i++)
        pthread_create(&thread[i], NULL, worker, (void *) (uintptr_t) i);
    pthread_barrier_wait(&start);
    forks();
    for (int i = 0; i < THREADS; i++)
        pthread_join(thread[i], NULL);
    munmap(shared_pages, SHARED_PAGES * PAGE);
}

// A page that one thread takes away: the other's next access faults, and
// never reaches the old memory.
static char *volatile taken_page;
static atomic_int turn; // odd: the reader's

static void *taker(void *arg) {
    (void) arg;
    for (int i = 0; i < 300; i++) {
        while (turn != 2 * i)
            sched_yield();
        char *p = taken_page;
        if (i % 3 == 0)
            mprotect(p, PAGE, PROT_NONE);
        else if (i % 3 == 1)
            munmap(p, PAGE);
        else
            map(p, PAGE, PROT_READ | PROT_WRITE, MAP_FIXED);
        turn = 2 * i + 1;
    }
    return NULL;
}

static void taken_away(void) {
    pthread_t thread;
    char *p = map(NULL, 3 * PAGE, PROT_READ | PROT_WRITE, 0) + PAGE;
    taken_page = p;
    *p = 5;
    turn = 0;
    pthread_create(&thread, NULL, taker, NULL);
    for (int i = 0; i < 300; i++) {
        while (turn != 2 * i + 1)
            sched_yield();
        if (i % 3 == 0)
            CHECK(faults(p, 1) == SEGV_ACCERR, "a page another thread protected");
        else if (i % 3 == 1)
            CHECK(faults(p, 1) == SEGV_MAPERR, "a page another thread unmapped");
        else
            CHECK(faults(p, 0) == 0 && *p == 0, "a page another thread replaced");
        map(p, PAGE, PROT_READ | PROT_WRITE, MAP_FIXED);
        *p = 5;
        p[-1] = p[PAGE] = 6;
        turn = 2 * i + 2;
    }
    pthread_join(thread, NULL);
    munmap(p - PAGE, 3 * PAGE);
}

// The si_code of the SIGSEGV that a call of the code gets, or 0.
static int call_faults(char *code) {
    fault_code = 0;
    fault_wanted = 1;
    if (sigsetjmp(fault_back, 1) == 0)
        ((void (*)(void)) code)();
    fault_wanted = 0;
    return fault_code;
}

// A jump to a page that is not mapped faults; once code is mapped there, by a
// signal handler that loads it for one, the same jump runs it.
static void code_arrives(void) {
#ifdef __aarch64__
    static const unsigned ret = 0xd65f03c0, nop = 0xd503201f;
    char name[] = "/tmp/edges_speed_XXXXXX";
    int fd = mkstemp(name);
    unlink(name);
    static unsigned page[PAGE / 4];
    for (unsigned i = 0; i < PAGE / 4; i++)
        page[i] = i % 2 ? ret : nop;
    CHECK(write(fd, page, sizeof(page)) == PAGE, "write code");
    for (int from_file = 0; from_file < 2; from_file++) {
        char *p = map(NULL, 3 * PAGE, PROT_READ | PROT_WRITE, 0);
        ((unsigned *) (p + PAGE))[-1] = nop;
        __builtin___clear_cache(p, p + PAGE);
        mprotect(p, PAGE, PROT_READ | PROT_EXEC);
        munmap(p + PAGE, PAGE);
        CHECK(call_faults(p + PAGE) == SEGV_MAPERR, "a call of no page");
        CHECK(call_faults(p + PAGE + 64) == SEGV_MAPERR, "a call into no page");
        CHECK(call_faults(p + PAGE - 4) == SEGV_MAPERR, "code that runs into no page");
        if (from_file) {
            CHECK(mmap(p + PAGE, PAGE, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, fd, 0) == p + PAGE, "map code");
        } else {
            map(p + PAGE, PAGE, PROT_READ | PROT_WRITE, MAP_FIXED);
            memcpy(p + PAGE, page, PAGE);
            __builtin___clear_cache(p + PAGE, p + 2 * PAGE);
            mprotect(p + PAGE, PAGE, PROT_READ | PROT_EXEC);
        }
        CHECK(call_faults(p + PAGE) == 0, "a call of code mapped after a fault");
        CHECK(call_faults(p + PAGE + 64) == 0, "a call into code mapped after a fault");
        CHECK(call_faults(p + PAGE - 4) == 0, "code that runs into code mapped after a fault");
        munmap(p, 3 * PAGE);
    }
    close(fd);
#endif
}

int main(void) {
    alarm(100);
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO};
    sigaction(SIGSEGV, &action, NULL);
    sigaction(SIGBUS, &action, NULL);
    one_thread();
    places();
    taken_away();
    code_arrives();
    many_threads();
    if (failures == 0)
        puts("edges_speed: ok");
    return failures != 0;
}
