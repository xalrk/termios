// Preloaded into the tests: /ltpdev, a block device node with no driver, opens
// as memory of 400 MiB. The tests want a device before they mount a tmpfs,
// which does not look at it.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <linux/fs.h>

#define SIZE (400ull << 20)

static int device(void) {
    int fd = memfd_create("ltpdev", 0);
    if (fd >= 0 && ftruncate(fd, SIZE) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int do_open(const char *path, int flags, mode_t mode) {
    if (path != NULL && (uintptr_t) path > 4096 && !(flags & O_PATH) &&
            syscall(SYS_faccessat, AT_FDCWD, path, F_OK) == 0 && strcmp(path, "/ltpdev") == 0)
        return device();
    return syscall(SYS_openat, AT_FDCWD, path, flags, mode);
}
#define OPEN(name) \
    int name(const char *path, int flags, ...) { \
        mode_t mode = 0; \
        if (flags & (O_CREAT | __O_TMPFILE)) { \
            va_list args; \
            va_start(args, flags); \
            mode = va_arg(args, mode_t); \
            va_end(args); \
        } \
        return do_open(path, flags, mode); \
    }
OPEN(open)
OPEN(open64)

int ioctl(int fd, unsigned long request, ...) {
    va_list args;
    va_start(args, request);
    void *arg = va_arg(args, void *);
    va_end(args);
    struct stat info;
    if ((request == BLKGETSIZE64 || request == BLKSSZGET) && fstat(fd, &info) == 0 &&
            S_ISREG(info.st_mode) && info.st_size == (off_t) SIZE) {
        if (request == BLKGETSIZE64)
            *(uint64_t *) arg = SIZE;
        else
            *(int *) arg = 512;
        return 0;
    }
    return syscall(SYS_ioctl, fd, request, arg);
}
