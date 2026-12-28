// A /proc/PID/mem descriptor opened by the user before the process becomes
// root (here a set-user-ID root program; sudo's command the same way) must
// not reach the raised program. Started as root; becomes uid 1000.
//   raise-mem RAISED-PROGRAM
#include "common.h"
#include <sys/prctl.h>
#include <sys/wait.h>

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc != 2)
        return 2;
    gid_t groups[] = {1000};
    become(1000, 1000, 1, groups);
    // Giving root up closed it to others, as on Linux; a program the user
    // starts is open to them.
    prctl(PR_SET_DUMPABLE, 1);
    int go[2], out[2];
    if (pipe(go) < 0 || pipe(out) < 0)
        return 2;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(go[0], 0);
        dup2(out[1], 1);
        char c;
        if (read(0, &c, 1) != 1)
            _exit(3);
        execl(argv[1], "raised", "mem", (char *) NULL);
        _exit(4);
    }
    close(go[0]);
    close(out[1]);
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/mem", (int) pid);
    int mem = open(path, O_RDWR);
    expect("user: open /proc/PID/mem of its own child", mem, 0);
    write(go[1], "x", 1); // the child runs the set-user-ID program
    FILE *in = fdopen(out[0], "r");
    void *addr = NULL;
    int euid = -1;
    if (fscanf(in, "%p %d", &addr, &euid) != 2) {
        check("raised program started", 0, "no address line");
        return 1;
    }
    check("the program runs as root", euid == 0, NULL);
    char buf[16] = "";
    ssize_t w = pwrite(mem, "OVERWRITTEN", 11, (off_t) (unsigned long) addr);
    check("user: write through the old descriptor into the root program refused", w < 0, NULL);
    ssize_t r = pread(mem, buf, sizeof(buf) - 1, (off_t) (unsigned long) addr);
    check("user: read through the old descriptor refused", r < 0, NULL);
    int again = open(path, O_RDWR);
    expect("user: open /proc/PID/mem of the root program", again, EACCES);
    write(go[1], "x", 1);
    char line[64] = "";
    fscanf(in, "%63s", line);
    check("the root program's memory is unchanged", strcmp(line, "untouched") == 0, line);
    int status;
    waitpid(pid, &status, 0);
    printf("raise-mem: %d failure(s)\n", failures);
    return failures != 0;
}
