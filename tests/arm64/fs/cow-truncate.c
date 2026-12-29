// A private writable file mapping shared with a child by fork, the file
// truncated by the parent, then a write in the child: the page to copy for
// the child lies past the file's end. Linux sends SIGBUS for the store and
// fails a system call writing there with EFAULT; the emulator must do the
// same instead of faulting on the host while it copies the page.
//
//   cow-truncate DIR
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG 4096
#define PAGES 16

static sigjmp_buf bus_env;
static volatile int bus_code;
static void on_bus(int sig, siginfo_t *info, void *uc) {
    (void) sig; (void) uc;
    bus_code = info->si_code;
    siglongjmp(bus_env, 1);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc != 2) {
        fprintf(stderr, "usage: cow-truncate DIR\n");
        return 2;
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/cow-truncate-file", argv[1]);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { perror("open"); return 1; }
    char page[PG];
    memset(page, 0x33, sizeof(page));
    for (int i = 0; i < PAGES; i++)
        if (write(fd, page, PG) != PG) { perror("write"); return 1; }
    volatile char *p = mmap(NULL, PAGES * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED) { perror("mmap"); return 1; }
    if (p[0] != 0x33 || p[5 * PG] != 0x33) { printf("FAIL: contents\n"); return 1; }
    int go[2];
    if (pipe(go) < 0) { perror("pipe"); return 1; }
    pid_t pid = fork();
    if (pid == 0) {
        char c;
        if (read(go[0], &c, 1) != 1) _exit(3);
        int failures = 0;
        struct sigaction sa = {0};
        sa.sa_sigaction = on_bus;
        sa.sa_flags = SA_SIGINFO;
        sigaction(SIGBUS, &sa, NULL);
        // A system call writing into the copy-on-write page.
        int zero = open("/dev/zero", O_RDONLY);
        ssize_t n = read(zero, (char *) p + 3 * PG, 1);
        printf("read into the truncated page: %zd (%s)\n", n, n < 0 ? strerror(errno) : "no error");
        if (n != -1 || errno != EFAULT) failures++;
        // A store.
        if (sigsetjmp(bus_env, 1) == 0) {
            p[2 * PG] = 1;
            printf("FAIL: the store to the truncated page succeeded\n");
            failures++;
        } else {
            printf("store to the truncated page: SIGBUS code %d\n", bus_code);
            if (bus_code != BUS_ADRERR) failures++;
        }
        _exit(failures ? 1 : 0);
    }
    if (ftruncate(fd, 0) < 0) { perror("ftruncate"); return 1; }
    if (write(go[1], "x", 1) != 1) { perror("write"); return 1; }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid) { perror("waitpid"); return 1; }
    unlink(path);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        printf("FAIL: child status %#x\n", status);
        return 1;
    }
    printf("cow-truncate-ok\n");
    return 0;
}
