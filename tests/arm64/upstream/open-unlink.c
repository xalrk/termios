// [T-ish-openat-inode-early-ref] A successful open() must yield a working fd
// even when another process is unlinking and recreating that very path
// concurrently: fstat() on it must succeed (Linux keeps the inode alive; fakefs
// must keep its metadata row until the last close). This is the interleaving
// the 2019 inodes_lock fix (d57b6d26) guards, re-run at high rate.
//
// Build for the guest (static): aarch64-linux-musl-gcc -static -O0 -o race regress_open_unlink_race.c
// Run inside iSH:              ish -f <rootfs> /bin/sh -c 'cat >/tmp/race; chmod +x /tmp/race; /tmp/race' < race
// Exit 0 when every worker saw only clean opens; 1 otherwise.
//
// The race is exercised by work done, not by a fixed number of attempts: an
// ENOENT is a legitimate outcome, and a worker can meet nothing else for a
// whole scheduler slice while the churn process waits for a CPU between its
// unlink and its create (on the runner's own kernel 3000 failed lookups take
// about 3 ms). So each worker keeps trying until it has MIN_OPENS successful
// opens and MIN_ATTEMPTS attempts, and the churn side keeps unlinking and
// recreating until every worker has reported. A worker still short of its
// opens at the deadline is reported as not exercised; that fails the test only
// when the churn side also fell short of MIN_CYCLES, i.e. a creator that could
// not make progress.
//
// An optional argument N first runs N unlink+create cycles with no reader, so
// the churn figures in the stats line can be compared with an uncontended run.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// Independent emulator instances must not race through fakefs metadata owned
// by another test invocation. Each run still has eight contending workers.
static char path[128];
#define PATH path
#define WORKERS 8
#define MIN_ATTEMPTS 3000
#define MIN_OPENS 100
#define MIN_CYCLES 3000
#define DEADLINE_S 60

// Report at most a few failures per worker, then a per-worker summary.
#define REPORT(w, ...) do { if (bad < 3) { printf("worker %d: ", w); printf(__VA_ARGS__); } } while (0)

// What a worker sends the churn process when it is done (one atomic pipe write).
struct result {
    long worker, attempts, opened, bad;
    long enoent_before_open;   // failed lookups before the first successful open
    long longest_enoent_run;   // longest stretch of consecutive failed lookups
};

static long long now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static long long deadline;

static struct result worker(int w) {
    struct result r = { .worker = w };
    int bad = 0;
    long run = 0;
    while (r.attempts < MIN_ATTEMPTS || r.opened < MIN_OPENS) {
        if ((r.attempts & 63) == 0 && now_us() > deadline) break;
        r.attempts++;
        int fd = open(PATH, O_RDONLY);
        if (fd < 0) {
            if (errno == ENOENT) {           // raced the unlink: legitimate
                if (r.opened == 0) r.enoent_before_open++;
                if (++run > r.longest_enoent_run) r.longest_enoent_run = run;
                continue;
            }
            REPORT(w, "open failed: %s\n", strerror(errno)); bad++; continue;
        }
        run = 0;
        r.opened++;
        struct stat st;
        if (fstat(fd, &st) < 0) { REPORT(w, "DOOMED FD: fstat after successful open: %s\n", strerror(errno)); bad++; }
        char b;
        if (read(fd, &b, 1) < 0) { REPORT(w, "read on open fd: %s\n", strerror(errno)); bad++; }
        close(fd);
    }
    if (bad) printf("worker %d: %d bad of %ld opened\n", w, bad, r.opened);
    r.bad = bad;
    return r;
}

// Reads one whole record; returns 1, 0 at end of file, -1 when none is ready.
static int read_result(int fd, struct result *r) {
    size_t got = 0;
    while (got < sizeof(*r)) {
        ssize_t n = read(fd, (char *)r + got, sizeof(*r) - got);
        if (n > 0) { got += n; continue; }
        if (n == 0) return got ? -1 : 0;
        if (errno == EINTR) continue;
        if (errno == EAGAIN && got == 0) return -1;
        if (errno == EAGAIN) continue;       // rest of a record still in flight
        return 0;
    }
    return 1;
}

// One unlink+create cycle of the churn side; returns its length in us.
static long long churn_cycle(long long *unlink_us, long long *create_us) {
    long long t0 = now_us();
    unlink(PATH);
    long long t1 = now_us();
    int f = open(PATH, O_CREAT | O_WRONLY, 0644);
    long long t2 = now_us();
    if (f >= 0) { write(f, "y", 1); close(f); }
    *unlink_us = t1 - t0;
    *create_us = t2 - t1;
    return t2 - t0;
}

int main(int argc, char **argv) {
    char directory[] = "/tmp/ish-open-unlink-XXXXXX";
    if (!mkdtemp(directory)) { perror("mkdtemp"); return 1; }
    snprintf(path, sizeof(path), "%s/file", directory);
    int fd = open(PATH, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0) { perror("create"); return 1; }
    write(fd, "x", 1); close(fd);
    long solo = argc > 1 ? atol(argv[1]) : 0, solo_slow = 0;
    long long solo_max = 0, u, c;
    for (long i = 0; i < solo; i++) {
        long long t = churn_cycle(&u, &c);
        if (t > solo_max) solo_max = t;
        if (t > 5000) solo_slow++;
    }
    int results[2];
    if (pipe(results) < 0) { perror("pipe"); return 1; }
    long long start = now_us();
    deadline = start + DEADLINE_S * 1000000LL;
    pid_t pids[WORKERS];
    for (int w = 0; w < WORKERS; w++) {
        pids[w] = fork();
        if (pids[w] == 0) {
            close(results[0]);
            struct result r = worker(w);
            fflush(stdout); // _exit() would discard the buffered reasons
            write(results[1], &r, sizeof(r));
            _exit(r.bad ? 1 : 0);
        }
    }
    close(results[1]);
    fcntl(results[0], F_SETFL, O_NONBLOCK);
    struct result got[WORKERS];
    int reported[WORKERS] = {0}, done = 0;
    long cycles = 0, slow = 0, slowest_at = 0;
    long long max_unlink = 0, max_create = 0, max_cycle = 0;
    // churn: the deletion side of the race, until every worker has had its opens
    while (done < WORKERS && now_us() <= deadline) {
        long long t = churn_cycle(&u, &c);
        if (u > max_unlink) max_unlink = u;
        if (c > max_create) max_create = c;
        if (t > max_cycle) { max_cycle = t; slowest_at = cycles; }
        if (t > 5000) slow++;
        cycles++;
        if ((cycles & 63) == 0) {
            struct result r;
            while (read_result(results[0], &r) == 1)
                if (r.worker >= 0 && r.worker < WORKERS && !reported[r.worker]) {
                    got[r.worker] = r; reported[r.worker] = 1; done++;
                }
        }
    }
    long long churn_us = now_us() - start;
    fcntl(results[0], F_SETFL, 0);
    struct result r;
    while (done < WORKERS && read_result(results[0], &r) == 1)
        if (r.worker >= 0 && r.worker < WORKERS && !reported[r.worker]) {
            got[r.worker] = r; reported[r.worker] = 1; done++;
        }
    int fails = 0, unexercised = 0;
    for (int w = 0; w < WORKERS; w++) {
        int st; waitpid(pids[w], &st, 0);
        int failed = !WIFEXITED(st) || WEXITSTATUS(st);
        if (WIFSIGNALED(st)) printf("worker %d: killed by signal %d\n", w, WTERMSIG(st));
        if (!reported[w]) {
            printf("worker %d: exited without a report\n", w);
            failed = 1;
        } else if (got[w].opened < MIN_OPENS) {
            printf("worker %d: not exercised: %ld of %d opens in %ld attempts before the %ds deadline\n",
                   w, got[w].opened, MIN_OPENS, got[w].attempts, DEADLINE_S);
            unexercised++;
        }
        fails += failed;
    }
    printf("open-unlink-stats: cycles=%ld churn_ms=%lld max_unlink_us=%lld max_create_us=%lld max_cycle_us=%lld"
           " slowest_cycle=%ld cycles_over_5ms=%ld",
           cycles, churn_us / 1000, max_unlink, max_create, max_cycle, slowest_at, slow);
    if (solo)
        printf(" solo_cycles=%ld solo_max_cycle_us=%lld solo_over_5ms=%ld", solo, solo_max, solo_slow);
    printf(" enoent_before_open=");
    for (int w = 0; w < WORKERS; w++) printf("%s%ld", w ? "," : "", reported[w] ? got[w].enoent_before_open : -1);
    printf(" longest_enoent_run=");
    for (int w = 0; w < WORKERS; w++) printf("%s%ld", w ? "," : "", reported[w] ? got[w].longest_enoent_run : -1);
    printf(" opened=");
    for (int w = 0; w < WORKERS; w++) printf("%s%ld", w ? "," : "", reported[w] ? got[w].opened : -1);
    printf("\n");
    unlink(PATH);
    rmdir(directory);
    int starved = unexercised && cycles < MIN_CYCLES;
    if (starved)
        printf("open_unlink_race: churn made only %ld of %d cycles in %lld ms while %d workers waited: creator starved\n",
               cycles, MIN_CYCLES, churn_us / 1000, unexercised);
    else if (unexercised)
        printf("open_unlink_race: %d workers not exercised although the churn ran %ld cycles\n", unexercised, cycles);
    printf("open_unlink_race: %d/%d workers clean\n", WORKERS - fails, WORKERS);
    return fails || starved ? 1 : 0;
}
