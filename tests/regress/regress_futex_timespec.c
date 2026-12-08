// futex waits check their timespec as Linux does: EINVAL for nanoseconds
// out of range or negative seconds, before the futex word is compared.
// iSH waited (or failed with EAGAIN) instead.
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

// From the Linux UAPI, named here: the test toolchain has no kernel headers.
#define FUTEX_WAIT_ 0
#define FUTEX_WAIT_BITSET_ 9
#define FUTEX_PRIVATE_FLAG_ 128

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static long futex(uint32_t *addr, int op, uint32_t val, struct timespec *ts, uint32_t val3) {
    return syscall(SYS_futex, addr, op, val, ts, NULL, val3);
}

int main(void) {
    alarm(30);
    setvbuf(stdout, NULL, _IONBF, 0);
    uint32_t word = 7;
    struct timespec bad[] = {{0, 1000000000}, {0, -1}, {-1, 0}, {-5, 500}};
    char what[120];
    for (int i = 0; i < 4; i++) {
        for (int bitset = 0; bitset < 2; bitset++) {
            int op = (bitset ? FUTEX_WAIT_BITSET_ : FUTEX_WAIT_) | FUTEX_PRIVATE_FLAG_;
            // The word matches: without the check this would wait.
            errno = 0;
            long r = futex(&word, op, 7, &bad[i], 0xffffffff);
            snprintf(what, sizeof(what), "%s {%ld, %ld}, word matching: EINVAL (%ld, %d)",
                     bitset ? "FUTEX_WAIT_BITSET" : "FUTEX_WAIT", (long) bad[i].tv_sec, bad[i].tv_nsec, r, errno);
            check(r < 0 && errno == EINVAL, what);
            errno = 0;
            r = futex(&word, op, 8, &bad[i], 0xffffffff);
            snprintf(what, sizeof(what), "%s {%ld, %ld}, word not matching: EINVAL (%ld, %d)",
                     bitset ? "FUTEX_WAIT_BITSET" : "FUTEX_WAIT", (long) bad[i].tv_sec, bad[i].tv_nsec, r, errno);
            check(r < 0 && errno == EINVAL, what);
        }
    }
    // A valid short timeout still times out.
    struct timespec ok = {0, 10 * 1000000};
    errno = 0;
    long r = futex(&word, FUTEX_WAIT_ | FUTEX_PRIVATE_FLAG_, 7, &ok, 0);
    check(r < 0 && errno == ETIMEDOUT, "a 10 ms timeout: ETIMEDOUT");
    printf("futex-timespec: %d failure(s)\n", failures);
    return failures != 0;
}
