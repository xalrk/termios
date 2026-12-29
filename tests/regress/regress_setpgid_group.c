// A process that joins another's process group with setpgid is signalled
// with that group: kill(-pgid) reaches it, and so do its own children. iSH
// put a joining process on the list of its own pid instead of the group's,
// so a later member of a shell pipeline (and a tmux client) missed every
// signal sent to the group, Ctrl-C and window size changes included.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

// waitpid with a deadline: 0 when the child did not end in time.
static pid_t wait_ms(pid_t pid, int *status, long ms) {
    for (long waited = 0; waited < ms; waited += 5) {
        pid_t r = waitpid(pid, status, WNOHANG);
        if (r != 0)
            return r;
        sleep_ms(5);
    }
    return 0;
}

// A child that tells the parent it is ready (one byte on fd) and then waits
// for signals for ever. With grandchild set it first forks one more such
// process, in its own process group, and reports that one's pid too.
static pid_t start(pid_t pgid, int ready_fd, int grandchild) {
    pid_t pid = fork();
    if (pid == 0) {
        if (pgid >= 0 && setpgid(0, pgid) != 0)
            _exit(3);
        if (grandchild) {
            // It is ready only after its pid is written: the parent reads
            // the pid first.
            int go[2];
            if (pipe(go) != 0)
                _exit(4);
            pid_t g = fork();
            if (g == 0) {
                char c = 'g';
                close(go[1]);
                if (read(go[0], &c, 1) != 0)
                    _exit(4);
                if (write(ready_fd, &c, 1) != 1)
                    _exit(4);
                for (;;)
                    pause();
            }
            if (write(ready_fd, &g, sizeof(g)) != sizeof(g))
                _exit(4);
            close(go[0]);
            close(go[1]);
        }
        char c = 'c';
        if (write(ready_fd, &c, 1) != 1)
            _exit(4);
        for (;;)
            pause();
    }
    // The parent sets it too, as a shell does, so either order works.
    if (pgid >= 0)
        setpgid(pid, pgid == 0 ? pid : pgid);
    return pid;
}

static int killed_by(pid_t pid, int sig, const char *what) {
    int status = 0;
    pid_t r = wait_ms(pid, &status, 3000);
    if (r == 0) {
        printf("    %s: still running\n", what);
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        return 0;
    }
    return r == pid && WIFSIGNALED(status) && WTERMSIG(status) == sig;
}

int main(void) {
    alarm(60);
    setvbuf(stdout, NULL, _IONBF, 0);
    int ready[2];
    if (pipe(ready) != 0)
        return 2;
    char c;

    for (int round = 0; round < 20; round++) {
        // A pipeline: the first process makes a group, the others join it,
        // the last one with a child of its own that it never moves.
        pid_t first = start(0, ready[1], 0);
        if (read(ready[0], &c, 1) != 1)
            return 2;
        pid_t second = start(first, ready[1], 0);
        if (read(ready[0], &c, 1) != 1)
            return 2;
        pid_t third = start(first, ready[1], 1);
        pid_t grandchild;
        if (read(ready[0], &grandchild, sizeof(grandchild)) != sizeof(grandchild))
            return 2;
        if (read(ready[0], &c, 1) != 1 || read(ready[0], &c, 1) != 1)
            return 2;
        int same = getpgid(second) == first && getpgid(third) == first && getpgid(grandchild) == first;
        if (round == 0)
            check(same, "every member reports the group of the first");

        // One that leaves the group and comes back.
        pid_t rejoin = start(-1, ready[1], 0);
        if (read(ready[0], &c, 1) != 1)
            return 2;
        int moved = setpgid(rejoin, rejoin) == 0 && setpgid(rejoin, first) == 0 &&
            getpgid(rejoin) == first;
        if (round == 0)
            check(moved, "a process leaves for a group of its own and joins again");

        int sent = kill(-first, SIGTERM) == 0;
        int ok_first = killed_by(first, SIGTERM, "first");
        int ok_second = killed_by(second, SIGTERM, "second");
        int ok_third = killed_by(third, SIGTERM, "third");
        int ok_rejoin = killed_by(rejoin, SIGTERM, "rejoined");
        // The grandchild is not ours: it is gone once kill(-pgid) finds no
        // one left in the group. Run as init, this process adopts it and
        // has to reap it.
        int gone = 0;
        for (int i = 0; i < 600 && !gone; i++) {
            while (waitpid(-1, NULL, WNOHANG) > 0) {}
            if (kill(-first, 0) != 0 && errno == ESRCH)
                gone = 1;
            else
                sleep_ms(5);
        }
        if (!gone)
            kill(grandchild, SIGKILL);
        if (round == 0 || !(sent && ok_first && ok_second && ok_third && ok_rejoin && gone)) {
            printf("  round %d:\n", round);
            check(sent, "kill(-pgid, SIGTERM) succeeds");
            check(ok_first, "the process that made the group ends by it");
            check(ok_second, "a process that joined the group ends by it");
            check(ok_third, "a second process that joined the group ends by it");
            check(ok_rejoin, "a process that joined again ends by it");
            check(gone, "the child of a joined process ends by it");
        }
        if (failures)
            break;
    }
    printf("setpgid-group: %d failure(s)\n", failures);
    return failures != 0;
}
