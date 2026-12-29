// The memory calls at the edges: what each changes before it fails, and what
// /proc shows of it.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#ifndef MREMAP_DONTUNMAP
#define MREMAP_DONTUNMAP 4
#endif
#ifndef PROT_GROWSDOWN
#define PROT_GROWSDOWN 0x01000000
#endif
#define FREE_ADVICE 8
#define RW (PROT_READ | PROT_WRITE)
#define ANON (MAP_PRIVATE | MAP_ANONYMOUS)

static int failures;
static size_t page;
#define CHECK(ok, what) do { if (!(ok)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)
#define FAILS(call, code, what) do { errno = 0; long r_ = (long) (call); \
    CHECK(r_ == -1 && errno == (code), what); } while (0)

// The kernel's own calls: a C library rounds and checks some arguments.
static char *map_at(void *at, size_t pages, int prot, int flags, int fd, off_t offset) {
    return (char *) syscall(SYS_mmap, at, pages * page, prot, flags, fd, offset);
}
static char *anon(size_t pages, int prot) {
    return map_at(NULL, pages, prot, ANON, -1, 0);
}
static char *move(void *old, size_t old_size, size_t new_size, int flags, void *to) {
    return (char *) syscall(SYS_mremap, old, old_size, new_size, flags, to);
}
static int protect(void *at, size_t size, int prot) {
    return syscall(SYS_mprotect, at, size, prot);
}

// A free place with pages of its own on both sides.
static char *room(size_t pages) {
    char *at = anon(pages + 2, PROT_NONE);
    munmap(at + page, pages * page);
    return at + page;
}
static void leave(char *room, size_t pages) {
    munmap(room - page, (pages + 2) * page);
}

static int mapped(void *at) {
    unsigned char in;
    return mincore(at, page, &in) == 0;
}

// A file of that many pages, each filled with its letter: a, b, c...
static int letters(int pages) {
    char name[] = "/tmp/edges-mem-XXXXXX";
    int fd = mkstemp(name);
    unlink(name);
    char *text = malloc(page);
    for (int i = 0; i < pages; i++) {
        memset(text, 'a' + i, page);
        if (write(fd, text, page) != (ssize_t) page)
            failures++;
    }
    free(text);
    return fd;
}

static sigjmp_buf back;
static volatile int fault_signal, fault_code;
static void *volatile fault_at;
static void on_fault(int sig, siginfo_t *info, void *context) {
    (void) context;
    fault_signal = sig;
    fault_code = info->si_code;
    fault_at = info->si_addr;
    siglongjmp(back, 1);
}
// 0 when the access works, or the signal.
static int touch(volatile char *at, int write) {
    fault_signal = 0;
    if (sigsetjmp(back, 1) == 0) {
        if (write)
            *at = 'w';
        else
            (void) *at;
    }
    return fault_signal;
}
static int faults(volatile char *at, int write, int sig, int code) {
    int ok = touch(at, write) == sig && fault_code == code && fault_at == (void *) at;
    if (!ok)
        printf("access %p: signal %d code %d at %p\n", (void *) at, fault_signal, fault_code, fault_at);
    return ok;
}

// The line of /proc/self/maps that holds an address.
struct region {
    uintptr_t start, end;
    char prot[5];
    unsigned long long offset, inode;
    unsigned major, minor;
    char name[256];
};
static int region(void *at, struct region *r) {
    FILE *maps = fopen("/proc/self/maps", "r");
    char line[512];
    int found = 0;
    while (!found && fgets(line, sizeof(line), maps) != NULL) {
        r->name[0] = '\0';
        sscanf(line, "%lx-%lx %4s %llx %x:%x %llu %255[^\n]", &r->start, &r->end, r->prot, &r->offset,
            &r->major, &r->minor, &r->inode, r->name);
        found = (uintptr_t) at >= r->start && (uintptr_t) at < r->end;
    }
    fclose(maps);
    return found;
}
static int region_is(void *at, void *start, size_t pages) {
    struct region r;
    return region(at, &r) && r.start == (uintptr_t) start && r.end == (uintptr_t) start + pages * page;
}
static long smaps_kb(void *at, const char *field) {
    FILE *smaps = fopen("/proc/self/smaps", "r");
    char line[512];
    long value = -1;
    int inside = 0;
    while (value < 0 && fgets(line, sizeof(line), smaps) != NULL) {
        unsigned long start, end;
        if (sscanf(line, "%lx-%lx ", &start, &end) == 2)
            inside = (uintptr_t) at >= start && (uintptr_t) at < end;
        else if (inside && strncmp(line, field, strlen(field)) == 0)
            value = strtol(line + strlen(field) + 1, NULL, 10);
    }
    fclose(smaps);
    return value;
}

// Runs a part in a child, for the limits it sets.
static void in_child(void (*part)(void)) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        failures = 0;
        part();
        fflush(stdout);
        _exit(failures != 0);
    }
    int status = -1;
    waitpid(pid, &status, 0);
    if (status != 0) {
        printf("FAIL a part ended with status %#x\n", status);
        failures++;
    }
}

static void placing(void) {
    char *at = room(3);
    CHECK(map_at(at, 1, RW, ANON | MAP_FIXED_NOREPLACE, -1, 0) == at, "map a free place");
    *at = 'k';
    FAILS(map_at(at, 2, RW, ANON | MAP_FIXED_NOREPLACE, -1, 0), EEXIST, "map over the start of a place in use");
    FAILS(map_at(at - page, 2, RW, ANON | MAP_FIXED_NOREPLACE, -1, 0), EEXIST, "map over its end");
    CHECK(*at == 'k' && !mapped(at + page), "nothing changed");
    CHECK(map_at(at + page, 2, RW, ANON | MAP_FIXED_NOREPLACE, -1, 0) == at + page, "map right behind it");
    FAILS(map_at(at + 1, 1, RW, ANON | MAP_FIXED, -1, 0), EINVAL, "map inside a page");
    FAILS(map_at((void *) -page, 1, RW, ANON | MAP_FIXED, -1, 0), ENOMEM, "map past the last address");
    FAILS(map_at((void *) -page, 2, RW, ANON | MAP_FIXED, -1, 0), ENOMEM, "map around the last address");
    FAILS(syscall(SYS_mmap, NULL, SIZE_MAX, RW, ANON, -1, 0), ENOMEM, "map everything");
    FAILS(syscall(SYS_mmap, NULL, (size_t) 1 << 62, PROT_NONE, ANON | MAP_NORESERVE, -1, 0), ENOMEM, "map too much");
    FAILS(syscall(SYS_munmap, at, SIZE_MAX), EINVAL, "unmap past the last address");
    FAILS(syscall(SYS_munmap, at + 1, page), EINVAL, "unmap from inside a page");
    FAILS(syscall(SYS_munmap, at, 0), EINVAL, "unmap nothing");
    CHECK(syscall(SYS_munmap, at, 1) == 0 && !mapped(at) && mapped(at + page), "unmap a page by one byte of it");
    CHECK(syscall(SYS_munmap, at, 3 * page) == 0 && syscall(SYS_munmap, at, 3 * page) == 0, "unmap a hole");
    leave(at, 3);

    FAILS(map_at(NULL, 1, RW, MAP_SHARED | MAP_ANONYMOUS | MAP_GROWSDOWN, -1, 0), EINVAL, "a shared stack");
    int fd = letters(1);
    FAILS(map_at(NULL, 1, RW, MAP_PRIVATE | MAP_GROWSDOWN, fd, 0), EINVAL, "a stack from a file");
    close(fd);
}

static void resizing(void) {
    char *at = room(6);
    map_at(at, 2, RW, ANON | MAP_FIXED, -1, 0);
    memset(at, '1', page), memset(at + page, '2', page);
    CHECK(move(at, 2 * page, 4 * page, 0, NULL) == at && at[page] == '2' && at[3 * page] == 0, "grow in place");
    CHECK(region_is(at, at, 4), "it is one mapping");
    FAILS(move(at, 4 * page, 7 * page, 0, NULL), ENOMEM, "grow into a neighbour");
    FAILS(move(at, 2 * page, 3 * page, 0, NULL), ENOMEM, "grow the first half");
    CHECK(move(at, 4 * page, page, 0, NULL) == at && mapped(at) && !mapped(at + page), "shrink");
    FAILS(move(at, 2 * page, 3 * page, MREMAP_MAYMOVE, NULL), EFAULT, "resize more than there is");
    FAILS(move(at + page, page, 2 * page, MREMAP_MAYMOVE, NULL), EFAULT, "resize a hole");
    FAILS(move(at, page, 0, MREMAP_MAYMOVE, NULL), EINVAL, "resize to nothing");
    FAILS(move(at, page, SIZE_MAX - 2 * page, MREMAP_MAYMOVE, NULL), EINVAL, "resize to everything");
    FAILS(move(at + 1, page, page, 0, NULL), EINVAL, "resize from inside a page");
    FAILS(move(at, page, page, 8, NULL), EINVAL, "an unknown flag");
    FAILS(move(at, page, page, MREMAP_FIXED, at + page), EINVAL, "a place without leave to move");
    FAILS(move(at, page, page, MREMAP_MAYMOVE | MREMAP_FIXED, at + 1), EINVAL, "a place inside a page");
    FAILS(move(at, page, 2 * page, MREMAP_MAYMOVE | MREMAP_FIXED, at), EINVAL, "a place on top of itself");
    FAILS(move(at, page, page, MREMAP_MAYMOVE | MREMAP_FIXED, (void *) -page), EINVAL, "a place past the end");

    // Two mappings are not resized as one.
    map_at(at + page, 1, PROT_READ, ANON | MAP_FIXED, -1, 0);
    FAILS(move(at, 2 * page, 3 * page, MREMAP_MAYMOVE, NULL), EFAULT, "resize two mappings");

    // The new place replaces what was there.
    map_at(at + 4 * page, 2, RW, ANON | MAP_FIXED, -1, 0);
    memset(at + 4 * page, 'o', 2 * page);
    at[0] = 'm';
    CHECK(move(at, page, 2 * page, MREMAP_MAYMOVE | MREMAP_FIXED, at + 4 * page) == at + 4 * page, "move over another");
    CHECK(at[4 * page] == 'm' && at[5 * page] == 0 && !mapped(at), "its contents came along");
    CHECK(move(at + 4 * page, 2 * page, page, MREMAP_MAYMOVE | MREMAP_FIXED, at) == at && at[0] == 'm' &&
        !mapped(at + 4 * page) && !mapped(at + 5 * page), "move and shrink");
    leave(at, 6);

    // The old place stays, empty.
    at = anon(2, RW);
    memset(at, 'd', 2 * page);
    char *to = move(at, 2 * page, 2 * page, MREMAP_MAYMOVE | MREMAP_DONTUNMAP, NULL);
    CHECK(to != MAP_FAILED && to != at && to[page] == 'd' && at[0] == 0 && at[page] == 0, "leave the old place empty");
    CHECK(touch(at, 1) == 0 && to[0] == 'd', "the two are apart");
    FAILS(move(at, page, 2 * page, MREMAP_MAYMOVE | MREMAP_DONTUNMAP, NULL), EINVAL, "leave it and grow");
    munmap(at, 2 * page), munmap(to, 2 * page);

    // An old size of 0 maps shared memory once more.
    at = map_at(NULL, 2, RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    at[page] = 's';
    to = move(at, 0, 2 * page, MREMAP_MAYMOVE, NULL);
    CHECK(to != MAP_FAILED && to != at && to[page] == 's', "a second map of shared memory");
    if (to != MAP_FAILED) {
        to[0] = 't';
        CHECK(at[0] == 't', "shows what is written to the other");
        munmap(at, 2 * page);
        CHECK(to[0] == 't' && to[page] == 's', "and lives on without it");
        munmap(to, 2 * page);
    }
    at = anon(1, RW);
    FAILS(move(at, 0, page, MREMAP_MAYMOVE, NULL), EINVAL, "but not of private memory");
    munmap(at, page);

    // Files: a mapping that grows shows the file's next pages, also when its
    // last page was written, in a process that shares it.
    int fd = letters(4);
    at = map_at(NULL, 2, RW, MAP_PRIVATE, fd, 0);
    at[page] = 'W';
    pid_t pid = fork();
    if (pid == 0) {
        at[page] = 'C';
        char *more = move(at, 2 * page, 4 * page, MREMAP_MAYMOVE, NULL);
        _exit(more == MAP_FAILED || more[0] != 'a' || more[page] != 'C' || more[page + 1] != 'b' ||
            more[2 * page] != 'c' || more[3 * page] != 'd');
    }
    int status;
    waitpid(pid, &status, 0);
    CHECK(status == 0, "a private file mapping grows into its file after a fork");
    CHECK(at[page] == 'W', "the parent's page is its own");
    to = move(at, 2 * page, 2 * page, MREMAP_MAYMOVE | MREMAP_DONTUNMAP, NULL);
    CHECK(to != MAP_FAILED && to[page] == 'W' && at[page] == 'b', "the old place shows the file again");
    if (to != MAP_FAILED)
        munmap(to, 2 * page);
    munmap(at, 2 * page);
    at = map_at(NULL, 2, RW, MAP_SHARED, fd, page);
    to = move(at, 0, 3 * page, MREMAP_MAYMOVE, NULL);
    CHECK(to != MAP_FAILED && to[0] == 'b' && to[2 * page] == 'd', "a second map of a file");
    if (to != MAP_FAILED)
        munmap(to, 3 * page);
    munmap(at, 2 * page);
    close(fd);
}

static void protecting(void) {
    char *at = anon(4, PROT_READ);
    munmap(at + 2 * page, page);
    FAILS(protect(at, 4 * page, RW), ENOMEM, "protect with a hole");
    CHECK(touch(at, 1) == 0 && touch(at + page, 1) == 0, "the pages before the hole changed");
    CHECK(faults(at + 3 * page, 1, SIGSEGV, SEGV_ACCERR), "those behind it did not");
    FAILS(protect(at + 2 * page, 2 * page, RW), ENOMEM, "protect from a hole on");
    CHECK(faults(at + 3 * page, 1, SIGSEGV, SEGV_ACCERR), "changes nothing");
    CHECK(protect(at + 2 * page, 0, RW) == 0, "protect nothing");
    FAILS(protect(at, page, 0x100), EINVAL, "an unknown protection");
    char *odd = map_at(NULL, 1, 0x100, ANON, -1, 0);
    CHECK(odd != MAP_FAILED && faults(odd, 0, SIGSEGV, SEGV_ACCERR), "a mapping with an unknown protection has none");
    munmap(odd, page);
    FAILS(protect(at, SIZE_MAX - page + 1, PROT_READ), ENOMEM, "protect past the end");
    munmap(at, 4 * page);

    // Pages before one that may not change do.
    char name[] = "/tmp/edges-mem-XXXXXX";
    int fd = mkstemp(name), readable = open(name, O_RDONLY);
    unlink(name);
    CHECK(readable >= 0 && ftruncate(fd, page) == 0, "a file opened for reading");
    at = room(3);
    map_at(at, 1, PROT_READ, ANON | MAP_FIXED, -1, 0);
    map_at(at + page, 1, PROT_READ, MAP_SHARED | MAP_FIXED, readable, 0);
    map_at(at + 2 * page, 1, PROT_READ, ANON | MAP_FIXED, -1, 0);
    FAILS(protect(at, 3 * page, RW), EACCES, "write to a file opened for reading");
    CHECK(touch(at, 1) == 0, "the page before it changed");
    CHECK(faults(at + page, 1, SIGSEGV, SEGV_ACCERR) && faults(at + 2 * page, 1, SIGSEGV, SEGV_ACCERR),
        "it and the page behind did not");
    leave(at, 3);
    close(readable), close(fd);

    // Without write access, without any, without a mapping.
    at = room(3);
    map_at(at, 1, PROT_NONE, ANON | MAP_FIXED, -1, 0);
    CHECK(faults(at + 5, 0, SIGSEGV, SEGV_ACCERR), "read without access");
    CHECK(faults(at + 5, 1, SIGSEGV, SEGV_ACCERR), "write without access");
    CHECK(faults(at + 2 * page + 7, 1, SIGSEGV, SEGV_MAPERR), "write to a hole");
    leave(at, 3);

    at = room(4);
    map_at(at, 4, RW, ANON | MAP_FIXED, -1, 0);
    FAILS(protect(at + 2 * page, page, PROT_READ | PROT_GROWSDOWN), EINVAL, "a stack's protection for what is none");
    map_at(at, 4, RW, ANON | MAP_FIXED | MAP_GROWSDOWN, -1, 0);
    CHECK(protect(at + 2 * page, page, PROT_READ | PROT_GROWSDOWN) == 0, "protect a stack down to its end");
    CHECK(faults(at, 1, SIGSEGV, SEGV_ACCERR) && faults(at + 2 * page, 1, SIGSEGV, SEGV_ACCERR) &&
        touch(at + 3 * page, 1) == 0, "the pages above keep theirs");
    leave(at, 4);
}

// What a file has got since it was mapped private. Behind the guest may be a
// Mac, which shows zeros there (docs/LIMITATIONS.md); on Linux hosts
// mmapstress04 of the Linux Test Project looks for the contents too.
static int shows_new(const char *at) {
    struct utsname system;
    uname(&system);
    return touch((char *) at, 0) == 0 && (memcmp(at, "new", 3) == 0 ||
        (strstr(system.release, "termios") != NULL && memcmp(at, "\0\0", 3) == 0));
}

static void files(void) {
    // The end of the file moves under the mapping.
    int fd = letters(1);
    char *at = map_at(NULL, 16, RW, MAP_SHARED, fd, 0), *copy = map_at(NULL, 16, RW, MAP_PRIVATE, fd, 0);
    char *reads = map_at(NULL, 16, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(at[0] == 'a' && faults(at + 8 * page + 3, 0, SIGBUS, BUS_ADRERR), "read past the end of a file");
    CHECK(faults(at + 8 * page + 3, 1, SIGBUS, BUS_ADRERR), "write past it");
    CHECK(faults(copy + 8 * page + 3, 0, SIGBUS, BUS_ADRERR), "read past it, privately");
    CHECK(faults(copy + 8 * page + 3, 1, SIGBUS, BUS_ADRERR), "write past it, privately");
    char byte;
    int zero = open("/dev/zero", O_RDWR);
    FAILS(read(zero, at + 8 * page, 1), EFAULT, "the kernel writes past it");
    FAILS(pwrite(fd, at + 8 * page, 1, 0), EFAULT, "the kernel reads past it");
    close(zero);
    CHECK(ftruncate(fd, 16 * page) == 0 && pwrite(fd, "new", 3, 8 * page) == 3, "grow the file");
    CHECK(touch(at + 8 * page, 0) == 0 && memcmp(at + 8 * page, "new", 3) == 0, "the mapping shows it");
    CHECK(touch(copy + 8 * page, 0) == 0, "the private one has the page");
    CHECK(shows_new(copy + 8 * page), "and shows it too");
    CHECK(touch(copy + 12 * page, 1) == 0 && copy[12 * page] == 'w' && copy[12 * page + 1] == 0 &&
        pread(fd, &byte, 1, 12 * page) == 1 && byte == 0, "a new page of it can be written");
    CHECK(shows_new(reads + 8 * page), "and one for reading");
    at[9 * page] = 'x';
    CHECK(pread(fd, &byte, 1, 9 * page) == 1 && byte == 'x', "what is written there is in the file");
    CHECK(ftruncate(fd, page) == 0 && faults(at + 9 * page, 0, SIGBUS, BUS_ADRERR), "shrink the file");
    CHECK(ftruncate(fd, 16 * page) == 0 && touch(at + 9 * page, 0) == 0 && at[9 * page] == 0, "and grow it again");
    munmap(at, 16 * page), munmap(copy, 16 * page), munmap(reads, 16 * page);
    close(fd);

    // Unmapped in part.
    fd = letters(5);
    at = map_at(NULL, 5, RW, MAP_PRIVATE, fd, 0);
    munmap(at + page, page);
    CHECK(at[0] == 'a' && at[2 * page] == 'c' && at[4 * page] == 'e', "what is left of a file mapping");
    struct region r;
    struct stat st;
    fstat(fd, &st);
    CHECK(region(at + 2 * page, &r) && r.offset == 2 * page && r.start == (uintptr_t) at + 2 * page, "its place in the file");
    CHECK(r.inode == st.st_ino, "its file");
    CHECK(strstr(r.name, "edges-mem") != NULL && strstr(r.name, " (deleted)") != NULL, "its name");
    if (strstr(r.name, " (deleted)") == NULL)
        printf("named '%s'\n", r.name);

    // Dropped, a private page is the file's again.
    at[2 * page] = 'X';
    CHECK(madvise(at + 2 * page, page, MADV_DONTNEED) == 0 && at[2 * page] == 'c', "drop a written page of a file");
    at[3 * page] = 'P';
    pid_t pid = fork();
    if (pid == 0) {
        at[3 * page] = 'Q';
        at[4 * page] = 'Q';
        // The mapping is still one, and the file's.
        struct region now;
        int one = region(at + 3 * page, &now) && now.start == (uintptr_t) at + 2 * page &&
            now.end == (uintptr_t) at + 5 * page && now.offset == 2 * page && strstr(now.name, "edges-mem") != NULL;
        int dropped = madvise(at + 3 * page, 2 * page, MADV_DONTNEED) == 0 && at[3 * page] == 'd' && at[4 * page] == 'e';
        at[3 * page] = 'R';
        _exit((one ? 0 : 1) | (dropped ? 0 : 2) | (at[3 * page] == 'R' && at[3 * page + 1] == 'd' ? 0 : 4));
    }
    int status;
    waitpid(pid, &status, 0);
    CHECK((status & 0x100) == 0, "a file mapping stays one after a fork and a write");
    CHECK((status & ~0x100) == 0, "drop pages of a file in a child");
    CHECK(at[3 * page] == 'P', "the parent keeps its page");
    munmap(at, 5 * page);

    // Mapped piece by piece, it is one mapping.
    at = room(3);
    for (int i = 0; i < 3; i++)
        map_at(at + i * page, 1, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, (i + 1) * page);
    CHECK(region_is(at + page, at, 3), "neighbours in a file and in memory are one mapping");
    map_at(at + page, 1, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 4 * page);
    CHECK(region_is(at, at, 1) && region_is(at + page, at + page, 1) && region_is(at + 2 * page, at + 2 * page, 1),
        "neighbours in memory only are not");
    leave(at, 3);

    // The pages of a shared mapping in another order.
    at = map_at(NULL, 4, RW, MAP_SHARED, fd, 0);
    CHECK(syscall(SYS_remap_file_pages, at, 2 * page, 0, 3, 0) == 0 && at[0] == 'd' && at[page] == 'e' &&
        at[2 * page] == 'c', "other pages of the file");
    FAILS(syscall(SYS_remap_file_pages, at, page, PROT_READ, 0, 0), EINVAL, "with a protection");
    munmap(at, 4 * page);
    FAILS(syscall(SYS_remap_file_pages, at, page, 0, 0, 0), EINVAL, "where nothing is mapped");
    close(fd);
}

static void advice(void) {
    char *at = anon(4, RW);
    memset(at, 'x', 4 * page);
    munmap(at + page, page);
    FAILS(madvise(at, 4 * page, MADV_DONTNEED), ENOMEM, "drop with a hole");
    CHECK(at[0] == 0 && at[2 * page] == 0 && at[3 * page] == 0, "both sides of it are dropped");
    memset(at + 2 * page, 'y', 2 * page);
    protect(at + 2 * page, page, PROT_NONE);
    CHECK(madvise(at + 2 * page, 2 * page, MADV_DONTNEED) == 0 && protect(at + 2 * page, page, PROT_READ) == 0 &&
        at[2 * page] == 0 && at[3 * page] == 0, "drop a page without access");
    CHECK(madvise(at, 1, MADV_DONTNEED) == 0, "drop a page by one byte of it");
    FAILS(madvise(at, 0, 1000), EINVAL, "unknown advice about nothing");
    FAILS(madvise(at + 1, page, MADV_DONTNEED), EINVAL, "advice from inside a page");
    munmap(at, 4 * page);

    at = map_at(NULL, 2, RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    memset(at, 's', 2 * page);
    CHECK(madvise(at, 2 * page, MADV_DONTNEED) == 0 && at[page] == 's', "shared memory is kept");
    FAILS(madvise(at, page, FREE_ADVICE), EINVAL, "it is not freed");
    CHECK(madvise(at + page, page, MADV_REMOVE) == 0 && at[0] == 's' && at[page] == 0, "but it can be removed");
    munmap(at, 2 * page);
    at = anon(1, RW);
    FAILS(madvise(at, page, MADV_REMOVE), EINVAL, "private memory is not removed");
    munmap(at, page);
    int fd = syscall(SYS_memfd_create, "removed", 0u);
    char byte = 'r';
    CHECK(ftruncate(fd, 2 * page) == 0 && pwrite(fd, &byte, 1, 0) == 1 && pwrite(fd, &byte, 1, page) == 1, "fill a file");
    at = map_at(NULL, 2, RW, MAP_SHARED, fd, 0);
    CHECK(madvise(at + page, page, MADV_REMOVE) == 0 && at[0] == 'r' && at[page] == 0 &&
        pread(fd, &byte, 1, page) == 1 && byte == 0, "a page of a file can be removed");
    munmap(at, 2 * page);
    close(fd);
}

static void looking(void) {
    char *at = anon(4, RW);
    unsigned char in[4];
    at[page] = 1;
    CHECK(mincore(at, 4 * page, in) == 0 && !(in[0] & 1) && (in[1] & 1) && !(in[2] & 1), "which pages are there");
    CHECK(mincore(at, 0, NULL) == 0, "none asked for");
    FAILS(mincore(at + 1, page, in), EINVAL, "from inside a page");
    FAILS(mincore(at, 4 * page, (void *) 16), EFAULT, "nowhere to put the answer");
    munmap(at + 2 * page, page);
    FAILS(mincore(at, 4 * page, in), ENOMEM, "with a hole");
    FAILS(msync(at, 4 * page, MS_SYNC), ENOMEM, "write back with a hole");
    FAILS(msync(at, page, MS_SYNC | MS_ASYNC), EINVAL, "write back now and later");
    mlock(at, page);
    FAILS(msync(at, page, MS_INVALIDATE), EBUSY, "invalidate a locked page");
    munlock(at, page);

    int fd = open("/proc/self/pagemap", O_RDONLY);
    uint64_t entry[4] = {0};
    CHECK(pread(fd, entry, sizeof(entry), (uintptr_t) at / page * 8) == sizeof(entry), "read the page map");
    CHECK((entry[1] >> 63) && !(entry[2] >> 63), "it shows which pages are there");
    FAILS(pread(fd, entry, 7, 0), EINVAL, "read part of an entry");
    close(fd);
    munmap(at, 4 * page);
}

static void neighbours(void) {
    char *at = room(6);
    map_at(at, 2, RW, ANON | MAP_FIXED, -1, 0);
    map_at(at + 2 * page, 2, RW, ANON | MAP_FIXED, -1, 0);
    CHECK(region_is(at, at, 4), "two like mappings are one");
    protect(at + page, page, PROT_READ);
    CHECK(region_is(at, at, 1) && region_is(at + page, at + page, 1) && region_is(at + 2 * page, at + 2 * page, 2),
        "a part protected is three");
    protect(at + page, page, RW);
    CHECK(region_is(at, at, 4), "and one again");
    mlock(at + page, page);
    CHECK(region_is(at + page, at + page, 1) && smaps_kb(at + page, "Locked:") == 4 && smaps_kb(at, "Locked:") == 0,
        "a locked page is a mapping of its own");
    munlock(at + page, page);
    munmap(at + page, page);
    CHECK(region_is(at, at, 1) && region_is(at + 2 * page, at + 2 * page, 2), "a hole parts it");
    leave(at, 6);

    // Reserved memory is shown too.
    size_t pages = (size_t) 1 << 18;
    at = map_at(NULL, pages, PROT_NONE, ANON | MAP_NORESERVE, -1, 0);
    CHECK(at != MAP_FAILED && region_is(at + page, at, pages), "reserved memory");
    protect(at + 4 * page, 4 * page, RW);
    at[5 * page] = 1;
    CHECK(region_is(at + 5 * page, at + 4 * page, 4) && region_is(at, at, 4), "and the part in use");
    munmap(at, pages * page);

    // (musl's sbrk refuses to move the end.)
    struct region r;
    char *top = (char *) syscall(SYS_brk, 0);
    CHECK((char *) syscall(SYS_brk, top + 3 * page) == top + 3 * page, "grow the heap");
    top[page] = 1;
    CHECK(region(top + page, &r) && strcmp(r.name, "[heap]") == 0, "the heap has its name");
    CHECK(strcmp(r.prot, "rw-p") == 0, "it is for reading and writing");
    CHECK(region(&r, &r) && strcmp(r.name, "[stack]") == 0, "and the stack");
    CHECK((char *) syscall(SYS_brk, top) == top && !mapped(top + 2 * page), "shrink the heap");
}

static void stacks(void) {
    size_t gap = 256;
    char *at = anon(600, RW);
    munmap(at, 600 * page);
    map_at(at + 590 * page, 10, RW, ANON | MAP_FIXED | MAP_GROWSDOWN, -1, 0);
    at[592 * page] = 1;
    CHECK(touch(at + 589 * page, 1) == 0 && touch(at + 400 * page + 8, 1) == 0, "a stack grows");
    CHECK(at[592 * page] == 1 && region_is(at + 595 * page, at + 400 * page, 200), "it is one mapping");
    struct region r;
    CHECK(region(at + 595 * page, &r) && r.name[0] == '\0' && r.prot[1] == 'w', "without the name of the main one");
    map_at(at + 40 * page, 1, RW, ANON | MAP_FIXED, -1, 0);
    CHECK(faults(at + (40 + gap - 10) * page, 1, SIGSEGV, SEGV_MAPERR), "but not up to a neighbour");
    CHECK(touch(at + (41 + gap) * page, 1) == 0, "only near it");
    munmap(at, 600 * page);

    at = anon(600, RW);
    munmap(at, 600 * page);
    map_at(at + 599 * page, 1, RW, ANON | MAP_FIXED | MAP_GROWSDOWN, -1, 0);
    struct rlimit limit;
    getrlimit(RLIMIT_STACK, &limit);
    limit.rlim_cur = 64 * page;
    setrlimit(RLIMIT_STACK, &limit);
    CHECK(touch(at + 540 * page, 1) == 0, "it grows up to the limit");
    CHECK(faults(at + 530 * page, 1, SIGSEGV, SEGV_MAPERR), "and not over it");
}

// (Without stdio, whose buffer would count.)
static size_t address_space(void) {
    char text[4096] = "";
    int fd = open("/proc/self/status", O_RDONLY);
    if (read(fd, text, sizeof(text) - 1) <= 0)
        failures++;
    close(fd);
    char *size = strstr(text, "VmSize:");
    return size != NULL ? strtoul(size + 7, NULL, 10) * 1024 : 0;
}

static void limits(void) {
    struct rlimit limit;
    char *at = anon(4, RW);
    getrlimit(RLIMIT_AS, &limit);
    struct rlimit before = limit;
    // The first look may make the stack larger, by a page of it.
    address_space();
    limit.rlim_cur = address_space();
    setrlimit(RLIMIT_AS, &limit);
    FAILS(anon(1, PROT_NONE), ENOMEM, "map over the limit");
    FAILS(move(at, 4 * page, 8 * page, MREMAP_MAYMOVE, NULL), ENOMEM, "grow over it");
    CHECK(map_at(at, 1, RW, ANON | MAP_FIXED, -1, 0) == at, "replace what counts already");
    char *top = (char *) syscall(SYS_brk, 0);
    CHECK((char *) syscall(SYS_brk, top + page) == top, "a heap over it");
    setrlimit(RLIMIT_AS, &before);
    CHECK(anon(1, PROT_NONE) != MAP_FAILED, "without the limit");

    getrlimit(RLIMIT_DATA, &limit);
    before = limit;
    limit.rlim_cur = page;
    setrlimit(RLIMIT_DATA, &limit);
    FAILS(anon(1, RW), ENOMEM, "data over the limit");
    char *text = anon(1, PROT_READ);
    CHECK(text != MAP_FAILED, "what is not written is no data");
    CHECK(map_at(NULL, 1, RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0) != MAP_FAILED, "nor what is shared");
    CHECK((char *) syscall(SYS_brk, top + page) == top, "a heap over the limit");
    setrlimit(RLIMIT_DATA, &before);
    CHECK(protect(text, page, RW) == 0, "with leave to");
}

static void faulting(void) {
    // An access over the end of a page faults where the next one begins.
    char *at = room(3);
    map_at(at, 1, RW, ANON | MAP_FIXED, -1, 0);
    char *edge = at + page - 4;
    int ok = 0;
    if (sigsetjmp(back, 1) == 0)
        *(volatile uint64_t *) edge = 1;
    else
        ok = fault_signal == SIGSEGV && fault_code == SEGV_MAPERR && fault_at == at + page;
    CHECK(ok, "write over the end of a mapping");
    map_at(at + page, 1, PROT_NONE, ANON | MAP_FIXED, -1, 0);
    ok = 0;
    if (sigsetjmp(back, 1) == 0)
        (void) *(volatile uint64_t *) edge;
    else
        ok = fault_signal == SIGSEGV && fault_code == SEGV_ACCERR && fault_at == at + page;
    CHECK(ok, "read over the end of what may be read");
    leave(at, 3);
    CHECK(faults((char *) 8, 1, SIGSEGV, SEGV_MAPERR), "write near address 0");
    CHECK(faults((char *) 8, 0, SIGSEGV, SEGV_MAPERR), "read there");
    CHECK(faults((char *) 0x7ffff0000008, 1, SIGSEGV, SEGV_MAPERR), "write far from everything");

    // Advice and locks over several mappings.
    at = anon(3, RW);
    memset(at, 'x', 3 * page);
    mlock(at + page, page);
    FAILS(madvise(at, 3 * page, MADV_DONTNEED), EINVAL, "drop with a locked page between");
    CHECK(at[0] == 0 && at[page] == 'x' && at[2 * page] == 'x', "only what is before it is dropped");
    munmap(at, 3 * page);
    at = anon(2, PROT_NONE);
    FAILS(mlock(at, page), ENOMEM, "lock a page without access");
    munmap(at, 2 * page);

    // A lock ends at a hole; one behind it counts for msync all the same.
    at = anon(4, RW);
    munmap(at + 2 * page, page);
    FAILS(mlock(at, 4 * page), ENOMEM, "lock with a hole");
    FAILS(msync(at + page, page, MS_INVALIDATE), EBUSY, "what is before it is locked");
    CHECK(msync(at + 3 * page, page, MS_INVALIDATE) == 0, "what is behind it is not");
    munlock(at, 2 * page), mlock(at + 3 * page, page);
    FAILS(msync(at, 4 * page, MS_INVALIDATE), EBUSY, "invalidate a hole and a locked page");
    munmap(at, 4 * page);

    // Of two pages that both fault, the first is named.
    int fd = letters(1);
    at = room(9);
    map_at(at, 8, RW, MAP_SHARED | MAP_FIXED, fd, 0);
    for (int write = 0; write < 2; write++) {
        edge = at + 8 * page - 4;
        ok = 0;
        if (sigsetjmp(back, 1) != 0)
            ok = fault_signal == SIGBUS && fault_code == BUS_ADRERR && fault_at == edge;
        else if (write)
            *(volatile uint64_t *) edge = 1;
        else
            (void) *(volatile uint64_t *) edge;
        CHECK(ok, write ? "write over two pages that are not there" : "read over them");
    }
    leave(at, 9);
    close(fd);

    // Pages had in advance.
    unsigned char in[2] = {0};
    at = map_at(NULL, 2, RW, ANON | MAP_POPULATE, -1, 0);
    CHECK(mincore(at, 2 * page, in) == 0 && (in[0] & 1) && (in[1] & 1), "map with all pages");
    munmap(at, 2 * page);
    at = anon(2, RW);
    CHECK(madvise(at, 2 * page, 23 /* MADV_POPULATE_WRITE */) == 0 && mincore(at, 2 * page, in) == 0 &&
        (in[0] & 1) && (in[1] & 1), "ask for all pages");
    protect(at, page, PROT_READ);
    FAILS(madvise(at, page, 23), EINVAL, "to write where one may not");
    munmap(at + page, page);
    FAILS(madvise(at, 2 * page, 22 /* MADV_POPULATE_READ */), ENOMEM, "over a hole");
    munmap(at, page);
}

// The same by many threads at once: each has its own pages, and finds in
// them what it put there.
#define ROUNDS 150
static int crowd_file;
static void *crowd_drops(void *arg) {
    char *at = map_at(NULL, 5, RW, MAP_PRIVATE, crowd_file, 0);
    for (int i = 0; i < ROUNDS; i++) {
        at[2 * page] = at[3 * page] = 'X';
        if (at[2 * page] != 'X' || madvise(at + page, 3 * page, MADV_DONTNEED) != 0 ||
                at[2 * page] != 'c' || at[3 * page] != 'd')
            return "drop pages of a file";
    }
    munmap(at, 5 * page);
    return arg;
}
static void *crowd_moves(void *arg) {
    for (int i = 0; i < ROUNDS; i++) {
        char *at = anon(2, RW);
        at[page] = 'm';
        at = move(at, 2 * page, 20 * page, MREMAP_MAYMOVE, NULL);
        if (at == MAP_FAILED || at[page] != 'm' || at[19 * page] != 0)
            return "grow";
        at[19 * page] = 'n';
        char *to = move(at, 20 * page, 20 * page, MREMAP_MAYMOVE | MREMAP_DONTUNMAP, NULL);
        if (to == MAP_FAILED || to[19 * page] != 'n' || at[19 * page] != 0)
            return "move and leave";
        munmap(at, 20 * page), munmap(to, 20 * page);
    }
    return arg;
}
static void *crowd_shares(void *arg) {
    for (int i = 0; i < ROUNDS; i++) {
        char *at = map_at(NULL, 3, RW, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        at[2 * page] = 's';
        char *to = move(at, 0, 3 * page, MREMAP_MAYMOVE, NULL);
        munmap(at, 3 * page);
        if (to == MAP_FAILED || to[2 * page] != 's' || madvise(to, 3 * page, MADV_REMOVE) != 0 || to[2 * page] != 0)
            return "a second map";
        munmap(to, 3 * page);
    }
    return arg;
}
// Read a little at a time, the lines are whole and in order all the same.
static int lines_whole(void) {
    char line[4400];
    size_t have = 0;
    unsigned long last = 0, start, end;
    int fd = open("/proc/self/maps", O_RDONLY), whole = 1;
    ssize_t n;
    while ((n = read(fd, line + have, 200)) > 0) {
        have += n;
        for (char *stop; (stop = memchr(line, '\n', have)) != NULL; have -= stop + 1 - line,
                memmove(line, stop + 1, have)) {
            char prot[5];
            *stop = '\0';
            if (sscanf(line, "%lx-%lx %4[rwxsp-] ", &start, &end, prot) != 3 || strlen(prot) != 4 ||
                    start < last || end <= start)
                whole = 0;
            last = end;
        }
        if (have > 4096)
            return 0;
    }
    close(fd);
    return whole && have == 0 && last != 0;
}
static void *crowd_looks(void *arg) {
    int fd = open("/proc/self/pagemap", O_RDONLY);
    uint64_t entry[512];
    for (int i = 0; i < ROUNDS / 5; i++) {
        struct region r;
        if (!lines_whole())
            return "read the lines of the mappings";
        if (!region(&fd, &r) || smaps_kb(&fd, "Rss:") <= 0 ||
                pread(fd, entry, sizeof(entry), (uintptr_t) &fd / page * 8 / 4096 * 4096) != sizeof(entry))
            return "look at the mappings";
    }
    close(fd);
    return arg;
}
static void *crowd_forks(void *arg) {
    char *at = map_at(NULL, 5, RW, MAP_PRIVATE, crowd_file, 0);
    at[4 * page] = 'P';
    for (int i = 0; i < ROUNDS / 5; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            at[4 * page] = 'C';
            _exit(madvise(at + 4 * page, page, MADV_DONTNEED) != 0 || at[4 * page] != 'e');
        }
        int status = -1;
        waitpid(pid, &status, 0);
        if (status != 0 || at[4 * page] != 'P')
            return "a child's pages";
    }
    munmap(at, 5 * page);
    return arg;
}

static void crowd(void) {
    void *(*parts[])(void *) = {crowd_drops, crowd_drops, crowd_moves, crowd_moves, crowd_shares, crowd_looks, crowd_forks};
    pthread_t threads[sizeof(parts) / sizeof(parts[0])];
    crowd_file = letters(5);
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++)
        pthread_create(&threads[i], NULL, parts[i], NULL);
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
        void *wrong;
        pthread_join(threads[i], &wrong);
        if (wrong != NULL) {
            printf("FAIL %s, with other threads\n", (char *) wrong);
            failures++;
        }
    }
    close(crowd_file);
}

// Forks one after another by two threads make every page shared again and
// again, while others have the kernel write to theirs, also a signal's frame
// on the stack: neither ever finds a page it may not write.
static atomic_int forkers;
static volatile sig_atomic_t signals;
static void on_usr1(int sig) {
    (void) sig;
    signals++;
}
static void *forks_often(void *arg) {
    for (int i = 0; i < 150; i++) {
        pid_t pid = fork();
        if (pid == 0)
            _exit(0);
        if (pid > 0)
            waitpid(pid, NULL, 0);
    }
    forkers--;
    return arg;
}
static void *kernel_writes(void *arg) {
    int zero = open("/dev/zero", O_RDONLY);
    char *at = anon(8, RW);
    while (forkers > 0) {
        for (int i = 0; i < 8; i++) {
            at[i * page + 1] = 'k';
            if (read(zero, at + i * page, 1) != 1 || at[i * page + 1] != 'k') {
                arg = "a write by the kernel while others fork";
                goto out;
            }
        }
        pthread_kill(pthread_self(), SIGUSR1);
    }
out:
    munmap(at, 8 * page);
    close(zero);
    return arg;
}
static void forked_writes(void) {
    signal(SIGUSR1, on_usr1);
    pthread_t threads[6];
    forkers = 2;
    for (int i = 0; i < 6; i++)
        pthread_create(&threads[i], NULL, i < 2 ? forks_often : kernel_writes, NULL);
    for (int i = 0; i < 6; i++) {
        void *wrong;
        pthread_join(threads[i], &wrong);
        CHECK(wrong == NULL, (char *) wrong);
    }
    CHECK(signals > 0, "signals while others fork");
}

static void stray(void) {
    signal(SIGSEGV, SIG_DFL);
    char *at = room(3);
    at[page] = 1;
}

int main(void) {
    page = sysconf(_SC_PAGESIZE);
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO};
    sigaction(SIGSEGV, &action, NULL);
    sigaction(SIGBUS, &action, NULL);
    placing();
    resizing();
    protecting();
    files();
    advice();
    looking();
    neighbours();
    in_child(stacks);
    in_child(limits);
    crowd();
    in_child(forked_writes);
    faulting();
    pid_t pid = fork();
    if (pid == 0) {
        stray();
        _exit(0);
    }
    int status;
    waitpid(pid, &status, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV, "a stray write ends a program");
    if (failures == 0)
        printf("edges_mem2: ok\n");
    return failures != 0;
}
