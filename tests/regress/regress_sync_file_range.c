// sync_file_range (AArch64 call 84: fd, offset, nbytes, flags) answers as
// on Linux: EINVAL for unknown flags and bad ranges, EBADF for a closed or
// O_PATH descriptor, ESPIPE for a pipe or socket, 0 for files and
// directories with each flag combination. It used to be a stub that failed
// with ENOSYS and printed a line each time (about 1000 during PostgreSQL's
// initdb); run_kernel_fixes.sh runs this with a clean stderr required.
// The call is made raw, so the argument order is the host kernel's.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#define NR_SYNC_FILE_RANGE 84
#define WAIT_BEFORE 1
#define WRITE 2
#define WAIT_AFTER 4

static int failures;

static void expect(const char *what, int fd, int64_t offset, int64_t nbytes, unsigned flags, int want) {
    errno = 0;
    long r = syscall(NR_SYNC_FILE_RANGE, fd, offset, nbytes, flags);
    int got = r < 0 ? errno : 0;
    if (got != want) {
        printf("FAIL %s: %s, want %s\n", what, got ? strerror(got) : "0", want ? strerror(want) : "0");
        failures++;
    }
}

int main(void) {
#if !defined(__aarch64__)
    printf("not AArch64: call 84 is another call here\n");
    return 2;
#endif
    char file[64];
    snprintf(file, sizeof file, "/tmp/regress-sync-file-range-%d", (int) getpid());
    int fd = open(file, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        perror("open");
        return 2;
    }
    char buf[8192];
    memset(buf, 'x', sizeof buf);
    if (write(fd, buf, sizeof buf) != (ssize_t) sizeof buf) {
        perror("write");
        return 2;
    }

    for (unsigned flags = 0; flags <= 7; flags++) {
        char what[64];
        snprintf(what, sizeof what, "file, flags %u", flags);
        expect(what, fd, 0, 0, flags, 0);
        snprintf(what, sizeof what, "file range, flags %u", flags);
        expect(what, fd, 4096, 4096, flags, 0);
    }
    expect("past the end", fd, 1 << 30, 4096, WRITE, 0);
    expect("up to the largest offset", fd, 1, INT64_MAX - 1, WRITE, 0);
    expect("flag 8", fd, 0, 0, 8, EINVAL);
    expect("flags 0x10 and write", fd, 0, 0, 0x10 | WRITE, EINVAL);
    expect("negative offset", fd, -1, 0, WRITE, EINVAL);
    expect("negative length", fd, 0, -1, WRITE, EINVAL);
    expect("range past the largest offset", fd, INT64_MAX, 1, WRITE, EINVAL);
    expect("closed descriptor", 1000, 0, 0, WRITE, EBADF);
    close(fd);

    int path = open(file, O_PATH);
    if (path >= 0) {
        expect("O_PATH", path, 0, 0, WRITE, EBADF);
        close(path);
    }
    int ro = open(file, O_RDONLY);
    if (ro >= 0) {
        expect("read-only file", ro, 0, 0, WAIT_BEFORE | WRITE | WAIT_AFTER, 0);
        close(ro);
    }
    unlink(file);

    int dir = open("/tmp", O_RDONLY | O_DIRECTORY);
    if (dir >= 0) {
        expect("directory", dir, 0, 0, WRITE | WAIT_AFTER, 0);
        close(dir);
    }

    int p[2];
    if (pipe(p) == 0) {
        expect("pipe", p[0], 0, 0, WRITE, ESPIPE);
        expect("pipe, no flags", p[1], 0, 0, 0, ESPIPE);
        close(p[0]);
        close(p[1]);
    }
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0) {
        expect("socket", sv[0], 0, 0, WRITE, ESPIPE);
        close(sv[0]);
        close(sv[1]);
    }

    printf("sync-file-range: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
