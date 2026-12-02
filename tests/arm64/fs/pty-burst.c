// A burst of input written to a pty master while the reader on the slave is
// busy switching modes, the way the session journal's Overhead test drives
// an interactive shell: 60 lines of ":\r" in one write. The reader works as
// readline does: raw mode (TCSADRAIN), one byte per read, echo, then cooked
// mode again for the "command", then a prompt. Every line must arrive, in
// order, within a time limit; a lost or late wake-up or a dropped byte shows
// as a missing prompt.
//
//   pty-burst raw   the readline-like reader
//   pty-burst bash  bash --norc -i, as in the journal test (when installed)
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define LINES 60
#define ROUNDS 20
static const char PROMPT[] = "PB> ";

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void reader(void) {
    struct termios cooked, raw;
    tcgetattr(0, &cooked);
    raw = cooked;
    cfmakeraw(&raw);
    raw.c_oflag |= OPOST | ONLCR;
    for (;;) {
        if (write(1, PROMPT, sizeof(PROMPT) - 1) < 0)
            _exit(1);
        tcsetattr(0, TCSADRAIN, &raw);
        char c;
        do {
            ssize_t n = read(0, &c, 1);
            if (n <= 0)
                _exit(0);
            if (write(1, &c, 1) < 0)
                _exit(1);
        } while (c != '\r' && c != '\n');
        tcsetattr(0, TCSADRAIN, &cooked);
        if (write(1, "\n", 1) < 0)
            _exit(1);
    }
}

// Counts prompts read from the master until want arrived or the time is up.
static int count_prompts(int master, int want, double limit, char *tail, size_t tail_size) {
    static char buf[1 << 16];
    size_t len = 0;
    int count = 0;
    double end = now() + limit;
    while (count < want && now() < end) {
        struct pollfd p = {master, POLLIN, 0};
        if (poll(&p, 1, 100) != 1)
            continue;
        char chunk[4096];
        ssize_t n = read(master, chunk, sizeof(chunk));
        if (n <= 0)
            break;
        if (len + n > sizeof(buf)) {
            memmove(buf, buf + len - 64, 64);
            len = 64;
        }
        memcpy(buf + len, chunk, n);
        len += n;
        count = 0;
        for (char *q = buf; (q = memmem(q, buf + len - q, PROMPT, sizeof(PROMPT) - 1)) != NULL; q++)
            count++;
    }
    size_t t = len < tail_size - 1 ? len : tail_size - 1;
    memcpy(tail, buf + len - t, t);
    tail[t] = '\0';
    return count;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *mode = argc > 1 ? argv[1] : "raw";
    int bash = strcmp(mode, "bash") == 0;
    if (bash && access("/bin/bash", X_OK) != 0) {
        printf("no bash: skipped\npty-burst-ok\n");
        return 0;
    }
    int failures = 0;
    for (int round = 0; round < ROUNDS; round++) {
        int master;
        pid_t pid = forkpty(&master, NULL, NULL, NULL);
        if (pid == 0) {
            if (bash) {
                setenv("PS1", PROMPT, 1);
                execl("/bin/bash", "bash", "--norc", "--noprofile", "-i", (char *) NULL);
                _exit(127);
            }
            reader();
        }
        char tail[512];
        // The first prompt, then three bursts, as the journal's Overhead
        // test sends (best of three).
        count_prompts(master, 1, 30, tail, sizeof(tail));
        char burst[2 * LINES];
        for (int i = 0; i < LINES; i++)
            memcpy(burst + 2 * i, ":\r", 2);
        for (int b = 0; b < 3; b++) {
            if (write(master, burst, sizeof(burst)) != (ssize_t) sizeof(burst))
                perror("write");
            double t0 = now();
            int got = count_prompts(master, LINES, 60, tail, sizeof(tail));
            if (got < LINES) {
                failures++;
                printf("round %d burst %d: %d of %d prompts after %.1f s; last output: %s\n", round, b, got, LINES,
                       now() - t0, tail);
                break;
            }
        }
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        close(master);
    }
    printf("pty-burst %s: %d of %d rounds lost input\n", mode, failures, ROUNDS);
    if (failures)
        return 1;
    printf("pty-burst-ok\n");
    return 0;
}
