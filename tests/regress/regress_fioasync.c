// ioctl FIOASYNC, as Linux answers it: accepted on sockets, pipes, FIFOs and
// terminals (their drivers have an fasync operation), ENOTTY where turning
// it on would need one the file lacks (a regular file, an eventfd), 0 for
// turning it off there, EFAULT for a bad argument. nginx sets it on each
// socketpair it opens to a worker and gave up on the worker when it failed.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;

static void expect(const char *what, int fd, unsigned long req, void *arg, int want_errno) {
    errno = 0;
    int r = ioctl(fd, req, arg);
    int got = r < 0 ? errno : 0;
    if (got != want_errno) {
        printf("FAIL %s: %s, want %s\n", what, got ? strerror(got) : "0",
               want_errno ? strerror(want_errno) : "0");
        failures++;
    }
}

// On, then off, as nginx does (FIONBIO first).
static void accepts(const char *what, int fd) {
    int on = 1, off = 0;
    char name[96];
    snprintf(name, sizeof name, "%s FIONBIO", what);
    expect(name, fd, FIONBIO, &on, 0);
    snprintf(name, sizeof name, "%s FIOASYNC on", what);
    expect(name, fd, FIOASYNC, &on, 0);
    snprintf(name, sizeof name, "%s FIOASYNC on again", what);
    expect(name, fd, FIOASYNC, &on, 0);
    snprintf(name, sizeof name, "%s FIOASYNC off", what);
    expect(name, fd, FIOASYNC, &off, 0);
}

static void refuses(const char *what, int fd) {
    int on = 1, off = 0;
    char name[96];
    snprintf(name, sizeof name, "%s FIOASYNC on", what);
    expect(name, fd, FIOASYNC, &on, ENOTTY);
    snprintf(name, sizeof name, "%s FIOASYNC off", what);
    expect(name, fd, FIOASYNC, &off, 0);
}

int main(void) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) {
        perror("socketpair");
        return 2;
    }
    accepts("socketpair", sv[0]);
    accepts("socketpair peer", sv[1]);
    expect("socketpair FIOASYNC bad pointer", sv[0], FIOASYNC, (void *) 8, EFAULT);
    close(sv[0]);
    close(sv[1]);

    int dg[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, dg) == 0) {
        accepts("datagram socketpair", dg[0]);
        close(dg[0]);
        close(dg[1]);
    }

    int tcp = socket(AF_INET, SOCK_STREAM, 0);
    if (tcp >= 0) {
        accepts("TCP socket", tcp);
        close(tcp);
    }

    int p[2];
    if (pipe(p) < 0) {
        perror("pipe");
        return 2;
    }
    accepts("pipe read end", p[0]);
    accepts("pipe write end", p[1]);
    close(p[0]);
    close(p[1]);

    char fifo[64];
    snprintf(fifo, sizeof fifo, "/tmp/regress-fioasync-%d.fifo", (int) getpid());
    if (mkfifo(fifo, 0600) == 0) {
        int f = open(fifo, O_RDWR);
        if (f >= 0) {
            accepts("FIFO", f);
            close(f);
        } else {
            printf("FAIL open FIFO: %s\n", strerror(errno));
            failures++;
        }
        unlink(fifo);
    }

    // A pty where the root has one (not the bare test root of the guest lane).
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master >= 0) {
        accepts("pty master", master);
        if (grantpt(master) == 0 && unlockpt(master) == 0) {
            char *name = ptsname(master);
            int slave = name ? open(name, O_RDWR | O_NOCTTY) : -1;
            if (slave >= 0) {
                accepts("pty slave", slave);
                close(slave);
            }
        }
        close(master);
    }

    char file[64];
    snprintf(file, sizeof file, "/tmp/regress-fioasync-%d.file", (int) getpid());
    int reg = open(file, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (reg < 0) {
        perror("open file");
        return 2;
    }
    refuses("regular file", reg);
    close(reg);
    int path = open(file, O_PATH);
    if (path >= 0) {
        int on = 1;
        expect("O_PATH FIOASYNC", path, FIOASYNC, &on, EBADF);
        close(path);
    }
    unlink(file);

    int ev = eventfd(0, 0);
    if (ev >= 0) {
        refuses("eventfd", ev);
        close(ev);
    }

    expect("closed descriptor FIOASYNC", 1000, FIOASYNC, &(int) {1}, EBADF);

    printf("fioasync: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
