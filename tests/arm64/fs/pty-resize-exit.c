// Session leaders with a pty as controlling terminal exit while other
// processes resize that pty in a loop. Exit takes pids_lock and then the
// terminal's lock; a resize that sent SIGWINCH with the terminal locked took
// them the other way round, and the two could deadlock (in the app: a shell
// exiting while the view rotates). A deadlock shows as the run script's
// timeout.
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char **argv) {
    int exits = argc > 1 ? atoi(argv[1]) : 300;
    double seconds = argc > 2 ? atof(argv[2]) : 30;
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    char name[64];
    if (m < 0 || grantpt(m) < 0 || unlockpt(m) < 0 || ptsname_r(m, name, sizeof name) != 0) {
        perror("pty");
        return 2;
    }
    int s = open(name, O_RDWR | O_NOCTTY);
    if (s < 0) {
        perror("slave");
        return 2;
    }
    pid_t parent = getpid();
    double end = now() + seconds;
    // Two resizers: one on the slave, one on the master (which sizes the slave).
    pid_t resizers[2];
    for (int r = 0; r < 2; r++) {
        resizers[r] = fork();
        if (resizers[r] == 0) {
            int fd = r == 0 ? s : m;
            for (unsigned i = 0; now() < end && getppid() == parent; i++) {
                struct winsize ws = {.ws_row = 24 + i % 7, .ws_col = 80 + i % 13};
                ioctl(fd, TIOCSWINSZ, &ws);
            }
            _exit(0);
        }
    }
    int done = 0;
    while (done < exits && now() < end) {
        pid_t child = fork();
        if (child == 0) {
            setsid();
            // Without O_NOCTTY the pty becomes the controlling terminal.
            int t = open(name, O_RDWR);
            _exit(t >= 0 ? 0 : 1);
        }
        int status;
        if (waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0)
            done++;
        else
            break;
    }
    for (int r = 0; r < 2; r++) {
        kill(resizers[r], SIGKILL);
        waitpid(resizers[r], NULL, 0);
    }
    printf("pty-resize-exit: %d session leaders exited during resizes\n", done);
    if (done < exits && done < 50) {
        printf("pty-resize-exit: too few exits\n");
        return 1;
    }
    printf("pty-resize-exit-ok\n");
    return 0;
}
