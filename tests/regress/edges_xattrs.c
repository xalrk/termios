// Extended attributes at the edges: names, sizes, flags, permissions, links,
// and what becomes of them with their file.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

static int failures;
static const char *where = "";
#define CHECK(ok, what) do { if (!(ok)) { printf("FAIL %s%s (errno %d)\n", where, what, errno); failures++; } } while (0)
#define FAILS(call, code, what) do { errno = 0; long r_ = (long) (call); \
    CHECK(r_ == -1 && errno == (code), what); } while (0)

static int in_guest;

static int same(const char *path, const char *name, const char *value) {
    char buf[64];
    ssize_t size = getxattr(path, name, buf, sizeof(buf));
    return size == (ssize_t) strlen(value) && memcmp(buf, value, size) == 0;
}
static int set(const char *path, const char *name, const char *value) {
    return setxattr(path, name, value, strlen(value), 0);
}
static int make(const char *path, int mode) {
    int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, mode);
    fchmod(fd, mode);
    return fd;
}
static int listed(const char *path, const char *name) {
    char list[4096];
    ssize_t size = listxattr(path, list, sizeof(list));
    for (char *at = list; at < list + size; at += strlen(at) + 1)
        if (strcmp(at, name) == 0)
            return 1;
    return 0;
}

static void names_and_sizes(void) {
    char buf[70000], name[300];
    int fd = make("f", 0644);
    FAILS(getxattr("f", "user.a", buf, 9), ENODATA, "get what is not there");
    CHECK(!listed("f", "user.a"), "list what is not there");
    FAILS(set("missing", "user.a", "1"), ENOENT, "set on no file");
    FAILS(setxattr("f", "user.a", "1", 1, XATTR_REPLACE), ENODATA, "replace what is not there");
    CHECK(setxattr("f", "user.a", "one", 3, XATTR_CREATE) == 0 && same("f", "user.a", "one"), "create");
    FAILS(setxattr("f", "user.a", "two", 3, XATTR_CREATE), EEXIST, "create twice");
    CHECK(setxattr("f", "user.a", "three", 5, XATTR_REPLACE) == 0 && same("f", "user.a", "three"), "replace");
    FAILS(setxattr("f", "user.a", "x", 1, 4), EINVAL, "an unknown flag");
    CHECK(getxattr("f", "user.a", NULL, 0) == 5, "the length alone");
    FAILS(getxattr("f", "user.a", buf, 4), ERANGE, "a small buffer");
    CHECK(setxattr("f", "user.empty", NULL, 0, 0) == 0 && getxattr("f", "user.empty", buf, 9) == 0, "an empty value");
    CHECK(listed("f", "user.a") && listed("f", "user.empty"), "both listed");
    FAILS(listxattr("f", buf, 3), ERANGE, "a small list");
    CHECK(fremovexattr(fd, "user.empty") == 0 && !listed("f", "user.empty"), "removed");
    FAILS(removexattr("f", "user.empty"), ENODATA, "removed twice");
    CHECK(fgetxattr(fd, "user.a", buf, 9) == 5 && fsetxattr(fd, "user.a", "fd", 2, 0) == 0 &&
            flistxattr(fd, buf, sizeof(buf)) >= 7 && same("f", "user.a", "fd"), "by a descriptor");

    FAILS(setxattr("f", "", "1", 1, 0), ERANGE, "an empty name");
    FAILS(getxattr("f", "user.", buf, 9), EINVAL, "a name of nothing but its kind");
    memset(name, 'n', sizeof(name));
    memcpy(name, "user.", 5);
    name[255] = '\0';
    CHECK(set("f", name, "long") == 0 && same("f", name, "long") && removexattr("f", name) == 0, "a name of 255 bytes");
    name[255] = 'n', name[256] = '\0';
    FAILS(set("f", name, "1"), ERANGE, "a name of 256 bytes");
    FAILS(set("f", "nokind", "1"), EOPNOTSUPP, "a name of no kind");
    FAILS(getxattr("f", "other.kind", buf, 9), EOPNOTSUPP, "a name of an unknown kind");
    FAILS(setxattr("f", "user.b", (void *) 8, 4, 0), EFAULT, "a value nowhere");
    FAILS(setxattr("f", (void *) 8, "1", 1, 0), EFAULT, "a name nowhere");
    FAILS(getxattr("f", "user.a", (void *) 8, 4), EFAULT, "a buffer nowhere");
    memset(buf, 'v', sizeof(buf));
    FAILS(setxattr("f", "user.big", buf, 65537, 0), E2BIG, "a value too large");
    CHECK(setxattr("f", "user.big", buf, 3000, 0) == 0 && getxattr("f", "user.big", buf + 3000, 3000) == 3000 &&
            memcmp(buf, buf + 3000, 3000) == 0, "3000 bytes");
    // Many Linux file systems have no room for this one.
    int err = setxattr("f", "user.big", buf, 65536, 0);
    CHECK(err == 0 ? getxattr("f", "user.big", buf, 70000) == 65536 : !in_guest && errno == ENOSPC, "64 KiB");
    removexattr("f", "user.big");

    close(fd);
    FAILS(fgetxattr(fd, "user.a", buf, 9), EBADF, "a closed descriptor");
    fd = open("f", O_PATH);
    FAILS(fgetxattr(fd, "user.a", buf, 9), EBADF, "a descriptor of a path");
    close(fd);
}

// Which files have user attributes, and links to them.
static void kinds_of_files(void) {
    char buf[64];
    close(make("f", 0644));
    set("f", "user.a", "f");
    CHECK(symlink("f", "link") == 0 && link("f", "hard") == 0 && mkfifo("fifo", 0644) == 0 && mkdir("dir", 0755) == 0,
            "files of each kind");
    CHECK(same("link", "user.a", "f"), "through a link");
    FAILS(lsetxattr("link", "user.a", "1", 1, 0), EPERM, "on a link itself");
    FAILS(lgetxattr("link", "user.a", buf, 9), ENODATA, "from a link itself");
    CHECK(llistxattr("link", buf, sizeof(buf)) >= 0, "the list of a link itself");
    FAILS(set("fifo", "user.a", "1"), EPERM, "on a FIFO");
    FAILS(getxattr("fifo", "user.a", buf, 9), ENODATA, "from a FIFO");
    int fd = open("fifo", O_RDWR);
    FAILS(fsetxattr(fd, "user.a", "1", 1, 0), EPERM, "on an open FIFO");
    FAILS(fgetxattr(fd, "nokind", buf, 9), EOPNOTSUPP, "no kind on an open FIFO");
    close(fd);
    CHECK(set("dir", "user.d", "dir") == 0 && same("dir", "user.d", "dir"), "on a directory");
    CHECK(same("hard", "user.a", "f") && set("hard", "user.a", "hard") == 0 && same("f", "user.a", "hard"),
            "one file, two names");
    CHECK(rename("f", "g") == 0 && same("g", "user.a", "hard"), "after a rename");

    // Without a name the file still has them, and the next file has not.
    fd = open("g", O_RDWR);
    unlink("g"), unlink("hard");
    CHECK(fgetxattr(fd, "user.a", buf, 9) == 4 && fsetxattr(fd, "user.b", "1", 1, 0) == 0 &&
            fgetxattr(fd, "user.b", buf, 9) == 1, "of a file without a name");
    close(fd);
    for (int i = 0; i < 8; i++) {
        snprintf(buf, sizeof(buf), "new%d", i);
        close(make(buf, 0644));
        CHECK(!listed(buf, "user.a") && !listed(buf, "user.b"), "a new file has none");
        unlink(buf);
    }
    // One replaced by a rename takes its attributes with it.
    close(make("x", 0644)), close(make("y", 0644));
    set("x", "user.a", "x"), set("y", "user.b", "y");
    CHECK(rename("x", "y") == 0 && same("y", "user.a", "x") && !listed("y", "user.b"), "a file renamed over another");
    unlink("y"), unlink("link"), unlink("fifo"), rmdir("dir");

    fd = open("/dev/null", O_RDWR);
    FAILS(fsetxattr(fd, "user.a", "1", 1, 0), EPERM, "on a device");
    close(fd);
    int pipes[2];
    if (pipe(pipes) == 0) {
        FAILS(fsetxattr(pipes[0], "user.a", "1", 1, 0), EPERM, "on a pipe");
        FAILS(fgetxattr(pipes[0], "user.a", buf, 9), ENODATA, "from a pipe");
        close(pipes[0]), close(pipes[1]);
    }
    FAILS(getxattr("/proc/self/status", "user.a", buf, 9), EOPNOTSUPP, "a file system without attributes");
}

// Tells of a change, to the change time and to inotify.
static void changes(void) {
    int fd = make("f", 0644);
    struct stat before, after;
    int watch = inotify_init1(IN_NONBLOCK);
    inotify_add_watch(watch, "f", IN_ATTRIB);
    char events[4096];
    for (int i = 0; i < 4; i++) {
        stat("f", &before);
        usleep(20000);
        CHECK((i == 0 ? set("f", "user.a", "1") : i == 1 ? fsetxattr(fd, "user.a", "2", 1, 0) :
                i == 2 ? removexattr("f", "user.a") : setxattr("f", "user.a", "3", 1, XATTR_REPLACE)) == (i == 3 ? -1 : 0),
                "the change itself");
        stat("f", &after);
        int moved = before.st_ctim.tv_sec != after.st_ctim.tv_sec || before.st_ctim.tv_nsec != after.st_ctim.tv_nsec;
        int told = read(watch, events, sizeof(events)) > 0;
        CHECK(moved == (i < 3), "the change time");
        CHECK(watch < 0 ? !in_guest : told == (i < 3), "IN_ATTRIB");
        CHECK(before.st_mtim.tv_sec == after.st_mtim.tv_sec && before.st_mtim.tv_nsec == after.st_mtim.tv_nsec,
                "the time of the contents stays");
    }
    // A write leaves attributes alone.
    set("f", "user.a", "kept");
    CHECK(write(fd, "x", 1) == 1 && ftruncate(fd, 0) == 0 && same("f", "user.a", "kept"), "after a write");
    close(watch), close(fd), unlink("f");
}

static void as_a_user(void) {
    char buf[64];
    FAILS(set("ro", "user.a", "1"), EACCES, "write to one it may only read");
    CHECK(same("ro", "user.r", "read"), "read from it");
    FAILS(getxattr("wo", "user.r", buf, 9), EACCES, "read from one it may only write");
    CHECK(set("wo", "user.w", "1") == 0, "write to it");
    FAILS(set("sticky", "user.a", "1"), EPERM, "a sticky directory of another's");
    FAILS(set("ro", "trusted.a", "1"), EPERM, "set trusted.*");
    FAILS(getxattr("ro", "trusted.t", buf, 9), ENODATA, "get trusted.*");
    FAILS(removexattr("ro", "trusted.t"), EPERM, "remove trusted.*");
    CHECK(!listed("ro", "trusted.t") && listed("ro", "user.r"), "trusted.* is not listed");
    FAILS(set("own", "security.other", "1"), EPERM, "set security.*");
    CHECK(set("own", "user.a", "mine") == 0 && same("own", "user.a", "mine"), "its own file");
    FAILS(getxattr("closed/f", "user.a", buf, 9), EACCES, "in a directory it may not enter");
}

static void permissions(void) {
    if (geteuid() != 0)
        return;
    umask(0);
    chmod(".", 0755);
    close(make("ro", 0644)), close(make("wo", 0622)), close(make("own", 0600));
    chown("own", 1000, 1000);
    mkdir("sticky", 01777), mkdir("closed", 0700), close(make("closed/f", 0666));
    CHECK(set("ro", "user.r", "read") == 0 && set("wo", "user.r", "read") == 0, "user.* as root");
    CHECK(set("ro", "trusted.t", "root's") == 0 && same("ro", "trusted.t", "root's") && listed("ro", "trusted.t"),
            "trusted.* as root");
    CHECK(set("sticky", "user.a", "root's") == 0, "a sticky directory as root");
    symlink("ro", "link");
    CHECK(lsetxattr("link", "trusted.l", "link", 4, 0) == 0 && !listed("ro", "trusted.l"), "trusted.* on a link");

    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        if (setgid(1000) != 0 || setuid(1000) != 0)
            _exit(99);
        failures = 0;
        as_a_user();
        fflush(stdout);
        _exit(failures);
    }
    int status = -1;
    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "as a user");

    // Capabilities on a file: refused, not kept without an effect.
    if (in_guest) {
        char cap[20] = {1, 0, 0, 2, 0, 4}, buf[64];
        FAILS(setxattr("own", "security.capability", cap, 20, 0), EOPNOTSUPP, "file capabilities");
        FAILS(getxattr("own", "security.capability", buf, 20), ENODATA, "none to read");
        FAILS(setxattr("own", "system.posix_acl_access", cap, 20, 0), EOPNOTSUPP, "access control lists");
        FAILS(getxattr("own", "system.posix_acl_access", buf, 20), EOPNOTSUPP, "none to read either");
        CHECK(set("own", "security.other", "s") == 0 && same("own", "security.other", "s"), "security.* as root");
    }
    unlink("link"), unlink("ro"), unlink("wo"), unlink("own"), unlink("closed/f"), rmdir("sticky"), rmdir("closed");
}

static void all(void) {
    names_and_sizes();
    unlink("f");
    kinds_of_files();
    changes();
    permissions();
}

// A tmpfs keeps them in memory: they count against its size, and give the
// room back.
static void in_memory(void) {
    if (geteuid() != 0 || mkdir("tmpfs", 0755) != 0)
        return;
    if (mount("tmpfs", "tmpfs", "tmpfs", 0, "size=400k") == 0) {
        if (chdir("tmpfs") == 0) {
            where = "on a tmpfs: ";
            all();
            char value[65536], name[32];
            memset(value, 'v', sizeof(value));
            for (int round = 0; round < 3 && in_guest; round++) {
                close(make("f", 0644));
                int kept = 0;
                for (int i = 0; i < 20; i++) {
                    snprintf(name, sizeof(name), "user.%d", i);
                    if (setxattr("f", name, value, sizeof(value), 0) == 0)
                        kept++;
                    else
                        CHECK(errno == ENOSPC, "a full file system");
                }
                CHECK(kept == 5 || kept == 6, "400 KiB of values");
                for (int i = 0; i < 3; i++)
                    CHECK(setxattr("f", "user.0", value, 100, 0) == 0, "a smaller value fits");
                unlink("f");
            }
            where = "";
            if (chdir("..") != 0)
                failures++;
        }
        CHECK(umount("tmpfs") == 0, "unmount the tmpfs");
    }
    rmdir("tmpfs");
}

int main(void) {
    struct utsname name;
    uname(&name);
    in_guest = strstr(name.release, "termios") != NULL;
    char dir[] = "/tmp/edges-xattrs-XXXXXX";
    if (mkdtemp(dir) == NULL || chdir(dir) != 0)
        return 1;
    int fd = make("probe", 0644);
    if (!in_guest && fsetxattr(fd, "user.a", "1", 1, 0) != 0 && errno == EOPNOTSUPP) {
        // An older Linux keeps no user attributes on a tmpfs.
        unlink("probe"), rmdir(dir);
        printf("edges_xattrs: ok\n");
        return 0;
    }
    close(fd), unlink("probe");
    all();
    in_memory();
    CHECK(chdir("/") == 0 && rmdir(dir) == 0, "nothing left behind");
    if (failures == 0)
        printf("edges_xattrs: ok\n");
    return failures != 0;
}
