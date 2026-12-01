// O_PATH descriptors: the open ignores every flag but O_CLOEXEC,
// O_DIRECTORY and O_NOFOLLOW (no truncation, no creation), and the
// descriptor only names the file: I/O, mmap, ftruncate, fchmod, fchown,
// ioctl and getdents fail with EBADF, while fstat, fstatfs, dup, fchdir, use
// as a dirfd and a re-open through /proc/self/fd work. The output is compared
// with the same program run natively.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

static const char *res(long r) {
    if (r >= 0)
        return "ok";
    switch (errno) {
    case EBADF: return "EBADF";
    case ENOENT: return "ENOENT";
    case EISDIR: return "EISDIR";
    case EINVAL: return "EINVAL";
    case ENOTDIR: return "ENOTDIR";
    case EACCES: return "EACCES";
    case EPERM: return "EPERM";
    case ENOTTY: return "ENOTTY";
    default: return "other";
    }
}

static char type_of(int fd) {
    struct stat st;
    if (fstat(fd, &st) < 0)
        return '-';
    return S_ISREG(st.st_mode) ? 'f' : S_ISDIR(st.st_mode) ? 'd' : S_ISCHR(st.st_mode) ? 'c' :
        S_ISLNK(st.st_mode) ? 'l' : '?';
}

// Everything an O_PATH descriptor of a file must refuse.
static void refused(const char *label, int fd) {
    char buf[8];
    struct iovec iov = {buf, sizeof buf};
    int n;
    printf("%s: fstat=%c", label, type_of(fd));
    printf(" read=%s", res(read(fd, buf, sizeof buf)));
    printf(" write=%s", res(write(fd, "x", 1)));
    printf(" pread=%s", res(pread(fd, buf, sizeof buf, 0)));
    printf(" pwrite=%s", res(pwrite(fd, "x", 1, 0)));
    printf(" readv=%s", res(readv(fd, &iov, 1)));
    printf(" writev=%s", res(writev(fd, &iov, 1)));
    void *map = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
    printf(" mmap=%s", map == MAP_FAILED ? res(-1) : "ok");
    if (map != MAP_FAILED)
        munmap(map, 4096);
    printf(" ftruncate=%s", res(ftruncate(fd, 0)));
    printf(" fchmod=%s", res(fchmod(fd, 0600)));
    printf(" fchown=%s", res(fchown(fd, -1, -1)));
    printf(" ioctl=%s", res(ioctl(fd, FIONREAD, &n)));
    printf(" fsync=%s", res(fsync(fd)));
    int flags = fcntl(fd, F_GETFL);
    printf(" getfl=%s", flags < 0 ? res(-1) : (flags & (O_PATH | O_ACCMODE | O_NONBLOCK)) == O_PATH ? "path" : "other");
    printf(" setfl=%s", res(fcntl(fd, F_SETFL, O_NONBLOCK)));
    int dup = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    printf(" dup=%c", dup >= 0 ? type_of(dup) : '-');
    if (dup >= 0)
        close(dup);
    struct statfs sfs;
    printf(" fstatfs=%s\n", res(fstatfs(fd, &sfs)));
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    char dir[512];
    snprintf(dir, sizeof dir, "%s/opath.XXXXXX", argc > 1 ? argv[1] : "/tmp");
    if (mkdtemp(dir) == NULL || chdir(dir) < 0) {
        perror("setup");
        return 2;
    }
    int f = open("f", O_WRONLY | O_CREAT, 0644);
    if (f < 0 || write(f, "data", 4) != 4 || close(f) < 0 || symlink("f", "link") < 0 || mkdir("d", 0755) < 0) {
        perror("setup");
        return 2;
    }
    struct stat st;

    // Flags that Linux ignores under O_PATH.
    int fd = open("f", O_PATH | O_WRONLY | O_TRUNC);
    printf("O_PATH|O_WRONLY|O_TRUNC: %s size=%lld\n", res(fd), stat("f", &st) == 0 ? (long long) st.st_size : -1LL);
    if (fd >= 0)
        refused("file", fd);
    if (fd >= 0)
        close(fd);
    fd = open("new", O_PATH | O_CREAT, 0644);
    printf("O_PATH|O_CREAT: %s created=%s\n", res(fd), access("new", F_OK) == 0 ? "yes" : "no");
    if (fd >= 0)
        close(fd);
    fd = open("d", O_PATH | O_RDWR);
    printf("O_PATH|O_RDWR on a directory: %s\n", res(fd));
    if (fd >= 0)
        close(fd);

    // A directory: no getdents, but fchdir and use as dirfd.
    fd = open("d", O_PATH | O_DIRECTORY);
    char dents[1024];
    printf("dir: fstat=%c getdents=%s", type_of(fd), res(syscall(SYS_getdents64, fd, dents, sizeof dents)));
    int inner = openat(fd, "../f", O_RDONLY);
    printf(" openat=%s", res(inner));
    if (inner >= 0)
        close(inner);
    printf(" fstatat=%s", res(fstatat(fd, "../f", &st, 0)));
    printf(" fchdir=%s", res(fchdir(fd)));
    char cwd[600];
    printf(" cwd=%s\n", getcwd(cwd, sizeof cwd) && strcmp(strrchr(cwd, '/'), "/d") == 0 ? "d" : "other");
    if (chdir(dir) < 0)
        return 2;
    if (fd >= 0)
        close(fd);

    // A re-open through /proc/self/fd is an ordinary open.
    fd = open("f", O_PATH);
    char proc[64], data[8] = {0};
    snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
    int again = open(proc, O_RDONLY);
    printf("reopen: %s read=%s", res(again), again >= 0 && read(again, data, 4) == 4 && memcmp(data, "data", 4) == 0 ? "data" : "none");
    if (again >= 0)
        close(again);
    if (fd >= 0)
        close(fd);
    printf("\n");

    // A link itself, and a device node.
    fd = open("link", O_PATH | O_NOFOLLOW);
    if (fd >= 0)
        refused("link", fd);
    if (fd >= 0)
        close(fd);
    fd = open("/dev/null", O_PATH | O_WRONLY);
    if (fd >= 0)
        refused("/dev/null", fd);
    if (fd >= 0)
        close(fd);

    printf("f after all: size=%lld\n", stat("f", &st) == 0 ? (long long) st.st_size : -1LL);
    unlink("link");
    unlink("f");
    unlink("new");
    rmdir("d");
    if (chdir("/") == 0)
        rmdir(dir);
    printf("opath-done\n");
    return 0;
}
