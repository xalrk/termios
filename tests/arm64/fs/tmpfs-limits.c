// tmpfs memory accounting. File pages are charged when written, to the
// mount's size and to the guest memory cap, and the charge goes on truncate,
// when the last name and descriptor of a file are gone, and at umount:
// /proc/meminfo's Shmem shows it. A 3 GiB sparse file with three written
// pages costs three pages; filling a 64 MiB mount fails with ENOSPC; size=0
// is the default size, not unlimited. A mapped file that shrinks keeps host
// pages under its mappings (zeros), so neither a store nor a kernel copy past
// the end takes down the emulator, and growing it again reads zeros. Needs
// root (mount). Usage: tmpfs-limits DIR, or tmpfs-limits map DIR for the
// mapping cases alone (run-tmpfs-limits.sh runs that with the host's /tmp
// read-only, as an iOS app's is).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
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

// start: Shmem with the mount made. Data pages and the index nodes above
// them (three for these: one per level under the root, which a 3 GiB file
// has three of) are charged; metadata is charged too, so the file's own
// baseline is taken after it is made.
static void sparse(long start) {
    int fd = open(P("sparse"), O_RDWR | O_CREAT, 0644);
    long made = shmem_kb();
    CHECK(fd >= 0 && ftruncate(fd, 3LL << 30) == 0, "ftruncate 3 GiB on a 64 MiB mount (errno %d)", errno);
    struct stat st;
    fstat(fd, &st);
    CHECK(st.st_size == 3LL << 30 && st.st_blocks == 0, "sparse: size %lld, blocks %lld", (long long) st.st_size,
          (long long) st.st_blocks);
    CHECK(shmem_kb() - made == 0, "growing charges nothing (Shmem +%ld kB)", shmem_kb() - made);
    char zero[8] = {1};
    CHECK(pread(fd, zero, 8, 2LL << 30) == 8 && memcmp(zero, "\0\0\0\0\0\0\0\0", 8) == 0, "a hole reads zeros");
    off_t at[3] = {0, 1LL << 30, (3LL << 30) - 4096};
    for (int i = 0; i < 3; i++)
        if (pwrite(fd, "page", 4, at[i]) != 4)
            CHECK(0, "pwrite at %lld (errno %d)", (long long) at[i], errno);
    fstat(fd, &st);
    CHECK(st.st_blocks == 3 * 8, "three pages written: blocks %lld", (long long) st.st_blocks);
    CHECK(shmem_kb() - made == 12 + 28, "three pages and seven index nodes charged (Shmem +%ld kB)", shmem_kb() - made);
    char back[4];
    CHECK(pread(fd, back, 4, 1LL << 30) == 4 && memcmp(back, "page", 4) == 0, "written page reads back");
    CHECK(ftruncate(fd, 4096) == 0, "shrink to one page");
    CHECK(shmem_kb() - made == 4 + 12, "shrinking frees the pages and nodes past the end (Shmem +%ld kB)",
          shmem_kb() - made);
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
    long now = shmem_kb() - start;
    CHECK(now <= held && now >= held - 4, "unlinked while open: still charged (only the name went)");
    close(fd);
    CHECK(shmem_kb() - start == 0, "last close frees it (Shmem +%ld kB)", shmem_kb() - start);
}

// Linux sends SIGBUS for a mapped page wholly past the end of the file;
// here such a page reads as zeros and takes stores that the next growth
// clears. What matters is that nothing crashes.
static void mapped(void) {
    int fd = open(P("m"), O_RDWR | O_CREAT, 0644);
    CHECK(fd >= 0 && ftruncate(fd, 16384) == 0 && pwrite(fd, "data", 4, 0) == 4, "a 16 KiB file");
    errno = 0;
    char *p = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(p != MAP_FAILED, "mmap shared (errno %d)", errno);
    if (p == MAP_FAILED) {
        close(fd);
        unlink(P("m"));
        return;
    }
    p[4096] = 'm';
    char c = 0;
    CHECK(pread(fd, &c, 1, 4096) == 1 && c == 'm', "a store through the map reaches the file");
    CHECK(ftruncate(fd, 0) == 0, "shrink to 0 while mapped");
    int zero = open("/dev/zero", O_RDONLY);
    errno = 0;
    ssize_t n = read(zero, p, 4096);
    CHECK(n == 4096 || (n < 0 && errno == EFAULT), "a kernel copy past the end: %zd (errno %d)", n, errno);
    close(zero);
    p[8192] = 'x';
    CHECK(p[8192] == 'x' || p[8192] == 0, "a store past the end");
    CHECK(ftruncate(fd, 16384) == 0, "grow back to 16 KiB");
    char back[2] = {1, 1};
    CHECK(pread(fd, back, 1, 8192) == 1 && pread(fd, back + 1, 1, 0) == 1 && back[0] == 0 && back[1] == 0,
          "grown again: zeros (%d %d)", back[0], back[1]);
    CHECK(p[8192] == 0 && p[0] == 0, "the map sees the zeros");
    munmap(p, 16384);
    // A map longer than the file: pages past the end are there.
    CHECK(ftruncate(fd, 4096) == 0, "a 4 KiB file");
    p = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(p != MAP_FAILED, "map 16 KiB of it");
    if (p != MAP_FAILED) {
        p[12288] = 'y';
        struct stat st;
        fstat(fd, &st);
        CHECK(st.st_size == 4096, "a store past the end leaves the size (%lld)", (long long) st.st_size);
        munmap(p, 16384);
    }
    close(fd);
    unlink(P("m"));
}

static char base_b[220];

// A second mount beside the first.
static int mount_b(const char *options) {
    mkdir(base_b, 0755);
    return mount("none", base_b, "tmpfs", 0, options);
}

// Single bytes 2^39 bytes apart: each needs its own index nodes, which are
// charged, so a 64 MiB mount takes about a quarter as many as it has pages.
static void far_apart(void) {
    CHECK(mount("none", base, "tmpfs", 0, "size=64m") == 0, "mount size=64m");
    int fd = open(P("far"), O_RDWR | O_CREAT, 0644);
    long i = 0;
    while (i < 20000 && pwrite(fd, "x", 1, (off_t) i << 39) == 1)
        i++;
    int err = errno;
    CHECK(i < 20000 && err == ENOSPC, "far-apart bytes stop with ENOSPC (errno %d)", err);
    CHECK(i > 3000 && i < 4400, "%ld far-apart bytes in 16384 pages", i);
    close(fd);
    unlink(P("far"));
    CHECK(umount(base) == 0, "umount");
}

// Link targets, names and inodes are charged and counted.
static void metadata(void) {
    CHECK(mount("none", base, "tmpfs", 0, "size=1m") == 0, "mount size=1m");
    static char target[4001];
    memset(target, 'a', 4000);
    int i = 0;
    char name[32];
    for (; i < 3000; i++) {
        snprintf(name, sizeof(name), "l%d", i);
        if (symlink(target, P(name)) < 0)
            break;
    }
    int err = errno;
    CHECK(i < 300 && err == ENOSPC, "4000-byte links on a 1 MiB mount: %d, then errno %d", i, err);
    for (int j = 0; j < i; j++) {
        snprintf(name, sizeof(name), "l%d", j);
        unlink(P(name));
    }
    CHECK(umount(base) == 0, "umount");
    CHECK(mount("none", base, "tmpfs", 0, "nr_inodes=64") == 0, "mount nr_inodes=64");
    int fd = open(P("f"), O_WRONLY | O_CREAT, 0644);
    close(fd);
    for (i = 0; i < 3000; i++) {
        snprintf(name, sizeof(name), "h%d", i);
        if (link(P("f"), P(name)) < 0)
            break;
    }
    err = errno;
    CHECK(i < 64 && err == ENOSPC, "hard links with nr_inodes=64: %d, then errno %d", i, err);
    for (int j = 0; j < i; j++) {
        snprintf(name, sizeof(name), "h%d", j);
        unlink(P(name));
    }
    unlink(P("f"));
    CHECK(umount(base) == 0, "umount");
}

// What a guest asks for is bounded by the budget of all mounts together.
static void clamps(void) {
    struct statfs sf;
    CHECK(mount("none", base, "tmpfs", 0, "size=100g,nr_inodes=100000000") == 0, "mount size=100g,nr_inodes=1e8");
    statfs(base, &sf);
    unsigned long long bytes = (unsigned long long) sf.f_blocks * sf.f_bsize;
    CHECK(bytes > 0 && bytes <= (2ULL << 30), "size=100g gives %llu MiB", bytes >> 20);
    CHECK(sf.f_files > 0 && sf.f_files <= (1ULL << 19), "nr_inodes=1e8 gives %llu", (unsigned long long) sf.f_files);
    CHECK(umount(base) == 0, "umount");
}

// Two mounts share one budget (2 GiB with the default cap): with 1200 MiB
// in the first, the second takes well under its own default size.
static void global_budget(void) {
    CHECK(mount("none", base, "tmpfs", 0, "size=1200m") == 0, "mount a, size=1200m");
    CHECK(mount_b(NULL) == 0, "mount b beside it (default size)");
    static char block[1 << 20];
    memset(block, 'g', sizeof(block));
    int fd = open(P("a"), O_WRONLY | O_CREAT, 0644);
    long long total = 0;
    ssize_t n;
    while ((n = write(fd, block, sizeof(block))) > 0)
        total += n;
    int err = errno;
    CHECK(err == ENOSPC && total > (1100LL << 20), "a fills at %lld MiB (errno %d)", total >> 20, err);
    char bx[240];
    snprintf(bx, sizeof(bx), "%s/x", base_b);
    int fb = open(bx, O_WRONLY | O_CREAT, 0644);
    long long in_b = 0;
    while (fb >= 0 && in_b < (1500LL << 20) && (n = write(fb, block, sizeof(block))) > 0)
        in_b += n;
    err = errno;
    CHECK(in_b < (1000LL << 20) && err == ENOMEM, "b stops at %lld MiB with the budget spent (errno %d)",
          in_b >> 20, err);
    if (fb >= 0)
        close(fb);
    close(fd);
    unlink(bx);
    CHECK(umount(base_b) == 0, "umount b");
    rmdir(base_b);
    unlink(P("a"));
    CHECK(umount(base) == 0, "umount a");
}

// A mapped file is charged for every page of its host file, holes
// included, since stores through a mapping are not seen: a map larger than
// what is left fails, one that fits works and costs its length (an LMDB-style
// map over a small file, within the budget), and windows mapped and filled
// one after another stop at the mount's size. Nothing gets past the budget.
static void sparse_map(long start) {
    int fd = open(P("lmdb"), O_RDWR | O_CREAT, 0644);
    long made = shmem_kb();
    CHECK(fd >= 0 && ftruncate(fd, 3LL << 30) == 0, "a 3 GiB sparse file");
    errno = 0;
    char *p = mmap(NULL, 3LL << 30, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(p == MAP_FAILED && (errno == ENOSPC || errno == ENOMEM),
          "map all 3 GiB of it on a 64 MiB mount: refused (errno %d)", errno);
    if (p != MAP_FAILED)
        munmap(p, 3LL << 30);
    CHECK(ftruncate(fd, 4096) == 0, "make it 4 KiB");
    p = mmap(NULL, 32 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(p != MAP_FAILED, "map 32 MiB of a 4 KiB file (errno %d)", errno);
    if (p != MAP_FAILED) {
        p[0] = 'd';
        munmap(p, 32 << 20);
    }
    long held = shmem_kb() - made;
    CHECK(held >= 32 * 1024 && held <= 32 * 1024 + 64, "the 32 MiB map is charged: %ld kB", held);
    close(fd);
    unlink(P("lmdb"));
    CHECK(shmem_kb() - start == 0, "unlink frees it (Shmem +%ld kB)", shmem_kb() - start);

    // mmap, fill, munmap at growing offsets: stops at the mount's size.
    fd = open(P("windows"), O_RDWR | O_CREAT, 0644);
    const size_t window = 8 << 20;
    long long filled = 0;
    for (off_t off = 0; off < (1LL << 30); off += window) {
        p = mmap(NULL, window, PROT_READ | PROT_WRITE, MAP_SHARED, fd, off);
        if (p == MAP_FAILED)
            break;
        memset(p, 1, window);
        munmap(p, window);
        filled += window;
    }
    int err = errno;
    CHECK(filled < (64LL << 20) && (err == ENOSPC || err == ENOMEM),
          "mapped windows stop at %lld MiB (errno %d)", filled >> 20, err);
    struct statfs sf;
    statfs(base, &sf);
    CHECK(shmem_kb() - start <= 64 * 1024, "Shmem stays within the mount: +%ld kB", shmem_kb() - start);
    close(fd);
    unlink(P("windows"));
    CHECK(shmem_kb() - start == 0, "unlink frees it (Shmem +%ld kB)", shmem_kb() - start);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 3 && strcmp(argv[1], "map") == 0) {
        snprintf(base, sizeof(base), "%s/tmpfs-limits-mnt", argv[2]);
        mkdir(base, 0755);
        if (mount("none", base, "tmpfs", 0, "size=64m") < 0) {
            printf("FAIL mount: %s\n", strerror(errno));
            return 1;
        }
        mapped();
        umount(base);
        rmdir(base);
        if (failures) {
            printf("tmpfs-limits-failed %d\n", failures);
            return 1;
        }
        printf("tmpfs-limits-ok\n");
        return 0;
    }
    if (argc != 2) {
        fprintf(stderr, "usage: tmpfs-limits [map] DIR\n");
        return 2;
    }
    snprintf(base, sizeof(base), "%s/tmpfs-limits-mnt", argv[1]);
    snprintf(base_b, sizeof(base_b), "%s/tmpfs-limits-b", argv[1]);
    mkdir(base, 0755);
    long before = shmem_kb();
    CHECK(before >= 0, "Shmem in /proc/meminfo: %ld kB", before);
    if (mount("none", base, "tmpfs", 0, "size=64m") < 0) {
        printf("FAIL mount: %s\n", strerror(errno));
        return 1;
    }
    long start = shmem_kb();
    CHECK(start - before <= 4, "an empty mount: its root (Shmem +%ld kB)", start - before);
    sparse(start);
    fill(start);
    mapped();
    CHECK(shmem_kb() - start == 0, "a mapped file's pages go with it (Shmem +%ld kB)", shmem_kb() - start);
    sparse_map(start);
    // A file left behind is freed by the umount.
    int fd = open(P("kept"), O_WRONLY | O_CREAT, 0644);
    CHECK(fd >= 0 && write(fd, "kept", 4) == 4, "write a file to leave behind");
    CHECK(umount(base) < 0 && errno == EBUSY, "umount with the file open: EBUSY");
    close(fd);
    long left = shmem_kb() - start;
    CHECK(left >= 4 && left <= 8, "left behind: one page and its metadata (Shmem +%ld kB)", left);
    CHECK(umount(base) == 0, "umount");
    CHECK(shmem_kb() - before == 0, "umount frees it (Shmem +%ld kB)", shmem_kb() - before);
    far_apart();
    metadata();
    clamps();
    global_budget();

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
