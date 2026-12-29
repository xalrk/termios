// Host-linked: the system calls that look up a descriptor hold a reference
// for the call and drop it on every return, successful or not. Each call is
// made many times on files, a directory, sockets and the other descriptor
// kinds, then every object must be back to the one reference the descriptor
// table holds, and the table must hold what it held before.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/fsnotify.h"
#include "kernel/init.h"
#include "kernel/signal.h"
#include "kernel/task.h"
#include "kernel/time.h"
#include "fs/fd.h"
#include "fs/real.h"
#include "fs/sock.h"

#define F_GETFL_ 3
#define F_SETFL_ 4
#define LOOPS 200

static addr_t mem;
static addr_t put_string(addr_t at, const char *s) {
    assert(!user_write(at, s, strlen(s) + 1));
    return at;
}

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static unsigned refs(fd_t f) {
    struct fd *fd = f_get(f);
    return fd != NULL ? atomic_load(&fd->refcount) : 0;
}

static unsigned table_used(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < current->files->size; i++)
        n += f_get(i) != NULL;
    return n;
}

int main(void) {
    alarm(60);
    char root[] = "/tmp/host-fd-refs-XXXXXX";
    assert(mkdtemp(root) != NULL);
    assert(!mount_root(&realfs, root) && !become_first_process());
    // PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS
    mem = sys_mmap64(0, 1 << 16, 3, 0x22, -1, 0);
    assert(mem < (addr_t) -4096);
    addr_t buf = mem + 0x8000, s_file = put_string(mem, "file"), s_dir = put_string(mem + 64, "dir"),
        s_sub = put_string(mem + 128, "sub"), s_root = put_string(mem + 192, "/"),
        s_missing = put_string(mem + 256, "missing"), s_empty = put_string(mem + 320, ""),
        s_mq = put_string(mem + 384, "/host-fd-refs");
    unsigned start = table_used();

    fd_t file = sys_openat(AT_FDCWD_, s_file, O_RDWR_ | O_CREAT_, 0644);
    assert(file >= 0);
    assert(sys_mkdirat(AT_FDCWD_, s_dir, 0755) == 0);
    fd_t dir = sys_openat(AT_FDCWD_, s_dir, O_RDONLY_ | O_DIRECTORY_, 0);
    assert(dir >= 0);
    assert(sys_socketpair(AF_LOCAL_, SOCK_STREAM_, 0, buf) == 0);
    fd_t pair[2];
    assert(!user_read(buf, pair, sizeof(pair)));
    fd_t timer = sys_timerfd_create(CLOCK_MONOTONIC_, 0);
    fd_t inotify = sys_inotify_init1(0);
    uint64_t mask = 1;
    assert(!user_write(buf, &mask, sizeof(mask)));
    fd_t signalfd = sys_signalfd4(-1, buf, 8, 0);
    fd_t mq = sys_mq_open(s_mq, O_RDWR_ | O_CREAT_ | O_NONBLOCK_, 0600, 0);
    assert(timer >= 0 && inotify >= 0 && signalfd >= 0 && mq >= 0);
    fd_t all[] = {file, dir, pair[0], pair[1], timer, inotify, signalfd, mq};
    const fd_t bad = 900; // no such descriptor: every call fails early

    for (int i = 0; i < LOOPS; i++) {
        for (unsigned k = 0; k < sizeof(all) / sizeof(all[0]); k++) {
            fd_t f = all[k];
            (void) sys_fstat64(f, buf);
            (void) sys_lseek64(f, 0, 0);
            (void) sys_fcntl(f, F_GETFL_, 0);
            (void) sys_fcntl(f, F_SETFL_, 0);
            (void) sys_ioctl(f, FIONBIO_, buf);
            (void) sys_fstatfs_arm64(f, buf);
            (void) sys_fchmod(f, 0644);
            (void) sys_ftruncate64(f, 4096);
            (void) sys_fsync(f);
            (void) sys_fadvise64(f, 0, 0, 0);
            (void) sys_flock(f, 8); // LOCK_UN
            (void) sys_getdents64(f, buf, 512);
            (void) sys_faccessat(f, s_sub, 0, 0);
            (void) sys_fstatat64(f, s_missing, buf, 0);
            (void) sys_fstatat64(f, s_empty, buf, 0x1000); // AT_EMPTY_PATH
            (void) sys_statx(f, s_empty, 0x1000, 0x7ff, buf);
            (void) sys_readlinkat(f, s_sub, buf, 64);
            (void) sys_mkdirat(f, s_sub, 0755);
            (void) sys_unlinkat(f, s_sub, 0x200); // AT_REMOVEDIR
            fd_t o = sys_openat(f, s_missing, O_RDONLY_, 0);
            if (o >= 0)
                sys_close(o);
            addr_t m = sys_mmap64(0, 4096, 1, 2, f, 0); // PROT_READ, MAP_PRIVATE
            if (m < (addr_t) -4096)
                (void) sys_munmap(m, 4096);
            (void) sys_getsockname(f, buf, buf + 256);
            (void) sys_sendto(f, s_file, 1, 0x40, 0, 0); // MSG_DONTWAIT
            (void) sys_recvfrom(f, buf, 16, 0x40, 0, 0);
            (void) sys_timerfd_gettime(f, buf);
            (void) sys_inotify_rm_watch(f, 12345);
            (void) sys_mq_getsetattr(f, 0, buf);
            (void) sys_mq_timedsend(f, s_file, 4, 0, 0);
            (void) sys_mq_timedreceive(f, buf, 8192, 0, 0);
            (void) sys_getpeername(f, buf, buf + 256);
            int one = 1;
            assert(!user_write(buf + 512, &one, sizeof(one)));
            (void) sys_setsockopt(f, SOL_SOCKET_, SO_RCVBUF_, buf + 512, sizeof(one));
            dword_t optlen = sizeof(one);
            assert(!user_write(buf + 520, &optlen, sizeof(optlen)));
            (void) sys_getsockopt(f, SOL_SOCKET_, SO_RCVBUF_, buf + 512, buf + 520);
            (void) sys_bind(f, s_file, 2);
            (void) sys_connect(f, s_file, 2);
            (void) sys_listen(f, 1);
            (void) sys_accept4(f, 0, 0, O_NONBLOCK_);
        }
        (void) sys_fstat64(bad, buf);
        (void) sys_fstatat64(bad, s_file, buf, 0);
        (void) sys_getdents64(bad, buf, 512);
        (void) sys_sendto(bad, s_file, 1, 0, 0, 0);
        (void) sys_mmap64(0, 4096, 1, 2, bad, 0);
        // the working directory: fchdir takes a reference of its own
        assert(sys_fchdir(dir) == 0);
        if (i == 0)
            check(refs(dir) == 2, "fchdir: the table's reference and the working directory's");
        (void) sys_fstatat64(AT_FDCWD_, s_missing, buf, 0);
        assert(sys_chdir(s_root) == 0);
    }

    const char *names[] = {"file", "directory", "socket", "socket peer", "timerfd", "inotify", "signalfd", "mqueue"};
    for (unsigned k = 0; k < sizeof(all) / sizeof(all[0]); k++) {
        char what[120];
        snprintf(what, sizeof(what), "%s: one reference after %d rounds of calls (has %u)", names[k], LOOPS, refs(all[k]));
        check(refs(all[k]) == 1, what);
    }
    for (unsigned k = 0; k < sizeof(all) / sizeof(all[0]); k++)
        sys_close(all[k]);
    check(table_used() == start, "the descriptor table is as it was");

    char cmd[sizeof(root) + 16];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    if (system(cmd) != 0)
        fprintf(stderr, "could not remove %s\n", root);
    if (failures) {
        printf("fd-refs: %d failure(s)\n", failures);
        return 1;
    }
    puts("fd-refs-ok");
    return 0;
}
