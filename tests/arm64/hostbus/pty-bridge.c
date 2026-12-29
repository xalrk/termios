// Host-only harness: runs the host bus with the fake providers and exposes
// one connection to a child process through a raw pseudo-terminal named by
// TERMIOS_BUS. Lets the guest client tools be tested on any Linux host.
//   pty-bridge COMMAND [ARGS...]    exit status is the command's
#include <fcntl.h>
#include <pthread.h>
#include <pty.h>
#include <signal.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include "tests/arm64/hostbus/harness.h"
#include "tests/arm64/hostbus/test-providers.h"

static struct fd *conn;
static int master;

static void *to_bus(void *arg) {
    (void) arg;
    uint8_t buf[8192];
    for (;;) {
        ssize_t n = read(master, buf, sizeof(buf));
        if (n <= 0)
            break;
        size_t off = 0;
        while (off < (size_t) n) {
            ssize_t w = h_write(conn, buf + off, (size_t) n - off);
            if (w < 0)
                return NULL;
            off += (size_t) w;
        }
    }
    return NULL;
}

static void *from_bus(void *arg) {
    (void) arg;
    uint8_t buf[8192];
    for (;;) {
        ssize_t n = conn->ops->read(conn, buf, sizeof(buf));
        if (n <= 0)
            break;
        size_t off = 0;
        while (off < (size_t) n) {
            ssize_t w = write(master, buf + off, (size_t) n - off);
            if (w <= 0)
                return NULL;
            off += (size_t) w;
        }
    }
    return NULL;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: pty-bridge COMMAND [ARGS...]\n");
        return 2;
    }
    hostbus_init();
    test_echo_register();
    test_policy_install();
    struct termios raw;
    cfmakeraw(&raw);
    char name[64];
    int slave;
    if (openpty(&master, &slave, name, &raw, NULL) < 0) {
        perror("openpty");
        return 2;
    }
    conn = h_open(false);
    pthread_t a, b;
    pthread_create(&a, NULL, to_bus, NULL);
    pthread_create(&b, NULL, from_bus, NULL);
    pid_t pid = fork();
    if (pid == 0) {
        close(master);
        close(slave);
        setenv("TERMIOS_BUS", name, 1);
        execvp(argv[1], argv + 1);
        _exit(127);
    }
    // Keep the slave open: with no slave descriptor the master reads EIO.
    int status;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
