// SIGSTOP followed at once by SIGCONT (Ctrl-Z then fg) leaves the process
// running: on Linux the SIGCONT discards the stop that is still pending.
// iSH applied a stop the target took after the SIGCONT had been sent, so the
// process stayed stopped although the continue came last. Each round sends
// the pair to a sleeping child and then reads its state from /proc.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS 20

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

// The state letter from /proc/PID/stat, or '?'.
static char proc_state(pid_t pid) {
    char path[64], buf[512];
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    FILE *f = fopen(path, "r");
    if (f == NULL)
        return '?';
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    char *paren = strrchr(buf, ')');
    return paren != NULL && paren[1] == ' ' ? paren[2] : '?';
}

int main(void) {
    alarm(60);
    pid_t pid = fork();
    if (pid == 0) {
        for (;;)
            sleep_ms(5);
    }
    sleep_ms(100);
    int stuck = 0;
    for (int round = 0; round < ROUNDS; round++) {
        kill(pid, SIGSTOP);
        kill(pid, SIGCONT);
        sleep_ms(100);
        char state = proc_state(pid);
        if (state == 'T' || state == 't') {
            stuck++;
            kill(pid, SIGCONT); // for the next round
            sleep_ms(50);
        }
    }
    printf("  %s  %d of %d stop-then-continue pairs left the process running\n",
        stuck == 0 ? "PASS" : "FAIL", ROUNDS - stuck, ROUNDS);
    kill(pid, SIGKILL);
    int status;
    waitpid(pid, &status, 0);
    printf("stop-cont-race: %d failure(s)\n", stuck != 0);
    return stuck != 0;
}
