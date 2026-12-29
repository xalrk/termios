// An execve from a thread other than the first: the new program runs as the
// process, with the process's id, as Linux's de_thread gives it. iSH kept
// the thread's own id (gettid() != getpid()), and the process went on as
// its first thread, which had exited: /proc/PID refused it.
//   regress_exec_thread_leader               the test
//   regress_exec_thread_leader child PID     the program the thread runs
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
static char self[4096];

static void *exec_thread(void *arg) {
    (void) arg;
    char pid[16];
    snprintf(pid, sizeof(pid), "%d", (int) getpid());
    char *argv[] = {"regress_exec_thread_leader", "child", pid, NULL};
    execve(self, argv, environ);
    _exit(90);
}

int main(int argc, char **argv) {
    if (argc > 2 && strcmp(argv[1], "child") == 0) {
        int failures = 0;
        pid_t pid = getpid(), tid = (pid_t) syscall(SYS_gettid);
        int same_pid = pid == atoi(argv[2]);
        printf("  %s  the new program keeps the process id (%d, was %s)\n", same_pid ? "PASS" : "FAIL", pid, argv[2]);
        failures += !same_pid;
        printf("  %s  and is its thread of that id (gettid %d)\n", tid == pid ? "PASS" : "FAIL", tid);
        failures += tid != pid;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%d/stat", pid);
        FILE *f = fopen(path, "r");
        char line[512] = "";
        int stat_ok = f != NULL && fgets(line, sizeof(line), f) != NULL && atoi(line) == pid;
        if (f)
            fclose(f);
        printf("  %s  /proc/PID/stat is there (%s)\n", stat_ok ? "PASS" : "FAIL", f ? "open" : strerror(errno));
        failures += !stat_ok;
        snprintf(path, sizeof(path), "/proc/%d/task/%d", pid, pid);
        struct stat st;
        int task_ok = stat(path, &st) == 0;
        printf("  %s  /proc/PID/task/PID is there\n", task_ok ? "PASS" : "FAIL");
        failures += !task_ok;
        return 40 + failures;
    }
    alarm(60);
    setvbuf(stdout, NULL, _IONBF, 0);
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n <= 0)
        return 1;
    self[n] = '\0';
    // In a child process, whose parent then waits for it by its id.
    pid_t child = fork();
    if (child == 0) {
        pthread_t thread;
        pthread_create(&thread, NULL, exec_thread, NULL);
        pthread_join(thread, NULL);
        _exit(91);
    }
    int status = 0;
    pid_t waited = waitpid(child, &status, 0);
    int ok = waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 40;
    printf("  %s  the parent waits for it by the process id (%d, status %d)\n", ok ? "PASS" : "FAIL",
           (int) waited, WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    int failures = !ok;
    printf("exec-thread-leader: %d failure(s)\n", failures);
    return failures != 0;
}
