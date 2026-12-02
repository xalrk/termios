// tmpfs memory accounting. File pages are charged when written, to the
// mount's size and to the guest memory cap, and the charge goes on truncate,
// when the last name and descriptor of a file are gone, and at umount:
// /proc/meminfo's Shmem shows it. A 3 GiB sparse file with three written
// pages costs three pages; filling a 64 MiB mount fails with ENOSPC; size=0
// is the default size, not unlimited. Needs root (mount). Usage:
// tmpfs-limits DIR (DIR is created and tmpfs mounted on it, then removed).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

static int failures;
static char base[200];

#define CHECK(cond, ...) do { \
    if (cond) { printf("ok   "); } else { printf("FAIL "); failures++; } \
    printf(__VA_ARGS__); printf("\n"); \
} while (0)

static long shmem_kb(void) {
    FILE *f = fopen("/proc/meminfo", "r");
    if (f == NULL)
        return -1;
    char line[128];
    long kb = -1;
    while (fgets(line, sizeof(line), f))
        if (sscanf(line, "Shmem: %ld kB", &kb) == 1)
            break;
    fclose(f);
    return kb;
}

static const char *P(const char *rel) {
    static char buf[2][400];
    static int which;
    char *b = buf[which++ % 2];
    snprintf(b, sizeof(buf[0]), "%s/%s", base, rel);
    return b;
}

static void sparse(long start) {
    int fd = open(P("sparse"), O_RDWR | O_CREAT, 0644);
    CHECK(fd >= 0 && ftruncate(fd, 3LL << 30) == 0, "ftruncate 3 GiB on a 64 MiB mount (errno %d)", errno);
    struct stat st;
    fstat(fd, &st);
    CHECK(st.st_size == 3LL << 30 && st.st_blocks == 0, "sparse: size %lld, blocks %lld", (long long) st.st_size,
          (long long) st.st_blocks);
    CHECK(shmem_kb() - start == 0, "growing charges nothing (Shmem +%ld kB)", shmem_kb() - start);
    char zero[8] = {1};
    CHECK(pread(fd, zero, 8, 2LL << 30) == 8 && memcmp(zero, "\0\0\0\0\0\0\0\0", 8) == 0, "a hole reads zeros");
    off_t at[3] = {0, 1LL << 30, (3LL << 30) - 4096};
    for (int i = 0; i < 3; i++)
        if (pwrite(fd, "page", 4, at[i]) != 4)
            CHECK(0, "pwrite at %lld (errno %d)", (long long) at[i], errno);
    fstat(fd, &st);
    CHECK(st.st_blocks == 3 * 8, "three pages written: blocks %lld", (long long) st.st_blocks);
    CHECK(shmem_kb() - start == 12, "three pages charged (Shmem +%ld kB)", shmem_kb() - start);
    char back[4];
    CHECK(pread(fd, back, 4, 1LL << 30) == 4 && memcmp(back, "page", 4) == 0, "written page reads back");
    CHECK(ftruncate(fd, 4096) == 0, "shrink to one page");
    CHECK(shmem_kb() - start == 4, "shrinking frees the pages past the end (Shmem +%ld kB)", shmem_kb() - start);
    CHECK(ftruncate(fd, 2) == 0 && ftruncate(fd, 4096) == 0 && pread(fd, back, 4, 0) == 4 &&
          memcmp(back, "pa\0\0", 4) == 0, "shrink then grow reads zeros past the old end");
    close(fd);
    unlink(P("sparse"));
    CHECK(shmem_kb() - start == 0, "unlink frees it (Shmem +%ld kB)", shmem_kb() - start);
}

static void fill(long start) {
    int fd = open(P("fill"), O_WRONLY | O_CREAT, 0644);
    static char block[65536];
    memset(block, 'x', sizeof(block));
    long long total = 0;
    ssize_t n;
    while ((n = write(fd, block, sizeof(block))) > 0)
        total += n;
    int err = errno;
    CHECK(n < 0 && err == ENOSPC, "filling stops with ENOSPC (errno %d)", err);
    CHECK(total > (60LL << 20) && total <= (64LL << 20), "wrote %lld bytes of 64 MiB", total);
    struct statfs sf;
    statfs(base, &sf);
    CHECK(sf.f_bfree == 0, "statfs: %llu blocks free", (unsigned long long) sf.f_bfree);
    long held = shmem_kb() - start;
    CHECK(held >= 60 * 1024, "the data is charged (Shmem +%ld kB)", held);
    // Unlinked but open: still charged until the last close.
    unlink(P("fill"));
    CHECK(shmem_kb() - start == held, "unlinked while open: still charged");
    close(fd);
    CHECK(shmem_kb() - start == 0, "last close frees it (Shmem +%ld kB)", shmem_kb() - start);
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: tmpfs-limits DIR\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    snprintf(base, sizeof(base), "%s/tmpfs-limits-mnt", argv[1]);
    mkdir(base, 0755);
    long start = shmem_kb();
    CHECK(start >= 0, "Shmem in /proc/meminfo: %ld kB", start);
    if (mount("none", base, "tmpfs", 0, "size=64m") < 0) {
        printf("FAIL mount: %s\n", strerror(errno));
        return 1;
    }
    sparse(start);
    fill(start);
    // A file left behind is freed by the umount.
    int fd = open(P("kept"), O_WRONLY | O_CREAT, 0644);
    CHECK(fd >= 0 && write(fd, "kept", 4) == 4, "write a file to leave behind");
    CHECK(umount(base) < 0 && errno == EBUSY, "umount with the file open: EBUSY");
    close(fd);
    CHECK(shmem_kb() - start == 4, "left behind: one page (Shmem +%ld kB)", shmem_kb() - start);
    CHECK(umount(base) == 0, "umount");
    CHECK(shmem_kb() - start == 0, "umount frees it (Shmem +%ld kB)", shmem_kb() - start);

    // size=0 is the default size: bounded, at most half of the memory cap.
    CHECK(mount("none", base, "tmpfs", 0, "size=0") == 0, "mount size=0");
    struct statfs sf;
    statfs(base, &sf);
    unsigned long long bytes = (unsigned long long) sf.f_blocks * sf.f_bsize;
    CHECK(bytes > 0 && bytes <= (2ULL << 30), "size=0 gives %llu MiB", bytes >> 20);
    umount(base);
    CHECK(mount("none", base, "tmpfs", 0, NULL) == 0, "mount without options");
    statfs(base, &sf);
    bytes = (unsigned long long) sf.f_blocks * sf.f_bsize;
    CHECK(bytes > 0 && bytes <= (2ULL << 30), "default size %llu MiB", bytes >> 20);
    umount(base);
    rmdir(base);
    if (failures) {
        printf("tmpfs-limits-failed %d\n", failures);
        return 1;
    }
    printf("tmpfs-limits-ok\n");
    return 0;
}
