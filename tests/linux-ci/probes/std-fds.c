// Repeats the standard-descriptor check that language runtimes (for example
// the Rust standard library) perform at startup: poll fds 0-2 with no events
// and a zero timeout, then fall back to fcntl and opening /dev/null.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(void) {
    struct pollfd fds[3] = {{0, 0, 0}, {1, 0, 0}, {2, 0, 0}};
    int r = poll(fds, 3, 0);
    int err = errno;
    printf("poll=%d errno=%d (%s) revents=%#x,%#x,%#x\n", r, r < 0 ? err : 0,
           r < 0 ? strerror(err) : "-", fds[0].revents, fds[1].revents, fds[2].revents);
    for (int fd = 0; fd < 3; fd++) {
        errno = 0;
        int flags = fcntl(fd, F_GETFD);
        printf("fcntl(%d, F_GETFD)=%d errno=%d\n", fd, flags, flags < 0 ? errno : 0);
    }
    int null_fd = open("/dev/null", O_RDWR);
    printf("open(/dev/null)=%d errno=%d\n", null_fd, null_fd < 0 ? errno : 0);
    return 0;
}
