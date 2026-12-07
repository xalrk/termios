// execve gives a process that shares its signal handlers with another
// (clone with CLONE_SIGHAND but not CLONE_THREAD) a table of its own, as
// Linux's unshare_sighand, before it resets the handlers: the other
// process keeps its handlers. iSH reset the shared table, so the other
// process lost them.
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static void handler(int sig) {
    (void) sig;
}

static char self[4096];
static char stack[256 * 1024] __attribute__((aligned(16)));

static int child(void *arg) {
    (void) arg;
    char *argv[] = {self, "new", NULL};
    execv(self, argv);
    _exit(3);
}

// The new program: its handlers were reset, SIGUSR2's ignoring kept.
static int new_program(void) {
    struct sigaction sa;
    sigaction(SIGUSR1, NULL, &sa);
    int ok = sa.sa_handler == SIG_DFL;
    sigaction(SIGUSR2, NULL, &sa);
    ok = ok && sa.sa_handler == SIG_IGN;
    // Changing a handler here must not reach the old process either.
    signal(SIGTERM, SIG_IGN);
    return ok ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "new") == 0)
        return new_program();
    setvbuf(stdout, NULL, _IONBF, 0);
    if (realpath(argv[0], self) == NULL)
        return 2;
    signal(SIGUSR1, handler);
    signal(SIGUSR2, SIG_IGN);
    int failures = 0;
    pid_t pid = clone(child, stack + sizeof(stack), CLONE_VM | CLONE_SIGHAND | SIGCHLD, NULL);
    if (pid < 0) {
        printf("clone: %s\n", strerror(errno));
        return 2;
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid)
        return 2;
    int child_ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    printf("  %s  the new program has default handlers (status %#x)\n", child_ok ? "PASS" : "FAIL", status);
    failures += !child_ok;
    struct sigaction sa;
    sigaction(SIGUSR1, NULL, &sa);
    int kept = sa.sa_handler == handler;
    printf("  %s  the process that shared the handlers keeps its SIGUSR1 handler\n", kept ? "PASS" : "FAIL");
    failures += !kept;
    sigaction(SIGTERM, NULL, &sa);
    int untouched = sa.sa_handler == SIG_DFL;
    printf("  %s  and does not get the new program's SIGTERM setting\n", untouched ? "PASS" : "FAIL");
    failures += !untouched;
    printf("exec-sighand: %d failure(s)\n", failures);
    return failures != 0;
}
