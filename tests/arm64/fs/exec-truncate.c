// A running program whose file is truncated in place (as `cp new prog` does
// to a program that is running): its code pages now lie past the file's
// end, and the next code it runs that was not translated yet must end the
// program with SIGBUS, as on Linux, not the emulator. Linux itself refuses
// the truncation with ETXTBSY; then the test only checks that.
//
//   exec-truncate DIR      copies itself to DIR/victim, runs it, truncates it
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// Far from main, in a page nothing runs before the truncation.
__attribute__((noinline, aligned(65536))) int far_away(int x) {
    return x * 7 + 3;
}

static void sleep_ms(int ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

static int copy(const char *from, const char *to) {
    int in = open(from, O_RDONLY), out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (in < 0 || out < 0)
        return -1;
    char buf[65536];
    ssize_t n;
    while ((n = read(in, buf, sizeof(buf))) > 0)
        if (write(out, buf, n) != n)
            return -1;
    close(in);
    close(out);
    return n < 0 ? -1 : 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && strcmp(argv[1], "victim") == 0) {
        sleep_ms(1500);
        // Runs code from pages past the end of the (now empty) file.
        int r = far_away(argc);
        printf("victim still ran: %d\n", r);
        return 0;
    }
    if (argc < 2) {
        fprintf(stderr, "usage: exec-truncate DIR\n");
        return 2;
    }
    char victim[512];
    snprintf(victim, sizeof(victim), "%s/exec-truncate-victim", argv[1]);
    if (copy("/proc/self/exe", victim) < 0) {
        perror("copy");
        return 1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        execl(victim, victim, "victim", (char *) NULL);
        _exit(127);
    }
    sleep_ms(500);
    int fd = open(victim, O_WRONLY | O_TRUNC);
    int failures = 0;
    if (fd < 0) {
        printf("truncating the running program: %s\n", strerror(errno));
        if (errno != ETXTBSY)
            failures++;
    } else {
        close(fd);
        printf("truncated the running program\n");
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (fd >= 0) {
        // Linux ends it with SIGBUS; SIGSEGV would be acceptable as well.
        int sig = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
        printf("victim ended by %s\n", sig ? strsignal(sig) : "exit");
        if (sig != SIGBUS && sig != SIGSEGV)
            failures++;
    }
    unlink(victim);
    if (failures) {
        printf("exec-truncate-failed\n");
        return 1;
    }
    printf("exec-truncate-ok\n");
    return 0;
}
