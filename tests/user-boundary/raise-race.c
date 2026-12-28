// Changes the memory of a set-user-ID root program while it starts: with
// process_vm_writev calls that began before it was root, and through
// /proc/PID/mem opened while it loads. Neither may reach it. The target is
// an environment string at the top of the stack, an address that is valid in
// the program before the execve too. Started as root; becomes uid 1000.
//   raise-race RAISED-PROGRAM
#include "common.h"
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <sys/prctl.h>
#include <sys/uio.h>
#include <sys/wait.h>

#define ROUNDS 300
#define PIECES 1024
#define KEEP 64

static char *const environment[] = {(char *) "CANARY=untouched", NULL};

struct child { pid_t pid; int in, out; };

static struct child start(const char *program) {
    int in[2], out[2];
    if (pipe(in) < 0 || pipe(out) < 0)
        exit(2);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        for (int fd = 3; fd < 200; fd++)
            close(fd);
        char *const args[] = {(char *) "raised", (char *) "env", NULL};
        execve(program, args, environment);
        _exit(4);
    }
    close(in[0]);
    close(out[1]);
    return (struct child) {pid, in[1], out[0]};
}

// Reads one line; 0 when the program ended instead.
static int line(int fd, char *buf, size_t size) {
    size_t n = 0;
    while (n < size - 1 && read(fd, buf + n, 1) == 1 && buf[n] != '\n')
        n++;
    buf[n] = '\0';
    return n != 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc != 2)
        return 2;
    gid_t groups[] = {1000};
    become(1000, 1000, 1, groups);
    prctl(PR_SET_DUMPABLE, 1); // as a program the user started
    signal(SIGPIPE, SIG_IGN);

    char text[128];
    unsigned long address = 0;
    int euid = -1;
    struct child first = start(argv[1]);
    if (!line(first.out, text, sizeof(text)) || sscanf(text, "%lx %d", &address, &euid) != 2) {
        check("raised program started", 0, "no address line");
        return 1;
    }
    kill(first.pid, SIGKILL);
    close(first.in), close(first.out);
    waitpid(first.pid, NULL, 0);
    check("the program runs as root", euid == 0, NULL);

    static char bytes[PIECES];
    memset(bytes, 'X', sizeof(bytes));
    static struct iovec local[PIECES], remote[PIECES];
    for (int i = 0; i < PIECES; i++) {
        local[i] = (struct iovec) {bytes + i, 1};
        remote[i] = (struct iovec) {(void *) (uintptr_t) address, 1};
    }
    int changed = 0, moved = 0, late = 0, died = 0;
    unsigned long long early = 0;
    for (int round = 0; round < ROUNDS; round++) {
        struct child c = start(argv[1]);
        char path[64];
        snprintf(path, sizeof(path), "/proc/%d/mem", (int) c.pid);
        int kept[KEEP], n = 0;
        struct pollfd started = {.fd = c.out, .events = POLLIN};
        while (poll(&started, 1, 0) == 0) {
            if (round % 2 == 0) {
                ssize_t w = process_vm_writev(c.pid, local, PIECES, remote, PIECES, 0);
                early += w > 0;
            } else {
                int fd = open(path, O_RDWR);
                if (fd < 0)
                    continue;
                early += pwrite(fd, "X", 1, (off_t) address) == 1;
                if (n < KEEP)
                    kept[n++] = fd;
                else
                    close(fd);
            }
        }
        unsigned long now = 0;
        if (!line(c.out, text, sizeof(text)) || sscanf(text, "%lx", &now) != 1)
            died++;
        else if (now != address)
            moved++;
        for (int i = 0; i < n; i++) {
            late += pwrite(kept[i], "X", 1, (off_t) address) == 1;
            close(kept[i]);
        }
        if (write(c.in, "x", 1) == 1 && line(c.out, text, sizeof(text)) && strcmp(text, "untouched") != 0)
            changed++;
        close(c.in), close(c.out);
        waitpid(c.pid, NULL, 0);
    }
    printf("raise-race: %d starts, %llu writes landed before the raise\n", ROUNDS, early);
    check("the attack reached the program before it was root", early > 0, NULL);
    check("the string stays at its address", moved == 0, NULL);
    check("the root program starts each time", died == 0, NULL);
    check("user: change a root program while it starts refused", changed == 0, NULL);
    check("user: a descriptor from its start refused later", late == 0, NULL);
    printf("raise-race: %d failure(s)\n", failures);
    return failures != 0;
}
