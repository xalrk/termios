// What a round trip between two threads costs with each thing the host has
// to wait on.
#define _GNU_SOURCE
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#ifdef __linux__
#include <sys/eventfd.h>
#include <sys/epoll.h>
#include <stdint.h>
#endif
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
enum { N = 50000 };
static pthread_mutex_t m[2] = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER};
static pthread_cond_t c[2] = {PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER};
static int full[2], p[2][2], how, spin;
static void put(int i) {
    char x = 0;
    if (how == 0 || how == 3) { write(p[i][1], &x, 1); return; }
#ifdef __linux__
    if (how == 4) { uint64_t one = 1; write(p[i][1], &one, 8); return; }
#endif
    pthread_mutex_lock(&m[i]); __atomic_store_n(&full[i], 1, __ATOMIC_RELEASE);
    if (how == 1) pthread_cond_broadcast(&c[i]);
    pthread_mutex_unlock(&m[i]);
    if (how == 2) pthread_cond_broadcast(&c[i]);
}
static void take(int i) {
    char x[8];
    if (how == 0) { read(p[i][0], x, 1); return; }
    if (how == 3) { struct pollfd f = {.fd = p[i][0], .events = POLLIN}; poll(&f, 1, 1000); read(p[i][0], x, 1); return; }
    if (how == 4) { read(p[i][0], x, 8); return; }
    if (spin) { double end = now() + spin / 1e6; while (!__atomic_load_n(&full[i], __ATOMIC_ACQUIRE) && now() < end) ; }
    pthread_mutex_lock(&m[i]);
    while (!full[i]) pthread_cond_wait(&c[i], &m[i]);
    full[i] = 0; pthread_mutex_unlock(&m[i]);
}
static void *other(void *a) { for (int i = 0; i < N; i++) { take(0); put(1); } return a; }
int main(void) {
    static const char *const names[] = {"pipe", "condition, locked", "condition, unlocked", "pipe with poll", "eventfd"};
    for (int k = 0; k < 2; k++) for (how = 0; how < 5; how++) for (spin = 0; spin <= (how == 2 ? 20 : 0); spin += 10) {
        full[0] = full[1] = 0;
        for (int i = 0; i < 2; i++) {
#ifdef __linux__
            if (how == 4) { p[i][0] = p[i][1] = eventfd(0, 0); continue; }
#else
            if (how == 4) return 0;
#endif
            pipe(p[i]);
        }
        pthread_t t; double s = now(); pthread_create(&t, NULL, other, NULL);
        for (int i = 0; i < N; i++) { put(0); take(1); }
        pthread_join(t, NULL);
        printf("%-20s spin %2d %6.2f us a round\n", names[how], spin, (now() - s) / N * 1e6);
        for (int i = 0; i < 2; i++) { close(p[i][0]); if (p[i][1] != p[i][0]) close(p[i][1]); }
    }
    return 0;
}
