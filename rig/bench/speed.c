// speed MODE THREADS MS: operations per second of one kind, all threads together.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static atomic_int stop, go;
static const char *mode;
static int threads;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static volatile long guarded;
static struct { _Alignas(128) long ops; } count[256];

static void *map(size_t size) {
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { perror("mmap"); exit(1); }
    return p;
}

static uint32_t compute(uint32_t *buf, size_t words, uint32_t x) {
    for (int i = 0; i < 1000; i++) {
        x = x * 1664525 + 1013904223;
        buf[(x >> 8) % words] += x;
    }
    return x;
}

static void *work(void *arg) {
    long id = (long) arg, ops = 0;
    size_t size = 0;
    int kind = -1;
    static const struct { const char *name; int kind; size_t size; } kinds[] = {
        {"yield", 0, 0}, {"usleep0", 1, 0}, {"mmap64k", 2, 64 << 10}, {"mmap1m", 2, 1 << 20}, {"mmap64m", 2, 64 << 20},
        {"mmap1g", 2, 1u << 30}, {"touch256k", 3, 256 << 10}, {"touch16m", 3, 16 << 20}, {"mutex", 4, 0}, {"malloc", 5, 0},
        {"compute", 6, 0}, {"computemmap", 7, 128 << 10}, {"protect", 8, 256 << 10}, {"dontneed", 9, 256 << 10},
        {"touchone", 10, 1 << 20}, {"thread", 11, 0},
    };
    for (unsigned i = 0; i < sizeof(kinds) / sizeof(*kinds); i++)
        if (strcmp(kinds[i].name, mode) == 0) { kind = kinds[i].kind; size = kinds[i].size; }
    if (kind < 0) { fprintf(stderr, "no mode %s\n", mode); exit(2); }
    char *own = kind == 8 || kind == 9 ? map(size) : NULL;
    uint32_t *buf = kind == 6 || kind == 7 ? malloc(1 << 20) : NULL;
    uint32_t x = (uint32_t) id;
    if (buf) memset(buf, 1, 1 << 20);
    while (!atomic_load(&go)) sched_yield();
    while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
        switch (kind) {
        case 0: sched_yield(); break;
        case 1: usleep(0); break;
        case 2: { char *p = map(size); munmap(p, size); break; }
        case 3: { char *p = map(size); for (size_t i = 0; i < size; i += 4096) p[i] = 1; munmap(p, size); break; }
        case 4: pthread_mutex_lock(&mutex); for (int i = 0; i < 20; i++) guarded++; pthread_mutex_unlock(&mutex); break;
        case 5: { void *p[16]; for (int i = 0; i < 16; i++) { p[i] = malloc(16 << i); *(char *) p[i] = 1; }
                  for (int i = 0; i < 16; i++) free(p[i]); break; }
        case 6: x = compute(buf, (1 << 20) / 4, x); break;
        // Thread 0 maps, the others compute: only their work is counted.
        case 7: if (id == 0) { char *p = map(size); p[0] = 1; munmap(p, size); usleep(200); ops--; }
                else x = compute(buf, (1 << 20) / 4, x); break;
        case 8: own[4096] = 1; mprotect(own, size, PROT_READ); mprotect(own, size, PROT_READ | PROT_WRITE); break;
        case 9: for (size_t i = 0; i < size; i += 4096) own[i] = 1; madvise(own, size, MADV_DONTNEED); break;
        case 10: { char *p = map(size); p[size / 2] = 1; munmap(p, size); break; }
        }
        ops++;
    }
    count[id].ops = ops;
    return (void *) (uintptr_t) x;
}

static void *nothing(void *arg) { return arg; }

int main(int argc, char **argv) {
    if (argc < 4) return 2;
    mode = argv[1];
    threads = atoi(argv[2]);
    long ms = atol(argv[3]);
    pthread_t t[256];
    struct timespec a, b, pause = {ms / 1000, ms % 1000 * 1000000};
    long total = 0;
    if (strcmp(mode, "thread") == 0) {
        clock_gettime(CLOCK_MONOTONIC, &a);
        do {
            for (int i = 0; i < threads; i++) pthread_create(&t[i], NULL, nothing, NULL);
            for (int i = 0; i < threads; i++) pthread_join(t[i], NULL);
            total += threads;
            clock_gettime(CLOCK_MONOTONIC, &b);
        } while ((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000 < ms);
    } else {
        for (long i = 0; i < threads; i++)
            if (pthread_create(&t[i], NULL, work, (void *) i)) { perror("pthread_create"); return 1; }
        clock_gettime(CLOCK_MONOTONIC, &a);
        atomic_store(&go, 1);
        nanosleep(&pause, NULL);
        atomic_store(&stop, 1);
        for (int i = 0; i < threads; i++) { pthread_join(t[i], NULL); total += count[i].ops; }
        clock_gettime(CLOCK_MONOTONIC, &b);
    }
    double s = (b.tv_sec - a.tv_sec) + (b.tv_nsec - a.tv_nsec) / 1e9;
    printf("%s %d %.0f\n", mode, threads, total / s);
    return 0;
}
