// A file truncated to nothing and grown back, over and over, while other
// threads run the instructions that the interpreter performs in its C
// memory helpers (atomics, CAS, CASP, exclusive pairs, structure loads and
// stores, accesses across a page, DC ZVA) on a shared mapping of it. Each
// access must either complete or give its thread SIGBUS, and the process
// must finish. In the emulator, a helper that checked the page and then
// touched it could find it truncated in between and end the emulator.
// Bounded by the number of truncations, not by time.
//   truncate-race DIR ROUNDS
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#define PG 4096
#define HAMMERS 3
static char *p;  // the file mapped 2 pages
static volatile int done;
static __thread sigjmp_buf env;
static long ops[HAMMERS], faults[HAMMERS];

static void on_bus(int sig) {
    (void) sig;
    siglongjmp(env, 1);
}

static void step(int k) {
    char *q = p;
    uint64_t one = 1, old, a = 0, b = 0;
    switch (k) {
        case 0: __asm__ volatile("ldaddal %x1, %x0, [%2]" : "=&r"(old) : "r"(one), "r"(q) : "memory"); break;
        case 1: __asm__ volatile("ldaddh %w1, %w0, [%2]" : "=&r"(old) : "r"(one), "r"(q + 8) : "memory"); break;
        case 2: __asm__ volatile("ldsmaxb %w1, %w0, [%2]" : "=&r"(old) : "r"(one), "r"(q + 10) : "memory"); break;
        case 3: __asm__ volatile("swpal %w1, %w0, [%2]" : "=&r"(old) : "r"(one), "r"(q + 12) : "memory"); break;
        case 4: old = 0; __asm__ volatile("casal %x0, %x1, [%2]" : "+&r"(old) : "r"(one), "r"(q + 16) : "memory"); break;
        case 5: {
            uint32_t value, status;
            __asm__ volatile("1: ldxr %w0, [%2]\n add %w0, %w0, #1\n stxr %w1, %w0, [%2]\n cbnz %w1, 1b"
                             : "=&r"(value), "=&r"(status) : "r"(q + 24) : "memory");
            break;
        }
        case 6: {
            register uint64_t s0 __asm__("x4") = 0, s1 __asm__("x5") = 0, t0 __asm__("x6") = 1, t1 __asm__("x7") = 2;
            __asm__ volatile("caspal x4, x5, x6, x7, [%4]" : "+r"(s0), "+r"(s1), "+r"(t0), "+r"(t1) : "r"(q + 32) : "memory");
            break;
        }
        case 7: {
            uint32_t status;
            __asm__ volatile("1: ldxp %0, %1, [%3]\n add %0, %0, #1\n stxp %w2, %0, %1, [%3]\n cbnz %w2, 1b"
                             : "=&r"(a), "=&r"(b), "=&r"(status) : "r"(q + 48) : "memory");
            break;
        }
        case 8: __asm__ volatile("ldr %0, [%1]" : "=r"(old) : "r"(q + PG - 3) : "memory"); break;
        case 9: __asm__ volatile("str %0, [%1]" : : "r"(one), "r"(q + PG - 5) : "memory"); break;
        case 10: __asm__ volatile("ld4 {v0.16b, v1.16b, v2.16b, v3.16b}, [%0]" : : "r"(q + 64) : "v0", "v1", "v2", "v3", "memory"); break;
        case 11: __asm__ volatile("st4 {v0.16b, v1.16b, v2.16b, v3.16b}, [%0]" : : "r"(q + 128) : "v0", "v1", "v2", "v3", "memory"); break;
        case 12: __asm__ volatile("dc zva, %0" : : "r"(q + 256) : "memory"); break;
        default: __asm__ volatile("ldp %0, %1, [%2]" : "=&r"(a), "=&r"(b) : "r"(q + PG - 8) : "memory"); break;
    }
}
#define STEPS 14

static void *hammer(void *arg) {
    long k = (long) arg;
    volatile long n = 0, f = 0, i = 0;
    if (sigsetjmp(env, 0))
        f++;
    while (!done) {
        step((int) (i++ % STEPS));
        n++;
    }
    ops[k] = n;
    faults[k] = f;
    return NULL;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc != 3) {
        fprintf(stderr, "usage: truncate-race DIR ROUNDS\n");
        return 2;
    }
    long rounds = atol(argv[2]);
    char path[512];
    snprintf(path, sizeof(path), "%s/truncate-race-file", argv[1]);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || ftruncate(fd, 2 * PG) != 0) {
        perror("file");
        return 1;
    }
    p = mmap(NULL, 2 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    // SA_NODEFER: the handler leaves with siglongjmp, which does not restore
    // the mask; SIGBUS must stay unblocked for the next fault.
    struct sigaction sa = {0};
    sa.sa_handler = on_bus;
    sa.sa_flags = SA_NODEFER;
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
    pthread_t threads[HAMMERS];
    for (long k = 0; k < HAMMERS; k++)
        pthread_create(&threads[k], NULL, hammer, (void *) k);
    for (long i = 0; i < rounds; i++) {
        if (ftruncate(fd, 0) != 0 || ftruncate(fd, 2 * PG) != 0) {
            perror("ftruncate");
            return 1;
        }
    }
    done = 1;
    long total = 0, total_faults = 0;
    for (long k = 0; k < HAMMERS; k++) {
        pthread_join(threads[k], NULL);
        total += ops[k];
        total_faults += faults[k];
    }
    unlink(path);
    printf("truncate-race-ok rounds %ld, accesses %ld, SIGBUS %ld\n", rounds, total, total_faults);
    return 0;
}
