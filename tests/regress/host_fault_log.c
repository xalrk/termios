// Host-linked: the line the app's fault handler writes for a host fault it
// does not recover also goes to the file ish_app_native_fault_log_open
// names, since an app started from the Home Screen has /dev/null as stderr.
// Two children fault after opening the file; both lines are there, each
// after the time, and the file is private to the owner.
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "platform/native_fault.h"

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
    if (!ok)
        failures++;
}

static void fault_in_child(const char *dir) {
    pid_t pid = fork();
    if (pid == 0) {
        if (ish_app_native_fault_log_open(dir) != 0 || ish_app_native_fault_install() != 0) {
            printf("  FAIL  child: open or install: %s\n", strerror(errno));
            _exit(1);
        }
        *(volatile int *) (uintptr_t) 8 = 1;
        _exit(2);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    char what[120];
    snprintf(what, sizeof(what), "the child dies of SIGSEGV (status %#x)", status);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV, what);
}

int main(void) {
    char dir[] = "/tmp/host_fault_log.XXXXXX";
    if (mkdtemp(dir) == NULL) {
        printf("mkdtemp: %s\n", strerror(errno));
        return 1;
    }
    fault_in_child(dir);
    fault_in_child(dir);

    char path[128];
    snprintf(path, sizeof(path), "%s/host-faults.log", dir);
    struct stat st;
    check(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600, "the log file exists with mode 0600");
    FILE *f = fopen(path, "r");
    char line[256];
    int lines = 0, good = 0;
    while (f != NULL && fgets(line, sizeof(line), f) != NULL) {
        lines++;
        unsigned long long when = 0;
        int at = 0;
        if (sscanf(line, "%llu %n", &when, &at) == 1 && when > 1000000000ULL &&
                strncmp(line + at, "Termios: unrecovered host fault: signal 11 addr 0x8 pc 0x", 57) == 0 &&
                strstr(line, " thread 0x") != NULL)
            good++;
        else
            printf("  line: %s", line);
    }
    if (f != NULL)
        fclose(f);
    char what[120];
    snprintf(what, sizeof(what), "one line per fault, each after the time (%d lines, %d as expected)", lines, good);
    check(lines == 2 && good == 2, what);
    unlink(path);
    rmdir(dir);
    if (failures)
        return 1;
    printf("fault-log-ok\n");
    return 0;
}
