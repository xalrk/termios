// A process on a pseudo-terminal killed while the master is still open:
// the session leader (an interactive shell) gets SIGKILL with a job in the
// foreground, the master is polled, read and closed around it. Each case
// runs in its own guest; the emulator used to die with a host SIGSEGV.
//
//   pty-kill shell        bash -i on the slave runs `sleep 300`; killpg, as
//                         tools/session-journal's tests do
//   pty-kill fg           the leader's child is the foreground group
//   pty-kill bg           the leader is the foreground, a child in the background
//   pty-kill master-first the master is closed, then the leader killed
//   pty-kill concurrent   one thread reads the master while another closes it
//                         and the leader is killed
// Jobs end by themselves (alarm), so nothing outlives the test. Run as the
// guest's first process (or a subreaper natively), the test also reaps the
// jobs once the leader is gone: the reap of the last process of a session
// whose leader was reaped first crashed the emulator.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

// Reads what the master has for up to ms milliseconds.
static void drain(int master, int ms) {
    char buf[4096];
    for (int waited = 0; waited < ms; waited += 50) {
        struct pollfd p = {master, POLLIN, 0};
        if (poll(&p, 1, 50) == 1) {
            if (!(p.revents & POLLIN) || read(master, buf, sizeof(buf)) <= 0)
                return;
        }
    }
}

// The leader: puts a child in its own process group, makes it the
// foreground (fg) or keeps it in the background, and waits.
static void leader(int fg) {
    pid_t job = fork();
    if (job == 0) {
        setpgid(0, 0);
        alarm(3);
        for (;;)
            pause();
    }
    setpgid(job, job);
    if (fg) {
        signal(SIGTTOU, SIG_IGN);
        tcsetpgrp(0, job);
    }
    alarm(20);
    for (;;)
        pause();
}

static void *reader(void *arg) {
    int master = *(int *) arg;
    char buf[256];
    for (int i = 0; i < 200; i++) {
        struct pollfd p = {master, POLLIN, 0};
        if (poll(&p, 1, 10) < 0 || read(master, buf, sizeof(buf)) < 0)
            if (errno == EBADF)
                break;
    }
    return NULL;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *mode = argc > 1 ? argv[1] : "fg";
    prctl(PR_SET_CHILD_SUBREAPER, 1);
    int master;
    pid_t pid = forkpty(&master, NULL, NULL, NULL);
    if (pid < 0) {
        perror("forkpty");
        return 1;
    }
    if (pid == 0) {
        if (strcmp(mode, "shell") == 0) {
            execl("/bin/bash", "bash", "--norc", "--noprofile", "-i", (char *) NULL);
            _exit(127);
        }
        leader(strcmp(mode, "bg") != 0);
    }
    if (strcmp(mode, "shell") == 0) {
        drain(master, 1500);
        // The shell's job ends by itself too.
        const char *line = "sleep 4\r";
        if (write(master, line, strlen(line)) != (ssize_t) strlen(line))
            perror("write");
        drain(master, 1500);
    } else {
        drain(master, 500);
    }
    pthread_t thread;
    int concurrent = strcmp(mode, "concurrent") == 0;
    if (concurrent)
        pthread_create(&thread, NULL, reader, &master);
    if (strcmp(mode, "master-first") == 0) {
        close(master);
        master = -1;
    }
    // The leader's own process group, as the journal tests kill it.
    pid_t pgid = getpgid(pid);
    if (pgid <= 1 || killpg(pgid, SIGKILL) < 0)
        kill(pid, SIGKILL);
    if (concurrent) {
        close(master);
        master = -1;
        pthread_join(thread, NULL);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid)
        perror("waitpid");
    if (master >= 0) {
        drain(master, 300);
        close(master);
    }
    // The jobs, now ours: the foreground one ended on the hang-up, the
    // background one ends on its alarm.
    int jobs = 0;
    while (waitpid(-1, NULL, 0) > 0)
        jobs++;
    printf("pty-kill %s: %d job(s) reaped\n", mode, jobs);
    printf("pty-kill %s: leader %s %d\n", mode, WIFSIGNALED(status) ? "signal" : "exit",
           WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
    printf("pty-kill-ok\n");
    return 0;
}
