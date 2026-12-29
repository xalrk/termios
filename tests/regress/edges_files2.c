// What Linux answers for names, holes, leases, links and times of files, on
// the main file system and on tmpfs.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/timerfd.h>
#include <sys/signalfd.h>
#include <sys/eventfd.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
static const char *place;
#define CHECK(ok, what) do { if (!(ok)) { \
    printf("FAIL %s: %s (line %d, errno %d)\n", place, what, __LINE__, errno); failures++; } } while (0)
#define FAILS(call, code, what) do { errno = 0; long r_ = (long) (call); \
    CHECK(r_ == -1 && errno == (code), what); } while (0)

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 1
#define RENAME_EXCHANGE 2
#endif
#ifndef SEEK_DATA
#define SEEK_DATA 3
#define SEEK_HOLE 4
#endif
#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE 1
#define FALLOC_FL_PUNCH_HOLE 2
#endif
#ifndef F_OFD_SETLK
#define F_OFD_SETLK 37
#endif
#ifndef IN_EXCL_UNLINK
#define IN_EXCL_UNLINK 0x04000000
#endif

static int renameat2_(const char *from, const char *to, unsigned flags) {
    return syscall(SYS_renameat2, AT_FDCWD, from, AT_FDCWD, to, flags);
}

static ssize_t copy_range(int in, off_t *in_at, int out, off_t *out_at, size_t size) {
    return syscall(SYS_copy_file_range, in, in_at, out, out_at, size, 0);
}

static void make(const char *name, const char *text) {
    int fd = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t) strlen(text), name);
    close(fd);
}

static int holds(const char *name, const char *text) {
    char found[64] = "";
    int fd = open(name, O_RDONLY);
    ssize_t size = read(fd, found, sizeof(found) - 1);
    close(fd);
    return size == (ssize_t) strlen(text) && strcmp(found, text) == 0;
}

static nlink_t links(const char *name) {
    struct stat st;
    return stat(name, &st) == 0 ? st.st_nlink : 0;
}

// Goes on as a user without any of root's rights.
static int setgroups_none(void) {
    return setgroups(0, NULL) == 0 && setgid(1000) == 0 && setuid(1000) == 0 ? 0 : -1;
}

// Times move with the clock tick of the kernel.
static void tick(void) {
    usleep(20000);
}

static int later(struct timespec a, struct timespec b) {
    return a.tv_sec > b.tv_sec || (a.tv_sec == b.tv_sec && a.tv_nsec > b.tv_nsec);
}

static void opening(void) {
    make("file", "0123456789");
    mkdir("dir", 0755);
    symlink("nowhere", "dangling");
    FAILS(open("new/", O_CREAT | O_WRONLY, 0600), EISDIR, "create with a slash at the end");
    FAILS(open("file/", O_RDONLY), ENOTDIR, "a file with a slash at the end");
    FAILS(open("new", O_CREAT | O_DIRECTORY | O_RDONLY, 0600), EINVAL, "O_CREAT with O_DIRECTORY");
    FAILS(open("new", O_DIRECTORY | O_RDONLY), ENOENT, "and nothing was made");
    FAILS(open("file", O_DIRECTORY | O_RDONLY), ENOTDIR, "O_DIRECTORY on a file");
    FAILS(open("dir", O_CREAT | O_RDONLY, 0600), EISDIR, "O_CREAT on a directory");
    FAILS(open("dangling", O_CREAT | O_EXCL | O_WRONLY, 0600), EEXIST, "O_EXCL on a dangling link");
    FAILS(open("", O_RDONLY), ENOENT, "an empty name");
    FAILS(mkdir("file/", 0755), EEXIST, "mkdir over a file with a slash");
    FAILS(mkdir("dir/", 0755), EEXIST, "mkdir over a directory with a slash");
    CHECK(mkdir("made/", 0755) == 0 && rmdir("made/") == 0, "mkdir and rmdir with a slash");
    FAILS(rmdir("dir/."), EINVAL, "rmdir of .");
    FAILS(unlink("dir/."), EISDIR, "unlink of .");
    FAILS(unlink("dir/.."), EISDIR, "unlink of ..");
    FAILS(unlink("none/."), ENOENT, "of nothing");
    mkdir("dir/sub", 0755);
    FAILS(rmdir("dir/sub/.."), ENOTEMPTY, "rmdir of ..");
    rmdir("dir/sub");
    FAILS(unlink("file/"), ENOTDIR, "unlink of a file with a slash");
    FAILS(unlink("dir"), EISDIR, "unlink of a directory");
    FAILS(unlink("dir/"), EISDIR, "unlink of a directory with a slash");
    FAILS(rmdir("file"), ENOTDIR, "rmdir of a file");
    FAILS(symlink("x", "new/"), ENOENT, "symlink with a slash");
    FAILS(symlink("", "new"), ENOENT, "an empty link");
    FAILS(link("file", "new/"), ENOENT, "link with a slash");
    FAILS(link("file/", "new"), ENOTDIR, "link of a file with a slash");
    FAILS(link("dir", "new"), EPERM, "link of a directory");
    FAILS(rename("file/", "new"), ENOTDIR, "rename of a file with a slash");
    FAILS(rename("file", "new/"), ENOTDIR, "rename of a file to a name with a slash");
    FAILS(mknod("new/", S_IFREG | 0600, 0), ENOENT, "mknod with a slash");
    FAILS(mknod("file/", S_IFREG | 0600, 0), EEXIST, "mknod over a file with a slash");
    FAILS(link("file", "file/"), EEXIST, "link over a file with a slash");
    FAILS(rename("missing", "new/"), ENOENT, "rename of nothing to a name with a slash");
    FAILS(truncate("file/", 0), ENOTDIR, "truncate with a slash");
    FAILS(truncate("dir", 0), EISDIR, "truncate of a directory");
    FAILS(truncate("file", -1), EINVAL, "truncate to a negative size");
    struct stat st;
    FAILS(lstat("file/", &st), ENOTDIR, "lstat with a slash");
    symlink("dir", "todir");
    CHECK(lstat("todir", &st) == 0 && S_ISLNK(st.st_mode), "lstat of a link");
    CHECK(lstat("todir/", &st) == 0 && S_ISDIR(st.st_mode), "lstat of a link with a slash");
    FAILS(rmdir("todir"), ENOTDIR, "rmdir of a link");
    FAILS(rmdir("todir/"), ENOTDIR, "rmdir of a link with a slash");
    FAILS(unlink("todir/"), ENOTDIR, "unlink of a link with a slash");

    // What open keeps of its flags for F_GETFL.
    int fd = open("file", O_RDWR | O_CREAT | O_TRUNC | O_NOCTTY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW, 0600);
    int flags = fcntl(fd, F_GETFL);
    CHECK((flags & (O_CREAT | O_EXCL | O_TRUNC | O_NOCTTY | O_CLOEXEC)) == 0, "F_GETFL leaves out what is over");
    CHECK((flags & (O_ACCMODE | O_NONBLOCK | O_NOFOLLOW)) == (O_RDWR | O_NONBLOCK | O_NOFOLLOW), "F_GETFL keeps the rest");
    CHECK(fcntl(fd, F_SETFL, O_APPEND) == 0 && (fcntl(fd, F_GETFL) & (O_APPEND | O_NONBLOCK)) == O_APPEND, "F_SETFL");
    close(fd);
    unlink("file"), unlink("dangling"), unlink("todir"), rmdir("dir");
}

static void appending(void) {
    make("file", "0123456789");
    int fd = open("file", O_RDWR | O_APPEND);
    CHECK(pwrite(fd, "ab", 2, 0) == 2 && holds("file", "0123456789ab"), "pwrite appends with O_APPEND");
    struct iovec part = {"cd", 2};
    CHECK(pwritev(fd, &part, 1, 3) == 2 && holds("file", "0123456789abcd"), "and pwritev");
    int in = open("file", O_RDONLY);
    FAILS(sendfile(fd, in, NULL, 2), EINVAL, "sendfile to an O_APPEND file");
    FAILS(copy_range(in, NULL, fd, NULL, 2), EBADF, "copy_file_range to an O_APPEND file");
    close(in);
    CHECK(fcntl(fd, F_SETFL, 0) == 0 && pwrite(fd, "X", 1, 0) == 1 && holds("file", "X123456789abcd"), "O_APPEND taken away");
    CHECK(fcntl(fd, F_SETFL, O_APPEND) == 0 && pwrite(fd, "e", 1, 0) == 1 && holds("file", "X123456789abcde"), "and given back");
    in = open("file", O_RDONLY);
    FAILS(copy_range(in, NULL, fd, NULL, 2), EBADF, "copy_file_range after F_SETFL");
    FAILS(sendfile(fd, in, NULL, 2), EINVAL, "sendfile after F_SETFL");
    close(in), close(fd);

    fd = open("file", O_RDWR | O_TRUNC);
    CHECK(write(fd, "0123456789", 10) == 10, "write");
    off_t from = 0, to = 5;
    FAILS(copy_range(fd, &from, fd, &to, 8), EINVAL, "copy_file_range onto itself");
    CHECK(copy_range(fd, &from, fd, &to, 5) == 5 && from == 5 && to == 10 && holds("file", "0123401234"), "and next to itself");
    from = 100, to = 0;
    CHECK(copy_range(fd, &from, fd, &to, 5) == 0, "from past the end");
    FAILS(pread(fd, &part, 1, -1), EINVAL, "pread at a negative offset");
    struct iovec none[2] = {{NULL, 0}, {NULL, 0}};
    CHECK(writev(fd, none, 2) == 0 && writev(fd, none, 0) == 0 && readv(fd, none, 2) == 0, "empty vectors");
    static struct iovec many[IOV_MAX + 1];
    for (int i = 0; i <= IOV_MAX; i++)
        many[i] = (struct iovec) {"z", 1};
    CHECK(ftruncate(fd, 0) == 0 && pwritev(fd, many, IOV_MAX, 0) == IOV_MAX, "IOV_MAX parts");
    FAILS(syscall(SYS_writev, fd, many, IOV_MAX + 1), EINVAL, "one part more");
    close(fd);
    unlink("file");
}

// preadv2 and pwritev2 with the flags for writing through to the disk.
static void through(void) {
    int fd = open("file", O_RDWR | O_CREAT | O_TRUNC, 0644);
    char out[] = "text", in[8] = "";
    struct iovec to = {out, 4}, from = {in, 4};
    CHECK(syscall(SYS_pwritev2, fd, &to, 1, 0L, 0L, 2) == 4 && syscall(SYS_pwritev2, fd, &to, 1, -1L, -1L, 4) == 4,
            "write with RWF_DSYNC and RWF_SYNC");
    CHECK(syscall(SYS_preadv2, fd, &from, 1, 0L, 0L, 0) == 4 && strcmp(in, "text") == 0, "read what was written");
    CHECK(syscall(SYS_pwritev2, fd, &to, 1, 0L, 0L, 1 << 20) == -1 && errno == EOPNOTSUPP, "an unknown flag");
    close(fd), unlink("file");
}

// A new file has the group that setfsgid chose.
static void grouped(void) {
    struct stat st;
    if (geteuid() != 0)
        return;
    syscall(SYS_setfsgid, 1234);
    make("file", "");
    mkdir("dir", 0755);
    CHECK(stat("file", &st) == 0 && st.st_gid == 1234 && stat("dir", &st) == 0 && st.st_gid == 1234, "setfsgid");
    syscall(SYS_setfsgid, getegid());
    unlink("file"), rmdir("dir");
}

static void renaming(void) {
    make("a", "a"), make("b", "b");
    link("a", "a2");
    CHECK(rename("a", "a2") == 0 && links("a") == 2 && links("a2") == 2, "rename onto another name of the file");
    CHECK(rename("a", "a") == 0 && holds("a", "a"), "rename onto itself");
    FAILS(renameat2_("a", "a2", RENAME_NOREPLACE), EEXIST, "RENAME_NOREPLACE");
    FAILS(renameat2_("a", "a", RENAME_NOREPLACE), EEXIST, "RENAME_NOREPLACE onto itself");
    FAILS(renameat2_("a", "none", RENAME_EXCHANGE), ENOENT, "RENAME_EXCHANGE with nothing");
    FAILS(renameat2_("a", "b", RENAME_EXCHANGE | RENAME_NOREPLACE), EINVAL, "both flags");
    FAILS(renameat2_("a", "b", 0x100), EINVAL, "an unknown flag");
    CHECK(renameat2_("a", "b", RENAME_EXCHANGE) == 0 && holds("a", "b") && holds("b", "a"), "RENAME_EXCHANGE");
    mkdir("d", 0755), mkdir("d/e", 0755), mkdir("empty", 0755), mkdir("full", 0755);
    make("full/x", "x");
    FAILS(rename("d", "d/e/f"), EINVAL, "a directory into itself");
    FAILS(rename("d/e", "d"), ENOTEMPTY, "a directory onto the one it is in");
    FAILS(rename("d", "full"), ENOTEMPTY, "a directory over a full one");
    FAILS(rename("d", "a"), ENOTDIR, "a directory over a file");
    FAILS(rename("a", "d"), EISDIR, "a file over a directory");
    FAILS(rename("d/.", "q"), EBUSY, "rename of .");
    FAILS(rename("a", "d/.."), EBUSY, "rename to ..");
    FAILS(renameat2_("a", "d/.", RENAME_NOREPLACE), EEXIST, "RENAME_NOREPLACE to .");
    FAILS(renameat2_("d", "d/e", RENAME_EXCHANGE), EINVAL, "exchange with a directory inside");
    CHECK(renameat2_("d", "a", RENAME_EXCHANGE) == 0 && holds("d", "b") && access("a/e", F_OK) == 0, "exchange of a directory and a file");
    CHECK(renameat2_("d", "a", RENAME_EXCHANGE) == 0, "and back");
    struct stat old, new;
    int gone = open("empty", O_RDONLY | O_DIRECTORY);
    stat("d", &old);
    CHECK(rename("d", "empty") == 0 && stat("empty", &new) == 0 && new.st_ino == old.st_ino && access("empty/e", F_OK) == 0,
            "a directory over an empty one");
    CHECK(fstat(gone, &new) == 0 && new.st_nlink == 0, "links of a directory that is gone");
    FAILS(openat(gone, "x", O_CREAT | O_WRONLY, 0600), ENOENT, "create in a directory that is gone");
    char room[512];
    FAILS(syscall(SYS_getdents64, gone, room, sizeof(room)), ENOENT, "list one");
    close(gone);
    CHECK(rename("empty/", "again/") == 0, "a directory with slashes");
    rmdir("again/e"), rmdir("again"), unlink("full/x"), rmdir("full");
    unlink("a"), unlink("a2"), unlink("b");
}

// A descriptor that only names a file.
static void path_only(void) {
    make("file", "text");
    mkdir("dir", 0755), make("dir/in", "in");
    symlink("file", "link");
    char text[8], name[64];
    struct stat st;
    struct timespec now[2] = {{0, UTIME_NOW}, {0, UTIME_NOW}};
    int fd = open("file", O_PATH | O_RDWR | O_APPEND);
    CHECK(fd >= 0 && (fcntl(fd, F_GETFL) & (O_PATH | O_ACCMODE | O_APPEND)) == O_PATH, "O_PATH leaves out the other flags");
    FAILS(read(fd, text, 1), EBADF, "read of O_PATH");
    FAILS(write(fd, text, 1), EBADF, "write");
    FAILS(pread(fd, text, 1, 0), EBADF, "pread");
    FAILS(lseek(fd, 0, SEEK_SET), EBADF, "lseek");
    FAILS(ftruncate(fd, 0), EBADF, "ftruncate");
    FAILS(fallocate(fd, 0, 0, 1), EBADF, "fallocate");
    // musl's own go by /proc then.
    FAILS(syscall(SYS_fchmod, fd, 0600), EBADF, "fchmod");
    FAILS(syscall(SYS_fchown, fd, -1, -1), EBADF, "fchown");
    FAILS(futimens(fd, now), EBADF, "futimens");
    FAILS(fsync(fd), EBADF, "fsync");
    FAILS(flock(fd, LOCK_SH), EBADF, "flock");
    FAILS(fcntl(fd, F_SETFL, O_NONBLOCK), EBADF, "F_SETFL");
    FAILS(fcntl(fd, F_SETLEASE, F_RDLCK), EBADF, "F_SETLEASE");
    CHECK(fstat(fd, &st) == 0 && st.st_size == 4, "fstat");
    snprintf(name, sizeof(name), "/proc/self/fd/%d", fd);
    CHECK(chmod(name, 0640) == 0 && fstat(fd, &st) == 0 && (st.st_mode & 0777) == 0640, "chmod by /proc");
    int again = open(name, O_RDWR);
    CHECK(again >= 0 && read(again, text, 8) == 4 && lseek(fd, 0, SEEK_CUR) < 0, "opened by /proc");
    close(again), close(fd);
    fd = open("link", O_PATH | O_NOFOLLOW);
    CHECK(fstat(fd, &st) == 0 && S_ISLNK(st.st_mode) && readlinkat(fd, "", text, 8) == 4, "a link itself");
    snprintf(name, sizeof(name), "/proc/self/fd/%d", fd);
    FAILS(open(name, O_RDONLY), ELOOP, "which cannot be opened");
    close(fd);
    fd = open("dir", O_PATH);
    int in = openat(fd, "in", O_RDONLY);
    CHECK(in >= 0 && read(in, text, 8) == 2 && fchdir(fd) == 0 && chdir("..") == 0, "a folder to start from");
    close(in), close(fd);
    unlink("link"), unlink("dir/in"), rmdir("dir"), unlink("file");
}

// An open file opened again by its link in /proc: another description, with
// the rights that the file gives.
static void again(void) {
    char name[64], text[8];
    make("file", "text");
    int fd = open("file", O_RDONLY);
    snprintf(name, sizeof(name), "/proc/self/fd/%d", fd);
    CHECK(read(fd, text, 2) == 2, "read");
    int other = open(name, O_RDWR);
    CHECK(other >= 0 && read(other, text, 8) == 4 && lseek(fd, 0, SEEK_CUR) == 2, "a position of its own");
    CHECK(pwrite(other, "T", 1, 0) == 1 && holds("file", "Text"), "for writing too");
    close(other);
    CHECK((other = open(name, O_WRONLY | O_TRUNC)) >= 0 && holds("file", ""), "and with O_TRUNC");
    close(other);
    FAILS(open(name, O_RDONLY | O_NOFOLLOW), ELOOP, "O_NOFOLLOW");
    FAILS(open(name, O_CREAT | O_EXCL | O_RDWR, 0600), EEXIST, "O_EXCL");
    rename("file", "moved");
    CHECK((other = open(name, O_RDONLY)) >= 0, "once it was moved");
    close(other);
    if (geteuid() != 0) {
        chmod("moved", 0400);
        FAILS(open(name, O_RDWR), EACCES, "without the right to write");
    }
    close(fd), unlink("moved");
}

// What is refused, and in which order.
static void refused(void) {
    make("file", "0123456789"), make("other", "");
    int fd = open("file", O_RDONLY), out = open("other", O_RDWR), dir = open(".", O_RDONLY), ends[2];
    CHECK(pipe(ends) == 0, "pipe");
    FAILS(ftruncate(fd, 0), EINVAL, "ftruncate for reading");
    FAILS(ftruncate(out, -1), EINVAL, "ftruncate to a negative size");
    FAILS(ftruncate(ends[1], 0), EINVAL, "ftruncate of a pipe");
    FAILS(ftruncate(dir, 0), EINVAL, "ftruncate of a folder");
    CHECK(ftruncate(out, 10000) == 0 && lseek(out, 0, SEEK_END) == 10000 && ftruncate(out, 0) == 0 &&
            lseek(out, 0, SEEK_CUR) == 10000, "the position stays");
    CHECK(pwrite(out, "abc", 3, 0) == 3 && ftruncate(out, 1) == 0 && ftruncate(out, 3) == 0, "shorter and longer");
    char text[8];
    CHECK(pread(out, text, 8, 0) == 3 && memcmp(text, "a\0", 3) == 0, "zeros where it was cut");
    FAILS(fallocate(fd, 0, 0, 1), EBADF, "fallocate for reading");
    FAILS(fallocate(out, 0, 0, 0), EINVAL, "of nothing");
    FAILS(fallocate(out, 0, -1, 1), EINVAL, "at a negative offset");
    FAILS(fallocate(out, FALLOC_FL_PUNCH_HOLE, 0, 1), EOPNOTSUPP, "a hole without KEEP_SIZE");
    FAILS(fallocate(out, 0, INT64_MAX, 1), EFBIG, "too far");
    FAILS(fallocate(ends[1], 0, 0, 1), ESPIPE, "of a pipe");
    FAILS(copy_range(fd, NULL, ends[1], NULL, 1), EINVAL, "copy_file_range to a pipe");
    FAILS(copy_range(dir, NULL, out, NULL, 1), EISDIR, "from a folder");
    FAILS(copy_range(out, NULL, fd, NULL, 1), EBADF, "to a file open for reading");
    FAILS(syscall(SYS_copy_file_range, fd, NULL, out, NULL, 1, 1), EINVAL, "with a flag");
    off_t from = 8, to = 2;
    ftruncate(out, 0);
    CHECK(copy_range(fd, &from, out, &to, 100) == 2 && from == 10 && to == 4 && lseek(fd, 0, SEEK_CUR) == 0, "up to the end");
    CHECK(pread(out, text, 8, 0) == 4 && memcmp(text, "\0\00089", 4) == 0, "after a hole");
    close(fd), close(out), close(dir), close(ends[0]), close(ends[1]);
    unlink("file"), unlink("other");
}

// What another user may not do to a file, and may.
static void strangers(void) {
    if (geteuid() != 0)
        return;
    make("open", "x"), make("shut", "x");
    chmod("open", 0666), chmod("shut", 0644), chmod(".", 01777);
    pid_t pid = fork();
    if (pid == 0) {
        int before = failures;
        struct timespec set[2] = {{1, 0}, {1, 0}}, omit[2] = {{0, UTIME_OMIT}, {0, UTIME_OMIT}}, mixed[2] = {{0, UTIME_NOW}, {0, UTIME_OMIT}};
        if (setgroups_none() < 0)
            _exit(1);
        CHECK(utimensat(AT_FDCWD, "open", NULL, 0) == 0, "the time now, for one who may write");
        FAILS(utimensat(AT_FDCWD, "shut", NULL, 0), EACCES, "not for one who may not");
        FAILS(utimensat(AT_FDCWD, "open", set, 0), EPERM, "another time is the owner's to set");
        FAILS(utimensat(AT_FDCWD, "open", mixed, 0), EPERM, "and one of the two");
        CHECK(utimensat(AT_FDCWD, "shut", omit, 0) == 0, "nothing to set");
        FAILS(chmod("open", 0600), EPERM, "chmod");
        FAILS(chown("open", 1234, -1), EPERM, "chown");
        FAILS(truncate("shut", 0), EACCES, "truncate");
        FAILS(unlink("open"), EPERM, "unlink in a sticky folder");
        FAILS(rename("open", "mine"), EPERM, "rename in one");
        FAILS(open("open", O_RDONLY | O_NOATIME), EPERM, "O_NOATIME");
        int fd = open("shut", O_RDONLY);
        char name[64];
        snprintf(name, sizeof(name), "/proc/self/fd/%d", fd);
        FAILS(open(name, O_RDWR), EACCES, "opened again for more");
        FAILS(fcntl(fd, F_SETLEASE, F_RDLCK), EACCES, "a lease");
        _exit(failures != before);
    }
    int status;
    waitpid(pid, &status, 0);
    CHECK(status == 0, "all of it");
    unlink("open"), unlink("shut");
}

// A descriptor does what it was opened for, and nothing else.
static void one_way(void) {
    make("file", "text"), make("other", "other");
    char text[8] = "xy";
    struct iovec part = {text, 2};
    int in = open("file", O_RDONLY), out = open("file", O_WRONLY), other = open("other", O_RDWR), ends[2];
    CHECK(pipe(ends) == 0 && write(ends[1], "pipe", 4) == 4, "pipe");
    FAILS(write(in, "x", 1), EBADF, "write to one open for reading");
    FAILS(write(in, "x", 0), EBADF, "of nothing too");
    FAILS(pwrite(in, "x", 1, 0), EBADF, "pwrite");
    FAILS(writev(in, &part, 1), EBADF, "writev");
    FAILS(pwritev(in, &part, 1, 0), EBADF, "pwritev");
    FAILS(sendfile(in, other, NULL, 2), EBADF, "sendfile");
    FAILS(copy_range(other, NULL, in, NULL, 2), EBADF, "copy_file_range");
    FAILS(splice(ends[0], NULL, in, NULL, 2, 0), EBADF, "splice");
    FAILS(fallocate(in, 0, 0, 100), EBADF, "fallocate");
    FAILS(mmap(NULL, 1, PROT_WRITE, MAP_SHARED, in, 0) == MAP_FAILED ? -1 : 0, EACCES, "a shared mapping");
    CHECK(holds("file", "text"), "and nothing changed");
    FAILS(read(out, text, 1), EBADF, "read from one open for writing");
    FAILS(pread(out, text, 1, 0), EBADF, "pread");
    FAILS(readv(out, &part, 1), EBADF, "readv");
    FAILS(sendfile(other, out, NULL, 2), EBADF, "sendfile from it");
    FAILS(copy_range(out, NULL, other, NULL, 2), EBADF, "copy_file_range from it");
    FAILS(splice(out, NULL, ends[1], NULL, 2, 0), EBADF, "splice from it");
    int dir = open(".", O_RDONLY);
    FAILS(write(dir, "x", 1), EBADF, "write to a folder");
    FAILS(read(dir, text, 1), EISDIR, "read from one");
    close(dir), close(in), close(out), close(other), close(ends[0]), close(ends[1]);
    CHECK((in = open("file", O_RDONLY | O_TRUNC)) >= 0 && holds("file", ""), "O_TRUNC with O_RDONLY");
    close(in);
    unlink("file"), unlink("other");
}

// A buffer of which only a part is there.
static void partly(void) {
    char *page = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), *nowhere = page + 4096;
    int here = strcmp(place, "tmpfs") == 0, fd = open("file", O_RDWR | O_CREAT | O_TRUNC, 0600), ends[2];
    memset(page, 'p', 4096);
    munmap(nowhere, 4096);
    ssize_t done = pwrite(fd, page + 96, 65536, 4095);
    CHECK(done == 4000 || (!here && done == -1 && errno == EFAULT), "what there is of it is written");
    struct stat st;
    CHECK(fstat(fd, &st) == 0 && st.st_size == (done > 0 ? 8095 : 0), "and no more");
    FAILS(pwrite(fd, nowhere, 5, 0), EFAULT, "nothing of it");
    CHECK(pwrite(fd, nowhere, 0, 0) == 0, "nothing asked for");
    CHECK(ftruncate(fd, 0) == 0 && pwrite(fd, page, 4096, 0) == 4096, "a page");
    CHECK(pread(fd, nowhere, 512, 70000) == 0, "read past the end into nowhere");
    FAILS(pread(fd, nowhere, 512, 0), EFAULT, "and before it");
    CHECK(lseek(fd, 0, SEEK_END) == 4096 && read(fd, nowhere, 512) == 0, "read at the end into nowhere");
    lseek(fd, 0, SEEK_SET);
    done = read(fd, nowhere - 10, 4096);
    CHECK((done == 10 && lseek(fd, 0, SEEK_CUR) == 10) || (done == -1 && errno == EFAULT), "the position moves by what was read");
    int out = open("file", O_RDONLY);
    FAILS(pwrite(out, nowhere, 5, 0), EBADF, "a descriptor for reading comes first");
    FAILS(pread(-1, nowhere, 5, -1), EINVAL, "a negative offset before the descriptor");
    FAILS(pwrite(-1, nowhere, 5, -1), EINVAL, "for writing too");
    CHECK(pipe2(ends, O_NONBLOCK) == 0, "pipe");
    FAILS(read(ends[0], nowhere, 5), EAGAIN, "an empty pipe before the buffer");
    close(ends[0]), close(ends[1]), close(out), close(fd);
    munmap(page, 4096);
    unlink("file");
}

// Descriptors that are no files.
static void special(void) {
    sigset_t none;
    sigemptyset(&none);
    char byte = 0;
    int waiting;
    int all[] = {epoll_create1(0), eventfd(0, EFD_NONBLOCK), timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK), signalfd(-1, &none, SFD_NONBLOCK)};
    for (int i = 0; i < 4; i++) {
        CHECK((fcntl(all[i], F_GETFL) & O_ACCMODE) == O_RDWR, "open for both");
        FAILS(read(all[i], &byte, 1), EINVAL, "read of a byte");
        FAILS(write(all[i], &byte, 1), EINVAL, "write of a byte");
        CHECK(lseek(all[i], 5, SEEK_SET) == 0, "lseek does nothing");
        FAILS(pread(all[i], &byte, 1, 0), ESPIPE, "pread");
        CHECK(fcntl(all[i], F_SETFL, O_APPEND) == 0 && (i == 3 || (fcntl(all[i], F_GETFL) & O_APPEND)), "O_APPEND");
        CHECK(ioctl(all[i], FIONREAD, &waiting) == -1 && (errno == ENOTTY || (i == 0 && errno == EINVAL)), "FIONREAD");
        close(all[i]);
    }
}

static void unlinked(void) {
    make("file", "text");
    link("file", "other");
    int fd = open("file", O_RDWR);
    struct stat st, now;
    fstat(fd, &st);
    tick();
    CHECK(unlink("file") == 0 && fstat(fd, &now) == 0 && now.st_nlink == 1 && later(now.st_ctim, st.st_ctim), "unlink of one name");
    CHECK(unlink("other") == 0 && fstat(fd, &now) == 0 && now.st_nlink == 0, "links of an unlinked file");
    char name[64], target[PATH_MAX];
    snprintf(name, sizeof(name), "/proc/self/fd/%d", fd);
    ssize_t size = readlink(name, target, sizeof(target) - 1);
    target[size < 0 ? 0 : size] = '\0';
    CHECK(size > 10 && strcmp(target + size - 10, " (deleted)") == 0, "its link in /proc");
    int again = open(name, O_RDONLY);
    char text[8];
    // Not every host can: then it says that the file is gone.
    CHECK(again >= 0 ? read(again, text, 8) == 4 && memcmp(text, "text", 4) == 0 : errno == ENOENT && strcmp(place, "main") == 0,
            "opened again by it");
    FAILS(linkat(AT_FDCWD, name, AT_FDCWD, "back", AT_SYMLINK_FOLLOW), ENOENT, "an unlinked file gets no new name");
    CHECK(fchmod(fd, 0600) == 0 && ftruncate(fd, 2) == 0 && fstat(fd, &now) == 0 && now.st_size == 2 && (now.st_mode & 0777) == 0600,
            "it is changed");
    close(again), close(fd);
}

// A file without a name, where the file system has them, and its link.
static void nameless(int needed) {
    int fd = open(".", O_TMPFILE | O_RDWR, 0640);
    if (fd < 0) {
        CHECK(!needed && errno == EOPNOTSUPP, "O_TMPFILE");
        return;
    }
    struct stat st;
    CHECK(fstat(fd, &st) == 0 && st.st_nlink == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0640, "a file without a name");
    CHECK(write(fd, "text", 4) == 4, "write to it");
    char name[64];
    snprintf(name, sizeof(name), "/proc/self/fd/%d", fd);
    CHECK(linkat(AT_FDCWD, name, AT_FDCWD, "named", AT_SYMLINK_FOLLOW) == 0 && holds("named", "text") && links("named") == 1, "named");
    FAILS(linkat(AT_FDCWD, name, AT_FDCWD, "named", AT_SYMLINK_FOLLOW), EEXIST, "a name that is there");
    close(fd);
    unlink("named");
    fd = open(".", O_TMPFILE | O_EXCL | O_WRONLY, 0600);
    snprintf(name, sizeof(name), "/proc/self/fd/%d", fd);
    FAILS(linkat(AT_FDCWD, name, AT_FDCWD, "named", AT_SYMLINK_FOLLOW), ENOENT, "O_EXCL keeps it without one");
    close(fd);
    FAILS(open(".", O_TMPFILE | O_RDONLY, 0600), EINVAL, "O_TMPFILE for reading");
    make("file", "");
    FAILS(open("file", O_TMPFILE | O_RDWR, 0600), ENOTDIR, "O_TMPFILE on a file");
    unlink("file");
}

static void holes(void) {
    enum { MB = 1 << 20 };
    int fd = open("file", O_RDWR | O_CREAT | O_TRUNC, 0600);
    static char block[65536];
    memset(block, 'x', sizeof(block));
    CHECK(pwrite(fd, block, sizeof(block), MB) == sizeof(block) && ftruncate(fd, 3 * MB) == 0, "a file with holes");
    fsync(fd);
    struct stat st;
    CHECK(fstat(fd, &st) == 0 && st.st_size == 3 * MB && st.st_blocks * 512 < MB, "takes the room of its data");
    CHECK(st.st_blksize >= 512, "st_blksize");
    CHECK(lseek(fd, 0, SEEK_HOLE) == 0, "a hole at the start");
    CHECK(lseek(fd, 0, SEEK_DATA) == MB, "data after it");
    CHECK(lseek(fd, MB + 5, SEEK_DATA) == MB + 5, "inside the data");
    CHECK(lseek(fd, MB, SEEK_HOLE) == MB + (off_t) sizeof(block), "the hole after it");
    FAILS(lseek(fd, 2 * MB, SEEK_DATA), ENXIO, "no data after that");
    FAILS(lseek(fd, 3 * MB, SEEK_HOLE), ENXIO, "a hole past the end");
    FAILS(lseek(fd, -1, SEEK_DATA), ENXIO, "before the start");
    FAILS(lseek(fd, 0, 9), EINVAL, "an unknown way to seek");
    if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, MB, 32768) == 0) {
        char c = 'q';
        CHECK(pread(fd, &c, 1, MB) == 1 && c == 0, "a punched hole reads as zeros");
        CHECK(lseek(fd, 0, SEEK_DATA) == MB + 32768, "and is a hole");
        CHECK(pread(fd, &c, 1, MB + 32768) == 1 && c == 'x', "the rest stays");
        CHECK(fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, MB + 32768 + 10, 100) == 0 &&
                pread(fd, &c, 1, MB + 32768 + 9) == 1 && c == 'x' && pread(fd, &c, 1, MB + 32768 + 10) == 1 && c == 0 &&
                pread(fd, &c, 1, MB + 32768 + 110) == 1 && c == 'x', "a hole smaller than a page");
    } else {
        CHECK(0, "FALLOC_FL_PUNCH_HOLE");
    }
    FAILS(fallocate(fd, FALLOC_FL_PUNCH_HOLE, 0, 4096), EOPNOTSUPP, "PUNCH_HOLE without KEEP_SIZE");
    FAILS(fallocate(fd, 0, 0, 0), EINVAL, "no length");
    FAILS(fallocate(fd, 0, -1, 10), EINVAL, "a negative offset");
    FAILS(fallocate(fd, 0x4000, 0, 10), EOPNOTSUPP, "an unknown mode");
    CHECK(ftruncate(fd, 0) == 0 && fallocate(fd, FALLOC_FL_KEEP_SIZE, 0, MB) == 0 && fstat(fd, &st) == 0 && st.st_size == 0 &&
            st.st_blocks * 512 >= MB, "room past the end");
    CHECK(fallocate(fd, 0, 0, 2 * MB) == 0 && fstat(fd, &st) == 0 && st.st_size == 2 * MB && st.st_blocks * 512 >= 2 * MB,
            "room and size");
    int reader = open("file", O_RDONLY), folder = open(".", O_RDONLY);
    FAILS(fallocate(reader, 0, 0, 10), EBADF, "fallocate of a file open for reading");
    FAILS(ftruncate(reader, 0), EINVAL, "ftruncate of it");
    FAILS(ftruncate(folder, 0), EINVAL, "ftruncate of a directory");
    close(reader), close(folder), close(fd);
    unlink("file");
}

static void reading_directories(void) {
    enum { COUNT = 400 };
    char name[300];
    mkdir("dir", 0755);
    for (int i = 0; i < COUNT; i++) {
        snprintf(name, sizeof(name), "dir/keep-%03d", i);
        close(open(name, O_CREAT | O_WRONLY, 0600));
    }
    int seen[COUNT] = {0}, turn = 0, twice = 0, lost = 0;
    int fd = open("dir", O_RDONLY | O_DIRECTORY);
    char buf[512];
    long size;
    // Names come and go while the rest are read.
    while ((size = syscall(SYS_getdents64, fd, buf, sizeof(buf))) > 0) {
        for (long at = 0; at < size;) {
            struct dirent *entry = (void *) (buf + at);
            if (strncmp(entry->d_name, "keep-", 5) == 0)
                seen[atoi(entry->d_name + 5)]++;
            at += entry->d_reclen;
        }
        snprintf(name, sizeof(name), "dir/a-new-%d", turn);
        close(open(name, O_CREAT | O_WRONLY, 0600));
        if (turn++ % 2)
            unlink(name);
    }
    for (int i = 0; i < COUNT; i++)
        twice += seen[i] > 1, lost += seen[i] == 0;
    CHECK(size == 0 && twice == 0, "no name twice");
    CHECK(lost == 0, "none lost");
    CHECK(lseek(fd, 0, SEEK_SET) == 0, "back to the start");
    FAILS(syscall(SYS_getdents64, fd, buf, 10), EINVAL, "no room for an entry");
    close(fd);

    DIR *dir = opendir("dir");
    for (int i = 0; i < 100; i++)
        readdir(dir);
    long at = telldir(dir);
    struct dirent *entry = readdir(dir);
    char next[256];
    strcpy(next, entry->d_name);
    while (readdir(dir) != NULL)
        ;
    seekdir(dir, at);
    entry = readdir(dir);
    CHECK(entry != NULL && strcmp(entry->d_name, next) == 0, "seekdir");
    rewinddir(dir);
    // All go while they are read, each deleted as it comes.
    int left = 0;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] != '.')
            unlinkat(dirfd(dir), entry->d_name, 0);
    }
    rewinddir(dir);
    while ((entry = readdir(dir)) != NULL)
        left += entry->d_name[0] != '.';
    CHECK(left == 0, "deleted while read");
    closedir(dir);
    CHECK(rmdir("dir") == 0, "and empty");
}

static void times(void) {
    struct stat was, now, dir;
    make("file", "text");
    struct timespec set[2] = {{1000000000, 5}, {1100000000, 7}};
    CHECK(utimensat(AT_FDCWD, "file", set, 0) == 0 && stat("file", &was) == 0 && was.st_atime == 1000000000 &&
            was.st_mtime == 1100000000 && was.st_mtim.tv_nsec == 7, "utimensat");
    tick();
    set[0].tv_nsec = UTIME_OMIT, set[1].tv_nsec = UTIME_NOW;
    CHECK(utimensat(AT_FDCWD, "file", set, 0) == 0 && stat("file", &now) == 0 && now.st_atime == 1000000000 &&
            now.st_mtime > 1100000000 && later(now.st_ctim, was.st_ctim), "UTIME_OMIT and UTIME_NOW");
    set[0].tv_nsec = set[1].tv_nsec = UTIME_OMIT;
    was = now;
    tick();
    CHECK(utimensat(AT_FDCWD, "file", set, 0) == 0 && stat("file", &now) == 0 && !later(now.st_ctim, was.st_ctim), "both UTIME_OMIT");
    set[0].tv_nsec = 1000000000;
    FAILS(utimensat(AT_FDCWD, "file", set, 0), EINVAL, "too many nanoseconds");
    int fd = open("file", O_RDWR);
#define MOVES(call, which, what) do { fstat(fd, &was); tick(); \
        CHECK((call) >= 0 && fstat(fd, &now) == 0 && later(now.which, was.which), what); } while (0)
    MOVES(chmod("file", 0600), st_ctim, "ctime after chmod");
    CHECK(!later(now.st_mtim, was.st_mtim), "not mtime");
    MOVES(fchmod(fd, 0644), st_ctim, "ctime after fchmod");
    MOVES(chown("file", geteuid(), getegid()), st_ctim, "ctime after chown");
    MOVES(link("file", "other"), st_ctim, "ctime after link");
    MOVES(rename("other", "third"), st_ctim, "ctime after rename");
    MOVES(unlink("third"), st_ctim, "ctime after unlink");
    MOVES(write(fd, "x", 1), st_mtim, "mtime after write");
    MOVES(ftruncate(fd, 2), st_mtim, "mtime after ftruncate");
    MOVES(truncate("file", 0), st_mtim, "mtime after truncate");
    close(fd);
    // Of a directory after each change in it.
    mkdir("dir", 0755);
    fd = open("dir", O_RDONLY | O_DIRECTORY);
#define DIR_MOVES(call, what) do { MOVES(call, st_mtim, what); CHECK(later(now.st_ctim, was.st_ctim), what); } while (0)
    DIR_MOVES(mknod("dir/file", S_IFREG | 0600, 0), "a directory after mknod");
    DIR_MOVES(mkdir("dir/sub", 0755), "after mkdir");
    CHECK(fstat(fd, &dir) == 0 && (dir.st_nlink == 3 || dir.st_nlink == 1), "links of a directory");
    DIR_MOVES(symlink("x", "dir/link"), "after symlink");
    DIR_MOVES(link("dir/file", "dir/hard"), "after link");
    DIR_MOVES(rename("dir/hard", "dir/moved"), "after rename");
    DIR_MOVES(rename("dir/moved", "moved"), "after a rename out of it");
    DIR_MOVES(rename("moved", "dir/moved"), "after a rename into it");
    DIR_MOVES(unlink("dir/moved"), "after unlink");
    DIR_MOVES(rmdir("dir/sub"), "after rmdir");
    MOVES(chmod("dir", 0700), st_ctim, "after chmod");
    CHECK(!later(now.st_mtim, was.st_mtim), "but not its mtime");
    close(fd);
    unlink("dir/file"), unlink("dir/link"), rmdir("dir"), unlink("file");
}

// Reading moves the access time when that is not after the last change.
static void reading(void) {
    struct stat st;
    if (strcmp(place, "tmpfs") != 0)
        return; // the other may be mounted without
    make("file", "text");
    symlink("file", "link");
    struct timespec set[2] = {{1000000000, 0}, {1100000000, 0}};
    utimensat(AT_FDCWD, "file", set, 0), utimensat(AT_FDCWD, "link", set, AT_SYMLINK_NOFOLLOW);
    tick(); // a read in the tick of the change would not be the last to count
    int fd = open("file", O_RDONLY | O_NOATIME);
    char c;
    CHECK(read(fd, &c, 1) == 1 && fstat(fd, &st) == 0 && st.st_atime == 1000000000, "O_NOATIME");
    close(fd);
    CHECK(holds("file", "text") && stat("file", &st) == 0 && st.st_atime > 1100000000, "access time after read");
    CHECK(readlink("link", &c, 1) == 1 && lstat("link", &st) == 0 && st.st_atime > 1100000000, "and after readlink");
    int once = 0;
    for (int i = 0; i < 5 && !once; i++) {
        stat("file", &st);
        struct timespec was = st.st_atim;
        tick();
        once = holds("file", "text") && stat("file", &st) == 0 && !later(st.st_atim, was);
    }
    // The one that others mounted may have strictatime.
    struct statvfs how;
    CHECK(once || (geteuid() != 0 && statvfs(".", &how) == 0 && !(how.f_flag & 4096)), "once");
    unlink("file"), unlink("link");
}

// statx's mount number, and its mark on what is mounted.
static int is_mounted(const char *name, uint64_t *id) {
    _Alignas(8) unsigned char buf[256] = {0};
    uint32_t mask;
    uint64_t attributes, known;
    if (syscall(SYS_statx, AT_FDCWD, name, 0, 0x17ff, buf) != 0)
        return -1;
    memcpy(&mask, buf, 4), memcpy(&attributes, buf + 8, 8), memcpy(&known, buf + 56, 8), memcpy(id, buf + 144, 8);
    return (mask & 0x1000) && (known & 0x2000) ? (attributes & 0x2000) != 0 : -1;
}

static void mounted(void) {
    uint64_t proc_id = 0, dir_id = 0, file_id = 0;
    make("file", "");
    CHECK(is_mounted("/proc", &proc_id) == 1, "/proc is mounted");
    int top = open("/proc", O_RDONLY), own = open("/proc/self", O_RDONLY);
    CHECK(top >= 0 && own >= 0, "open the folders of /proc");
    close(top), close(own);
    CHECK(is_mounted(".", &dir_id) == 0 && is_mounted("file", &file_id) == 0 && dir_id == file_id && dir_id != proc_id,
            "a folder on a mount is not");
    char name[64], text[256] = "", *line;
    int fd = open("file", O_RDONLY);
    snprintf(name, sizeof(name), "/proc/self/fdinfo/%d", fd);
    int info = open(name, O_RDONLY);
    CHECK(read(info, text, sizeof(text) - 1) > 0 && (line = strstr(text, "mnt_id:")) != NULL &&
            strtoull(line + 7, NULL, 10) == file_id, "the number of its mount");
    close(info), close(fd);
    unlink("file");
}

static void modes(void) {
    struct stat st;
    make("file", "x");
    // Another who runs without root's rights.
    if (geteuid() == 0) {
        chmod("file", 06777);
        chmod(".", 0777);
        pid_t pid = fork();
        if (pid == 0) {
            if (setgroups_none() < 0)
                _exit(1);
            int fd = open("file", O_WRONLY);
            _exit(write(fd, "y", 1) != 1);
        }
        int status;
        waitpid(pid, &status, 0);
        CHECK(status == 0 && stat("file", &st) == 0 && (st.st_mode & 07777) == 0777, "a write takes setuid and setgid away");
        chmod("file", 06777);
        CHECK(chown("file", 1, 1) == 0 && stat("file", &st) == 0 && (st.st_mode & 07777) == 0777, "and so does chown");
        chmod("file", 02767);
        CHECK(chown("file", 0, 0) == 0 && stat("file", &st) == 0 && (st.st_mode & 07777) == 02767, "setgid without group execute stays");
        mkdir("dir", 0755);
        chown("dir", 0, 7), chmod("dir", 02755);
        make("dir/file", ""), mkdir("dir/sub", 0755);
        CHECK(stat("dir/file", &st) == 0 && st.st_gid == 7 && !(st.st_mode & S_ISGID), "a file in a setgid directory");
        CHECK(stat("dir/sub", &st) == 0 && st.st_gid == 7 && (st.st_mode & S_ISGID), "a directory in one");
        unlink("dir/file"), rmdir("dir/sub"), rmdir("dir");
    }
    // Naming the owner it has, or none, is a chown too.
    chmod("file", 06755);
    CHECK(chown("file", geteuid(), -1) == 0 && stat("file", &st) == 0 && (st.st_mode & 07777) == 0755, "chown to the same owner");
    chmod("file", 06755);
    CHECK(chown("file", -1, -1) == 0 && stat("file", &st) == 0 && (st.st_mode & 07777) == 0755, "and to none");
    FAILS(chown("missing", -1, -1), ENOENT, "chown of nothing to none");
    FAILS(flock(-1, 0), EINVAL, "flock without an operation");
    mode_t mask = umask(027);
    int fd = open("masked", O_CREAT | O_WRONLY, 0777);
    CHECK(fstat(fd, &st) == 0 && (st.st_mode & 07777) == 0750, "umask");
    close(fd);
    mkdir("maskdir", 01777);
    CHECK(stat("maskdir", &st) == 0 && (st.st_mode & 07777) == 01750, "umask of mkdir");
    umask(mask);
    rmdir("maskdir"), unlink("masked"), unlink("file");
}

static int try_lock(const char *name, int cmd, short type) {
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open(name, O_RDWR);
        struct flock lock = {.l_type = type, .l_whence = SEEK_SET};
        _exit(cmd == LOCK_EX ? flock(fd, LOCK_EX | LOCK_NB) != 0 : fcntl(fd, cmd, &lock) != 0);
    }
    int status = -1;
    waitpid(pid, &status, 0);
    return status == 0;
}

static void locking(void) {
    make("file", "0123456789");
    int fd = open("file", O_RDWR), other = open("file", O_RDWR), copy = dup(fd);
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    CHECK(fcntl(fd, F_SETLK, &lock) == 0 && fcntl(other, F_SETLK, &lock) == 0, "record locks are the process's");
    CHECK(!try_lock("file", F_SETLK, F_RDLCK), "and hold against others");
    CHECK(flock(fd, LOCK_EX | LOCK_NB) == 0, "flock beside a record lock");
    CHECK(flock(copy, LOCK_EX | LOCK_NB) == 0, "flock again by a copy");
    FAILS(flock(other, LOCK_EX | LOCK_NB), EWOULDBLOCK, "flock by another open");
    lock.l_pid = 0;
    FAILS(fcntl(other, F_OFD_SETLK, &lock), EAGAIN, "an OFD lock against a record lock");
    close(other);
    CHECK(try_lock("file", F_SETLK, F_WRLCK), "any close ends the record locks");
    close(fd);
    CHECK(!try_lock("file", LOCK_EX, 0), "a copy keeps the flock");
    CHECK(fcntl(copy, F_OFD_SETLK, &lock) == 0 && !try_lock("file", F_SETLK, F_WRLCK), "an OFD lock");
    pid_t pid = fork();
    if (pid == 0)
        _exit(flock(copy, LOCK_UN) != 0);
    waitpid(pid, NULL, 0);
    CHECK(try_lock("file", LOCK_EX, 0), "a child ends the flock it shares");
    close(copy);
    CHECK(try_lock("file", F_SETLK, F_WRLCK), "the last close ends the OFD lock");

    // Each waits for what the other has.
    fd = open("file", O_RDWR);
    int ready[2], go[2];
    if (pipe(ready) < 0 || pipe(go) < 0)
        return;
    struct flock first = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 1}, second = first;
    second.l_start = 1;
    fcntl(fd, F_SETLK, &first);
    pid = fork();
    if (pid == 0) {
        char c = 0;
        alarm(20);
        fcntl(fd, F_SETLK, &second);
        if (write(ready[1], &c, 1) != 1)
            _exit(1);
        _exit(fcntl(fd, F_SETLKW, &first) != 0);
    }
    char c;
    CHECK(read(ready[0], &c, 1) == 1, "the other has its lock");
    usleep(200000);
    alarm(20);
    FAILS(fcntl(fd, F_SETLKW, &second), EDEADLK, "a deadlock");
    alarm(0);
    first.l_type = F_UNLCK;
    fcntl(fd, F_SETLK, &first);
    int status = -1;
    waitpid(pid, &status, 0);
    CHECK(status == 0, "the other gets on");
    close(ready[0]), close(ready[1]), close(go[0]), close(go[1]), close(fd);
    unlink("file");
}

static void names(void) {
    char name[NAME_MAX + 2], path[PATH_MAX + 8];
    memset(name, 'n', sizeof(name));
    name[NAME_MAX] = '\0';
    make(name, "long");
    CHECK(holds(name, "long") && unlink(name) == 0, "a name of 255 bytes");
    name[NAME_MAX] = 'n', name[NAME_MAX + 1] = '\0';
    FAILS(open(name, O_CREAT | O_WRONLY, 0600), ENAMETOOLONG, "one of 256");
    make("file", "x");
    size_t length = PATH_MAX - 1;
    memset(path, '/', sizeof(path));
    for (size_t i = 0; i + 1 < length - 4; i += 2)
        path[i] = '.';
    memcpy(path + length - 4, "file", 5);
    CHECK(access(path, F_OK) == 0, "a path of 4095 bytes");
    memcpy(path + length - 4, "/file", 6);
    FAILS(access(path, F_OK), ENAMETOOLONG, "one of 4096");
    unlink("file");

    // Names are bytes: case, normal form and what is not UTF-8 all count.
    static const char *const all[] = {"case", "Case", "CASE", "caf\xc3\xa9", "cafe\xcc\x81", "\xff\xfe", "\xc3", "a\nb", "\\", "...", "stra\xc3\x9f" "e", "strasse"};
    enum { ALL = sizeof(all) / sizeof(all[0]) };
    int fine = 1, found = 0, kept = 0, has[ALL];
    // The root file system of an iPhone keeps its names in APFS, which takes
    // only UTF-8 and holds an accented letter for the same in either normal
    // form (docs/LIMITATIONS.md). Case counts there as well.
    struct utsname system;
    uname(&system);
    int apfs = strstr(system.release, "termios") != NULL && strcmp(place, "main") == 0;
    for (int i = 0; i < ALL; i++) {
        int fd = open(all[i], O_CREAT | O_EXCL | O_WRONLY, 0600);
        has[i] = fd >= 0;
        kept += has[i];
        if (fd < 0 && apfs && (errno == EILSEQ ? all[i][0] == '\xff' || all[i][0] == '\xc3' : errno == EEXIST && i == 4)) {
            printf("skip name %d: the host's file system does not keep it (%s)\n", i, strerror(errno));
            continue;
        }
        fine &= fd >= 0 && write(fd, all[i], strlen(all[i])) > 0;
        close(fd);
    }
    CHECK(fine, "names that differ in little");
    for (int i = 0; i < ALL; i++)
        fine &= !has[i] || holds(all[i], all[i]);
    CHECK(fine, "are different files");
    DIR *dir = opendir(".");
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        for (int i = 0; i < ALL; i++)
            found += strcmp(entry->d_name, all[i]) == 0;
    }
    closedir(dir);
    CHECK(found == kept, "and listed as they are");
    CHECK(rename("case", "cAse") == 0 && holds("cAse", "case") && access("case", F_OK) < 0 && holds("Case", "Case"), "renamed in case only");
    unlink("cAse");
    for (int i = 1; i < ALL; i++)
        fine &= !has[i] || unlink(all[i]) == 0;
    CHECK(fine, "each deleted");
}

static volatile sig_atomic_t signals, signal_fd;
static void on_break(int sig, siginfo_t *info, void *context) {
    (void) sig, (void) context;
    signals++;
    signal_fd = info->si_fd;
}

// How a child's open or truncate ends while this process holds a lease; the
// lease is given up when its signal comes, unless keep.
static int against(const char *name, int flags, int release) {
    int before = signals;
    pid_t pid = fork();
    if (pid == 0) {
        alarm(20);
        int fd = flags == -1 ? truncate(name, 0) : open(name, flags);
        _exit(fd < 0 ? errno : 0);
    }
    int status = 0;
    for (int i = 0; i < 400; i++) {
        if (signals != before && release != -1) {
            CHECK(fcntl(signal_fd, F_SETLEASE, release) == 0, "the lease is given up");
            release = -1;
        }
        if (waitpid(pid, &status, WNOHANG) == pid)
            return WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
        usleep(10000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    return -1;
}

// Giving a lease up also forgets the signal chosen for it.
static int lease(int fd, int type) {
    fcntl(fd, F_SETSIG, SIGRTMIN + 1);
    return fcntl(fd, F_SETLEASE, type);
}

static void leases(void) {
    int before = signals;
    make("file", "text");
    struct sigaction action = {.sa_sigaction = on_break, .sa_flags = SA_SIGINFO}, old;
    sigaction(SIGRTMIN + 1, &action, &old);
    int fd = open("file", O_RDONLY), writer;
    CHECK(fcntl(fd, F_GETLEASE) == F_UNLCK, "no lease");
    FAILS(fcntl(fd, F_SETLEASE, 9), EINVAL, "an unknown lease");
    FAILS(fcntl(fd, F_SETLEASE, F_UNLCK), EAGAIN, "none to give up");
    int folder = open(".", O_RDONLY);
    int code = fcntl(folder, F_SETLEASE, F_RDLCK) < 0 ? errno : 0;
    CHECK(code == EINVAL, "a lease on a directory");
    close(folder);
    writer = open("file", O_RDWR);
    FAILS(fcntl(writer, F_SETLEASE, F_RDLCK), EAGAIN, "a read lease of a file open for writing");
    FAILS(fcntl(fd, F_SETLEASE, F_WRLCK), EAGAIN, "a write lease of a file open twice");
    close(writer);
    CHECK(lease(fd, F_RDLCK) == 0 && fcntl(fd, F_GETLEASE) == F_RDLCK, "a read lease");
    CHECK(against("file", O_RDONLY, F_UNLCK) == 0 && signals == before, "leaves readers alone");
    FAILS(open("file", O_WRONLY | O_NONBLOCK), EWOULDBLOCK, "a writer that does not wait");
    CHECK(signals == before + 1 && signal_fd == fd, "tells the holder");
    CHECK(fcntl(fd, F_GETLEASE) == F_UNLCK, "which sees what it is asked for");
    CHECK(fcntl(fd, F_SETLEASE, F_UNLCK) == 0 && fcntl(fd, F_GETSIG) == 0, "and gives it up");
    CHECK((writer = open("file", O_WRONLY | O_NONBLOCK)) >= 0, "then writers come in");
    close(writer);
    before = signals;
    CHECK(lease(fd, F_WRLCK) == 0 && fcntl(fd, F_GETLEASE) == F_WRLCK, "a write lease");
    CHECK(against("file", O_RDONLY, F_RDLCK) == 0 && signals == before + 1, "made a read lease for a reader");
    CHECK(fcntl(fd, F_GETLEASE) == F_RDLCK, "which stays");
    CHECK(against("file", O_WRONLY, F_UNLCK) == 0 && signals == before + 2, "given up for a writer");
    CHECK(lease(fd, F_RDLCK) == 0 && against("file", -1, F_UNLCK) == 0 && signals == before + 3, "and for truncate");
    // The lease is the open file's: a copy has it, the last close ends it.
    int copy = dup(fd);
    CHECK(lease(fd, F_RDLCK) == 0 && fcntl(copy, F_GETLEASE) == F_RDLCK, "a copy has it too");
    close(fd);
    FAILS(open("file", O_WRONLY | O_NONBLOCK), EWOULDBLOCK, "one close does not end it");
    close(copy);
    CHECK((writer = open("file", O_WRONLY | O_NONBLOCK)) >= 0, "the last one does");
    close(writer);
    // A break ends on a signal.
    fd = open("file", O_RDONLY);
    CHECK(lease(fd, F_RDLCK) == 0, "a lease again");
    pid_t pid = fork();
    if (pid == 0) {
        struct sigaction ring = {.sa_sigaction = on_break, .sa_flags = SA_SIGINFO};
        sigaction(SIGALRM, &ring, NULL);
        ualarm(200000, 0);
        _exit(open("file", O_WRONLY) < 0 && errno == EINTR ? 0 : 1);
    }
    int status = -1;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    CHECK(status == 0, "a wait for a lease ends on a signal");
    fcntl(fd, F_SETLEASE, F_UNLCK);
    close(fd);
    if (geteuid() == 0) {
        fd = open("file", O_RDONLY);
        fchmod(fd, 0666);
        if ((pid = fork()) == 0)
            _exit(setgroups_none() == 0 && fcntl(fd, F_SETLEASE, F_RDLCK) < 0 && errno == EACCES ? 0 : 1);
        waitpid(pid, &status, 0);
        CHECK(status == 0, "a lease is for the owner");
        close(fd);
    }
    sigaction(SIGRTMIN + 1, &old, NULL);
    unlink("file");
}

static int events(int watch, char *names, size_t room) {
    _Alignas(struct inotify_event) char buf[4096];
    int count = 0;
    names[0] = '\0';
    ssize_t size = read(watch, buf, sizeof(buf));
    for (ssize_t at = 0; at < size; count++) {
        struct inotify_event *event = (void *) (buf + at);
        size_t used = strlen(names);
        snprintf(names + used, room - used, "%x:%s ", event->mask, event->len ? event->name : "");
        at += sizeof(*event) + event->len;
    }
    return count;
}

static void watching(void) {
    char names[512];
    mkdir("dir", 0755);
    make("dir/file", "x");
    int fd = open("dir/file", O_WRONLY), watch = inotify_init1(IN_NONBLOCK);
    if (watch < 0 && errno == EMFILE) { // the user has as many as allowed
        close(fd), unlink("dir/file"), rmdir("dir");
        return;
    }
    int wd = inotify_add_watch(watch, "dir", IN_MODIFY | IN_CLOSE_WRITE);
    unlink("dir/file");
    CHECK(write(fd, "y", 1) == 1 && events(watch, names, sizeof(names)) == 1 && strstr(names, "2:file") != NULL,
            "an unlinked file is still told of");
    inotify_rm_watch(watch, wd);
    events(watch, names, sizeof(names));
    inotify_add_watch(watch, "dir", IN_MODIFY | IN_EXCL_UNLINK);
    CHECK(write(fd, "y", 1) == 1 && events(watch, names, sizeof(names)) == 0, "but not with IN_EXCL_UNLINK");
    close(fd), close(watch);
    // One on the file itself stays until the last descriptor is closed.
    make("dir/file", "x");
    fd = open("dir/file", O_WRONLY), watch = inotify_init1(IN_NONBLOCK);
    if (watch >= 0) {
        inotify_add_watch(watch, "dir/file", IN_MODIFY);
        unlink("dir/file");
        CHECK(write(fd, "y", 1) == 1 && events(watch, names, sizeof(names)) == 1 && strstr(names, "2:") != NULL, "a watch on an unlinked file");
        close(fd);
        CHECK(events(watch, names, sizeof(names)) == 1 && strstr(names, "8000:") != NULL, "which ends with it");
        close(watch);
    } else {
        close(fd), unlink("dir/file");
    }
    rmdir("dir");
}

// Watches do not hold a file system: they end once nothing else uses it.
static void unmounting(void) {
    char names[512];
    if (geteuid() != 0 || strcmp(place, "main") != 0)
        return;
    mkdir("on", 0755), mkdir("too", 0755);
    static const struct { int flags, open, bound; const char *what; } all[] = {
        {0, 0, 0, "unmounted"}, {MNT_DETACH, 0, 0, "unmounted lazily"}, {MNT_DETACH, 1, 0, "with a file open"},
        {MNT_DETACH, 0, 1, "with a bind mount left"}, {0, 0, 1, "and not lazily"},
    };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        if (mount("tmpfs", "on", "tmpfs", 0, NULL) != 0)
            break;
        make("on/file", "x");
        int watch = inotify_init1(IN_NONBLOCK), fd = all[i].open ? open("on/file", O_WRONLY) : -1;
        if (watch < 0 && errno == EMFILE) { // the user has as many as allowed
            close(fd), umount2("on", MNT_DETACH);
            break;
        }
        inotify_add_watch(watch, "on", IN_MODIFY), inotify_add_watch(watch, "on/file", IN_MODIFY);
        if (all[i].bound)
            CHECK(mount("on", "too", NULL, MS_BIND, NULL) == 0, "a bind mount");
        CHECK(umount2("on", all[i].flags) == 0, all[i].what);
        if (all[i].open) {
            CHECK(events(watch, names, sizeof(names)) == 0, "the open file holds it");
            CHECK(write(fd, "y", 1) == 1 && events(watch, names, sizeof(names)) == 2, "and is watched");
            close(fd);
        }
        if (all[i].bound) {
            CHECK(events(watch, names, sizeof(names)) == 0, "the bind mount holds it");
            CHECK(umount("too") == 0, "the last one unmounted");
        }
        // IN_UNMOUNT and IN_IGNORED for each of the two.
        CHECK(events(watch, names, sizeof(names)) == 4 && strstr(names, "2000:") != NULL && strstr(names, "8000:") != NULL, all[i].what);
        FAILS(inotify_rm_watch(watch, 1), EINVAL, "the watch is over");
        close(watch);
    }
    rmdir("on"), rmdir("too");
}

struct handle {
    unsigned bytes;
    int type;
    unsigned char data[128];
};

static void handles(void) {
    struct handle handle = {0}, small = {0};
    int mount_id = 0, mount_id2 = 0;
    make("file", "text");
    symlink("file", "link");
    errno = 0;
    int r = syscall(SYS_name_to_handle_at, AT_FDCWD, "file", &small, &mount_id, 0);
    CHECK(r == -1 && errno == EOVERFLOW && small.bytes > 0 && small.bytes <= 128, "the size of a handle");
    handle.bytes = 129;
    FAILS(syscall(SYS_name_to_handle_at, AT_FDCWD, "file", &handle, &mount_id, 0), EINVAL, "a size too large");
    handle.bytes = 128;
    FAILS(syscall(SYS_name_to_handle_at, AT_FDCWD, "file", &handle, &mount_id, 0x40), EINVAL, "an unknown flag");
    FAILS(syscall(SYS_name_to_handle_at, AT_FDCWD, "", &handle, &mount_id, 0), ENOENT, "an empty name");
    CHECK(syscall(SYS_name_to_handle_at, AT_FDCWD, "file", &handle, &mount_id, 0) == 0 && handle.bytes == small.bytes, "a handle");
    int fd = open("file", O_RDONLY), folder = open(".", O_RDONLY);
    struct handle same = {.bytes = 128};
    CHECK(syscall(SYS_name_to_handle_at, fd, "", &same, &mount_id2, AT_EMPTY_PATH) == 0 && mount_id == mount_id2 &&
            same.bytes == handle.bytes && memcmp(same.data, handle.data, handle.bytes) == 0, "the same by descriptor");
    close(fd);
    if (geteuid() == 0) {
        char text[8] = "";
        rename("file", "moved");
        fd = syscall(SYS_open_by_handle_at, folder, &handle, O_RDONLY);
        CHECK(fd >= 0 && read(fd, text, 8) == 4 && strcmp(text, "text") == 0, "opened by its handle under a new name");
        close(fd);
        handle.bytes = 0;
        FAILS(syscall(SYS_open_by_handle_at, folder, &handle, O_RDONLY), EINVAL, "a handle of no bytes");
        handle.bytes = small.bytes;
        same.bytes = 128;
        syscall(SYS_name_to_handle_at, AT_FDCWD, "link", &same, &mount_id, 0);
        FAILS(syscall(SYS_open_by_handle_at, folder, &same, O_RDONLY), ELOOP, "the handle of a link");
        FAILS(syscall(SYS_open_by_handle_at, -5, &handle, O_RDONLY), EBADF, "no descriptor");
        pid_t pid = fork();
        if (pid == 0)
            _exit(setgroups_none() == 0 && syscall(SYS_open_by_handle_at, folder, &handle, O_RDONLY) < 0 && errno == EPERM ? 0 : 1);
        int status = -1;
        waitpid(pid, &status, 0);
        CHECK(status == 0, "handles are root's");
        unlink("moved");
        FAILS(syscall(SYS_open_by_handle_at, folder, &handle, O_RDONLY), ESTALE, "a file that is gone");
        make("file", "new");
        fd = syscall(SYS_open_by_handle_at, folder, &handle, O_RDONLY);
        CHECK(fd < 0 && errno == ESTALE, "and a new one is not it");
        close(fd);
    } else {
        FAILS(syscall(SYS_open_by_handle_at, folder, &handle, O_RDONLY), EPERM, "handles are root's");
    }
    close(folder);
    unlink("file"), unlink("link");
}

static void run_in(const char *base, const char *what) {
    char dir[PATH_MAX];
    place = what;
    snprintf(dir, sizeof(dir), "%s/edges2-XXXXXX", base);
    if (mkdtemp(dir) == NULL || chdir(dir) < 0) {
        CHECK(0, "a folder to work in");
        return;
    }
    int tmpfs = strcmp(what, "tmpfs") == 0;
    static const struct { const char *name; void (*run)(void); } parts[] = {
        {"opening", opening}, {"appending", appending}, {"renaming", renaming}, {"unlinked", unlinked},
        {"holes", holes}, {"reading directories", reading_directories}, {"one_way", one_way}, {"partly", partly}, {"special", special}, {"path_only", path_only}, {"again", again}, {"refused", refused}, {"strangers", strangers}, {"through", through}, {"grouped", grouped}, {"times", times}, {"reading", reading}, {"mounted", mounted}, {"modes", modes},
        {"locking", locking}, {"names", names}, {"leases", leases}, {"watching", watching}, {"unmounting", unmounting}, {"handles", handles},
    };
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
        if (getenv("EDGES_ONLY") == NULL || strcmp(getenv("EDGES_ONLY"), parts[i].name) == 0)
            parts[i].run();
    }
    nameless(tmpfs);
    CHECK(chdir("/") == 0 && rmdir(dir) == 0, "nothing is left");
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    umask(022);
    const char *base = getenv("EDGES_DIR");
    run_in(base != NULL ? base : "/tmp", "main");
    // tmpfs, mounted for this where that is allowed.
    char point[] = "/tmp/edges2-mount-XXXXXX";
    struct statfs fs;
    if (mkdtemp(point) == NULL)
        return 1;
    int table = open("/proc/self/mountinfo", O_RDONLY);
    struct pollfd watch = {.fd = table, .events = POLLPRI};
    place = "mounts";
    CHECK(poll(&watch, 1, 0) == 0, "nothing was mounted yet");
    int waits = epoll_create1(0), other = open("/proc/mounts", O_RDONLY);
    struct epoll_event event = {.events = EPOLLPRI};
    CHECK(epoll_ctl(waits, EPOLL_CTL_ADD, other, &event) == 0 && epoll_wait(waits, &event, 1, 0) == 0,
            "epoll takes the table");
    if (geteuid() == 0 && mount("tmpfs", point, "tmpfs", 0, NULL) == 0) {
        CHECK(poll(&watch, 1, 1000) == 1 && watch.revents == (POLLPRI | POLLERR), "a mount is told of");
        CHECK(poll(&watch, 1, 0) == 0, "once");
        CHECK(epoll_wait(waits, &event, 1, 1000) == 1 && event.events & EPOLLPRI, "epoll tells of it too");
        run_in(point, "tmpfs");
        poll(&watch, 1, 0);
        place = "mounts";
        CHECK(umount(point) == 0 && poll(&watch, 1, 1000) == 1, "and so is its end");
    } else if (statfs("/dev/shm", &fs) == 0 && fs.f_type == 0x01021994) {
        run_in("/dev/shm", "tmpfs");
    }
    close(table);
    close(other);
    close(waits);
    rmdir(point);
    if (failures == 0)
        printf("edges_files2: ok\n");
    return failures != 0;
}
