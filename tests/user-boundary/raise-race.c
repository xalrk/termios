// Reaches for a set-user-ID root program while it starts, in three ways, one
// per round: process_vm_writev calls that began before it was root, writes
// through /proc/PID/mem opened while it loads, and pidfd_getfd of a
// descriptor it opens. None may work. The first writes to an environment
// string at the top of the stack, an address that is valid in the program
// before the execve too; the second to the program's own data, which nothing
// writes again once it is loaded. Started as root; becomes uid 1000.
//   raise-race RAISED-PROGRAM
#include "common.h"
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>

#define ROUNDS 450
#define PIECES 1024
#define KEEP 64

static char *const environment[] = {(char *) "CANARY=untouched", NULL};

struct child { pid_t pid; int in, out; };

static struct child start(const char *program, const char *mode) {
    int in[2], out[2];
    if (pipe(in) < 0 || pipe(out) < 0)
        exit(2);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        for (int fd = 3; fd < 200; fd++)
            close(fd);
        char *const args[] = {(char *) "raised", (char *) mode, NULL};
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
    static const char *const modes[] = {"env", "mem", "file"};
    unsigned long address[3] = {0};
    for (int way = 0; way < 3; way++) {
        int euid = -1;
        struct child first = start(argv[1], modes[way]);
        if (!line(first.out, text, sizeof(text)) || sscanf(text, "%lx %d", &address[way], &euid) != 2 || euid != 0) {
            check("the program starts as root", 0, modes[way]);
            return 1;
        }
        close(first.in), close(first.out);
        waitpid(first.pid, NULL, 0);
    }

    static char bytes[PIECES];
    memset(bytes, 'X', sizeof(bytes));
    static struct iovec local[PIECES], remote[PIECES];
    for (int i = 0; i < PIECES; i++) {
        local[i] = (struct iovec) {bytes + i, 1};
        remote[i] = (struct iovec) {(void *) (uintptr_t) address[0], 1};
    }
    int changed[2] = {0}, moved = 0, late = 0, died = 0, taken = 0;
    unsigned long long tries[3] = {0};
    for (int round = 0; round < ROUNDS; round++) {
        int way = round % 3;
        struct child c = start(argv[1], modes[way]);
        char path[64];
        snprintf(path, sizeof(path), "/proc/%d/mem", (int) c.pid);
        int process = syscall(SYS_pidfd_open, c.pid, 0);
        // The last ones opened: the first are from before the execve.
        int kept[KEEP], n = 0;
        struct pollfd started = {.fd = c.out, .events = POLLIN};
        while (poll(&started, 1, 0) == 0) {
            if (way == 0) {
                tries[0] += process_vm_writev(c.pid, local, PIECES, remote, PIECES, 0) > 0;
            } else if (way == 1) {
                int fd = open(path, O_RDWR);
                if (fd < 0)
                    continue;
                tries[1]++;
                pwrite(fd, "X", 1, (off_t) address[1]);
                if (n >= KEEP)
                    close(kept[n % KEEP]);
                kept[n++ % KEEP] = fd;
            } else {
                // Before the execve descriptor 3 is closed: only the raised
                // program opens one there.
                int fd = syscall(SYS_pidfd_getfd, process, 3, 0);
                tries[2] += fd >= 0 || errno == EPERM; // raised already
                if (fd >= 0) {
                    taken += pread(fd, text, 1, 0) == 1;
                    close(fd);
                }
            }
        }
        unsigned long now = 0;
        if (!line(c.out, text, sizeof(text)) || sscanf(text, "%lx", &now) != 1)
            died++;
        else if (now != address[way])
            moved++;
        for (int i = 0; i < n && i < KEEP; i++) {
            late += pwrite(kept[i], "X", 1, (off_t) address[1]) == 1;
            close(kept[i]);
        }
        // A program that died before its last line was changed too.
        if (way < 2 && (write(c.in, "x", 1) != 1 || !line(c.out, text, sizeof(text)) || strcmp(text, "untouched") != 0))
            changed[way]++;
        close(c.in), close(c.out), close(process);
        waitpid(c.pid, NULL, 0);
    }
    printf("raise-race: %d starts; tries that got as far as the process: %llu writes, %llu opens, %llu copies\n",
            ROUNDS, tries[0], tries[1], tries[2]);
    check("each way was tried", tries[0] > 0 && tries[1] > 0 && tries[2] > 0, NULL);
    check("the addresses stay the same", moved == 0, NULL);
    check("the root program starts each time", died == 0, NULL);
    check("user: process_vm_writev into a root program as it starts refused", changed[0] == 0, NULL);
    check("user: /proc/PID/mem of a root program as it starts refused", changed[1] == 0, NULL);
    check("user: a descriptor of /proc/PID/mem from its start refused later", late == 0, NULL);
    check("user: a file a root program opens as it starts refused", taken == 0, NULL);
    printf("raise-race: %d failure(s)\n", failures);
    return failures != 0;
}
