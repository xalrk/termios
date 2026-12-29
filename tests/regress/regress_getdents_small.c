// getdents64 with a buffer too small for the next entry fails with EINVAL,
// as on Linux, and the entry is still there for a larger buffer. iSH
// returned 0, the end of the directory, so the listing came back empty.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

// The kernel's record (musl has no struct dirent64).
struct linux_dirent64_ {
    unsigned long long d_ino;
    long long d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[];
};

static long getdents64_(int fd, void *buf, size_t size) {
    return syscall(SYS_getdents64, fd, buf, size);
}

// Counts the entries named like the files made below in a listing.
static int count_ours(char *buf, long n) {
    int found = 0;
    for (long off = 0; off < n;) {
        struct linux_dirent64_ *d = (struct linux_dirent64_ *) (buf + off);
        if (strncmp(d->d_name, "entry-with-a-long-name-", 23) == 0)
            found++;
        off += d->d_reclen;
    }
    return found;
}

int main(void) {
    alarm(60);
    setvbuf(stdout, NULL, _IONBF, 0);
    char dir[] = "/tmp/getdents-small-XXXXXX";
    if (mkdtemp(dir) == NULL)
        return 2;
    char path[256];
    for (int i = 0; i < 3; i++) {
        snprintf(path, sizeof(path), "%s/entry-with-a-long-name-%d", dir, i);
        int f = open(path, O_CREAT | O_WRONLY, 0644);
        if (f < 0)
            return 2;
        close(f);
    }
    int fd = open(dir, O_RDONLY | O_DIRECTORY);
    if (fd < 0)
        return 2;

    char tiny[8];
    errno = 0;
    long r = getdents64_(fd, tiny, sizeof(tiny));
    int e = errno;
    printf("    with 8 bytes: %ld (errno %d)\n", r, e);
    check(r < 0 && e == EINVAL, "a buffer too small for any entry: EINVAL, not 0");

    // Read on, one entry at a time is enough room for "." but the long
    // names need more: each too-small read fails and loses nothing.
    char buf[4096];
    int total = 0, einval = 0;
    for (int round = 0; round < 50; round++) {
        char small[40];
        long n = getdents64_(fd, small, sizeof(small));
        if (n < 0 && errno == EINVAL) {
            einval++;
            n = getdents64_(fd, buf, sizeof(buf));
            if (n > 0)
                total += count_ours(buf, n);
            if (n == 0)
                break;
            continue;
        }
        if (n <= 0)
            break;
        total += count_ours(small, n);
    }
    printf("    found %d of 3 entries, %d EINVAL\n", total, einval);
    check(total == 3 && einval >= 1, "the entry that did not fit comes with a larger buffer");
    close(fd);

    for (int i = 0; i < 3; i++) {
        snprintf(path, sizeof(path), "%s/entry-with-a-long-name-%d", dir, i);
        unlink(path);
    }
    rmdir(dir);
    printf("getdents-small: %d failure(s)\n", failures);
    return failures != 0;
}
