// preadv2/pwritev2 offsets: -1 means the current file position (as
// readv/writev), so it works on pipes, and other negative offsets fail with
// EINVAL. Called both through libc (which passes the high half of the offset
// in its own register, -1 for an offset of -1) and directly the way Bun does
// (high half 0). Bun's stdout writer failed with EINVAL on pipes because of
// this.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

static void show(const char *what, long r) {
    if (r < 0)
        printf("%s: -1 %s\n", what, strerror(errno));
    else
        printf("%s: %ld\n", what, r);
}

static long raw_pwritev2(int fd, const struct iovec *iov, int n, long off, int flags) {
    return syscall(SYS_pwritev2, fd, iov, n, off, 0L, flags);
}
static long raw_preadv2(int fd, const struct iovec *iov, int n, long off, int flags) {
    return syscall(SYS_preadv2, fd, iov, n, off, 0L, flags);
}

int main(void) {
    char buf[16];
    struct iovec out = {"hello\n", 6}, in = {buf, 6};
    int p[2];
    if (pipe(p) < 0) { perror("pipe"); return 2; }
    show("pipe pwritev2(-1) libc", pwritev2(p[1], &out, 1, -1, 0));
    show("pipe pwritev2(-1) raw", raw_pwritev2(p[1], &out, 1, -1, 0));
    show("pipe preadv2(-1) libc", preadv2(p[0], &in, 1, -1, 0));
    show("pipe preadv2(-1) raw", raw_preadv2(p[0], &in, 1, -1, 0));
    fcntl(p[0], F_SETFL, O_NONBLOCK); // never wait if a read finds nothing
    show("pipe pwritev2(0)", pwritev2(p[1], &out, 1, 0, 0));
    show("pipe pwritev(-1)", pwritev(p[1], &out, 1, -1));

    char path[] = "/tmp/rwv2-XXXXXX";
    int fd = mkstemp(path);
    unlink(path);
    show("file pwritev2(-1) libc", pwritev2(fd, &out, 1, -1, 0));
    show("file pwritev2(-1) raw", raw_pwritev2(fd, &out, 1, -1, 0));
    show("file position", lseek(fd, 0, SEEK_CUR));
    show("file pwritev2(2)", pwritev2(fd, &out, 1, 2, 0));
    show("file position after positional", lseek(fd, 0, SEEK_CUR));
    show("file pwritev2(-2)", pwritev2(fd, &out, 1, -2, 0));
    lseek(fd, 0, SEEK_SET);
    memset(buf, 0, sizeof(buf));
    show("file preadv2(-1)", preadv2(fd, &in, 1, -1, 0));
    printf("file contents: %.*s|\n", 6, buf);
    show("file preadv2(0, bad flags)", preadv2(fd, &in, 1, 0, 0x1000));
    close(fd);
    printf("rwv2-done\n");
    return 0;
}
