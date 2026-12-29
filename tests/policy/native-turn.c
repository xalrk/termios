// Tests the turn of native programs (app/NativeTurn.h) with the waiting
// rules of app/NativeProgram.m modelled around it: the state changes, many
// threads taking turns (never two runs at once, no lost wake-up), and the
// pipeline "rg | rg", whose two commands are accepted together and must
// never wait for each other for good, a slow exec setup, and a thread left
// over from an earlier run. Runs on Linux and macOS.
#include "app/NativeTurn.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static unsigned checks;
#define CHECK(condition) do { checks++; if (!(condition)) { \
    fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition); exit(1); } } while (0)

static long long now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long) now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static unsigned long gen;
static bool overdue;
#define START(turn, task, now) native_turn_start(turn, task, now, &gen, &overdue)

static void test_states(void) {
    struct native_turn turn = {0};
    int a = 0, b = 0;
    CHECK(native_turn_free_for(&turn, &a, 0));
    CHECK(native_turn_reserve(&turn, &a, 0));
    // Reserved for a: free for a, not for b, until the lease ends.
    CHECK(native_turn_free_for(&turn, &a, 1) && !native_turn_free_for(&turn, &b, 1));
    CHECK(!native_turn_reserve(&turn, &b, NATIVE_TURN_LEASE_MS - 1));
    CHECK(!START(&turn, &b, 1));
    CHECK(START(&turn, &a, 1) && turn.running && turn.reserved_by == NULL);
    CHECK(!native_turn_free_for(&turn, &a, 2) && !native_turn_free_for(&turn, &b, 2));
    CHECK(!native_turn_reserve(&turn, &b, 2) && !START(&turn, &a, 2));
    native_turn_end(&turn, gen);
    CHECK(native_turn_free_for(&turn, &b, 3));
    // A reservation whose exec failed after accepting lapses.
    CHECK(native_turn_reserve(&turn, &a, 10));
    CHECK(!native_turn_free_for(&turn, &b, 10 + NATIVE_TURN_LEASE_MS - 1));
    CHECK(native_turn_free_for(&turn, &b, 10 + NATIVE_TURN_LEASE_MS));
    CHECK(START(&turn, &b, 10 + NATIVE_TURN_LEASE_MS));
    // a's late start after the lapse finds the turn taken.
    CHECK(!START(&turn, &a, 11 + NATIVE_TURN_LEASE_MS));
    native_turn_end(&turn, gen);
    // Giving back a reservation; only one's own.
    CHECK(native_turn_reserve(&turn, &a, 20));
    native_turn_unreserve(&turn, &b);
    CHECK(!native_turn_free_for(&turn, &b, 21));
    native_turn_unreserve(&turn, &a);
    CHECK(native_turn_free_for(&turn, &b, 21));
    // An ended run whose entry thread is being joined holds the turn until
    // the join, or until the limit when the thread never ends; the late join
    // then leaves the next run's turn alone.
    CHECK(START(&turn, &a, 100) && !overdue);
    unsigned long first = gen;
    native_turn_ending(&turn, first, 200, 50);
    CHECK(!native_turn_free_for(&turn, &b, 249));
    CHECK(native_turn_free_for(&turn, &b, 250));
    CHECK(START(&turn, &b, 250) && overdue && gen != first);
    native_turn_end(&turn, first);
    CHECK(turn.running && !native_turn_free_for(&turn, &a, 251));
    native_turn_ending(&turn, first, 260, 0); // a stale generation changes nothing
    CHECK(!native_turn_free_for(&turn, &a, 261));
    native_turn_end(&turn, gen);
    CHECK(native_turn_free_for(&turn, &a, 262));
    // Joined in time: the turn passes at once.
    CHECK(START(&turn, &a, 300) && !overdue);
    native_turn_ending(&turn, gen, 300, 2000);
    native_turn_end(&turn, gen);
    CHECK(native_turn_free_for(&turn, &b, 301));
    // A cancelled run: how long ago, while it holds the turn and until it
    // ends; not while its ended thread is being joined; not a stale one.
    CHECK(START(&turn, &a, 400) && native_turn_abandoned_ms(&turn, 400) == -1);
    native_turn_abandon(&turn, gen - 1, 410);
    CHECK(native_turn_abandoned_ms(&turn, 410) == -1);
    native_turn_abandon(&turn, gen, 410);
    CHECK(native_turn_abandoned_ms(&turn, 710) == 300 && !native_turn_free_for(&turn, &b, 710));
    native_turn_ending(&turn, gen, 800, 2000);
    CHECK(native_turn_abandoned_ms(&turn, 900) == -1 && !native_turn_free_for(&turn, &b, 900));
    native_turn_end(&turn, gen);
    CHECK(native_turn_abandoned_ms(&turn, 901) == -1 && native_turn_free_for(&turn, &b, 901));
    CHECK(START(&turn, &b, 1000) && native_turn_abandoned_ms(&turn, 1000) == -1);
    native_turn_end(&turn, gen);
    // Exec's path setup between accepting and starting can take seconds:
    // the reservation is still in force after five.
    CHECK(native_turn_reserve(&turn, &a, 2000));
    CHECK(!native_turn_reserve(&turn, &b, 7000) && !START(&turn, &b, 7000));
    CHECK(START(&turn, &a, 7000));
    native_turn_end(&turn, gen);
}

// --- The model: run_lock, run_cond and wait_for_turn as in the app ---

#define STALL_MS 300
#define WAIT_LIMIT_MS 60000
#define PASS_MAX_MS 1000

static pthread_mutex_t run_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t run_cond = PTHREAD_COND_INITIALIZER;
static struct native_turn turn;
static atomic_int running_now, most_at_once;
static _Atomic long long stdin_wait_since;

// 0 with the turn free for task, or -1 when waiting looks like a deadlock.
static int wait_for_turn(const void *task, bool fallback) {
    long long last = now_ms(), waited = 0;
    while (!native_turn_free_for(&turn, task, now_ms())) {
        long long reading = atomic_load(&stdin_wait_since);
        if ((reading != 0 && now_ms() - reading >= STALL_MS) ||
                (fallback && native_turn_abandoned_ms(&turn, now_ms()) >= STALL_MS) || waited >= WAIT_LIMIT_MS)
            return -1;
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_nsec += 2000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&run_cond, &run_lock, &deadline);
        // Only time spent waiting counts, at most PASS_MAX_MS a pass.
        long long now = now_ms();
        waited += now - last < PASS_MAX_MS ? now - last : PASS_MAX_MS;
        last = now;
    }
    return 0;
}

// native_program_accept for a command the guest also has: true with the turn
// reserved, false to run the guest's own program.
static bool accept(const void *task) {
    pthread_mutex_lock(&run_lock);
    bool ok = native_turn_reserve(&turn, task, now_ms()) || (wait_for_turn(task, true) == 0 &&
            native_turn_reserve(&turn, task, now_ms()));
    pthread_mutex_unlock(&run_lock);
    return ok;
}

// native_program_main: true when the run started, with its generation.
static __thread unsigned long my_generation;
static bool start(const void *task) {
    pthread_mutex_lock(&run_lock);
    bool ok = native_turn_free_for(&turn, task, now_ms()) || wait_for_turn(task, false) == 0;
    if (ok)
        CHECK(native_turn_start(&turn, task, now_ms(), &my_generation, &(bool) {false}));
    else
        native_turn_unreserve(&turn, task);
    pthread_cond_broadcast(&run_cond);
    pthread_mutex_unlock(&run_lock);
    if (ok) {
        int n = atomic_fetch_add(&running_now, 1) + 1;
        int most = atomic_load(&most_at_once);
        while (n > most && !atomic_compare_exchange_weak(&most_at_once, &most, n)) {
        }
    }
    return ok;
}

// Exec failed after accepting: native_program_decline.
static void decline(const void *task) {
    pthread_mutex_lock(&run_lock);
    native_turn_unreserve(&turn, task);
    pthread_cond_broadcast(&run_cond);
    pthread_mutex_unlock(&run_lock);
}

// The run has ended and its thread has been joined (reap_entry_thread).
static void end(void) {
    atomic_fetch_sub(&running_now, 1);
    pthread_mutex_lock(&run_lock);
    native_turn_end(&turn, my_generation);
    pthread_cond_broadcast(&run_cond);
    pthread_mutex_unlock(&run_lock);
}

#define THREADS 12
#define ROUNDS 400
static atomic_int native_runs, guest_runs;

static void *taker(void *arg) {
    (void) arg;
    unsigned seed = (unsigned) (uintptr_t) &seed;
    for (int i = 0; i < ROUNDS; i++) {
        int task = 0;
        if (!accept(&task)) {
            atomic_fetch_add(&guest_runs, 1);
            continue;
        }
        if (rand_r(&seed) % 4 == 0)
            usleep(rand_r(&seed) % 200); // the exec's work between the two steps
        if (start(&task)) {
            if (rand_r(&seed) % 2)
                usleep(rand_r(&seed) % 300);
            atomic_fetch_add(&native_runs, 1);
            end();
        }
    }
    return NULL;
}

static void test_many_threads(void) {
    pthread_t threads[THREADS];
    for (int i = 0; i < THREADS; i++)
        CHECK(pthread_create(&threads[i], NULL, taker, NULL) == 0);
    for (int i = 0; i < THREADS; i++)
        pthread_join(threads[i], NULL);
    CHECK(atomic_load(&most_at_once) == 1);
    CHECK(atomic_load(&native_runs) + atomic_load(&guest_runs) == THREADS * ROUNDS);
    CHECK(atomic_load(&native_runs) > 0);
    CHECK(!turn.running);
}

// "rg | rg": the writer's output is the reader's input. Accepted at the same
// moment, in either order; the reader reads (waits for input) when it runs.
struct pipeline {
    atomic_int ready; // both threads start together (macOS has no barriers)
    atomic_bool written;
    bool writer_native, reader_native;
};

static void together(struct pipeline *p) {
    atomic_fetch_add(&p->ready, 1);
    while (atomic_load(&p->ready) < 2) {
    }
}

static void *writer(void *arg) {
    struct pipeline *p = arg;
    int task = 0;
    together(p);
    p->writer_native = accept(&task) && start(&task);
    atomic_store(&p->written, true); // writes and ends, natively or as the guest's program
    if (p->writer_native)
        end();
    return NULL;
}

static void *reader(void *arg) {
    struct pipeline *p = arg;
    int task = 0;
    together(p);
    p->reader_native = accept(&task) && start(&task);
    if (p->reader_native)
        atomic_store(&stdin_wait_since, now_ms());
    while (!atomic_load(&p->written))
        usleep(500);
    if (p->reader_native) {
        atomic_store(&stdin_wait_since, 0);
        end();
    }
    return NULL;
}

static void test_pipelines(void) {
    unsigned both = 0;
    for (int i = 0; i < 30; i++) {
        struct pipeline p = {.written = false};
        pthread_t w, r;
        long long begun = now_ms();
        CHECK(pthread_create(&w, NULL, writer, &p) == 0 && pthread_create(&r, NULL, reader, &p) == 0);
        pthread_join(w, NULL);
        pthread_join(r, NULL);
        // Never waits for good: at most the stall time and a little more.
        CHECK(now_ms() - begun < 5000);
        CHECK(p.writer_native || p.reader_native);
        both += p.writer_native && p.reader_native;
    }
    CHECK(!turn.running);
    printf("native-turn: pipelines with both native: %u of 30\n", both);
}

// A run ended by exit on another thread: its entry thread never returns, so
// the joiner waits for good, and the next command still gets the turn after
// the limit.
static pthread_mutex_t never_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t never_cond = PTHREAD_COND_INITIALIZER;

static void *stuck_entry(void *arg) {
    (void) arg;
    pthread_mutex_lock(&never_lock);
    for (;;)
        pthread_cond_wait(&never_cond, &never_lock);
    return NULL;
}

struct joiner { pthread_t entry; unsigned long generation; };

static void *joiner(void *arg) {
    struct joiner *j = arg;
    pthread_join(j->entry, NULL); // never returns here
    pthread_mutex_lock(&run_lock);
    native_turn_end(&turn, j->generation);
    pthread_mutex_unlock(&run_lock);
    return NULL;
}

static void test_entry_never_returns(void) {
    int first = 0, next = 0;
    CHECK(accept(&first) && start(&first));
    static struct joiner j;
    j.generation = my_generation;
    CHECK(pthread_create(&j.entry, NULL, stuck_entry, NULL) == 0);
    pthread_t reaper;
    pthread_mutex_lock(&run_lock);
    native_turn_ending(&turn, j.generation, now_ms(), 200);
    pthread_mutex_unlock(&run_lock);
    CHECK(pthread_create(&reaper, NULL, joiner, &j) == 0 && pthread_detach(reaper) == 0);
    atomic_fetch_sub(&running_now, 1);
    long long begun = now_ms();
    CHECK(accept(&next) && start(&next));
    long long waited = now_ms() - begun;
    CHECK(waited >= 150 && waited < 2000);
    end();
    CHECK(!turn.running);
}

// A cancelled run that does not end (a search that writes nothing): a
// command that can run the guest's program instead gives up after the
// grace, not after the wait limit; one that cannot waits for the cancelled
// run to end. When the cancelled
// run then ends through exit on another thread, whose entry thread never
// returns, it is released there, and the next command gets the turn within
// the join limit.
static void abandon_current(void) {
    pthread_mutex_lock(&run_lock);
    native_turn_abandon(&turn, my_generation, now_ms());
    pthread_mutex_unlock(&run_lock);
    atomic_fetch_sub(&running_now, 1);
}

static unsigned long abandoned_generation;

static void *end_later(void *arg) {
    (void) arg;
    usleep(500000);
    pthread_mutex_lock(&run_lock);
    native_turn_end(&turn, abandoned_generation);
    pthread_cond_broadcast(&run_cond);
    pthread_mutex_unlock(&run_lock);
    return NULL;
}

static void test_abandoned(void) {
    int first = 0, next = 0;
    CHECK(accept(&first) && start(&first));
    abandon_current();
    long long begun = now_ms();
    CHECK(!accept(&next)); // runs the guest's own program
    long long waited = now_ms() - begun;
    CHECK(waited >= STALL_MS - 50 && waited < 1500);
    // No guest program: waits for the cancelled run, which ends 500 ms on.
    abandoned_generation = my_generation;
    pthread_t later;
    CHECK(pthread_create(&later, NULL, end_later, NULL) == 0 && pthread_detach(later) == 0);
    begun = now_ms();
    CHECK(start(&next));
    waited = now_ms() - begun;
    CHECK(waited >= 400 && waited < 2000);
    end();
    CHECK(accept(&first) && start(&first));
    abandon_current();
    // finish_run on a thread other than the entry thread releases the
    // cancelled run: the turn passes when the entry thread is joined, or
    // after the limit.
    static struct joiner j;
    j.generation = my_generation;
    CHECK(pthread_create(&j.entry, NULL, stuck_entry, NULL) == 0);
    pthread_t reaper;
    pthread_mutex_lock(&run_lock);
    native_turn_ending(&turn, j.generation, now_ms(), 200);
    pthread_mutex_unlock(&run_lock);
    CHECK(pthread_create(&reaper, NULL, joiner, &j) == 0 && pthread_detach(reaper) == 0);
    begun = now_ms();
    CHECK(accept(&next) && start(&next));
    waited = now_ms() - begun;
    CHECK(waited >= 150 && waited < 2000);
    end();
    CHECK(!turn.running);
}

// An exec refused after its command was accepted gives the reservation back,
// so the next command takes the turn at once, natively, without waiting for
// the lease to lapse; a reservation not given back still lapses.
static void test_declined(void) {
    int first = 0, next = 0;
    CHECK(accept(&first));
    decline(&first);
    long long begun = now_ms();
    CHECK(accept(&next) && now_ms() - begun < 100);
    CHECK(start(&next));
    end();
    CHECK(accept(&first)); // not given back: the lease is the backstop
    begun = now_ms();
    CHECK(accept(&next) && start(&next));
    long long waited = now_ms() - begun;
    CHECK(waited >= NATIVE_TURN_LEASE_MS - 50 && waited < NATIVE_TURN_LEASE_MS + 1000);
    end();
    CHECK(!turn.running && turn.reserved_by == NULL);
}

// A command whose exec takes a few seconds to set up its path arguments
// keeps the turn it was accepted with: a command accepted meanwhile waits for
// that run, and neither ends up without a way to run.
static atomic_bool slow_started;

static void *slow_setup(void *arg) {
    (void) arg;
    int task = 0;
    CHECK(accept(&task));
    usleep(2500000); // longer than a lease of the old length
    CHECK(start(&task));
    atomic_store(&slow_started, true);
    usleep(100000);
    end();
    return NULL;
}

static void test_slow_setup(void) {
    pthread_t slow;
    atomic_store(&slow_started, false);
    CHECK(pthread_create(&slow, NULL, slow_setup, NULL) == 0);
    usleep(100000);
    int next = 0;
    CHECK(accept(&next) && atomic_load(&slow_started));
    CHECK(start(&next));
    end();
    pthread_join(slow, NULL);
    CHECK(!turn.running && turn.reserved_by == NULL);
}

// A thread the program created during one run and that is still going when
// a later run starts ends its own run when it calls exit, never the later
// one: every thread of the program carries its run, passed on by the thread
// that created it (thread_run, native_pthread_create and run_for_caller in
// app/NativeProgram.m). The image alone names only the latest run.
struct model_run {
    bool done;
    int status;
};

static struct model_run *latest_run; // under run_lock
static __thread struct model_run *thread_run;

static struct model_run *run_for_caller(void) {
    if (thread_run != NULL)
        return thread_run;
    pthread_mutex_lock(&run_lock);
    struct model_run *run = latest_run;
    pthread_mutex_unlock(&run_lock);
    return run;
}

static void finish_run(struct model_run *run, int status) {
    pthread_mutex_lock(&run_lock);
    if (!run->done) {
        run->done = true;
        run->status = status;
    }
    pthread_cond_broadcast(&run_cond);
    pthread_mutex_unlock(&run_lock);
}

struct thread_start {
    struct model_run *run;
};

static atomic_bool straggler_go;

static void *straggler(void *arg) {
    thread_run = ((struct thread_start *) arg)->run; // the trampoline
    while (!atomic_load(&straggler_go))
        usleep(1000);
    finish_run(run_for_caller(), 7); // exit(7), long after its run ended
    return NULL;
}

static struct thread_start straggler_start;
static pthread_t straggler_thread;

static void *entry(void *arg) {
    thread_run = arg;
    straggler_start.run = run_for_caller(); // native_pthread_create
    CHECK(pthread_create(&straggler_thread, NULL, straggler, &straggler_start) == 0);
    finish_run(run_for_caller(), 0); // main returns 0
    return NULL;
}

static void test_straggler(void) {
    static struct model_run first, second;
    int task = 0;
    CHECK(accept(&task) && start(&task));
    pthread_mutex_lock(&run_lock);
    latest_run = &first;
    pthread_mutex_unlock(&run_lock);
    pthread_t entry_thread;
    CHECK(pthread_create(&entry_thread, NULL, entry, &first) == 0);
    pthread_join(entry_thread, NULL);
    end();
    CHECK(first.done && first.status == 0);
    CHECK(accept(&task) && start(&task));
    pthread_mutex_lock(&run_lock);
    latest_run = &second;
    pthread_mutex_unlock(&run_lock);
    atomic_store(&straggler_go, true);
    pthread_join(straggler_thread, NULL);
    CHECK(!second.done && first.status == 0);
    CHECK(run_for_caller() == &second); // a caller without a run of its own
    finish_run(&second, 0);
    end();
    CHECK(second.done && second.status == 0 && !turn.running);
}

int main(void) {
    alarm(120); // a deadlock fails the test instead of hanging it
    test_states();
    test_many_threads();
    test_pipelines();
    test_entry_never_returns();
    test_abandoned();
    test_declined();
    test_slow_setup();
    test_straggler();
    printf("native-turn: %u checks passed (%d native runs, %d fell back)\n", checks,
            atomic_load(&native_runs), atomic_load(&guest_runs));
    return 0;
}
