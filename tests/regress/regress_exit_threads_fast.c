// A process with threads ends as soon as its threads have: exit_group no
// longer looks for them every 10 ms and then sleeps 50 ms more, so every
// threaded program took 60 ms or more to end. Each round forks a child
// with threads waiting on a condition variable, in a pipe read, in a sleep
// and in a busy loop; the child notes the time and calls exit(5), and the
// parent takes the time its waitpid returns. Each round also times a child
// without threads, the baseline, so that a loaded machine slows both: the
// median of 15 rounds must be under the baseline's median plus 40 ms (the
// fixed 60 ms is well over it), and every child must exit with status 5.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static long long now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int pipe_rd;
static pthread_barrier_t started;

static void *cond_waiter(void *arg) {
    (void) arg;
    pthread_barrier_wait(&started);
    pthread_mutex_lock(&lock);
    for (;;)
        pthread_cond_wait(&cond, &lock);
    return NULL;
}

static void *reader(void *arg) {
    (void) arg;
    pthread_barrier_wait(&started);
    char c;
    for (;;)
        if (read(pipe_rd, &c, 1) == 0)
            pause();
    return NULL;
}

static void *sleeper(void *arg) {
    (void) arg;
    pthread_barrier_wait(&started);
    for (;;)
        sleep(100);
    return NULL;
}

static void *spinner(void *arg) {
    (void) arg;
    pthread_barrier_wait(&started);
    volatile unsigned long n = 0;
    for (;;)
        n++;
    return NULL;
}

static int cmp(const void *a, const void *b) {
    long long x = *(const long long *) a, y = *(const long long *) b;
    return (x > y) - (x < y);
}

static long long median_of(const long long *values, int count) {
    long long sorted[count];
    for (int i = 0; i < count; i++)
        sorted[i] = values[i];
    qsort(sorted, count, sizeof(sorted[0]), cmp);
    return sorted[count / 2];
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    enum { ROUNDS = 15 };
    long long ms10[ROUNDS], base10[ROUNDS];
    int failures = 0;
    for (int run = 0; run < 2 * ROUNDS; run++) {
        int round = run / 2, threads = run % 2 == 0;
        int times[2], idle[2];
        if (pipe(times) != 0 || pipe(idle) != 0)
            return 2;
        pid_t child = fork();
        if (child == 0) {
            if (threads) {
                pipe_rd = idle[0];
                pthread_barrier_init(&started, NULL, 9);
                void *(*kinds[])(void *) = {cond_waiter, reader, sleeper, spinner};
                pthread_t t;
                for (int i = 0; i < 8; i++)
                    pthread_create(&t, NULL, kinds[i % 4], NULL);
                pthread_barrier_wait(&started);
            }
            usleep(20000);
            long long t0 = now_us();
            if (write(times[1], &t0, sizeof(t0)) != sizeof(t0))
                _exit(3);
            exit(5);
        }
        close(times[1]);
        long long t0 = 0;
        if (read(times[0], &t0, sizeof(t0)) != sizeof(t0))
            t0 = now_us();
        int status = 0;
        waitpid(child, &status, 0);
        long long t1 = now_us();
        close(times[0]);
        close(idle[0]);
        close(idle[1]);
        (threads ? ms10 : base10)[round] = (t1 - t0) / 100;
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 5) {
            printf("  FAIL  round %d%s: status %#x\n", round, threads ? "" : " (no threads)", status);
            failures++;
        }
    }
    long long median = median_of(ms10, ROUNDS), base = median_of(base10, ROUNDS);
    printf("    exit with 8 threads: median %lld.%lld ms; without threads: median %lld.%lld ms\n",
            median / 10, median % 10, base / 10, base % 10);
    int fast = median < base + 400;
    printf("  %s  the median exit with threads takes under 40 ms more than without\n",
            fast ? "PASS" : "FAIL");
    failures += !fast;
    printf("exit-threads-fast: %d failure(s)\n", failures);
    return failures != 0;
}
