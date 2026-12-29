// The program a test raises to root: installed set-user-ID root by run.sh.
// "mem": prints the address of a string and its effective uid, waits for a
// byte on standard input, then prints the string (which nobody may have
// changed). "env": the same with the environment string CANARY.
// "death": prints the signal its parent's death sends.
// "file": opens a file only root may read and waits for a byte.
// "share FILE IN OUT": opens a file only root may read and writes its
// descriptor, working directory and umask to descriptor OUT; after a byte
// on descriptor IN, writes them again.
#define _GNU_SOURCE
#include <sys/prctl.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static volatile char target[32] = "untouched";

int main(int argc, char **argv) {
    char c, cwd[256] = "";
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc > 1 && (strcmp(argv[1], "mem") == 0 || strcmp(argv[1], "env") == 0)) {
        const volatile char *text = argv[1][0] == 'm' ? target : getenv("CANARY");
        printf("%p %d\n", (void *) text, (int) geteuid());
        if (read(0, &c, 1) != 1)
            return 1;
        printf("%s\n", (const char *) text);
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "death") == 0) {
        int death = -1;
        prctl(PR_GET_PDEATHSIG, &death);
        printf("%x %d\n", death, (int) geteuid());
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "file") == 0) {
        int fd = open("/etc/shadow", O_RDONLY);
        printf("%x %d\n", fd, (int) geteuid());
        return read(0, &c, 1) != 1;
    }
    if (argc == 5 && strcmp(argv[1], "share") == 0) {
        int in = atoi(argv[3]), out = atoi(argv[4]);
        int fd = open(argv[2], O_RDONLY);
        mode_t mask = umask(022);
        umask(mask);
        getcwd(cwd, sizeof(cwd));
        dprintf(out, "%d %d %s %03o\n", fd, (int) geteuid(), cwd, (unsigned) mask);
        if (read(in, &c, 1) != 1)
            return 1;
        mask = umask(022);
        getcwd(cwd, sizeof(cwd));
        char buf[8] = "";
        int n = (int) pread(fd, buf, sizeof(buf) - 1, 0);
        dprintf(out, "%s %03o %d\n", cwd, (unsigned) mask, n);
        return 0;
    }
    return 2;
}
