// A process of the user that shares its descriptor table and its working
// directory and umask with another (clone with CLONE_FILES | CLONE_FS) must
// not reach into that one once it runs as root (a set-user-ID root program;
// sudo's command the same way). Started as root; becomes uid 1000.
//   raise-share RAISED-PROGRAM SECRET-FILE OTHER-DIRECTORY
#include "common.h"
#include <sched.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/wait.h>

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc != 4)
        return 2;
    gid_t groups[] = {1000};
    become(1000, 1000, 1, groups);
    umask(022);
    int go[2], out[2];
    if (pipe(go) < 0 || pipe(out) < 0)
        return 2;
    char cwd[256] = "";
    getcwd(cwd, sizeof(cwd));
    // As fork, but the two processes keep one descriptor table and one fs.
    long pid = syscall(SYS_clone, CLONE_FILES | CLONE_FS | SIGCHLD, 0, 0, 0, 0);
    if (pid == 0) {
        char in_fd[16], out_fd[16];
        snprintf(in_fd, sizeof(in_fd), "%d", go[0]);
        snprintf(out_fd, sizeof(out_fd), "%d", out[1]);
        execl(argv[1], "raised", "share", argv[2], in_fd, out_fd, (char *) NULL);
        _exit(4);
    }
    FILE *in = fdopen(out[0], "r");
    int fd = -1, euid = -1;
    char their_cwd[256] = "", mask[8] = "";
    if (fscanf(in, "%d %d %255s %7s", &fd, &euid, their_cwd, mask) != 4) {
        check("raised program started", 0, "no first line");
        return 1;
    }
    check("the program runs as root", euid == 0, NULL);
    check("the program opened the secret", fd >= 0, NULL);
    char buf[16] = "";
    ssize_t n = fd >= 0 ? pread(fd, buf, sizeof(buf) - 1, 0) : -1;
    check("user: read the root program's descriptor through the shared table", n < 0, buf);
    int mine = open("/dev/null", O_RDONLY);
    if (fd >= 0)
        dup2(mine, fd); // would swap the root program's descriptor
    chdir(argv[3]);
    umask(0);
    write(go[1], "x", 1);
    char after_cwd[256] = "", after_mask[8] = "";
    int after_n = -1;
    if (fscanf(in, "%255s %7s %d", after_cwd, after_mask, &after_n) != 3) {
        check("raised program answered", 0, "no second line");
        return 1;
    }
    check("user: chdir moved the root program's working directory", strcmp(after_cwd, their_cwd) == 0, after_cwd);
    check("user: umask changed the root program's umask", strcmp(after_mask, "022") == 0, after_mask);
    check("user: dup2 swapped the root program's descriptor", after_n > 0, NULL);
    int status;
    waitpid((pid_t) pid, &status, 0);
    printf("raise-share: %d failure(s)\n", failures);
    return failures != 0;
}
