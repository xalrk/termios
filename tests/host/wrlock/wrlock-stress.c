// Stress test of wrlock_t (util/sync.h): many readers, a few writers, a
// try-lock writer and threads that drop a read lock to take the write lock
// (the upgrade pattern mem_ptr uses), with checks that a writer is always
// alone and that every thread finishes. Readers that come back between
// "quanta" use read_wrlock_behind_writer, as task_run_current does. A hang
// is a failure (the caller runs this under a timeout).
//
// Usage: wrlock-stress [ITERATIONS]. Prints wrlock-stress-ok.
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include "util/sync.h"

int current_pid(void) { return 1; }

#define READERS 8
#define WRITERS 2
#define UPGRADERS 2

static wrlock_t lock;
static atomic_int readers_in, writers_in;
static long shared_a, shared_b;   // changed only under the write lock
static atomic_int failures;
static int iterations = 20000;

static void fail(const char *what) {
    if (atomic_fetch_add(&failures, 1) < 10)
        fprintf(stderr, "wrlock-stress: %s\n", what);
}

static void reader_section(void) {
    atomic_fetch_add(&readers_in, 1);
    if (atomic_load(&writers_in) != 0)
        fail("a reader is inside while a writer is");
    if (shared_a != shared_b)
        fail("a reader saw a half-done write");
    atomic_fetch_sub(&readers_in, 1);
}

static void writer_section(void) {
    if (atomic_fetch_add(&writers_in, 1) != 0)
        fail("two writers are inside");
    if (atomic_load(&readers_in) != 0)
        fail("a writer is inside while a reader is");
    shared_a++;
    shared_b++;
    atomic_fetch_sub(&writers_in, 1);
}

static void *reader(void *arg) {
    int kind = (int) (intptr_t) arg % 3;
    for (int i = 0; i < iterations; i++) {
        if (kind == 0) {
            read_wrlock_behind_writer(&lock);
        } else if (kind == 1) {
            read_wrlock(&lock);
        } else if (!read_wrtrylock(&lock)) {
            continue;
        }
        reader_section();
        read_wrunlock(&lock);
    }
    return NULL;
}

static void *writer(void *arg) {
    (void) arg;
    for (int i = 0; i < iterations / 10; i++) {
        write_wrlock(&lock);
        writer_section();
        write_wrunlock(&lock);
    }
    return NULL;
}

static void *try_writer(void *arg) {
    (void) arg;
    for (int i = 0; i < iterations; i++) {
        if (write_wrtrylock(&lock)) {
            writer_section();
            write_wrunlock(&lock);
        }
    }
    return NULL;
}

// Read, drop the read lock, write, then read again: mem_ptr's upgrade.
static void *upgrader(void *arg) {
    (void) arg;
    for (int i = 0; i < iterations / 10; i++) {
        read_wrlock(&lock);
        reader_section();
        read_wrunlock(&lock);
        write_wrlock(&lock);
        writer_section();
        write_wrunlock(&lock);
        read_wrlock_behind_writer(&lock);
        reader_section();
        read_wrunlock(&lock);
    }
    return NULL;
}

int main(int argc, char **argv) {
    if (argc > 1)
        iterations = atoi(argv[1]);
    wrlock_init(&lock);
    pthread_t t[READERS + WRITERS + UPGRADERS + 1];
    int n = 0;
    for (int i = 0; i < READERS; i++)
        pthread_create(&t[n++], NULL, reader, (void *) (intptr_t) i);
    for (int i = 0; i < WRITERS; i++)
        pthread_create(&t[n++], NULL, writer, NULL);
    for (int i = 0; i < UPGRADERS; i++)
        pthread_create(&t[n++], NULL, upgrader, NULL);
    pthread_create(&t[n++], NULL, try_writer, NULL);
    for (int i = 0; i < n; i++)
        pthread_join(t[i], NULL);
    long expected_min = (long) (WRITERS + UPGRADERS) * (iterations / 10);
    if (shared_a != shared_b || shared_a < expected_min)
        fail("the writes do not add up");
    if (atomic_load(&lock.writers) != 0 || atomic_load(&lock.sleepers) != 0 || atomic_load(&lock.val) != 0)
        fail("the lock is not idle at the end");
    wrlock_destroy(&lock);
    if (atomic_load(&failures)) {
        printf("wrlock-stress: %d failure(s)\n", atomic_load(&failures));
        return 1;
    }
    printf("wrlock-stress-ok writes=%ld\n", shared_a);
    return 0;
}
