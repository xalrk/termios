// /proc/self/statm follows every change of the address space, also when it
// is read again and again with nothing changed in between (the counts of an
// unchanged address space are kept): mmap, mprotect both ways, a no-reserve
// arena (a lazy reservation in iSH) with part of it made writable, a first
// write into it, a MAP_FIXED mapping over part of it, and munmap of all.
// statm is read with plain system calls, so that no allocation of the test
// itself changes the address space between two reads.
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

struct counts {
    long long size, data;
};

static struct counts statm(void) {
    char buf[256];
    struct counts c = {-1, -1};
    int fd = open("/proc/self/statm", O_RDONLY);
    if (fd < 0)
        return c;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return c;
    buf[n] = '\0';
    long long f[7] = {0};
    char *p = buf;
    for (int i = 0; i < 7; i++)
        f[i] = strtoll(p, &p, 10);
    c.size = f[0];
    c.data = f[5];
    return c;
}

#define MAX_STEPS 32
static struct {
    const char *what;
    long long size, data, want_size, want_data;
    int again;
} steps[MAX_STEPS];
static int nsteps;
static struct counts base;

// The counts now must be the starting ones plus the given pages, and a
// second read must give the same.
static void expect(const char *what, long long size_pages, long long data_pages) {
    struct counts c = statm(), d = statm();
    if (nsteps < MAX_STEPS) {
        steps[nsteps].what = what;
        steps[nsteps].size = c.size - base.size;
        steps[nsteps].data = c.data - base.data;
        steps[nsteps].want_size = size_pages;
        steps[nsteps].want_data = data_pages;
        steps[nsteps].again = c.size == d.size && c.data == d.data;
        nsteps++;
    }
}

int main(void) {
    long page = sysconf(_SC_PAGESIZE);
    statm();
    base = statm();
    if (base.size <= 0) {
        printf("cannot read /proc/self/statm\n");
        return 1;
    }
    expect("start", 0, 0);

    char *a = mmap(NULL, 256 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (a == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    expect("mmap 256 writable pages", 256, 256);
    a[0] = 1;
    expect("first write", 256, 256);
    mprotect(a, 256 * page, PROT_READ);
    expect("mprotect read-only", 256, 0);
    mprotect(a, 256 * page, PROT_READ | PROT_WRITE);
    expect("mprotect writable again", 256, 256);
    munmap(a + 128 * page, 128 * page);
    expect("munmap half", 128, 128);

    // 512 MiB without reserve: iSH keeps it as a lazy reservation.
    size_t arena_pages = (512L << 20) / page;
    char *r = mmap(NULL, arena_pages * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (r == MAP_FAILED) {
        perror("mmap arena");
        return 1;
    }
    expect("no-reserve arena", 128 + (long long) arena_pages, 128);
    mprotect(r + 1024 * page, 64 * page, PROT_READ | PROT_WRITE);
    expect("part of the arena writable", 128 + (long long) arena_pages, 128 + 64);
    r[1024 * page] = 1;
    expect("first write into the arena", 128 + (long long) arena_pages, 128 + 64);
    char *f = mmap(r + 4096 * page, 16 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
            -1, 0);
    if (f == MAP_FAILED) {
        perror("mmap fixed");
        return 1;
    }
    expect("MAP_FIXED over the arena", 128 + (long long) arena_pages, 128 + 64 + 16);
    munmap(r, arena_pages * page);
    expect("munmap the arena", 128, 128);
    munmap(a, 128 * page);
    expect("munmap the rest", 0, 0);

    int failures = 0;
    for (int i = 0; i < nsteps; i++) {
        int ok = steps[i].size == steps[i].want_size && steps[i].data == steps[i].want_data && steps[i].again;
        printf("  %s  %s: size %+lld data %+lld (want %+lld %+lld)%s\n", ok ? "PASS" : "FAIL", steps[i].what,
                steps[i].size, steps[i].data, steps[i].want_size, steps[i].want_data,
                steps[i].again ? "" : ", a second read differs");
        failures += !ok;
    }
    printf("proc-vm-follow: %d failure(s)\n", failures);
    return failures != 0;
}
