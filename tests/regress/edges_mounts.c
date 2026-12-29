// Mounts and opening files at the edges: read-only mounts, remounts, binds
// and moves, programs that cannot be read, and programs open for writing.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

static int failures;
#define CHECK(ok, what) do { if (!(ok)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)
#define FAILS(call, code, what) do { errno = 0; long r_ = (long) (call); \
    CHECK(r_ == -1 && errno == (code), what); } while (0)
#define WORKS(call, what) do { errno = 0; long r_ = (long) (call); CHECK(r_ >= 0, what); } while (0)

#ifndef MS_NOSYMFOLLOW
#define MS_NOSYMFOLLOW 256
#endif
#define ST_RDONLY_ 1
#define ST_NOSUID_ 2
#define ST_NODEV_ 4
#define ST_NOEXEC_ 8
#define ST_NOATIME_ 0x400

static void put(const char *path, const char *text, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t) strlen(text) || fchmod(fd, mode) < 0)
        printf("setup: %s: errno %d\n", path, errno);
    close(fd);
}

static int holds(const char *path, const char *text) {
    char buf[64] = "";
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    return n == (ssize_t) strlen(text) && memcmp(buf, text, n) == 0;
}

static int opens(const char *path, int flags) {
    int fd = open(path, flags, 0644);
    if (fd >= 0)
        close(fd);
    return fd < 0 ? -1 : 0;
}

static long mount_flags(const char *path) {
    struct statfs st;
    return statfs(path, &st) < 0 ? -1 : (long) st.f_flags;
}

// Whether /proc/self/mountinfo has a line with both texts in it.
static int listed(const char *one, const char *two) {
    char line[4096];
    int found = 0;
    FILE *f = fopen("/proc/self/mountinfo", "r");
    while (f != NULL && fgets(line, sizeof(line), f) != NULL)
        found |= strstr(line, one) != NULL && strstr(line, two) != NULL;
    if (f != NULL)
        fclose(f);
    return found;
}

// Every call that would change the read-only mount in the working directory,
// which has the file f, the directory d, the link l, and the FIFO p.
static void nothing_changes(void) {
    struct timespec now[2] = {{.tv_nsec = UTIME_NOW}, {.tv_nsec = UTIME_NOW}};
    struct timespec omit[2] = {{.tv_nsec = UTIME_OMIT}, {.tv_nsec = UTIME_OMIT}};
    WORKS(opens("f", O_RDONLY), "ro: open for reading");
    FAILS(opens("f", O_WRONLY), EROFS, "ro: open for writing");
    FAILS(opens("f", O_RDWR), EROFS, "ro: open for both");
    FAILS(opens("f", O_RDONLY | O_TRUNC), EROFS, "ro: open with O_TRUNC");
    WORKS(opens("f", O_RDONLY | O_CREAT), "ro: O_CREAT of a file that is there");
    FAILS(opens("f", O_RDONLY | O_CREAT | O_EXCL), EEXIST, "ro: O_EXCL of a file that is there");
    FAILS(opens("n", O_RDONLY | O_CREAT), EROFS, "ro: O_CREAT of a new file");
    FAILS(opens("n", O_WRONLY), ENOENT, "ro: open a missing file for writing");
    FAILS(opens("d", O_WRONLY), EISDIR, "ro: open a directory for writing");
    FAILS(opens("d", O_RDONLY | O_CREAT), EISDIR, "ro: O_CREAT of a directory");
    CHECK(holds("f", "text"), "ro: the file is as it was");
    int fifo = open("p", O_RDWR | O_CREAT | O_TRUNC | O_NONBLOCK, 0600);
    CHECK(fifo >= 0 && write(fifo, "x", 1) == 1, "ro: a FIFO is written to");
    close(fifo);
    FAILS(truncate("f", 1), EROFS, "ro: truncate");
    FAILS(truncate("n", 1), ENOENT, "ro: truncate a missing file");
    FAILS(truncate("d", 1), EISDIR, "ro: truncate a directory");
    FAILS(truncate("p", 1), EINVAL, "ro: truncate a FIFO");
    FAILS(chmod("f", 0600), EROFS, "ro: chmod");
    FAILS(chmod("n", 0600), ENOENT, "ro: chmod a missing file");
    FAILS(chown("f", -1, getegid()), EROFS, "ro: chown");
    FAILS(lchown("l", -1, getegid()), EROFS, "ro: lchown");
    FAILS(utimensat(AT_FDCWD, "f", now, 0), EROFS, "ro: utimensat");
    WORKS(utimensat(AT_FDCWD, "f", omit, 0), "ro: utimensat that sets nothing");
    int fd = open("f", O_RDONLY);
    FAILS(fchmod(fd, 0600), EROFS, "ro: fchmod");
    FAILS(fchown(fd, -1, getegid()), EROFS, "ro: fchown");
    FAILS(futimens(fd, now), EROFS, "ro: futimens");
    FAILS(setxattr("f", "user.a", "1", 1, 0), EROFS, "ro: setxattr");
    FAILS(fsetxattr(fd, "user.a", "1", 1, 0), EROFS, "ro: fsetxattr");
    FAILS(removexattr("f", "user.a"), EROFS, "ro: removexattr");
    FAILS(fremovexattr(fd, "user.a"), EROFS, "ro: fremovexattr");
    close(fd);
    FAILS(link("f", "n"), EROFS, "ro: link");
    FAILS(link("f", "d"), EEXIST, "ro: link to a name that is there");
    FAILS(link("n", "m"), ENOENT, "ro: link of a missing file");
    FAILS(symlink("f", "n"), EROFS, "ro: symlink");
    FAILS(symlink("f", "l"), EEXIST, "ro: symlink to a name that is there");
    FAILS(mkdir("n", 0755), EROFS, "ro: mkdir");
    FAILS(mkdir("d", 0755), EEXIST, "ro: mkdir of a directory that is there");
    FAILS(mkdir("n/m", 0755), ENOENT, "ro: mkdir in a missing directory");
    FAILS(mknod("n", S_IFIFO | 0600, 0), EROFS, "ro: mknod");
    FAILS(mknod("p", S_IFIFO | 0600, 0), EEXIST, "ro: mknod of a name that is there");
    FAILS(unlink("f"), EROFS, "ro: unlink");
    FAILS(unlink("n"), EROFS, "ro: unlink a missing file");
    FAILS(rmdir("d"), EROFS, "ro: rmdir");
    FAILS(rmdir("d/."), EINVAL, "ro: rmdir of .");
    FAILS(rename("f", "n"), EROFS, "ro: rename");
    FAILS(rename("n", "m"), EROFS, "ro: rename a missing file");
    FAILS(rename("f", "../elsewhere"), EXDEV, "ro: rename to another mount");
    FAILS(access("f", W_OK), EROFS, "ro: access of a file");
    FAILS(access("d", W_OK), EROFS, "ro: access of a directory");
    WORKS(access("f", R_OK), "ro: access for reading");
    WORKS(access("p", W_OK), "ro: access of a FIFO");
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un name = {.sun_family = AF_UNIX, .sun_path = "n"};
    FAILS(bind(s, (struct sockaddr *) &name, sizeof(name)), EROFS, "ro: bind of a Unix socket");
    close(s);
}

static void read_only(const char *base) {
    WORKS(chdir(base), "chdir to the test's directory");
    mkdir("m", 0755);
    WORKS(mount(NULL, "m", "tmpfs", 0, NULL), "mount a tmpfs without a source");
    put("m/f", "text", 0644);
    mkdir("m/d", 0755);
    symlink("f", "m/l");
    mkfifo("m/p", 0600);

    // A file open for writing keeps the file system from becoming read-only.
    int fd = open("m/f", O_RDWR);
    FAILS(mount(NULL, "m", NULL, MS_REMOUNT | MS_RDONLY, NULL), EBUSY, "remount ro with a file open for writing");
    CHECK(!(mount_flags("m") & ST_RDONLY_), "a remount that failed changed nothing");
    void *map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    FAILS(mount(NULL, "m", NULL, MS_REMOUNT | MS_RDONLY, NULL), EBUSY, "remount ro with a file mapped for writing");
    munmap(map, 4096);
    WORKS(mount(NULL, "m", NULL, MS_REMOUNT | MS_RDONLY, NULL), "remount ro");
    CHECK(mount_flags("m") & ST_RDONLY_, "statfs tells of a read-only mount");
    CHECK(listed("/m ro", " - tmpfs"), "mountinfo tells of a read-only mount");
    WORKS(chdir("m"), "chdir to the mount");
    nothing_changes();
    WORKS(chdir(".."), "chdir back");
    WORKS(mount(NULL, "m", NULL, MS_REMOUNT, NULL), "remount rw");
    WORKS(opens("m/n", O_WRONLY | O_CREAT), "a new file after the remount");
    WORKS(unlink("m/n"), "unlink after the remount");

    // The same for a mount of it that alone is read-only.
    mkdir("b", 0755);
    WORKS(mount("m", "b", NULL, MS_BIND, NULL), "bind");
    WORKS(mount(NULL, "b", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL), "remount the bind mount ro");
    CHECK((mount_flags("b") & ST_RDONLY_) && !(mount_flags("m") & ST_RDONLY_), "statfs of the two mounts");
    WORKS(chdir("b"), "chdir to the bind mount");
    nothing_changes();
    WORKS(chdir(".."), "chdir back from it");
    WORKS(opens("m/n", O_WRONLY | O_CREAT), "a new file through the other mount");
    CHECK(access("b/n", F_OK) == 0, "which the read-only one shows");
    FAILS(rename("m/n", "b/n"), EXDEV, "rename between two mounts of one file system");
    FAILS(link("m/n", "b/o"), EROFS, "link into the read-only one");
    WORKS(mount(NULL, "b", NULL, MS_REMOUNT | MS_BIND, NULL), "remount the bind mount rw");
    FAILS(link("m/n", "b/o"), EXDEV, "link between two mounts of one file system");
    fd = open("b/n", O_WRONLY);
    FAILS(mount(NULL, "b", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL), EBUSY, "remount ro a bind mount written to");
    FAILS(mount(NULL, "m", NULL, MS_REMOUNT | MS_RDONLY, NULL), EBUSY, "remount ro a file system written to elsewhere");
    WORKS(mount(NULL, "m", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL), "remount ro only the other mount");
    WORKS(mount(NULL, "m", NULL, MS_REMOUNT | MS_BIND, NULL), "and rw again");
    close(fd);
    WORKS(umount("b"), "umount the bind mount");
    CHECK(access("b/n", F_OK) < 0, "nothing is left of it");
}

static void binds_and_moves(void) {
    // A part of a file system, a single file, and what is mounted below.
    mkdir("m/d/e", 0755);
    put("m/d/e/g", "deep", 0644);
    WORKS(mount("m/d", "b", NULL, MS_BIND, NULL), "bind a directory below the mount");
    CHECK(holds("b/e/g", "deep"), "the bind mount shows it");
    char buf[4096], here[4096];
    getcwd(here, sizeof(here));
    int fd = open("b/e/g", O_RDONLY);
    char fd_name[64], want[4200];
    snprintf(fd_name, sizeof(fd_name), "/proc/self/fd/%d", fd);
    ssize_t n = readlink(fd_name, buf, sizeof(buf) - 1);
    buf[n > 0 ? n : 0] = '\0';
    snprintf(want, sizeof(want), "%s/b/e/g", here);
    CHECK(strcmp(buf, want) == 0, "a file opened through it has its path there");
    FAILS(umount("b"), EBUSY, "umount with a file open");
    close(fd);
    WORKS(chdir("b/e"), "chdir through it");
    getcwd(buf, sizeof(buf));
    snprintf(want, sizeof(want), "%s/b/e", here);
    CHECK(strcmp(buf, want) == 0, "getcwd in it");
    CHECK(access("../../m", F_OK) == 0, ".. leads out where it is mounted");
    WORKS(chdir(here), "chdir back");
    CHECK(listed(" /d ", "/b "), "mountinfo names the part it shows");
    WORKS(rename("m/d/e", "m/d/x"), "rename below what is shown");
    CHECK(holds("b/x/g", "deep"), "the bind mount follows");
    WORKS(umount("b"), "umount");
    FAILS(umount("b"), EINVAL, "umount what is not mounted");

    put("target", "under", 0644);
    WORKS(mount("m/f", "target", NULL, MS_BIND, NULL), "bind a file");
    CHECK(holds("target", "text"), "the file shows the other");
    FAILS(unlink("target"), EBUSY, "unlink a mount point");
    put("other", "", 0644);
    FAILS(rename("other", "target"), EBUSY, "rename over a mount point");
    FAILS(rename("target", "other"), EBUSY, "rename a mount point");
    FAILS(rename("m/f", "target"), EXDEV, "rename over a mount point on another mount");
    WORKS(umount("target"), "umount the file");
    CHECK(holds("target", "under"), "the file is back");
    FAILS(mount("m/f", "b", NULL, MS_BIND, NULL), ENOTDIR, "bind a file on a directory");
    FAILS(mount("m", "target", NULL, MS_BIND, NULL), ENOTDIR, "bind a directory on a file");
    FAILS(mount("missing", "b", NULL, MS_BIND, NULL), ENOENT, "bind what is missing");

    WORKS(mount(NULL, "m/d", "tmpfs", 0, NULL), "mount below");
    put("m/d/inner", "inner", 0644);
    WORKS(mount("m", "b", NULL, MS_BIND, NULL), "bind without MS_REC");
    CHECK(access("b/d/inner", F_OK) < 0 && access("b/d/x", F_OK) == 0, "it shows what is under the mount below");
    WORKS(umount("b"), "umount it");
    WORKS(mount("m", "b", NULL, MS_BIND | MS_REC, NULL), "bind with MS_REC");
    CHECK(holds("b/d/inner", "inner"), "it shows the mount below too");
    FAILS(umount("b"), EBUSY, "umount with a mount below");

    mkdir("c", 0755);
    WORKS(mount("b", "c", NULL, MS_MOVE, NULL), "move");
    CHECK(holds("c/d/inner", "inner") && access("b/d", F_OK) < 0, "the mount and the one below it moved");
    FAILS(mount("c", "c/d", NULL, MS_MOVE, NULL), ELOOP, "move a mount below itself");
    FAILS(mount("c/d/inner", "target", NULL, MS_MOVE, NULL), EINVAL, "move what is no mount point");
    FAILS(mount(NULL, "b", NULL, MS_REMOUNT | MS_RDONLY, NULL), EINVAL, "remount what is no mount point");
    WORKS(umount2("c", MNT_DETACH), "umount all of it lazily");
    CHECK(access("c/d", F_OK) < 0 && holds("m/d/inner", "inner"), "the first mounts are still there");
    WORKS(umount("m/d"), "umount below");

    // A newer mount hides an older one below its mount point.
    WORKS(mount(NULL, "m/d", "tmpfs", 0, NULL), "mount below again");
    WORKS(mount(NULL, "m", "tmpfs", 0, NULL), "mount over both");
    CHECK(access("m/d", F_OK) < 0, "the mount below is hidden");
    WORKS(umount("m"), "umount the one on top");
    WORKS(umount("m/d"), "umount the one that was hidden");
}

static void flags(void) {
    WORKS(mount(NULL, "m", NULL, MS_REMOUNT | MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_NOATIME, NULL), "remount with flags");
    long all = ST_NOSUID_ | ST_NODEV_ | ST_NOEXEC_ | ST_NOATIME_;
    CHECK((mount_flags("m") & all) == all, "statfs tells of the flags");
    CHECK(listed("/m rw,nosuid,nodev,noexec,noatime", ""), "mountinfo tells of the flags");
    put("m/run", "#!/bin/sh\nexit 0\n", 0755);
    FAILS(access("m/run", X_OK), EACCES, "access of a program on a noexec mount");
    WORKS(mount("m", "b", NULL, MS_BIND, NULL), "bind a mount with flags");
    CHECK((mount_flags("b") & all) == all, "the bind mount has them too");
    WORKS(umount("b"), "umount it");
    WORKS(mount(NULL, "m", NULL, MS_REMOUNT, NULL), "remount without");
    CHECK((mount_flags("m") & (all & ~ST_NOATIME_)) == 0, "the flags are gone");
    WORKS(access("m/run", X_OK), "the program may run");
    FAILS(mount(NULL, "m", NULL, MS_SHARED | MS_PRIVATE, NULL), EINVAL, "two kinds of propagation");
    WORKS(mount(NULL, "m", NULL, MS_PRIVATE, NULL), "make a mount private");
    if (mount(NULL, "m", NULL, MS_REMOUNT | MS_NOSYMFOLLOW, NULL) == 0) { // Linux 5.10
        FAILS(opens("m/l", O_RDONLY), ELOOP, "follow a link on a nosymfollow mount");
        CHECK(readlink("m/l", (char [8]) {0}, 8) == 1, "read a link on it");
        WORKS(mount(NULL, "m", NULL, MS_REMOUNT, NULL), "remount without nosymfollow");
    }
    WORKS(mount(NULL, "m", NULL, MS_REMOUNT, "size=1m"), "remount a tmpfs with a size");
    struct statfs st;
    CHECK(statfs("m", &st) == 0 && (uint64_t) st.f_blocks * st.f_bsize == 1 << 20, "the size is the new one");
}

static int copy_self(const char *path, mode_t mode) {
    char buf[65536];
    int in = open("/proc/self/exe", O_RDONLY), out = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0700);
    ssize_t n;
    while ((n = read(in, buf, sizeof(buf))) > 0)
        if (write(out, buf, n) != n)
            return -1;
    close(in);
    return fchmod(out, mode) < 0 ? -1 : close(out);
}

// Starts path (or, without one, the file fd names) with one argument, and
// waits for it: its exit status, or the errno of the execve.
static int run(const char *path, int fd, char *arg) {
    int report[2], error = 0, status = 0;
    if (pipe2(report, O_CLOEXEC) < 0)
        return -1;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        char *argv[] = {"edges", arg, NULL}, *envp[] = {NULL};
        if (path != NULL)
            execve(path, argv, envp);
        else
            syscall(SYS_execveat, fd, "", argv, envp, AT_EMPTY_PATH);
        error = errno;
        write(report[1], &error, sizeof(error));
        _exit(1);
    }
    close(report[1]);
    if (read(report[0], &error, sizeof(error)) != sizeof(error))
        error = 0;
    close(report[0]);
    waitpid(pid, &status, 0);
    return error != 0 ? error : WIFEXITED(status) ? -WEXITSTATUS(status) : -1000;
}

// The program without read permission, as an ordinary user, whose file it is
// (the owner's bits count for the owner).
static void unreadable(void) {
    WORKS(copy_self("x", 0111), "make the program");
    FAILS(opens("x", O_RDONLY), EACCES, "read a program of mode 0111");
    CHECK(run("x", -1, "exit") == -7, "run it");
    put("s", "#!./x exit\n", 0755);
    CHECK(run("s", -1, "unused") == -7, "run a script with it as the interpreter");
    int fd = open("x", O_PATH);
    FAILS(read(fd, (char [4]) {0}, 4), EBADF, "read a descriptor that only names it");
    CHECK(run(NULL, fd, "exit") == -7, "run it by a descriptor that only names it");
    char name[64];
    snprintf(name, sizeof(name), "/proc/self/fd/%d", fd);
    FAILS(opens(name, O_RDONLY), EACCES, "read it by that descriptor's name");
    close(fd);
    put("t", "text", 0111);
    CHECK(run("t", -1, "exit") == ENOEXEC, "a text of mode 0111 is no program");
    CHECK(run("dir", -1, "exit") == EACCES, "a directory is no program");
    mkfifo("fifo", 0777);
    CHECK(run("fifo", -1, "exit") == EACCES, "a FIFO is no program");

    // A process running it is closed to its user.
    int out[2], in[2];
    if (pipe(out) < 0 || pipe(in) < 0)
        return;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        close(in[0]), close(in[1]), close(out[0]), close(out[1]);
        execl("x", "edges", "wait", (char *) NULL);
        _exit(1);
    }
    char c;
    CHECK(read(out[0], &c, 1) == 1 && c == 'n', "it is not dumpable");
    snprintf(name, sizeof(name), "/proc/%d/mem", pid);
    FAILS(opens(name, O_RDONLY), EACCES, "open its memory");
    snprintf(name, sizeof(name), "/proc/%d/maps", pid);
    int maps = open(name, O_RDONLY); // Linux checks here or at the read
    CHECK(maps < 0 || read(maps, &c, 1) <= 0, "read its maps");
    close(maps);
    snprintf(name, sizeof(name), "/proc/%d/exe", pid);
    CHECK(opens(name, O_RDONLY) < 0, "read the program by its process");
    FAILS(ptrace(PTRACE_ATTACH, pid, NULL, NULL), EPERM, "trace it");
    int process = syscall(SYS_pidfd_open, pid, 0);
    FAILS(syscall(SYS_pidfd_getfd, process, 0, 0), EPERM, "take a descriptor of it");
    close(process);
    close(in[1]);
    waitpid(pid, NULL, 0);
    close(in[0]), close(out[0]), close(out[1]);

    // Nor does a tracer it had before see its memory: not started here, on
    // Linux started and closed to it.
    pid = fork();
    if (pid == 0) {
        ptrace(PTRACE_TRACEME, 0, NULL, NULL);
        execl("x", "edges", "exit", (char *) NULL);
        _exit(1);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (WIFSTOPPED(status)) {
        snprintf(name, sizeof(name), "/proc/%d/mem", pid);
        CHECK(opens(name, O_RDONLY) < 0, "a tracer opens its memory");
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
    }
}

static void open_for_writing(void) {
    WORKS(copy_self("w", 0755), "make a program to write to");
    CHECK(run("w", -1, "exit") == -7, "run it once closed");
    int fd = open("w", O_WRONLY);
    CHECK(run("w", -1, "exit") == ETXTBSY, "run it while open for writing");
    put("i", "#!./w exit\n", 0755);
    CHECK(run("i", -1, "unused") == ETXTBSY, "run a script with it as the interpreter");
    // Replaced by rename, as package managers do, the name is another file.
    WORKS(copy_self("new", 0755), "make another");
    WORKS(rename("new", "w"), "which takes its name");
    CHECK(run("w", -1, "exit") == -7, "run that one");
    close(fd);
    fd = open("w", O_RDWR);
    void *map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    CHECK(run("w", -1, "exit") == ETXTBSY, "run it while mapped for writing");
    munmap(map, 4096);
    CHECK(run("w", -1, "exit") == -7, "run it once unmapped");
    for (int i = 0; i < 50; i++) {
        // A writer that ended is gone when its parent knows.
        pid_t pid = fork();
        if (pid == 0) {
            int own = open("w", O_RDWR);
            char *map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, own, 0);
            _exit(map == MAP_FAILED);
        }
        waitpid(pid, NULL, 0);
        if (run("w", -1, "exit") != -7) {
            CHECK(0, "run it after its writer ended");
            break;
        }
    }
    // While it runs it is not written to, but may be replaced.
    int in[2], out[2];
    if (pipe(in) < 0 || pipe(out) < 0)
        return;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        close(in[0]), close(in[1]), close(out[0]), close(out[1]);
        execl("w", "edges", "wait", (char *) NULL);
        _exit(1);
    }
    char c;
    CHECK(read(out[0], &c, 1) == 1, "it runs");
    FAILS(opens("w", O_WRONLY), ETXTBSY, "open a running program for writing");
    FAILS(opens("w", O_RDONLY | O_TRUNC), ETXTBSY, "truncate a running program at open");
    FAILS(truncate("w", 0), ETXTBSY, "truncate a running program");
    copy_self("new", 0755);
    WORKS(rename("new", "w"), "replace a running program");
    WORKS(opens("w", O_WRONLY), "write to the one in its place");
    close(in[1]);
    waitpid(pid, NULL, 0);
    close(in[0]), close(out[0]), close(out[1]);
    int memory = syscall(SYS_memfd_create, "program", 0);
    char buf[65536];
    int self = open("/proc/self/exe", O_RDONLY);
    ssize_t n;
    while ((n = read(self, buf, sizeof(buf))) > 0)
        write(memory, buf, n);
    close(self);
    CHECK(run(NULL, memory, "exit") == -7, "run a memfd still open for writing");
    close(memory);
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "exit") == 0)
        return 7;
    if (argc > 1 && strcmp(argv[1], "wait") == 0) {
        char c = prctl(PR_GET_DUMPABLE) == 1 ? 'd' : 'n';
        write(1, &c, 1);
        read(0, &c, 1);
        return 0;
    }
    alarm(100);
    signal(SIGPIPE, SIG_IGN);
    umask(022);
    char base[] = "/tmp/edges-mounts-XXXXXX";
    if (mkdtemp(base) == NULL || chmod(base, 0755) < 0 || chdir(base) < 0) {
        perror(base);
        return 1;
    }
    // An ordinary user, for what root may always do.
    int root = geteuid() == 0, status = 0;
    mkdir("u", 0755);
    if (root)
        chown("u", 1000, 1000);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        if ((root && (setgid(1000) < 0 || setuid(1000) < 0)) || chdir("u") < 0 || mkdir("dir", 0755) < 0) {
            CHECK(0, "become an ordinary user in a directory of its own");
        } else {
            unreadable();
            open_for_writing();
        }
        fflush(stdout);
        _exit(failures);
    }
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status), "the user's part ends");
    failures += WIFEXITED(status) ? WEXITSTATUS(status) : 0;

    if (root) {
        // In a mount namespace of its own where there are such.
        unshare(CLONE_NEWNS);
        WORKS(mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL), "make all mounts private");
        read_only(base);
        binds_and_moves();
        flags();
        WORKS(umount("m"), "umount the tmpfs");
    } else {
        puts("not root: the mounts are not checked");
    }
    char remove[64];
    snprintf(remove, sizeof(remove), "rm -rf %s", base);
    chdir("/");
    system(remove);
    if (failures == 0)
        puts("edges_mounts: ok");
    return failures != 0;
}
