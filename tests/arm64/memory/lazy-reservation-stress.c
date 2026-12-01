// Stress for first writes into a large lazy MAP_NORESERVE reservation.
//
// Writer threads stream 48-byte post-indexed ST3 stores into fresh 2 MiB
// chunks of an 8 GiB MAP_NORESERVE mapping, starting at the chunk boundary or
// crossing into it from the previous chunk. At the same time other threads
// munmap/mmap(MAP_FIXED), mprotect and madvise(MADV_DONTNEED) other chunks of
// the same reservation (which splits the emulator's reservation list) and
// allocate and free large heaps. Each written chunk is read back.
//
// Usage: lazy-reservation-stress [seconds]        (default 20)
//        lazy-reservation-stress cap               map 3.75 GiB of ordinary
//            anonymous memory without touching it, then write 512 MiB into the
//            lazy reservation. Linux overcommits both; the emulator charges
//            the untouched mapping against its anonymous page cap.
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define CHUNK (2UL << 20)
#define RES_SIZE (8UL << 30)
#define DISTURB_ZONE 256 // chunks at the top, never written by writers
#define WRITERS 4
#define STREAM_BYTES (48UL * 683) // a little over 32 KiB

static char *base;
static size_t nchunks;
static atomic_ulong next_chunk;
static atomic_int stop;
static atomic_ulong chunks_written, disturb_ops, heap_ops;
static atomic_ulong current[WRITERS]; // chunk each writer works on

static void die(const char *what, size_t chunk) {
    printf("lazy-stress-fail %s chunk=%zu errno=%d\n", what, chunk, errno);
    fflush(stdout);
    _exit(2);
}

// n post-indexed 48-byte ST3 stores starting at p, the same store shape as the
// SIMD loop in the original report.
static void st3_stream(char *p, size_t n, uint8_t seed) {
    __asm__ volatile(
        "dup v1.16b, %w[a]\n\t"
        "dup v2.16b, %w[b]\n\t"
        "dup v3.16b, %w[c]\n\t"
        "1:\n\t"
        "st3 {v1.16b, v2.16b, v3.16b}, [%[p]], #48\n\t"
        "subs %[n], %[n], #1\n\t"
        "b.ne 1b\n\t"
        : [p] "+r"(p), [n] "+r"(n)
        : [a] "r"((unsigned)seed), [b] "r"((unsigned)(seed + 1)), [c] "r"((unsigned)(seed + 2))
        : "v1", "v2", "v3", "memory", "cc");
}

static void write_chunk(size_t c) {
    char *chunk = base + c * CHUNK;
    uint8_t seed = (uint8_t)(c * 7 + 1);
    char *start;
    switch (c % 3) {
    case 0: start = chunk; break;                    // first store at the boundary
    case 1: chunk[-4096] = 1; start = chunk - 24; break; // cross from a committed page
    default: start = chunk - 24; break;              // cross from an uncommitted page
    }
    st3_stream(start, STREAM_BYTES / 48, seed);
    // ST3 interleaves: byte 3k is from v1, 3k+1 from v2, 3k+2 from v3.
    size_t off = (size_t)(chunk - start);
    for (size_t i = 0; i < 4096; i++) {
        size_t k = off + i;
        uint8_t want = (uint8_t)(seed + (k % 3));
        if ((uint8_t)chunk[i] != want)
            die("readback", c);
    }
}

static void *writer(void *arg) {
    size_t id = (uintptr_t)arg;
    while (!atomic_load(&stop)) {
        size_t c = atomic_fetch_add(&next_chunk, 1) + 1;
        atomic_store(&current[id], c);
        if (c >= nchunks - DISTURB_ZONE - 1)
            break;
        write_chunk(c);
        atomic_fetch_add(&chunks_written, 1);
    }
    return NULL;
}

static uint64_t rng(uint64_t *s) {
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return *s;
}

static void *disturber(void *arg) {
    uint64_t s = 0x9e3779b97f4a7c15ull ^ (uintptr_t)arg;
    while (!atomic_load(&stop)) {
        // Neighbours of the chunks the writers touch now, in the zone they
        // never write, and chunks they have finished.
        // Finished chunks lie below every chunk a writer works on (a writer
        // also stores into the last page of the chunk before its own).
        size_t c, low = atomic_load(&next_chunk);
        for (int i = 0; i < WRITERS; i++) {
            size_t w = atomic_load(&current[i]);
            if (w < low) low = w;
        }
        if ((rng(&s) & 1) || low < 8)
            c = nchunks - 1 - rng(&s) % (DISTURB_ZONE - 1);
        else
            c = 1 + rng(&s) % (low - 4);
        // Each disturber owns every other chunk, so one never munmaps a
        // chunk between another's munmap and mmap (Linux would fail that too).
        c = (c & ~(size_t)1) | (((uintptr_t)arg - 1) & 1);
        char *p = base + c * CHUNK;
        switch (rng(&s) % 4) {
        case 0:
            if (madvise(p, CHUNK, MADV_DONTNEED)) die("madvise", c);
            break;
        case 1:
            if (mprotect(p, CHUNK, PROT_NONE)) die("mprotect-none", c);
            if (mprotect(p, CHUNK, PROT_READ | PROT_WRITE)) die("mprotect-rw", c);
            break;
        case 2:
            if (mmap(p, CHUNK, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED)
                die("mmap-fixed", c);
            break;
        default:
            if (munmap(p, CHUNK)) die("munmap", c);
            if (mmap(p, CHUNK, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED)
                die("remap", c);
            break;
        }
        atomic_fetch_add(&disturb_ops, 1);
    }
    return NULL;
}

static void *heap_churn(void *arg) {
    (void)arg;
    while (!atomic_load(&stop)) {
        size_t len = 96UL << 20;
        char *h = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (h == MAP_FAILED) die("heap-mmap", 0);
        for (size_t i = 0; i < (8UL << 20); i += 4096) h[i] = (char)i;
        void *m = malloc(24UL << 20);
        if (m == NULL) die("malloc", 0);
        memset(m, 1, 1UL << 20);
        free(m);
        if (munmap(h, len)) die("heap-munmap", 0);
        atomic_fetch_add(&heap_ops, 1);
    }
    return NULL;
}

static void map_reservation(void) {
    base = mmap(NULL, RES_SIZE, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (base == MAP_FAILED) die("reserve", 0);
    // Align the chunk grid to 2 MiB like the allocator in the report.
    char *aligned = (char *)(((uintptr_t)base + CHUNK - 1) & ~(CHUNK - 1));
    nchunks = (RES_SIZE - (size_t)(aligned - base)) / CHUNK;
    base = aligned;
}

static int run_cap(void) {
    map_reservation();
    size_t big = (15UL << 30) / 4; // 3.75 GiB, never touched
    char *b = mmap(NULL, big, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (b == MAP_FAILED) die("cap-mmap", 0);
    printf("lazy-stress cap: mapped %zu MiB untouched, writing 512 MiB lazily\n", big >> 20);
    fflush(stdout);
    for (size_t c = 1; c <= 256; c++) {
        write_chunk(c * 3); // case 0: first store exactly at the chunk boundary
        // Commit the rest of the chunk too, 2 MiB per step.
        for (size_t off = 4096; off < CHUNK; off += 4096) base[c * 3 * CHUNK + off] = 1;
    }
    printf("lazy-stress-cap-ok\n");
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && strcmp(argv[1], "cap") == 0)
        return run_cap();
    int seconds = argc > 1 ? atoi(argv[1]) : 20;
    map_reservation();
    pthread_t w[WRITERS], d[2], h;
    for (int i = 0; i < WRITERS; i++) pthread_create(&w[i], NULL, writer, (void *)(uintptr_t)i);
    for (int i = 0; i < 2; i++) pthread_create(&d[i], NULL, disturber, (void *)(uintptr_t)(i + 1));
    pthread_create(&h, NULL, heap_churn, NULL);
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        usleep(100000);
        clock_gettime(CLOCK_MONOTONIC, &t);
        if (t.tv_sec - t0.tv_sec >= seconds) break;
        if (atomic_load(&next_chunk) >= nchunks - DISTURB_ZONE - 1) break;
    }
    atomic_store(&stop, 1);
    for (int i = 0; i < WRITERS; i++) pthread_join(w[i], NULL);
    for (int i = 0; i < 2; i++) pthread_join(d[i], NULL);
    pthread_join(h, NULL);
    printf("lazy-stress-ok chunks=%lu disturb=%lu heap=%lu\n",
           (unsigned long)atomic_load(&chunks_written), (unsigned long)atomic_load(&disturb_ops),
           (unsigned long)atomic_load(&heap_ops));
    return 0;
}
