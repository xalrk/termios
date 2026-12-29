// mmap with an address hint that is not page-aligned and no MAP_FIXED maps
// the memory (Linux rounds the hint up to a page); with MAP_FIXED it is
// EINVAL. iSH refused the unaligned hint with EINVAL.
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

int main(void) {
    long page = sysconf(_SC_PAGESIZE);
    // A free spot: map and unmap to find one.
    char *spot = mmap(NULL, 4 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (spot == MAP_FAILED)
        return 2;
    munmap(spot, 4 * page);

    char *hint = spot + page + 123;
    char *p = mmap(hint, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int e = errno;
    printf("    unaligned hint %p: %p\n", (void *) hint, p == MAP_FAILED ? NULL : (void *) p);
    check(p != MAP_FAILED, "an unaligned hint without MAP_FIXED maps");
    if (p != MAP_FAILED) {
        check(((uintptr_t) p & (page - 1)) == 0, "at a page-aligned address");
        p[0] = 1;
        p[page - 1] = 2;
        check(p[0] == 1 && p[page - 1] == 2, "that can be written");
        munmap(p, page);
    } else {
        printf("    errno %d\n", e);
    }

    errno = 0;
    p = mmap(hint, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    check(p == MAP_FAILED && errno == EINVAL, "an unaligned address with MAP_FIXED: EINVAL");

    printf("mmap-hint: %d failure(s)\n", failures);
    return failures != 0;
}
