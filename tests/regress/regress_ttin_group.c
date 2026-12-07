// A read of the controlling terminal from a background process group sends
// SIGTTIN to that whole group, as Linux does, so the rest of a background
// pipeline stops with the reader. iSH sent it to the reader's process
// alone. A session leader with a pty as its terminal starts a background
// group of two: one reads the terminal, the other sleeps; both must stop.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

// waitpid(WUNTRACED) with a deadline: the signal that stopped pid, else 0.
static int stopped_by(pid_t pid, long ms) {
    for (long waited = 0; waited < ms; waited += 5) {
        int status;
        pid_t r = waitpid(pid, &status, WUNTRACED | WNOHANG);
        if (r == pid)
            return WIFSTOPPED(status) ? WSTOPSIG(status) : -1;
        if (r < 0)
            return -1;
        sleep_ms(5);
    }
    return 0;
}

// The session leader: 0 when both members stopped by SIGTTIN.
static int session(void) {
    if (setsid() < 0)
        return 10;
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0 || grantpt(master) != 0 || unlockpt(master) != 0)
        return 11;
    char *name = ptsname(master);
    int slave = name ? open(name, O_RDWR) : -1;
    if (slave < 0 || ioctl(slave, TIOCSCTTY, 0) != 0)
        return 12;
    // This process's group stays in the foreground.
    if (tcsetpgrp(slave, getpgrp()) != 0)
        return 13;
    signal(SIGTTOU, SIG_IGN);

    pid_t reader = fork();
    if (reader == 0) {
        setpgid(0, 0);
        signal(SIGTTIN, SIG_DFL);
        sleep_ms(100);
        char c;
        ssize_t r = read(slave, &c, 1);
        (void) r;
        for (;;)
            pause();
    }
    setpgid(reader, reader);
    pid_t sleeper = fork();
    if (sleeper == 0) {
        setpgid(0, reader);
        for (;;)
            pause();
    }
    setpgid(sleeper, reader);

    int reader_sig = stopped_by(reader, 3000);
    int sleeper_sig = stopped_by(sleeper, 3000);
    printf("    reader stopped by %d, the other member by %d\n", reader_sig, sleeper_sig);
    kill(-reader, SIGKILL);
    waitpid(reader, NULL, 0);
    waitpid(sleeper, NULL, 0);
    int bad = 0;
    printf("  %s  the reader in the background stops with SIGTTIN\n", reader_sig == SIGTTIN ? "PASS" : "FAIL");
    bad += reader_sig != SIGTTIN;
    printf("  %s  so does the other process of its group\n", sleeper_sig == SIGTTIN ? "PASS" : "FAIL");
    bad += sleeper_sig != SIGTTIN;
    return bad;
}

int main(void) {
    alarm(60);
    setvbuf(stdout, NULL, _IONBF, 0);
    pid_t leader = fork();
    if (leader == 0)
        _exit(session());
    int status = 0;
    waitpid(leader, &status, 0);
    int failures = WIFEXITED(status) ? WEXITSTATUS(status) : 100;
    if (failures >= 10)
        printf("  FAIL  set up (step %d)\n", failures);
    printf("ttin-group: %d failure(s)\n", failures);
    return failures != 0;
}
