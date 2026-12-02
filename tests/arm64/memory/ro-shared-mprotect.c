// A shared mapping of a file opened read-only can never become writable,
// as on Linux: mprotect(PROT_WRITE) on it fails with EACCES, and so does
// mapping it shared and writable; a private mapping may become writable.
// The interpreter's write accessors rely on this: a guest page writable in
// its page table is writable on the host too. Checked for a file on the
// guest filesystem (also mapped past its end) and for a tmpfs file opened
// read-only (a memfd reopened through /proc/self/fd, or, where that is not
// supported, a file on a tmpfs the test mounts; skipped without either).
//   ro-shared-mprotect DIR
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define PG 4096
static int failed;

static void expect(const char *what, int result, int want_errno) {
    int ok = want_errno ? result == -1 && errno == want_errno : result == 0;
    printf("%s: %s (want %s): %s\n", what, result == 0 ? "allowed" : strerror(errno),
           want_errno ? strerror(want_errno) : "allowed", ok ? "ok" : "FAIL");
    failed += !ok;
}

static void check(const char *name, int fd, size_t length) {
    char what[160];
    void *map = mmap(NULL, length, PROT_READ, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        printf("%s: mmap shared read-only: %s: FAIL\n", name, strerror(errno));
        failed++;
        return;
    }
    snprintf(what, sizeof(what), "%s: mprotect(PROT_WRITE) on a shared map", name);
    errno = 0;
    expect(what, mprotect(map, length, PROT_READ | PROT_WRITE), EACCES);
    munmap(map, length);

    snprintf(what, sizeof(what), "%s: mmap shared and writable", name);
    errno = 0;
    map = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    expect(what, map == MAP_FAILED ? -1 : 0, EACCES);
    if (map != MAP_FAILED)
        munmap(map, length);

    snprintf(what, sizeof(what), "%s: mprotect(PROT_WRITE) on a private map", name);
    map = mmap(NULL, length, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map == MAP_FAILED) {
        printf("%s: mmap private: %s: FAIL\n", name, strerror(errno));
        failed++;
        return;
    }
    expect(what, mprotect(map, length, PROT_READ | PROT_WRITE), 0);
    munmap(map, length);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc != 2) {
        fprintf(stderr, "usage: ro-shared-mprotect DIR\n");
        return 2;
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/ro-shared-mprotect-file", argv[1]);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    static char page[2 * PG];
    if (fd < 0 || write(fd, page, sizeof(page)) != (ssize_t) sizeof(page)) {
        perror("file");
        return 1;
    }
    close(fd);
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        perror("open read-only");
        return 1;
    }
    check("file", fd, 2 * PG);
    check("file mapped past its end", fd, 8 * PG);
    close(fd);
    unlink(path);

    int memfd = memfd_create("ro-shared-mprotect", 0);
    if (memfd < 0 || write(memfd, page, sizeof(page)) != (ssize_t) sizeof(page)) {
        printf("memfd: %s: FAIL\n", strerror(errno));
        failed++;
    } else {
        char self[64];
        snprintf(self, sizeof(self), "/proc/self/fd/%d", memfd);
        int ro = open(self, O_RDONLY);
        if (ro >= 0) {
            check("memfd reopened read-only", ro, 2 * PG);
            close(ro);
        } else {
            printf("memfd reopened read-only: %s; trying a tmpfs mount\n", strerror(errno));
            char dir[512], file[600];
            snprintf(dir, sizeof(dir), "%s/ro-shared-tmpfs", argv[1]);
            snprintf(file, sizeof(file), "%s/file", dir);
            mkdir(dir, 0755);
            if (mount("tmpfs", dir, "tmpfs", 0, NULL) != 0) {
                printf("tmpfs: mount: %s: skipped\n", strerror(errno));
            } else {
                int rw = open(file, O_RDWR | O_CREAT | O_TRUNC, 0644);
                if (rw < 0 || write(rw, page, sizeof(page)) != (ssize_t) sizeof(page)) {
                    printf("tmpfs file: %s: FAIL\n", strerror(errno));
                    failed++;
                } else {
                    close(rw);
                    ro = open(file, O_RDONLY);
                    if (ro < 0) {
                        printf("tmpfs file opened read-only: %s: FAIL\n", strerror(errno));
                        failed++;
                    } else {
                        check("tmpfs file opened read-only", ro, 2 * PG);
                        close(ro);
                    }
                }
                unlink(file);
                umount(dir);
            }
            rmdir(dir);
        }
        close(memfd);
    }
    if (failed) {
        printf("ro-shared-mprotect-failed %d\n", failed);
        return 1;
    }
    printf("ro-shared-mprotect-ok\n");
    return 0;
}
