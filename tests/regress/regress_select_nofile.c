// select with an nfds that a raised RLIMIT_NOFILE allows. The emulator put
// six descriptor sets of BITS_SIZE(nfds) bytes on the host stack, bounded
// only by RLIMIT_NOFILE, which root may raise without limit there: an nfds
// near 2^30 asked for 768 MiB of stack. Sets beyond FD_SETSIZE now come
// from the heap, and an nfds above 2^20 (Linux's default fs.nr_open, past
// which Linux has no descriptors) fails with EINVAL. On Linux itself the
// limit cannot be raised past fs.nr_open, so the large cases run only where
// setrlimit allowed it. poll had the same stack arrays, one entry per
// pollfd, and gets the same bounds.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/syscall.h>
#include <unistd.h>

#define NR_OPEN_DEFAULT (1 << 20)

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
    if (!ok)
        failures++;
}

// The raw call: libc's FD_SET macros stop at FD_SETSIZE.
static long raw_select(long nfds, void *r, void *w, void *x) {
    struct timespec zero = {0, 0};
    return syscall(SYS_pselect6, nfds, r, w, x, &zero, NULL);
}

static void set_bit(unsigned char *set, int fd) { set[fd / 8] |= 1u << (fd % 8); }
static int test_bit(const unsigned char *set, int fd) { return (set[fd / 8] >> (fd % 8)) & 1; }

// A pipe with data, moved to descriptor high (when the limit allows), and
// selected for reading with nfds = nfds.
static void ready_pipe(long nfds, int high) {
    char what[200];
    int p[2];
    if (pipe(p) != 0 || write(p[1], "x", 1) != 1) {
        check(0, "pipe");
        return;
    }
    int fd = p[0];
    if (high != fd) {
        if (dup2(p[0], high) != high) {
            snprintf(what, sizeof(what), "dup2 to %d: %s", high, strerror(errno));
            check(0, what);
            close(p[0]);
            close(p[1]);
            return;
        }
        close(p[0]);
        fd = high;
    }
    size_t size = nfds / 8 + 1;
    unsigned char *r = calloc(1, size), *w = calloc(1, size), *x = calloc(1, size);
    set_bit(r, fd);
    set_bit(w, p[1]);
    errno = 0;
    long n = raw_select(nfds, r, w, x);
    snprintf(what, sizeof(what), "select(%ld) with a readable pipe at %d: %ld (%s)", nfds, fd, n,
        n < 0 ? strerror(errno) : "ok");
    check(n == 2 && test_bit(r, fd) && test_bit(w, p[1]), what);
    free(r);
    free(w);
    free(x);
    close(fd);
    close(p[1]);
}

// nfds pollfds, all -1 except one readable pipe in the last entry.
static void poll_many(long nfds) {
    char what[160];
    int p[2];
    if (pipe(p) != 0 || write(p[1], "x", 1) != 1) {
        check(0, "pipe");
        return;
    }
    struct pollfd *fds = calloc(nfds, sizeof(*fds));
    for (long i = 0; i < nfds; i++)
        fds[i].fd = -1;
    fds[nfds - 1].fd = p[0];
    fds[nfds - 1].events = POLLIN;
    errno = 0;
    int n = poll(fds, nfds, 0);
    snprintf(what, sizeof(what), "poll(%ld entries) with a readable pipe: %d (%s)", nfds, n, n < 0 ? strerror(errno) : "ok");
    check(n == 1 && fds[nfds - 1].revents == POLLIN, what);
    free(fds);
    close(p[0]);
    close(p[1]);
}

int main(void) {
    struct rlimit rl;
    getrlimit(RLIMIT_NOFILE, &rl);
    struct rlimit big = {1UL << 30, 1UL << 30};
    if (setrlimit(RLIMIT_NOFILE, &big) == 0) {
        printf("  RLIMIT_NOFILE raised to 2^30\n");
    } else {
        printf("  RLIMIT_NOFILE stays at %llu (%s)\n", (unsigned long long) rl.rlim_max, strerror(errno));
        rl.rlim_cur = rl.rlim_max;
        setrlimit(RLIMIT_NOFILE, &rl);
    }
    getrlimit(RLIMIT_NOFILE, &rl);
    long limit = rl.rlim_cur > (1UL << 30) ? (1L << 30) : (long) rl.rlim_cur;

    ready_pipe(64, 64 - 1);
    // Beyond FD_SETSIZE: sets from the heap, up to 2^20 descriptors.
    long big_nfds = limit < NR_OPEN_DEFAULT ? limit : NR_OPEN_DEFAULT;
    if (big_nfds > 1024) {
        ready_pipe(big_nfds, big_nfds - 1);
        poll_many(big_nfds);
    } else
        printf("  skip  select above FD_SETSIZE: RLIMIT_NOFILE is %ld\n", limit);

    if (limit > NR_OPEN_DEFAULT) {
        char what[120];
        long sizes[] = {NR_OPEN_DEFAULT + 1, limit};
        for (int i = 0; i < 2; i++) {
            errno = 0;
            long n = raw_select(sizes[i], NULL, NULL, NULL);
            snprintf(what, sizeof(what), "select(%ld) past 2^20: EINVAL (got %ld, %s)", sizes[i], n, strerror(errno));
            check(n == -1 && errno == EINVAL, what);
            errno = 0;
            n = poll(NULL, sizes[i], 0);
            snprintf(what, sizeof(what), "poll(%ld entries) past 2^20: EINVAL (got %ld, %s)", sizes[i], n, strerror(errno));
            check(n == -1 && errno == EINVAL, what);
        }
    }
    printf("select-nofile: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
