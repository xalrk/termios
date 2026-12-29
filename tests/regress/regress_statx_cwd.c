// statx(AT_FDCWD, "", AT_EMPTY_PATH) describes the working directory, as on
// Linux. The emulator took AT_FDCWD for a descriptor there and crashed.
// The raw system call: older musl has no statx wrapper.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef AT_EMPTY_PATH
#define AT_EMPTY_PATH 0x1000
#endif

// struct statx from the Linux UAPI, up to the fields read here.
struct statx_head {
    uint32_t mask, blksize;
    uint64_t attributes;
    uint32_t nlink, uid, gid;
    uint16_t mode, spare0;
    uint64_t ino;
};

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

int main(void) {
    struct stat cwd;
    check(chdir("/tmp") == 0 && stat(".", &cwd) == 0, "chdir /tmp");
    union {
        struct statx_head head;
        char whole[256];
    } sx;
    memset(&sx, 0, sizeof(sx));
    long r = syscall(SYS_statx, AT_FDCWD, "", AT_EMPTY_PATH, 0x7ff /* STATX_BASIC_STATS */, &sx);
    check(r == 0, "statx(AT_FDCWD, \"\", AT_EMPTY_PATH) succeeds");
    check(r == 0 && S_ISDIR(sx.head.mode) && sx.head.ino == cwd.st_ino, "it describes the working directory");
    printf("statx-cwd: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
