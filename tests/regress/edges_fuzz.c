// What random sequences of calls showed to differ from Linux.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(ok, what) do { if (!(ok)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)

// Neither has a time or a period before one is set, also where an earlier
// timer was in memory.
static void new_timers(void) {
    int clean = 1;
    for (int i = 0; i < 200; i++) {
        struct itimerspec value = {.it_interval = {1000 + i, 5}, .it_value = {1000, 7}}, got;
        int fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
        memset(&got, 1, sizeof(got));
        if (fd < 0 || timerfd_gettime(fd, &got) < 0 || got.it_interval.tv_sec != 0 || got.it_interval.tv_nsec != 0 ||
                got.it_value.tv_sec != 0 || got.it_value.tv_nsec != 0)
            clean = 0;
        timerfd_settime(fd, 0, &value, NULL);
        close(fd);
        timer_t timer;
        struct sigevent none = {.sigev_notify = SIGEV_NONE};
        memset(&got, 1, sizeof(got));
        if (timer_create(CLOCK_MONOTONIC, &none, &timer) < 0) {
            clean = 0;
            continue;
        }
        if (timer_gettime(timer, &got) < 0 || got.it_interval.tv_sec != 0 || got.it_value.tv_sec != 0)
            clean = 0;
        timer_settime(timer, 0, &value, NULL);
        timer_delete(timer);
    }
    CHECK(clean, "a new timer has no time and no period");
}

// vmsplice with SPLICE_F_NONBLOCK puts into a named pipe what there is room
// for, though the descriptor itself would wait.
static void full_fifo(void) {
    char folder[] = "/tmp/edges-fuzz-XXXXXX", path[64];
    CHECK(mkdtemp(folder) != NULL, "mkdtemp");
    snprintf(path, sizeof(path), "%s/fifo", folder);
    CHECK(mkfifo(path, 0600) == 0, "mkfifo");
    int fd = open(path, O_RDWR | O_CLOEXEC);
    static char data[200000], back[200000];
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = i * 7 + i / 251;
    struct iovec iov[2] = {{data, 1000}, {data + 1000, sizeof(data) - 1000}};
    alarm(20);
    ssize_t put = vmsplice(fd, iov, 2, SPLICE_F_NONBLOCK);
    CHECK(put > 0 && put < (ssize_t) sizeof(data), "vmsplice of more than a named pipe holds");
    CHECK(vmsplice(fd, iov, 2, SPLICE_F_NONBLOCK) == -1 && errno == EAGAIN, "vmsplice into a full named pipe");
    ssize_t got = 0, n;
    while (got < put && (n = read(fd, back + got, put - got)) > 0)
        got += n;
    CHECK(got == put && !memcmp(back, data, got), "what vmsplice put into a named pipe");
    alarm(0);
    close(fd);
    unlink(path);
    rmdir(folder);
}

int main(void) {
    new_timers();
    full_fifo();
    if (failures == 0)
        printf("edges_fuzz: ok\n");
    return failures != 0;
}
