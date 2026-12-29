// Runs the Darwin code of fs/real.c and fs/fake.c, cut out by the job, on a Mac.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/attr.h>
typedef int64_t off_t_;
struct fd { int real_fd; int flags; };
#define O_APPEND_ 02000
#define FALLOC_FL_KEEP_SIZE_ 1
#define FALLOC_FL_PUNCH_HOLE_ 2
#define FALLOC_FL_ZERO_RANGE_ 0x10
#define _EOPNOTSUPP -95
#define MAX_NAME 256
static int errno_map(void) { return -errno; }
#include "cut.h"
static int bad;
#define CHECK(c, what) do { if (!(c)) bad = 1; printf("%s %s (errno %d)\n", (c) ? "ok  " : "FAIL", what, errno); } while (0)
int main(void) {
    static char full[256 * 1024], got[256 * 1024], want[256 * 1024];
    memset(full, 'x', sizeof(full)), memcpy(want, full, sizeof(full));
    int n = open("holes", O_RDWR | O_CREAT | O_TRUNC, 0600);
    struct fd fd = {.real_fd = n};
    struct stat a, b;
    CHECK(write(n, full, sizeof(full)) == sizeof(full) && fsync(n) == 0 && fstat(n, &a) == 0, "write");
    int res = realfs_fallocate(&fd, FALLOC_FL_PUNCH_HOLE_, 10000, 100000);
    memset(want + 10000, 0, 100000);
    printf("punch %d\n", res);
    CHECK(res == 0 && pread(n, got, sizeof(got), 0) == sizeof(got) && memcmp(got, want, sizeof(got)) == 0, "zeros in the hole only");
    fsync(n), fstat(n, &b);
    CHECK(b.st_blocks < a.st_blocks && b.st_size == a.st_size, "room given back");
    off_t hole = lseek(n, 0, SEEK_HOLE), data = lseek(n, 50000, SEEK_DATA);
    printf("hole at %lld, data at %lld\n", (long long) hole, (long long) data);
    CHECK(hole >= 10000 && hole < 30000 && data > 90000 && data <= 110000, "SEEK_HOLE and SEEK_DATA");
    fstat(n, &a);
    res = realfs_fallocate(&fd, 0, 0, 1 << 20);
    fstat(n, &b);
    printf("reserve %d, blocks %lld to %lld\n", res, (long long) a.st_blocks, (long long) b.st_blocks);
    CHECK(res == 0 && b.st_size == a.st_size && b.st_blocks > a.st_blocks, "room taken, same size");
    CHECK(realfs_fallocate(&fd, 0, 0, (off_t) 1 << 50) == -ENOSPC, "too much room");
    // caf\u00e9 in both normal forms.
    int one = open("caf\xc3\xa9", O_RDWR | O_CREAT | O_EXCL, 0600), two = open("cafe\xcc\x81", O_RDWR);
    CHECK(one >= 0 && two >= 0, "both forms find one file");
    CHECK(!host_name_differs(one, "/d/caf\xc3\xa9"), "the name it was made with");
    CHECK(host_name_differs(two, "/d/cafe\xcc\x81"), "the other form");
    char name[256];
    memset(name, 'n', 255), name[255] = 0;
    one = open(name, O_RDWR | O_CREAT, 0600);
    CHECK(one >= 0 && !host_name_differs(one, name), "a name of 255 bytes");
    puts(bad ? "mac: FAILED" : "mac: ok");
    return bad;
}
