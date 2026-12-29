// The call patterns of programs people use: git and SQLite with their locks,
// package managers, shells and make, editors that watch files, terminal
// multiplexers, agents behind Unix sockets, event loops, and resolvers.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/sendfile.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(ok, what) do { if (!(ok)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)
#define FAILS(call, code, what) do { errno = 0; long r_ = (long) (call); \
    CHECK(r_ == -1 && errno == (code), what); } while (0)
#define WORKS(call, what) CHECK((call) == 0, what)

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 1
#define RENAME_EXCHANGE 2
#endif
#ifndef SYS_close_range
#define SYS_close_range 436
#endif
#ifndef SYS_faccessat2
#define SYS_faccessat2 439
#endif
#ifndef SYS_renameat2
#define SYS_renameat2 276
#endif
#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef RWF_NOWAIT
#define RWF_NOWAIT 8
#endif
#ifndef TIOCGPTPEER
#define TIOCGPTPEER 0x5441
#endif
#ifndef P_PIDFD
#define P_PIDFD 3
#endif
#ifndef IUTF8
#define IUTF8 040000
#endif

static void nap(int ms) {
    struct timespec t = {ms / 1000, ms % 1000 * 1000000L};
    nanosleep(&t, NULL);
}

static long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static int ready(int fd, int events, int ms) {
    struct pollfd p = {.fd = fd, .events = events};
    return poll(&p, 1, ms) < 0 ? -1 : p.revents;
}

static void put(const char *path, const char *text) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t) strlen(text))
        CHECK(0, path);
    close(fd);
}

static int holds(const char *path, const char *text) {
    char got[256];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : read(fd, got, sizeof(got));
    close(fd);
    return n == (ssize_t) strlen(text) && memcmp(got, text, n) == 0;
}

static int leads_to(const char *path, const char *name) {
    char got[256];
    ssize_t n = readlink(path, got, sizeof(got));
    return n == (ssize_t) strlen(name) && memcmp(got, name, n) == 0;
}

static int status_of(pid_t pid) {
    int status = -1;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
        ;
    return status;
}

static volatile sig_atomic_t seen[65];
static void on_signal(int sig) { seen[sig]++; }
static void catch(int sig, int flags) {
    struct sigaction action = {.sa_handler = on_signal, .sa_flags = flags};
    sigaction(sig, &action, NULL);
}

// git: lock files, loose objects, probes of a new repository.
static void git(void) {
    struct stat a, b;
    int fd = open("index.lock", O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    CHECK(fd >= 0, "take index.lock");
    FAILS(open("index.lock", O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0666), EEXIST, "take it twice");
    CHECK(write(fd, "index 1", 7) == 7 && fsync(fd) == 0 && fstat(fd, &a) == 0, "write it");
    CHECK(close(fd) == 0 && rename("index.lock", "index") == 0 && stat("index", &b) == 0 &&
            a.st_ino == b.st_ino && a.st_dev == b.st_dev && b.st_size == 7, "commit it by a rename");
    // An old mapping keeps the old file after another one takes its name.
    fd = open("index", O_RDONLY);
    char *map = mmap(NULL, 7, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    close(fd);
    put("index.lock", "index 2 longer");
    CHECK(rename("index.lock", "index") == 0 && map != MAP_FAILED && memcmp(map, "index 1", 7) == 0 &&
            holds("index", "index 2 longer"), "a mapped index that is replaced");
    munmap(map, 7);

    // A loose object: written under another name, made read-only, linked.
    FAILS(open("objects/ab/tmp_obj_x", O_RDWR | O_CREAT | O_EXCL, 0600), ENOENT, "no folder yet");
    WORKS(mkdir("objects", 0777) | mkdir("objects/ab", 0777), "make it");
    FAILS(mkdir("objects/ab", 0777), EEXIST, "make it again");
    char name[] = "objects/ab/tmp_obj_XXXXXX";
    fd = mkstemp(name);
    CHECK(write(fd, "blob", 4) == 4 && fchmod(fd, 0444) == 0 && fsync(fd) == 0 && close(fd) == 0, "write an object");
    CHECK(link(name, "objects/ab/cd") == 0 && stat(name, &a) == 0 && a.st_nlink == 2, "link it");
    FAILS(link(name, "objects/ab/cd"), EEXIST, "link it over itself");
    CHECK(unlink(name) == 0 && stat("objects/ab/cd", &a) == 0 && a.st_nlink == 1 && (a.st_mode & 0777) == 0444,
            "drop the first name");
    put("objects/ab/new", "blob");
    WORKS(rename("objects/ab/new", "objects/ab/cd"), "rename over a read-only object");
    FAILS(rmdir("objects/ab"), ENOTEMPTY, "remove a full folder");
    FAILS(unlink("objects/ab"), EISDIR, "unlink a folder");
    FAILS(open("objects", O_WRONLY), EISDIR, "write a folder");
    FAILS(open("objects", O_RDWR | O_CREAT, 0666), EISDIR, "create over a folder");

    // git init asks whether the file system keeps modes, links, and names.
    put("config", "x");
    CHECK(lstat("config", &a) == 0 && chmod("config", a.st_mode ^ S_IXUSR) == 0 && lstat("config", &b) == 0 &&
            a.st_mode != b.st_mode, "an executable bit that stays");
    CHECK(symlink("testing", "tXXXXXX") == 0 && lstat("tXXXXXX", &a) == 0 && S_ISLNK(a.st_mode) && a.st_size == 7,
            "a symbolic link");
    FAILS(access("CoNfIg", F_OK), ENOENT, "names with and without capitals differ");
    put("\xc3\xa4", "");
    FAILS(access("a\xcc\x88", F_OK), ENOENT, "composed and decomposed names differ");

    // Reflogs and gc.log are appended to by several processes at once.
    pid_t writers[4];
    for (int i = 0; i < 4; i++)
        if ((writers[i] = fork()) == 0) {
            int log = open("log", O_WRONLY | O_CREAT | O_APPEND, 0666);
            for (int n = 0; n < 50; n++)
                if (write(log, "0123456789abcde\n", 16) != 16)
                    _exit(1);
            _exit(0);
        }
    int fine = 1;
    for (int i = 0; i < 4; i++)
        fine &= status_of(writers[i]) == 0;
    FILE *log = fopen("log", "r");
    char line[64];
    int lines = 0;
    while (log != NULL && fgets(line, sizeof(line), log) != NULL)
        lines += strcmp(line, "0123456789abcde\n") == 0;
    if (log != NULL)
        fclose(log);
    CHECK(fine && lines == 200, "appends of several processes");

    // rm -rf reads a folder while it empties it.
    WORKS(mkdir("many", 0777), "a folder of many files");
    for (int i = 0; i < 400; i++) {
        snprintf(line, sizeof(line), "many/file-with-a-longer-name-%d", i);
        close(open(line, O_WRONLY | O_CREAT, 0666));
    }
    DIR *dir = opendir("many");
    struct dirent *entry;
    int removed = 0;
    while (dir != NULL && (entry = readdir(dir)) != NULL)
        if (entry->d_name[0] != '.') {
            CHECK(entry->d_type == DT_REG || entry->d_type == DT_UNKNOWN, "the kind of an entry");
            removed += unlinkat(dirfd(dir), entry->d_name, 0) == 0;
        }
    closedir(dir);
    CHECK(removed == 400 && rmdir("many") == 0, "a folder emptied while it is read");

    // The working folder of a process is removed under it.
    WORKS(mkdir("gone", 0777) | chdir("gone") | rmdir("../gone"), "remove the working folder");
    FAILS(open("file", O_WRONLY | O_CREAT, 0666), ENOENT, "a file in it");
    WORKS(chdir("/"), "and leave it");
}

static int record(int fd, int kind, off_t from, off_t length) {
    struct flock lock = {.l_type = kind, .l_whence = SEEK_SET, .l_start = from, .l_len = length};
    return fcntl(fd, F_SETLK, &lock);
}

// SQLite: its locks on bytes past the end of the file, its journal, and the
// shared memory of a write-ahead log.
static void sqlite(void) {
    enum { PENDING = 0x40000000, RESERVED = PENDING + 1, SHARED = PENDING + 2, SHARED_SIZE = 510 };
    int fd = open("db", O_RDWR | O_CREAT | O_CLOEXEC, 0644), to[2], from[2];
    WORKS(pipe(to) | pipe(from), "pipes");
    WORKS(record(fd, F_RDLCK, PENDING, 1) | record(fd, F_RDLCK, SHARED, SHARED_SIZE) |
            record(fd, F_UNLCK, PENDING, 1), "a shared lock");
    pid_t pid = fork();
    if (pid == 0) {
        char c;
        int mine = open("db", O_RDWR | O_CLOEXEC);
        WORKS(record(mine, F_RDLCK, SHARED, SHARED_SIZE), "a second reader");
        WORKS(record(mine, F_WRLCK, RESERVED, 1), "which will write");
        if (write(from[1], "r", 1) != 1 || read(to[0], &c, 1) != 1)
            _exit(9);
        FAILS(record(mine, F_WRLCK, SHARED, SHARED_SIZE), EAGAIN, "write while another reads");
        if (write(from[1], "w", 1) != 1 || read(to[0], &c, 1) != 1)
            _exit(9);
        WORKS(record(mine, F_WRLCK, SHARED, SHARED_SIZE), "write once it stopped");
        CHECK(pwrite(mine, "page", 4, 4096) == 4 && fdatasync(mine) == 0, "write a page");
        if (write(from[1], "x", 1) != 1 || read(to[0], &c, 1) != 1)
            _exit(9);
        // Any close of the file by the process drops all its locks.
        close(open("db", O_RDONLY));
        if (write(from[1], "c", 1) != 1 || read(to[0], &c, 1) != 1)
            _exit(9);
        _exit(failures != 0);
    }
    char c;
    CHECK(read(from[0], &c, 1) == 1, "the other process");
    FAILS(record(fd, F_WRLCK, RESERVED, 1), EAGAIN, "a second writer");
    struct flock test = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = RESERVED, .l_len = 1};
    CHECK(fcntl(fd, F_GETLK, &test) == 0 && test.l_type == F_WRLCK && test.l_pid == pid && test.l_start == RESERVED &&
            test.l_len == 1, "who writes");
    CHECK(write(to[1], "g", 1) == 1 && read(from[0], &c, 1) == 1, "its turn");
    WORKS(record(fd, F_UNLCK, 0, 0), "stop reading");
    CHECK(write(to[1], "g", 1) == 1 && read(from[0], &c, 1) == 1, "its turn");
    FAILS(record(fd, F_RDLCK, SHARED, SHARED_SIZE), EAGAIN, "read while it writes");
    CHECK(write(to[1], "g", 1) == 1 && read(from[0], &c, 1) == 1, "its turn");
    WORKS(record(fd, F_WRLCK, SHARED, SHARED_SIZE), "locks dropped by a close of the same file");
    CHECK(write(to[1], "g", 1) == 1 && WEXITSTATUS(status_of(pid)) == 0, "the writer");
    struct stat st;
    CHECK(fstat(fd, &st) == 0 && st.st_size == 4100, "the size it left");

    // The index of the log: grown a page at a time, mapped by both.
    int shm = open("db-shm", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644);
    CHECK(pwrite(shm, "", 1, 32767) == 1, "grow the index by its last byte");
    volatile int *index = mmap(NULL, 32768, PROT_READ | PROT_WRITE, MAP_SHARED, shm, 0);
    CHECK(index != MAP_FAILED && index[0] == 0, "map it");
    pid = fork();
    if (pid == 0) {
        int mine = open("db-shm", O_RDWR | O_CLOEXEC);
        volatile int *other = mmap(NULL, 32768, PROT_READ | PROT_WRITE, MAP_SHARED, mine, 0);
        other[1] = 7;
        __atomic_store_n(&other[0], 1, __ATOMIC_RELEASE);
        _exit(0);
    }
    status_of(pid);
    CHECK(__atomic_load_n(&index[0], __ATOMIC_ACQUIRE) == 1 && index[1] == 7, "seen through both maps");
    int whole = 0;
    CHECK(pread(shm, &whole, 4, 4) == 4 && whole == 7, "and by a read");

    int journal = open("db-journal", O_RDWR | O_CREAT | O_CLOEXEC, 0644), folder = open(".", O_RDONLY | O_CLOEXEC);
    WORKS(write(journal, "journal", 7) != 7 || fsync(journal) || unlink("db-journal") || fsync(folder), "a journal removed");
    CHECK(pread(journal, &c, 1, 0) == 1 && c == 'j' && fstat(journal, &st) == 0 && st.st_nlink == 0,
            "and still open");
    close(journal), close(folder), close(shm), close(fd);
}

static void rename2(const char *from, const char *to, int flags, int code, const char *what) {
    errno = 0;
    long done = syscall(SYS_renameat2, AT_FDCWD, from, AT_FDCWD, to, flags);
    CHECK(code == 0 ? done == 0 : done == -1 && errno == code, what);
}

// apk, dpkg, pip, and npm: trees moved into place, links, copies, owners.
static void packages(void) {
    struct stat st;
    WORKS(mkdir("new", 0755) | mkdir("new/lib", 0755) | mkdir("old", 0755) | mkdir("empty", 0755), "folders");
    put("new/lib/a", "a"), put("old/b", "b"), put("file", "file");
    FAILS(rename("new", "old"), ENOTEMPTY, "a folder over a full one");
    FAILS(rename("new", "file"), ENOTDIR, "a folder over a file");
    FAILS(rename("file", "old"), EISDIR, "a file over a folder");
    FAILS(rename("new", "new/lib/x"), EINVAL, "a folder into itself");
    FAILS(rename("missing", "x"), ENOENT, "a name that is not there");
    FAILS(rename("new", "empty/x/y"), ENOENT, "into a folder that is not there");
    WORKS(rename("new", "empty"), "a folder over an empty one");
    CHECK(holds("empty/lib/a", "a") && access("new", F_OK) == -1, "with all it has");
    WORKS(rename("old", "old~") | rename("empty", "old"), "an old tree set aside");
    rename2("old", "old~", RENAME_NOREPLACE, EEXIST, "a rename that must not replace");
    rename2("old", "old~", RENAME_EXCHANGE, 0, "two trees exchanged");
    CHECK(holds("old/b", "b") && holds("old~/lib/a", "a"), "each in the other's place");
    rename2("file", "old", RENAME_EXCHANGE, 0, "a file and a folder exchanged");
    CHECK(stat("file", &st) == 0 && S_ISDIR(st.st_mode) && holds("old", "file"), "each in the other's place");
    int kept = open("file/b", O_RDONLY);
    char c, text[64];
    WORKS(rename("file", "moved"), "a folder with an open file");
    CHECK(read(kept, &c, 1) == 1 && c == 'b', "which goes on");
    close(kept);

    // Links: replaced in one step, never followed when changed.
    WORKS(symlink("libx.so.1.0", "libx.so.1"), "a link to nothing");
    FAILS(symlink("libx.so.1.1", "libx.so.1"), EEXIST, "a link over a link");
    WORKS(symlink("libx.so.1.1", "libx.tmp") | rename("libx.tmp", "libx.so.1"), "a link replaced");
    CHECK(readlink("libx.so.1", text, 5) == 5 && memcmp(text, "libx.", 5) == 0, "a part of where it leads");
    CHECK(readlink("libx.so.1", text, sizeof(text)) == 11, "where it leads");
    FAILS(readlink("old", text, sizeof(text)), EINVAL, "where a file leads");
    FAILS(readlink("missing", text, sizeof(text)), ENOENT, "where nothing leads");
    FAILS(open("libx.so.1", O_RDONLY | O_NOFOLLOW), ELOOP, "open the link itself");
    FAILS(open("libx.so.1", O_RDONLY), ENOENT, "open what it leads to");
    struct timespec times[2] = {{1000000000, 5000}, {1000000001, 123456000}};
    CHECK(utimensat(AT_FDCWD, "libx.so.1", times, AT_SYMLINK_NOFOLLOW) == 0 && lstat("libx.so.1", &st) == 0 &&
            st.st_mtim.tv_sec == 1000000001 && st.st_mtim.tv_nsec == 123456000, "the times of the link");
    WORKS(lchown("libx.so.1", getuid(), getgid()), "the owner of the link");
    WORKS(fchownat(AT_FDCWD, "libx.so.1", -1, -1, AT_SYMLINK_NOFOLLOW), "an owner left as it is");
    WORKS(symlink("moved", "to-folder"), "a link to a folder");
    CHECK(lstat("to-folder/", &st) == 0 && S_ISDIR(st.st_mode), "a slash leads through a link");
    FAILS(open("old/", O_RDONLY), ENOTDIR, "a slash after a file");
    FAILS(rmdir("to-folder"), ENOTDIR, "rmdir of a link");
    FAILS(link("moved", "hard"), EPERM, "a hard link to a folder");
    CHECK(link("libx.so.1", "libx.hard") == 0 && lstat("libx.hard", &st) == 0 && S_ISLNK(st.st_mode) &&
            st.st_nlink == 2, "a hard link to a link");

    // Modes: what the umask leaves, and what a chown takes.
    umask(027);
    close(open("masked", O_WRONLY | O_CREAT, 0777));
    CHECK(stat("masked", &st) == 0 && (st.st_mode & 07777) == 0750, "a mode under a umask");
    WORKS(mkdir("masked.d", 01777), "a folder under it");
    CHECK(stat("masked.d", &st) == 0 && (st.st_mode & 07777) == 01750, "its mode");
    umask(022);
    CHECK(chmod("masked", 04755) == 0 && stat("masked", &st) == 0 && (st.st_mode & 07777) == 04755, "set-user-ID");
    CHECK(chown("masked", getuid(), getgid()) == 0 && stat("masked", &st) == 0 && (st.st_mode & 07777) == 0755,
            "taken away by a chown");
    FAILS(syscall(SYS_faccessat2, AT_FDCWD, "old", X_OK, AT_EACCESS), EACCES, "a file nobody may start");

    // Copies: by the kernel, and by read and write.
    char big[70000];
    for (size_t i = 0; i < sizeof(big); i++)
        big[i] = i * 7 + i / 251;
    int in = open("big", O_RDWR | O_CREAT | O_TRUNC, 0644), out = open("copy", O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(write(in, big, sizeof(big)) == sizeof(big) && lseek(in, 0, SEEK_SET) == 0, "a file to copy");
    size_t total = 0;
    ssize_t n;
    while ((n = syscall(SYS_copy_file_range, in, NULL, out, NULL, 1 << 30, 0)) > 0)
        total += n;
    CHECK(n == 0 && total == sizeof(big), "copy_file_range to the end");
    static char back[70000];
    CHECK(pread(out, back, sizeof(back), 0) == sizeof(back) && memcmp(back, big, sizeof(big)) == 0, "the same bytes");
    off_t at = 60000;
    CHECK(ftruncate(out, 0) == 0 && lseek(out, 0, SEEK_SET) == 0 && sendfile(out, in, &at, 1 << 20) == 10000 &&
            at == 70000 && fstat(out, &st) == 0 && st.st_size == 10000, "sendfile from a file to a file");
    close(out);
    out = open("copy", O_WRONLY | O_APPEND);
    FAILS(syscall(SYS_copy_file_range, in, NULL, out, NULL, 10, 0), EBADF, "copy_file_range to an appended file");
    FAILS(sendfile(out, in, &at, 10), EINVAL, "and sendfile");
    close(out);

    // tar and pip look for holes; an unpacked archive may have them.
    out = open("sparse", O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(pwrite(out, "end", 3, 1 << 20) == 3 && fstat(out, &st) == 0 && st.st_size == (1 << 20) + 3, "a file with a hole");
    off_t data = lseek(out, 0, SEEK_DATA), hole = lseek(out, 0, SEEK_HOLE);
    CHECK((data == 1 << 20 && hole == 0) || (data == 0 && hole == st.st_size) || (data > 0 && data <= 1 << 20 && hole == 0),
            "its data and its hole");
    FAILS(lseek(out, st.st_size, SEEK_DATA), ENXIO, "data past the end");
    CHECK(lseek(out, st.st_size - 1, SEEK_HOLE) == st.st_size, "a hole at the end");
    CHECK(pread(out, text, 4, 1000) == 4 && memcmp(text, "\0\0\0", 4) == 0, "zeros in the hole");
    WORKS(posix_fallocate(out, 0, 1 << 21), "room for more");
    CHECK(fstat(out, &st) == 0 && st.st_size == 1 << 21, "which grows the file");
    WORKS(posix_fadvise(out, 0, 0, POSIX_FADV_DONTNEED) | sync_file_range(out, 0, 0, SYNC_FILE_RANGE_WRITE), "advice");
    close(out);

    // dpkg and apk lock their databases and ask for space.
    int lock = open("lock", O_RDWR | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0640), again = open("lock", O_RDWR);
    WORKS(flock(lock, LOCK_EX | LOCK_NB), "lock a database");
    FAILS(flock(again, LOCK_SH | LOCK_NB), EWOULDBLOCK, "twice");
    CHECK(flock(lock, LOCK_SH | LOCK_NB) == 0 && flock(again, LOCK_SH | LOCK_NB) == 0, "share it");
    FAILS(flock(lock, LOCK_EX | LOCK_NB), EWOULDBLOCK, "a shared lock that cannot be made exclusive");
    close(again);
    WORKS(flock(lock, LOCK_EX | LOCK_NB), "and once it can");
    close(lock);
    struct statvfs space;
    CHECK(statvfs(".", &space) == 0 && space.f_bsize >= 512 && space.f_blocks > 0 && space.f_namemax == 255, "the space left");

    // A temporary file without a name, given one at the end (apk, cargo). A
    // file system without them must say so in the way that has a fallback.
    out = open(".", O_TMPFILE | O_RDWR | O_CLOEXEC, 0644);
    if (out >= 0) {
        CHECK(write(out, "tmp", 3) == 3, "write a file without a name");
        snprintf(text, sizeof(text), "/proc/self/fd/%d", out);
        CHECK(linkat(AT_FDCWD, text, AT_FDCWD, "named", AT_SYMLINK_FOLLOW) == 0 && holds("named", "tmp"), "name it");
        close(out);
    } else {
        CHECK(errno == EOPNOTSUPP || errno == EISDIR, "no files without a name");
    }
    int root = open(".", O_PATH | O_DIRECTORY | O_CLOEXEC);
    CHECK(mkdirat(root, "at", 0755) == 0 && fstatat(root, "at", &st, 0) == 0 && fstatat(root, "", &st, AT_EMPTY_PATH) == 0 &&
            unlinkat(root, "at", AT_REMOVEDIR) == 0, "below a folder that is only a place");
    FAILS(fsync(root), EBADF, "which cannot be synced");
    close(root);
    close(in);
}

// Shells, make, and Python's subprocess: how they start programs.
extern char **environ;
static void processes(void) {
    // posix_spawn with files, a group, and signals set for the new program.
    int out[2];
    char text[256];
    WORKS(pipe2(out, O_CLOEXEC), "a pipe closed by execve");
    posix_spawn_file_actions_t files;
    posix_spawnattr_t how;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_adddup2(&files, out[1], 1);
    posix_spawn_file_actions_addopen(&files, 0, "/dev/null", O_RDONLY, 0);
    posix_spawnattr_init(&how);
    sigset_t set, none;
    sigemptyset(&none), sigemptyset(&set), sigaddset(&set, SIGPIPE), sigaddset(&set, SIGINT);
    signal(SIGPIPE, SIG_IGN);
    posix_spawnattr_setsigdefault(&how, &set);
    posix_spawnattr_setsigmask(&how, &none);
    posix_spawnattr_setpgroup(&how, 0);
    posix_spawnattr_setflags(&how, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
    char *self[] = {"edges", "status", NULL};
    pid_t pid = -1;
    int err = posix_spawn(&pid, "/proc/self/exe", &files, &how, self, environ);
    close(out[1]);
    ssize_t n, size = 0;
    while ((n = read(out[0], text + size, sizeof(text) - 1 - size)) > 0)
        size += n;
    text[size] = 0;
    char expected[64];
    snprintf(expected, sizeof(expected), "pgid %d ignored 0 blocked 0 files 3\n", pid);
    CHECK(err == 0 && strcmp(text, expected) == 0, "a program started by posix_spawn");
    if (strcmp(text, expected) != 0)
        printf("  got %s", text);
    CHECK(status_of(pid) == 0, "its status");
    close(out[0]);
    signal(SIGPIPE, SIG_DFL);
    CHECK(posix_spawn(&pid, "/no/such/program", NULL, NULL, self, environ) == ENOENT, "a program that is not there");
    CHECK(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD, "leaves no child");
    CHECK(posix_spawn(&pid, "/", NULL, NULL, self, environ) == EACCES, "a folder as a program");
    posix_spawn_file_actions_destroy(&files), posix_spawnattr_destroy(&how);

    // Python: vfork, close_range, and a pipe on which execve reports.
    int report[2], extra = open("/dev/null", O_RDONLY);
    WORKS(pipe2(report, O_CLOEXEC), "a pipe for errors");
    fcntl(extra, F_DUPFD, 200);
    pid = vfork();
    if (pid == 0) {
        syscall(SYS_close_range, 3, ~0U, 4 /* CLOSE_RANGE_CLOEXEC */);
        execl("/proc/self/exe", "edges", "status", "quiet", (char *) NULL);
        _exit(127);
    }
    close(report[1]);
    CHECK(read(report[0], text, 1) == 0 && WEXITSTATUS(status_of(pid)) == 3, "descriptors closed by close_range");
    close(report[0]);
    pid = fork();
    if (pid == 0) {
        syscall(SYS_close_range, extra, ~0U, 0);
        _exit(fcntl(extra, F_GETFD) == -1 && fcntl(200, F_GETFD) == -1 && fcntl(1, F_GETFD) == 0 ? 0 : 1);
    }
    CHECK(status_of(pid) == 0, "closed at once");
    FAILS(syscall(SYS_close_range, 5, 4, 0), EINVAL, "a range from its end");
    CHECK(fcntl(200, F_GETFD) == 0 && close(200) == 0, "F_DUPFD from a number");
    int copy = fcntl(extra, F_DUPFD_CLOEXEC, 100);
    CHECK(copy == 100 && fcntl(copy, F_GETFD) == FD_CLOEXEC, "F_DUPFD_CLOEXEC");
    close(copy), close(extra);

    // The descriptors of a process, listed while they are closed.
    for (int i = 0; i < 20; i++)
        fcntl(0, F_DUPFD, 300 + i * 3);
    DIR *dir = opendir("/proc/self/fd");
    struct dirent *entry;
    int closed = 0;
    while (dir != NULL && (entry = readdir(dir)) != NULL) {
        int fd = atoi(entry->d_name);
        if (fd >= 300)
            closed += close(fd) == 0;
    }
    if (dir != NULL)
        closedir(dir);
    CHECK(closed == 20, "all descriptors found in /proc/self/fd");

    // Waiting: without taking, by group, by descriptor, and for a signal.
    pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        pause();
        _exit(0);
    }
    setpgid(pid, pid);
    siginfo_t info;
    memset(&info, 1, sizeof(info));
    CHECK(waitid(P_ALL, 0, &info, WEXITED | WNOHANG) == 0 && info.si_pid == 0 && info.si_signo == 0, "nobody has ended");
    kill(-pid, SIGSTOP);
    int status;
    CHECK(waitpid(-pid, &status, WUNTRACED) == pid && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP, "a stopped job");
    kill(-pid, SIGCONT);
    CHECK(waitpid(pid, &status, WCONTINUED) == pid && WIFCONTINUED(status), "a continued job");
    int process = syscall(SYS_pidfd_open, pid, 0);
    CHECK(process >= 0 && ready(process, POLLIN, 0) == 0, "a process that runs");
    kill(pid, SIGTERM);
    CHECK(ready(process, POLLIN, 5000) == POLLIN, "and one that ended");
    CHECK(waitid(P_PID, pid, &info, WEXITED | WNOWAIT) == 0 && info.si_code == CLD_KILLED && info.si_status == SIGTERM &&
            info.si_pid == pid && info.si_uid == getuid(), "waitid that leaves it");
    CHECK(waitid(P_PIDFD, process, &info, WEXITED) == 0 && info.si_pid == pid, "waitid by descriptor");
    FAILS(waitpid(pid, &status, 0), ECHILD, "and it is gone");
    FAILS(kill(pid, 0), ESRCH, "to a signal too");
    close(process);

    // An orphan goes to a subreaper (systemd, tini, npm's supervisors).
    prctl(PR_SET_CHILD_SUBREAPER, 1);
    int name[2];
    WORKS(pipe(name), "pipe");
    pid = fork();
    if (pid == 0) {
        pid_t grandchild = fork();
        if (grandchild == 0) {
            nap(100);
            _exit(getppid() == 1 ? 1 : 5);
        }
        _exit(write(name[1], &grandchild, sizeof(grandchild)) != sizeof(grandchild));
    }
    pid_t orphan = 0;
    CHECK(status_of(pid) == 0 && read(name[0], &orphan, sizeof(orphan)) == sizeof(orphan) &&
            WEXITSTATUS(status_of(orphan)) == 5, "an orphan taken in");
    prctl(PR_SET_CHILD_SUBREAPER, 0);
    // A helper that must not outlive the program that started it: its end
    // closes the pipe.
    pid = fork();
    if (pid == 0) {
        int up[2];
        close(name[0]);
        if (pipe(up) == 0 && fork() == 0) {
            prctl(PR_SET_PDEATHSIG, SIGKILL);
            if (write(up[1], "r", 1) == 1)
                sleep(10);
            _exit(0);
        }
        char c;
        _exit(read(up[0], &c, 1) != 1);
    }
    close(name[1]);
    CHECK(status_of(pid) == 0 && ready(name[0], POLLIN, 5000) == POLLHUP, "a helper ends with its parent");
    close(name[0]);

    // Names of threads and processes (ps, top, tmux's automatic names).
    char comm[32] = "";
    WORKS(prctl(PR_SET_NAME, "a-name-that-is-long", 0, 0, 0), "a name");
    CHECK(prctl(PR_GET_NAME, comm, 0, 0, 0) == 0 && strcmp(comm, "a-name-that-is-") == 0 &&
            holds("/proc/self/comm", "a-name-that-is-\n"), "cut to its length");
    put("/proc/self/comm", "short");
    CHECK(holds("/proc/self/comm", "short\n"), "set by a write");
}

// What posix_spawn left the program with.
static int spawned(int argc) {
    sigset_t blocked;
    sigprocmask(SIG_SETMASK, NULL, &blocked);
    int ignored = 0, held = 0, files = 0;
    for (int sig = 1; sig < 32; sig++) {
        struct sigaction action;
        sigaction(sig, NULL, &action);
        ignored += action.sa_handler == SIG_IGN && (sig == SIGPIPE || sig == SIGINT);
        held += sigismember(&blocked, sig);
    }
    for (int fd = 0; fd < 1000; fd++)
        files += fcntl(fd, F_GETFD) != -1;
    if (argc > 2)
        return files;
    printf("pgid %d ignored %d blocked %d files %d\n", getpgrp(), ignored, held, files);
    return 0;
}

// make's and cargo's tokens: a pipe or a fifo shared by all the programs of a
// build, read without waiting by some and with a wait by others.
static void jobserver(void) {
    int ends[2];
    char c;
    WORKS(pipe(ends), "a pipe of tokens");
    CHECK(write(ends[1], "+++", 3) == 3, "three of them");
    // A second open of the pipe has its own flags.
    char name[64];
    snprintf(name, sizeof(name), "/proc/self/fd/%d", ends[0]);
    int own = open(name, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    CHECK(own >= 0 && fcntl(own, F_GETFL) & O_NONBLOCK && !(fcntl(ends[0], F_GETFL) & O_NONBLOCK), "opened again");
    CHECK(read(own, &c, 1) == 1 && read(ends[0], &c, 1) == 1 && read(own, &c, 1) == 1, "one after another");
    FAILS(read(own, &c, 1), EAGAIN, "none left");
    struct iovec one = {&c, 1};
    errno = 0;
    ssize_t n = syscall(SYS_preadv2, ends[0], &one, 1, -1L, -1L, RWF_NOWAIT);
    CHECK(n == -1 && (errno == EAGAIN || errno == EOPNOTSUPP), "a read that must not wait");
    CHECK(write(ends[1], "+", 1) == 1, "one back");
    n = syscall(SYS_preadv2, ends[0], &one, 1, -1L, -1L, RWF_NOWAIT);
    CHECK(n == 1 || (n == -1 && errno == EOPNOTSUPP && read(ends[0], &c, 1) == 1), "taken at once");

    // make waits for a token or for a child, whichever is first: SIGCHLD is
    // let in only during pselect.
    sigset_t chld, before;
    sigemptyset(&chld), sigaddset(&chld, SIGCHLD);
    catch(SIGCHLD, SA_RESTART);
    sigprocmask(SIG_BLOCK, &chld, &before);
    pid_t pid = fork();
    if (pid == 0)
        _exit(0);
    fd_set reads;
    FD_ZERO(&reads);
    FD_SET(ends[0], &reads);
    FAILS(pselect(ends[0] + 1, &reads, NULL, NULL, NULL, &before), EINTR, "a child ends during pselect");
    CHECK(seen[SIGCHLD] == 1 && status_of(pid) == 0, "its signal");
    sigset_t now;
    sigprocmask(SIG_SETMASK, NULL, &now);
    CHECK(sigismember(&now, SIGCHLD), "and the mask is back");
    pid = fork();
    if (pid == 0)
        _exit(write(ends[1], "+", 1) != 1 || pause());
    FD_ZERO(&reads);
    FD_SET(ends[0], &reads);
    CHECK(pselect(ends[0] + 1, &reads, NULL, NULL, NULL, &before) == 1 && FD_ISSET(ends[0], &reads) &&
            read(ends[0], &c, 1) == 1, "a token comes back");
    kill(pid, SIGKILL), status_of(pid);
    sigprocmask(SIG_SETMASK, &before, NULL);

    // A read that waits for a token goes on after a child has ended.
    pid = fork();
    if (pid == 0) {
        if (fork() == 0) {
            nap(150);
            _exit(write(ends[1], "+", 1) != 1);
        }
        nap(50);
        _exit(0);
    }
    CHECK(read(ends[0], &c, 1) == 1, "a read across SIGCHLD");
    status_of(pid);
    signal(SIGCHLD, SIG_DFL);
    close(own), close(ends[0]), close(ends[1]);

    // The fifo of make 4.4, open for both directions at once.
    WORKS(mkfifo("tokens", 0600), "a fifo of tokens");
    FAILS(open("tokens", O_WRONLY | O_NONBLOCK), ENXIO, "nobody reads it");
    int both = open("tokens", O_RDWR | O_CLOEXEC);
    CHECK(both >= 0 && write(both, "++", 2) == 2, "open for both");
    pid = fork();
    if (pid == 0) {
        int mine = open("tokens", O_RDONLY | O_NONBLOCK), back = open("tokens", O_WRONLY);
        int fine = read(mine, &c, 1) == 1 && ready(mine, POLLIN, 0) == POLLIN && read(mine, &c, 1) == 1 &&
            read(mine, &c, 1) == -1 && errno == EAGAIN && ready(mine, POLLIN, 0) == 0 && write(back, "+", 1) == 1;
        _exit(!fine);
    }
    CHECK(status_of(pid) == 0 && ready(both, POLLIN, 0) == POLLIN && read(both, &c, 1) == 1, "used by another program");
    CHECK(ready(both, POLLIN | POLLOUT, 0) == POLLOUT, "empty again");
    close(both);

    // A pipeline: a writer whose reader has gone, and a reader's end of file.
    WORKS(pipe(ends), "a pipeline");
    pid = fork();
    if (pid == 0) {
        close(ends[0]);
        static char much[1 << 17];
        while (write(ends[1], much, sizeof(much)) > 0)
            ;
        _exit(0);
    }
    close(ends[1]);
    CHECK(read(ends[0], &c, 1) == 1, "its first byte");
    close(ends[0]);
    int status = status_of(pid);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGPIPE, "ended by SIGPIPE");
    WORKS(pipe2(ends, O_NONBLOCK), "a full pipe");
    static char page[65536];
    CHECK(write(ends[1], page, sizeof(page)) == 65536, "filled");
    FAILS(write(ends[1], "x", 1), EAGAIN, "one more");
    CHECK(ready(ends[1], POLLOUT, 0) == 0 && read(ends[0], page, 4096) == 4096 && ready(ends[1], POLLOUT, 0) == POLLOUT,
            "room again");
    CHECK(fcntl(ends[0], F_GETPIPE_SZ) == 65536, "its size");
    close(ends[1]), close(ends[0]);
}

// libuv, asyncio, and other event loops.
static void loops(void) {
    int loop = epoll_create1(EPOLL_CLOEXEC), wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    struct epoll_event event = {.events = EPOLLIN | EPOLLET, .data.fd = wake}, got[8];
    WORKS(epoll_ctl(loop, EPOLL_CTL_ADD, wake, &event), "watch an eventfd");
    FAILS(epoll_ctl(loop, EPOLL_CTL_ADD, wake, &event), EEXIST, "watch it twice");
    int file = open("file", O_RDWR | O_CREAT, 0600);
    FAILS(epoll_ctl(loop, EPOLL_CTL_ADD, file, &event), EPERM, "watch a file");
    int other = eventfd(0, 0);
    FAILS(epoll_ctl(loop, EPOLL_CTL_MOD, other, &event), ENOENT, "change what is not watched");
    FAILS(epoll_ctl(loop, EPOLL_CTL_DEL, other, &event), ENOENT, "drop what is not watched");
    close(other);
    FAILS(epoll_ctl(loop, EPOLL_CTL_ADD, 999, &event), EBADF, "watch no descriptor");
    char link[64];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", loop);
    CHECK(leads_to(link, "anon_inode:[eventpoll]"), "the name of an epoll");
    snprintf(link, sizeof(link), "/proc/self/fd/%d", wake);
    CHECK(leads_to(link, "anon_inode:[eventfd]"), "and of an eventfd");
    uint64_t value = 1;
    for (int i = 0; i < 3; i++) {
        CHECK(write(wake, &value, 8) == 8 && epoll_wait(loop, got, 8, 1000) == 1 && got[0].data.fd == wake &&
                got[0].events == EPOLLIN, "each write wakes an edge-triggered loop");
        CHECK(epoll_wait(loop, got, 8, 0) == 0, "once");
    }
    CHECK(read(wake, &value, 8) == 8 && value == 3, "their sum");
    FAILS(read(wake, &value, 8), EAGAIN, "and nothing more");

    // Signals and timers as descriptors.
    sigset_t set;
    sigemptyset(&set), sigaddset(&set, SIGCHLD), sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, NULL);
    int signals = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
    int timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    event.events = EPOLLIN, event.data.fd = signals;
    WORKS(epoll_ctl(loop, EPOLL_CTL_ADD, signals, &event), "watch signals");
    event.data.fd = timer;
    WORKS(epoll_ctl(loop, EPOLL_CTL_ADD, timer, &event), "watch a timer");
    pid_t pid = fork();
    if (pid == 0)
        _exit(7);
    CHECK(epoll_wait(loop, got, 8, 5000) == 1 && got[0].data.fd == signals, "a child ends");
    struct signalfd_siginfo about[2];
    CHECK(read(signals, about, sizeof(about)) == sizeof(about[0]) && about[0].ssi_signo == SIGCHLD &&
            about[0].ssi_pid == (uint32_t) pid && about[0].ssi_status == 7 && about[0].ssi_code == CLD_EXITED, "which one");
    status_of(pid);
    FAILS(read(signals, about, sizeof(about)), EAGAIN, "no more signals");
    struct itimerspec when = {.it_value = {0, 20000000}, .it_interval = {0, 20000000}};
    WORKS(timerfd_settime(timer, 0, &when, NULL), "a timer");
    CHECK(epoll_wait(loop, got, 8, 5000) == 1 && got[0].data.fd == timer, "it fires");
    nap(70);
    CHECK(read(timer, &value, 8) == 8 && value >= 3 && value < 100, "how often");
    memset(&when, 0, sizeof(when));
    WORKS(timerfd_settime(timer, 0, &when, NULL), "it stops");
    FAILS(read(timer, &value, 8), EAGAIN, "and stays quiet");
    clock_gettime(CLOCK_MONOTONIC, &when.it_value);
    WORKS(timerfd_settime(timer, TFD_TIMER_ABSTIME, &when, NULL), "a time that has passed");
    CHECK(epoll_wait(loop, got, 8, 1000) == 1 && read(timer, &value, 8) == 8 && value == 1, "fires at once");

    // Sockets that a peer half closes, then closes.
    int pair[2];
    WORKS(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, pair), "a pair");
    event.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET, event.data.fd = pair[0];
    WORKS(epoll_ctl(loop, EPOLL_CTL_ADD, pair[0], &event), "watch one end");
    CHECK(epoll_wait(loop, got, 8, 1000) == 1 && got[0].events == EPOLLOUT, "room to write");
    CHECK(write(pair[1], "hello", 5) == 5 && epoll_wait(loop, got, 8, 1000) == 1 && got[0].events == (EPOLLIN | EPOLLOUT),
            "something to read");
    char text[64];
    CHECK(read(pair[0], text, 2) == 2 && epoll_wait(loop, got, 8, 0) == 0, "no new edge for the rest");
    WORKS(shutdown(pair[1], SHUT_WR), "half closed");
    CHECK(epoll_wait(loop, got, 8, 1000) == 1 && got[0].events == (EPOLLIN | EPOLLOUT | EPOLLRDHUP), "is told");
    CHECK(read(pair[0], text, 64) == 3 && read(pair[0], text, 64) == 0, "the rest and the end");
    CHECK(write(pair[0], "back", 4) == 4 && read(pair[1], text, 64) == 4, "the other direction works");
    close(pair[1]);
    CHECK(epoll_wait(loop, got, 8, 1000) == 1 && (got[0].events & (EPOLLHUP | EPOLLRDHUP | EPOLLIN)) ==
            (EPOLLHUP | EPOLLRDHUP | EPOLLIN), "closed");
    signal(SIGPIPE, SIG_IGN);
    FAILS(write(pair[0], "x", 1), EPIPE, "a write to nobody");
    close(pair[0]);
    CHECK(epoll_wait(loop, got, 8, 0) == 0, "a closed descriptor is not watched");

    // One event at a time, and a descriptor watched again after each.
    WORKS(pipe2(pair, O_NONBLOCK | O_CLOEXEC), "a pipe");
    event.events = EPOLLIN | EPOLLONESHOT, event.data.fd = pair[0];
    WORKS(epoll_ctl(loop, EPOLL_CTL_ADD, pair[0], &event), "watch it once");
    CHECK(write(pair[1], "ab", 2) == 2 && epoll_wait(loop, got, 8, 1000) == 1 && epoll_wait(loop, got, 8, 0) == 0, "told once");
    WORKS(epoll_ctl(loop, EPOLL_CTL_MOD, pair[0], &event), "watch it again");
    CHECK(epoll_wait(loop, got, 8, 1000) == 1 && got[0].events == EPOLLIN, "told again");
    WORKS(epoll_ctl(loop, EPOLL_CTL_MOD, pair[0], &event), "once more");
    close(pair[1]);
    CHECK(epoll_wait(loop, got, 8, 1000) == 1 && got[0].events == (EPOLLIN | EPOLLHUP), "with its writer gone");
    CHECK(read(pair[0], text, 64) == 2 && read(pair[0], text, 64) == 0, "and read to the end");
    close(pair[0]);

    // A descriptor whose copy stays open is watched on after its close.
    int copy = dup(wake);
    close(wake);
    CHECK(write(copy, &value, 8) == 8 && epoll_wait(loop, got, 8, 1000) == 1 && got[0].data.fd == wake, "a copy keeps it");
    close(copy);

    // epoll_pwait lets a signal in only while it waits.
    catch(SIGUSR1, 0);
    seen[SIGUSR1] = 0;
    sigset_t none;
    sigemptyset(&none);
    close(signals);
    raise(SIGUSR1);
    CHECK(seen[SIGUSR1] == 0, "a signal held back");
    FAILS(epoll_pwait(loop, got, 8, 5000, &none), EINTR, "let in by epoll_pwait");
    CHECK(seen[SIGUSR1] == 1, "once");
    long long start = now_ms();
    CHECK(epoll_wait(loop, got, 8, 30) == 0 && now_ms() - start >= 29, "a wait for its whole time");

    // Many ready at once are handed out in turn.
    int pipes[6][2], told[6] = {0};
    for (int i = 0; i < 6; i++) {
        WORKS(pipe(pipes[i]), "pipe");
        event.events = EPOLLIN, event.data.fd = i;
        epoll_ctl(loop, EPOLL_CTL_ADD, pipes[i][0], &event);
        CHECK(write(pipes[i][1], "x", 1) == 1, "fill");
    }
    for (int i = 0; i < 3; i++) {
        int n = epoll_wait(loop, got, 2, 1000);
        for (int k = 0; k < n; k++)
            told[got[k].data.fd]++;
    }
    CHECK(told[0] == 1 && told[1] == 1 && told[2] == 1 && told[3] == 1 && told[4] == 1 && told[5] == 1, "each in turn");
    for (int i = 0; i < 6; i++)
        close(pipes[i][0]), close(pipes[i][1]);
    // FIONBIO, which libuv prefers to fcntl.
    int on = 1;
    WORKS(pipe(pair), "pipe");
    CHECK(ioctl(pair[0], FIONBIO, &on) == 0 && (fcntl(pair[0], F_GETFL) & O_NONBLOCK), "FIONBIO");
    on = 0;
    CHECK(ioctl(pair[0], FIONBIO, &on) == 0 && !(fcntl(pair[0], F_GETFL) & O_NONBLOCK), "and back");
    CHECK(ioctl(file, FIOCLEX) == 0 && fcntl(file, F_GETFD) == FD_CLOEXEC && ioctl(file, FIONCLEX) == 0 &&
            fcntl(file, F_GETFD) == 0, "FIOCLEX");
    close(pair[0]), close(pair[1]), close(file), close(timer), close(loop);
}

// The events of one watch or two, as text: names instead of bits.
static const char *events(int fd, int first) {
    static char text[2048];
    static const char *const names[] = {"access", "modify", "attrib", "close_write", "close_nowrite", "open", "moved_from",
        "moved_to", "create", "delete", "delete_self", "move_self"};
    char buf[8192] __attribute__((aligned(8)));
    size_t used = 0;
    text[0] = 0;
    while (ready(fd, POLLIN, 50) == POLLIN) {
        ssize_t n = read(fd, buf, sizeof(buf));
        for (char *p = buf; p < buf + n; p += sizeof(struct inotify_event) + ((struct inotify_event *) p)->len) {
            struct inotify_event *e = (void *) p;
            for (int i = 0; i < 12; i++)
                if (e->mask & 1 << i)
                    used += snprintf(text + used, sizeof(text) - used, "%s%s%s%s%s%s", used ? " " : "",
                            e->wd == first ? "" : "+", names[i], e->mask & IN_ISDIR ? "/" : "", e->len ? ":" : "",
                            e->len ? e->name : "");
            if (e->mask & IN_IGNORED)
                used += snprintf(text + used, sizeof(text) - used, " %signored", e->wd == first ? "" : "+");
        }
    }
    return text;
}

static void saw(int fd, int first, const char *expected, const char *what) {
    const char *got = events(fd, first);
    CHECK(strcmp(got, expected) == 0, what);
    if (strcmp(got, expected) != 0)
        printf("  got  %s\n  want %s\n", got, expected);
}

// Editors, tail -f, and watchers such as Node's.
static void watches(void) {
    WORKS(mkdir("w", 0777), "a folder");
    put("w/doc", "one");
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    int mask = IN_ATTRIB | IN_CREATE | IN_MODIFY | IN_DELETE | IN_DELETE_SELF | IN_MOVE_SELF | IN_MOVED_FROM | IN_MOVED_TO;
    int folder = inotify_add_watch(fd, "w", mask), file = inotify_add_watch(fd, "w/doc", mask | IN_CLOSE_WRITE);
    CHECK(folder > 0 && file > folder, "two watches");
    CHECK(inotify_add_watch(fd, "w", mask) == folder, "the same folder has the same watch");
    FAILS(inotify_add_watch(fd, "missing", mask), ENOENT, "watch nothing");
    FAILS(inotify_add_watch(fd, "w/doc", mask | IN_ONLYDIR), ENOTDIR, "watch a file as a folder");
    char c;
    FAILS(read(fd, &c, 1), EAGAIN, "nothing has happened");

    int out = open("w/doc", O_WRONLY | O_APPEND);
    CHECK(write(out, " two", 4) == 4, "write");
    close(out);
    saw(fd, folder, "modify:doc +modify +close_write", "a line appended");
    // Vim: a swap file, the old text moved to a backup, the new text written.
    put("w/.doc.swp", "swap");
    WORKS(rename("w/doc", "w/doc~"), "back up");
    put("w/doc", "three");
    WORKS(chmod("w/doc", 0600) | unlink("w/doc~") | unlink("w/.doc.swp"), "tidy up");
    saw(fd, folder, "create:.doc.swp modify:.doc.swp moved_from:doc moved_to:doc~ +move_self create:doc modify:doc attrib:doc "
            "+attrib +delete_self +ignored delete:doc~ delete:.doc.swp", "Vim's way to save");
    // Emacs, VS Code, and pip: the new text moved over the old.
    file = inotify_add_watch(fd, "w/doc", mask);
    put("w/doc.tmp", "four");
    WORKS(rename("w/doc.tmp", "w/doc"), "replace");
    saw(fd, folder, "create:doc.tmp modify:doc.tmp moved_from:doc.tmp moved_to:doc +attrib +delete_self +ignored",
            "a file replaced by a rename");
    FAILS(inotify_rm_watch(fd, file), EINVAL, "its watch is gone");
    WORKS(mkdir("w/sub", 0777) | rmdir("w/sub") | link("w/doc", "w/hard") | symlink("doc", "w/soft") | truncate("w/doc", 1),
            "more changes");
    saw(fd, folder, "create/:sub delete/:sub create:hard create:soft modify:doc", "folders and links");
    // The pair of a rename has one number.
    WORKS(rename("w/hard", "w/hard2"), "rename");
    char buf[512] __attribute__((aligned(8)));
    CHECK(ready(fd, POLLIN, 1000) == POLLIN, "told of it");
    int size = 0;
    CHECK(ioctl(fd, FIONREAD, &size) == 0 && size == 64, "how much there is");
    ssize_t n = read(fd, buf, sizeof(buf));
    struct inotify_event *from = (void *) buf, *to = (void *) (buf + sizeof(*from) + from->len);
    CHECK(n == 64 && from->mask == IN_MOVED_FROM && to->mask == IN_MOVED_TO && from->cookie != 0 && from->cookie == to->cookie &&
            from->len == 16, "both halves");
    WORKS(inotify_rm_watch(fd, folder), "stop");
    put("w/doc", "five");
    saw(fd, folder, " ignored", "nothing more");
    // tail -f reads on after what it has read.
    int tail = open("w/doc", O_RDONLY);
    char text[16];
    CHECK(read(tail, text, 16) == 4 && read(tail, text, 16) == 0, "read to the end");
    file = inotify_add_watch(fd, "w/doc", IN_MODIFY);
    out = open("w/doc", O_WRONLY | O_APPEND);
    CHECK(write(out, "more", 4) == 4 && ready(fd, POLLIN, 1000) == POLLIN && read(tail, text, 16) == 4, "and what is new");
    close(out), close(tail), close(fd);
}

static ssize_t send_fds(int to, const char *text, const int *fds, int count) {
    union { struct cmsghdr header; char space[CMSG_SPACE(8 * sizeof(int))]; } control;
    memset(&control, 0, sizeof(control));
    struct iovec data = {(char *) text, strlen(text)};
    struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1};
    if (count > 0) {
        message.msg_control = &control;
        message.msg_controllen = CMSG_SPACE(count * sizeof(int));
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET, header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(count * sizeof(int));
        memcpy(CMSG_DATA(header), fds, count * sizeof(int));
    }
    return sendmsg(to, &message, MSG_NOSIGNAL);
}

// Returns the bytes read; *count is the room for descriptors, then how many
// came; *flags what recvmsg said.
static ssize_t receive_fds(int from, char *text, size_t size, int *fds, int *count, int *flags) {
    union { struct cmsghdr header; char space[CMSG_SPACE(8 * sizeof(int))]; } control;
    memset(&control, 0, sizeof(control));
    struct iovec data = {text, size};
    struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1};
    if (*count > 0)
        message.msg_control = &control, message.msg_controllen = CMSG_LEN(*count * sizeof(int));
    ssize_t n = recvmsg(from, &message, *flags);
    *count = 0;
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    if (n >= 0 && header != NULL && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS) {
        *count = (header->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        memcpy(fds, CMSG_DATA(header), *count * sizeof(int));
    }
    *flags = message.msg_flags;
    return n;
}

// tmux, ssh-agent, and gpg-agent: servers behind a socket in a folder.
static void agents(void) {
    struct sockaddr_un name = {.sun_family = AF_UNIX, .sun_path = "agent.sock"}, got;
    socklen_t length = offsetof(struct sockaddr_un, sun_path) + strlen(name.sun_path) + 1, size;
    int server = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0), client = socket(AF_UNIX, SOCK_STREAM, 0);
    FAILS(connect(client, (void *) &name, sizeof(name)), ENOENT, "no server yet");
    mode_t mask = umask(0177);
    WORKS(bind(server, (void *) &name, sizeof(name)), "a socket in the folder");
    umask(mask);
    struct stat st;
    CHECK(stat(name.sun_path, &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0600, "its mode");
    FAILS(connect(client, (void *) &name, sizeof(name)), ECONNREFUSED, "a server that does not listen");
    WORKS(listen(server, 5) | connect(client, (void *) &name, sizeof(name)), "connect before accept");
    int other = socket(AF_UNIX, SOCK_STREAM, 0);
    FAILS(bind(other, (void *) &name, sizeof(name)), EADDRINUSE, "the same name again");
    FAILS(open(name.sun_path, O_RDWR), ENXIO, "open the socket as a file");
    close(other);
    size = sizeof(got);
    int peer = accept4(server, (void *) &got, &size, SOCK_NONBLOCK | SOCK_CLOEXEC);
    CHECK(peer >= 0 && size == sizeof(sa_family_t) && got.sun_family == AF_UNIX, "a client without a name");
    CHECK((fcntl(peer, F_GETFL) & O_NONBLOCK) && fcntl(peer, F_GETFD) == FD_CLOEXEC, "flags of accept4");
    size = sizeof(got);
    CHECK(getpeername(client, (void *) &got, &size) == 0 && size == length && strcmp(got.sun_path, "agent.sock") == 0,
            "the name of the server");
    struct ucred who;
    size = sizeof(who);
    CHECK(getsockopt(peer, SOL_SOCKET, SO_PEERCRED, &who, &size) == 0 && who.pid == getpid() && who.uid == geteuid() &&
            who.gid == getegid(), "who the client is");

    // tmux passes the terminal's descriptors to its server.
    int ends[2], fds[8], count, flags;
    char text[64];
    WORKS(pipe(ends), "a pipe to pass");
    CHECK(send_fds(client, "identify", ends, 2) == 8, "pass two descriptors");
    close(ends[0]);
    count = 8, flags = MSG_CMSG_CLOEXEC;
    CHECK(receive_fds(peer, text, sizeof(text), fds, &count, &flags) == 8 && count == 2 && !(flags & MSG_CTRUNC), "receive them");
    CHECK(count == 2 && fcntl(fds[0], F_GETFD) == FD_CLOEXEC && write(ends[1], "x", 1) == 1 && read(fds[0], text, 1) == 1,
            "and use them");
    if (count == 2)
        close(fds[0]), close(fds[1]);
    // A descriptor stays with the bytes it was sent with.
    CHECK(send(client, "ab", 2, 0) == 2 && send_fds(client, "cd", &ends[1], 1) == 2 && send(client, "ef", 2, 0) == 2, "send three");
    count = 8, flags = 0;
    ssize_t n = receive_fds(peer, text, sizeof(text), fds, &count, &flags);
    // Darwin's receive goes on into plain bytes that follow, and does not say
    // where the message ended (docs/LIMITATIONS.md).
    struct utsname system;
    uname(&system);
    int joined = n == 6 && count == 1 && memcmp(text, "abcdef", 6) == 0 && strstr(system.release, "termios") != NULL;
    if (joined)
        puts("skip the end of a message with descriptors: the host's receive goes past it");
    CHECK(joined || (n == 4 && count == 1 && memcmp(text, "abcd", 4) == 0), "bytes up to the end of its message");
    if (count == 1)
        close(fds[0]);
    count = 8, flags = 0;
    CHECK(joined || (receive_fds(peer, text, sizeof(text), fds, &count, &flags) == 2 && count == 0), "bytes without one");
    // Room for fewer descriptors than were sent.
    int three[3] = {0, 1, 2};
    CHECK(send_fds(client, "t", three, 3) == 1, "send three descriptors");
    count = 1, flags = 0;
    CHECK(receive_fds(peer, text, sizeof(text), fds, &count, &flags) == 1 && count >= 1 && count <= 2 && (flags & MSG_CTRUNC),
            "room for one");
    for (int i = 0; i < count; i++)
        close(fds[i]);
    CHECK(send_fds(client, "u", three, 1) == 1 && read(peer, text, 8) == 1, "a read drops the descriptor");
    int bad = 999;
    FAILS(send_fds(client, "v", &bad, 1), EBADF, "pass a closed descriptor");
    // Looking at bytes without taking them, and waiting for all.
    CHECK(send(client, "peek", 4, 0) == 4 && recv(peer, text, 2, MSG_PEEK) == 2 && recv(peer, text, 64, 0) == 4 &&
            memcmp(text, "peek", 4) == 0, "peek");
    FAILS(recv(peer, text, 64, 0), EAGAIN, "nothing left");
    struct timeval wait = {0, 30000};
    CHECK(setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait)) == 0 && recv(client, text, 1, 0) == -1 &&
            errno == EAGAIN, "a receive that gives up");
    close(ends[1]);
    close(server);
    CHECK(write(client, "still", 5) == 5 && read(peer, text, 64) == 5, "connections outlive the server's socket");
    close(peer);
    CHECK(read(client, text, 1) == 0, "the end");
    FAILS(send(client, "x", 1, MSG_NOSIGNAL), EPIPE, "nobody there");
    close(client);
    client = socket(AF_UNIX, SOCK_STREAM, 0);
    FAILS(connect(client, (void *) &name, sizeof(name)), ECONNREFUSED, "a name whose server has gone");
    close(client), unlink(name.sun_path);

    // The server closes with bytes unread: the client's next read fails.
    int pair[2];
    WORKS(socketpair(AF_UNIX, SOCK_STREAM, 0, pair), "a pair");
    CHECK(write(pair[0], "unread", 6) == 6 && close(pair[1]) == 0, "close with bytes unread");
    FAILS(read(pair[0], text, 1), ECONNRESET, "is told once");
    CHECK(read(pair[0], text, 1) == 0, "then the end");
    close(pair[0]);

    // Records (sd_notify, journald, and sudo).
    WORKS(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair), "packets");
    CHECK(send(pair[0], "first", 5, 0) == 5 && send(pair[0], "2nd", 3, 0) == 3, "two packets");
    CHECK(recv(pair[1], text, 2, MSG_TRUNC) == 5 && recv(pair[1], text, 64, 0) == 3, "a packet cut short, and the next");
    close(pair[0]);
    CHECK(recv(pair[1], text, 64, 0) == 0, "the end of packets");
    close(pair[1]);
    int log = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0), sender = socket(AF_UNIX, SOCK_DGRAM, 0), on = 1;
    struct sockaddr_un place = {.sun_family = AF_UNIX, .sun_path = "log.sock"};
    WORKS(bind(log, (void *) &place, sizeof(place)) | setsockopt(log, SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)), "a log");
    CHECK(sendto(sender, "line", 4, MSG_NOSIGNAL, (void *) &place, sizeof(place)) == 4, "a line for it");
    union { struct cmsghdr header; char space[CMSG_SPACE(sizeof(struct ucred))]; } control;
    struct iovec data = {text, sizeof(text)};
    struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1, .msg_control = &control, .msg_controllen = sizeof(control)};
    struct cmsghdr *header;
    CHECK(recvmsg(log, &message, 0) == 4 && (header = CMSG_FIRSTHDR(&message)) != NULL &&
            header->cmsg_type == SCM_CREDENTIALS && ((struct ucred *) CMSG_DATA(header))->pid == getpid(), "and who wrote it");
    close(log);
    FAILS(sendto(sender, "line", 4, MSG_NOSIGNAL, (void *) &place, sizeof(place)), ECONNREFUSED, "a log that has gone");
    close(sender);
}

static int value_of(int fd, int level, int option) {
    int value = -12345;
    socklen_t size = sizeof(value);
    if (getsockopt(fd, level, option, &value, &size) < 0 || size > sizeof(value))
        return -errno;
    return size == 1 ? *(unsigned char *) &value : value;
}

// ssh, curl, git, and Node: connections made without waiting, and the way
// getaddrinfo and resolvers ask.
static void network(void) {
    struct sockaddr_in here = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)}, got;
    socklen_t size = sizeof(here);
    int server = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), on = 1;
    WORKS(setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)), "SO_REUSEADDR");
    WORKS(bind(server, (void *) &here, size) | getsockname(server, (void *) &here, &size) | listen(server, 128), "a server");
    CHECK(value_of(server, SOL_SOCKET, SO_ACCEPTCONN) == 1 && value_of(server, SOL_SOCKET, SO_TYPE) == SOCK_STREAM &&
            value_of(server, SOL_SOCKET, SO_DOMAIN) == AF_INET && value_of(server, SOL_SOCKET, SO_PROTOCOL) == IPPROTO_TCP &&
            value_of(server, SOL_SOCKET, SO_ERROR) == 0, "what it is");
    int client = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP);
    CHECK(value_of(client, SOL_SOCKET, SO_ACCEPTCONN) == 0, "a socket that does not listen");
    int started = connect(client, (void *) &here, sizeof(here));
    CHECK(started == 0 || errno == EINPROGRESS, "a connection begun");
    CHECK(ready(client, POLLOUT, 5000) == POLLOUT && value_of(client, SOL_SOCKET, SO_ERROR) == 0, "and made");
    FAILS(connect(client, (void *) &here, sizeof(here)) == 0 ? connect(client, (void *) &here, sizeof(here)) : -1, EISCONN,
            "made twice");
    int peer = accept4(server, (void *) &got, &size, SOCK_CLOEXEC);
    struct sockaddr_in mine;
    CHECK(peer >= 0 && getsockname(client, (void *) &mine, &size) == 0 && mine.sin_port == got.sin_port &&
            size == sizeof(mine), "both know its port");

    // The options these programs set, and read back.
    static const struct { int level, option, value, back; const char *name; } options[] = {
        {IPPROTO_TCP, TCP_NODELAY, 1, 1, "TCP_NODELAY"},
        {SOL_SOCKET, SO_KEEPALIVE, 1, 1, "SO_KEEPALIVE"},
        {IPPROTO_TCP, TCP_KEEPIDLE, 60, 60, "TCP_KEEPIDLE"},
        {IPPROTO_TCP, TCP_KEEPINTVL, 15, 15, "TCP_KEEPINTVL"},
        {IPPROTO_TCP, TCP_KEEPCNT, 4, 4, "TCP_KEEPCNT"},
        {IPPROTO_TCP, TCP_USER_TIMEOUT, 30000, 30000, "TCP_USER_TIMEOUT"},
        {IPPROTO_TCP, TCP_QUICKACK, 1, 1, "TCP_QUICKACK"},
        {IPPROTO_TCP, TCP_NOTSENT_LOWAT, 16384, 16384, "TCP_NOTSENT_LOWAT"},
        {IPPROTO_IP, IP_TOS, 0x10, 0x10, "IP_TOS"},
        {IPPROTO_IP, IP_TTL, 64, 64, "IP_TTL"},
        {SOL_SOCKET, SO_PRIORITY, 6, 6, "SO_PRIORITY"},
        {SOL_SOCKET, SO_REUSEPORT, 1, 1, "SO_REUSEPORT"},
        {SOL_SOCKET, SO_RCVBUF, 20000, 40000, "SO_RCVBUF"},
        {SOL_SOCKET, SO_SNDBUF, 20000, 40000, "SO_SNDBUF"},
        {SOL_SOCKET, SO_BROADCAST, 1, 1, "SO_BROADCAST"},
        {SOL_SOCKET, SO_OOBINLINE, 1, 1, "SO_OOBINLINE"},
    };
    for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); i++) {
        CHECK(setsockopt(client, options[i].level, options[i].option, &options[i].value, sizeof(int)) == 0, options[i].name);
        int back = value_of(client, options[i].level, options[i].option);
        CHECK(back == options[i].back, options[i].name);
        if (back != options[i].back)
            printf("  reads back %d\n", back);
    }
    struct tcp_info about;
    size = sizeof(about);
    CHECK(getsockopt(client, IPPROTO_TCP, TCP_INFO, &about, &size) == 0 && about.tcpi_state == 1, "TCP_INFO");
    CHECK(value_of(client, IPPROTO_TCP, TCP_MAXSEG) > 500, "TCP_MAXSEG");
    char algorithm[16] = "";
    size = sizeof(algorithm);
    CHECK(getsockopt(client, IPPROTO_TCP, TCP_CONGESTION, algorithm, &size) == 0 && algorithm[0] != 0, "TCP_CONGESTION");
    struct linger linger = {1, 5}, back;
    size = sizeof(back);
    CHECK(setsockopt(client, SOL_SOCKET, SO_LINGER, &linger, sizeof(linger)) == 0 &&
            getsockopt(client, SOL_SOCKET, SO_LINGER, &back, &size) == 0 && back.l_onoff == 1 && back.l_linger == 5, "SO_LINGER");

    // Bytes in pieces, a half close, and a reset.
    char text[64], number[64];
    struct stat st;
    snprintf(text, sizeof(text), "/proc/self/fd/%d", client);
    CHECK(fstat(client, &st) == 0 && S_ISSOCK(st.st_mode) && st.st_ino != 0, "a socket's number");
    snprintf(number, sizeof(number), "socket:[%llu]", (unsigned long long) st.st_ino);
    CHECK(leads_to(text, number), "and name");
    int count = 0;
    struct iovec parts[2] = {{"GET ", 4}, {"/\r\n", 3}};
    CHECK(writev(client, parts, 2) == 7 && ready(peer, POLLIN, 1000) == POLLIN && ioctl(peer, FIONREAD, &count) == 0 &&
            count == 7, "a request");
    CHECK(recv(peer, text, 64, MSG_PEEK) == 7 && recv(peer, text, 64, MSG_DONTWAIT) == 7, "looked at, then taken");
    FAILS(recv(peer, text, 64, MSG_DONTWAIT), EAGAIN, "all of it");
    WORKS(shutdown(client, SHUT_WR), "no more from here");
    CHECK(read(peer, text, 64) == 0 && (ready(peer, POLLIN | POLLOUT | POLLRDHUP, 0) == (POLLIN | POLLOUT | POLLRDHUP)), "is told");
    FAILS(send(client, "x", 1, MSG_NOSIGNAL), EPIPE, "nor can there be");
    CHECK(send(peer, "answer", 6, MSG_MORE) == 6 && send(peer, "!", 1, 0) == 1 && ready(client, POLLIN, 1000) & POLLIN, "the answer");
    size_t all = 0;
    ssize_t n;
    while (all < 7 && ready(client, POLLIN, 1000) & POLLIN && (n = read(client, text, 64)) > 0)
        all += n;
    CHECK(all == 7, "all of it");
    linger.l_linger = 0;
    setsockopt(peer, SOL_SOCKET, SO_LINGER, &linger, sizeof(linger));
    close(peer);
    CHECK(ready(client, POLLIN, 1000) & POLLIN, "the peer resets");
    FAILS(read(client, text, 64), ECONNRESET, "is told once");
    CHECK(read(client, text, 64) == 0, "then the end");
    close(client);

    // Nobody listens.
    close(server);
    client = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    started = connect(client, (void *) &here, sizeof(here));
    if (started == -1 && errno == EINPROGRESS) {
        int state = ready(client, POLLOUT, 5000);
        CHECK(state == (POLLOUT | POLLERR | POLLHUP), "a connection refused");
        CHECK(value_of(client, SOL_SOCKET, SO_ERROR) == ECONNREFUSED && value_of(client, SOL_SOCKET, SO_ERROR) == 0, "told once");
    } else {
        CHECK(started == -1 && errno == ECONNREFUSED, "a connection refused at once");
    }
    size = sizeof(got);
    FAILS(getpeername(client, (void *) &got, &size), ENOTCONN, "no peer");
    close(client);

    // getaddrinfo sorts addresses by what connecting a datagram socket says,
    // and takes the same socket to the next address through AF_UNSPEC.
    int udp = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_IP);
    here.sin_port = htons(65535);
    size = sizeof(mine);
    CHECK(connect(udp, (void *) &here, sizeof(here)) == 0 && getsockname(udp, (void *) &mine, &size) == 0 &&
            mine.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && mine.sin_port != 0, "the address it would send from");
    struct sockaddr none = {.sa_family = AF_UNSPEC};
    WORKS(connect(udp, &none, sizeof(none)), "disconnect");
    FAILS(getpeername(udp, (void *) &got, &size), ENOTCONN, "no peer any more");
    FAILS(send(udp, "x", 1, 0), EDESTADDRREQ, "nowhere to send");
    close(udp);

    // A resolver: two questions in one call, a wait, and the answers.
    int dns = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    here.sin_port = 0, size = sizeof(here);
    WORKS(bind(dns, (void *) &here, sizeof(here)) | getsockname(dns, (void *) &here, &size), "a name server");
    udp = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    WORKS(setsockopt(udp, IPPROTO_IP, IP_RECVERR, &on, sizeof(on)), "IP_RECVERR");
    WORKS(connect(udp, (void *) &here, sizeof(here)), "ask it");
    struct iovec asked[2] = {{"question A", 10}, {"question AAAA", 13}};
    struct mmsghdr both[2] = {{.msg_hdr = {.msg_iov = &asked[0], .msg_iovlen = 1}}, {.msg_hdr = {.msg_iov = &asked[1], .msg_iovlen = 1}}};
    CHECK(sendmmsg(udp, both, 2, MSG_NOSIGNAL) == 2 && both[0].msg_len == 10 && both[1].msg_len == 13, "two at once");
    size = sizeof(got);
    CHECK(recvfrom(dns, text, 64, 0, (void *) &got, &size) == 10 && recvfrom(dns, text, 4, MSG_TRUNC, NULL, NULL) == 13, "asked");
    CHECK(sendto(dns, "answer", 6, 0, (void *) &got, size) == 6 && ready(udp, POLLIN, 1000) == POLLIN &&
            ioctl(udp, FIONREAD, &count) == 0 && count == 6, "an answer");
    size = sizeof(got);
    CHECK(recvfrom(udp, text, 64, 0, (void *) &got, &size) == 6 && got.sin_port == here.sin_port, "from the server");
    close(dns);
    CHECK(send(udp, "again", 5, MSG_NOSIGNAL) == 5 && (ready(udp, POLLIN, 1000) & POLLERR), "a server that has gone");
    FAILS(recv(udp, text, 64, 0), ECONNREFUSED, "is told");
    close(udp);

    // A socket for both families.
    int six = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0), off = 0;
    if (six >= 0) {
        struct sockaddr_in6 any = {.sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT};
        CHECK(setsockopt(six, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off)) == 0 && value_of(six, IPPROTO_IPV6, IPV6_V6ONLY) == 0,
                "IPV6_V6ONLY");
        CHECK(value_of(six, SOL_SOCKET, SO_DOMAIN) == AF_INET6, "SO_DOMAIN");
        CHECK(setsockopt(six, IPPROTO_IPV6, IPV6_TCLASS, &(int) {0x10}, sizeof(int)) == 0 &&
                value_of(six, IPPROTO_IPV6, IPV6_TCLASS) == 0x10, "IPV6_TCLASS");
        FAILS(bind(six, (void *) &any, sizeof(struct sockaddr_in)), EINVAL, "an address cut short");
        close(six);
    }
}

// Linkers, databases, and Python's multiprocessing: files as memory.
static void memory(void) {
    long page = sysconf(_SC_PAGESIZE);
    int fd = open("grow", O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(write(fd, "start", 5) == 5, "a small file");
    char *map = mmap(NULL, 16 * page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED && memcmp(map, "start\0\0", 7) == 0, "mapped past its end");
    // It grows, by a size and by a write, and the mapping shows it.
    WORKS(ftruncate(fd, 4 * page), "grow it");
    map[3 * page] = 'm';
    char c = 0;
    CHECK(pread(fd, &c, 1, 3 * page) == 1 && c == 'm', "a store past the old end");
    CHECK(pwrite(fd, "w", 1, 10 * page) == 1 && map[10 * page] == 'w' && map[9 * page] == 0, "a write past the old end");
    map[0] = 'S';
    WORKS(msync(map, 16 * page, MS_SYNC), "msync");
    char *more = mremap(map, 16 * page, 64 * page, MREMAP_MAYMOVE);
    CHECK(more != MAP_FAILED && more[0] == 'S' && more[10 * page] == 'w', "a larger mapping");
    WORKS(ftruncate(fd, 64 * page), "and file");
    more[63 * page] = 'e';
    CHECK(pread(fd, &c, 1, 63 * page) == 1 && c == 'e', "its last page");
    FAILS(msync(more + 1, page, MS_SYNC), EINVAL, "msync from inside a page");
    munmap(more, 64 * page);
    // A linker writes its output through a mapping, then renames it.
    pid_t pid = fork();
    if (pid == 0) {
        char *mine = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        strcpy(mine, "from the child");
        _exit(0);
    }
    status_of(pid);
    char text[32] = "";
    CHECK(pread(fd, text, 14, 0) == 14 && strcmp(text, "from the child") == 0, "a store of another process");
    int reader = open("grow", O_RDONLY);
    FAILS(mmap(NULL, page, PROT_WRITE, MAP_SHARED, reader, 0) == MAP_FAILED ? -1 : 0, EACCES, "write a read-only file");
    map = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE, reader, 0);
    map[0] = 'X';
    CHECK(pread(fd, &c, 1, 0) == 1 && c == 'f', "a private copy");
    CHECK(mprotect(map, page, PROT_READ | PROT_EXEC) == 0 && map[0] == 'X', "made executable");
    FAILS(mmap(map, page, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED ? -1 : 0, EEXIST,
            "a place that is taken");
    FAILS(mmap(NULL, 0, PROT_READ, MAP_PRIVATE, reader, 0) == MAP_FAILED ? -1 : 0, EINVAL, "a mapping of nothing");
    FAILS(mmap(NULL, page, PROT_READ, MAP_PRIVATE, reader, 1) == MAP_FAILED ? -1 : 0, EINVAL, "from inside a page");
    munmap(map, page), close(reader), close(fd);

    // Files without a name, sealed (runc, Wayland, and Python).
    fd = syscall(SYS_memfd_create, "doc", 3 /* MFD_CLOEXEC | MFD_ALLOW_SEALING */);
    CHECK(fd >= 0 && write(fd, "sealed", 6) == 6, "memfd_create");
    CHECK(fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE) == 0 &&
            fcntl(fd, F_GET_SEALS) == (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE), "seals");
    FAILS(write(fd, "x", 1), EPERM, "write it");
    FAILS(ftruncate(fd, 1), EPERM, "cut it");
    snprintf(text, sizeof(text), "/proc/self/fd/%d", fd);
    char target[64] = "";
    CHECK(readlink(text, target, 63) == 20 && strcmp(target, "/memfd:doc (deleted)") == 0, "its name");
    close(fd);

    // Named semaphores and shared memory live in /dev/shm.
    snprintf(text, sizeof(text), "/edges-%d", getpid());
    sem_t *sem = sem_open(text, O_CREAT | O_EXCL, 0600, 1);
    CHECK(sem != SEM_FAILED, "a named semaphore");
    if (sem != SEM_FAILED) {
        FAILS(sem_open(text, O_CREAT | O_EXCL, 0600, 1) == SEM_FAILED ? -1 : 0, EEXIST, "made twice");
        pid = fork();
        if (pid == 0) {
            sem_t *mine = sem_open(text, 0);
            _exit(mine == SEM_FAILED || sem_trywait(mine) != 0 || sem_trywait(mine) == 0 || errno != EAGAIN ||
                    sem_post(mine) != 0);
        }
        CHECK(status_of(pid) == 0 && sem_trywait(sem) == 0, "used by two processes");
        CHECK(sem_close(sem) == 0 && sem_unlink(text) == 0 && sem_unlink(text) == -1 && errno == ENOENT, "removed");
    }
    fd = shm_open(text, O_RDWR | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0 && ftruncate(fd, 3 * page) == 0, "shared memory");
    map = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED && shm_unlink(text) == 0, "mapped, and its name removed");
    pid = fork();
    if (pid == 0) {
        map[2 * page] = 5;
        _exit(0);
    }
    status_of(pid);
    CHECK(map[2 * page] == 5, "written by another process");
    munmap(map, 3 * page), close(fd);
}

// struct statx and its call: older musl has neither.
struct file_status {
    uint32_t stx_mask, stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink, stx_uid, stx_gid;
    uint16_t stx_mode, pad;
    uint64_t stx_ino, stx_size, stx_blocks, stx_attributes_mask;
    struct { int64_t tv_sec; uint32_t tv_nsec; int32_t pad; } stx_atime, stx_btime, stx_ctime, stx_mtime;
    uint32_t stx_rdev_major, stx_rdev_minor, stx_dev_major, stx_dev_minor;
    uint64_t rest[14];
};

static int file_status(int at, const char *path, int flags, unsigned mask, struct file_status *status) {
    return syscall(SYS_statx, at, path, flags, mask, status);
}

static char *slurp(const char *path) {
    static char text[65536];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    size_t used = 0;
    ssize_t n = 0;
    while (fd >= 0 && used < sizeof(text) - 1 && (n = read(fd, text + used, sizeof(text) - 1 - used)) > 0)
        used += n;
    text[used] = 0;
    if (fd < 0 || n < 0)
        printf("  %s: %s\n", path, strerror(errno));
    if (fd >= 0)
        close(fd);
    return text;
}

static long long number(const char *path) {
    char *text = slurp(path), *end;
    long long value = strtoll(text, &end, 10);
    return end == text ? -1 : value;
}

// What the programs read of the system and of themselves.
static void self(void) {
    char text[PATH_MAX], other[PATH_MAX], *at;
    struct stat a, b;
    ssize_t n = readlink("/proc/self/exe", text, sizeof(text) - 1);
    text[n < 0 ? 0 : n] = 0;
    CHECK(n > 0 && text[0] == '/' && stat(text, &a) == 0 && stat("/proc/self/exe", &b) == 0 && a.st_ino == b.st_ino, "exe");
    CHECK(getcwd(other, sizeof(other)) != NULL && (n = readlink("/proc/self/cwd", text, sizeof(text) - 1)) > 0 &&
            (text[n] = 0, strcmp(text, other) == 0), "cwd");
    CHECK(readlink("/proc/self/root", text, sizeof(text)) >= 1 && text[0] == '/', "root");
    CHECK((n = readlink("/proc/self", text, sizeof(text) - 1)) > 0 && (text[n] = 0, atoi(text) == getpid()), "self");
    CHECK(stat("/proc/self", &a) == 0 && S_ISDIR(a.st_mode) && a.st_uid == geteuid(), "whose it is");
    at = slurp("/proc/self/cmdline");
    CHECK(at[0] != 0, "cmdline");
    int pid = 0, ppid = 0, pgrp = 0, session = 0;
    char state = 0;
    at = strrchr(slurp("/proc/self/stat"), ')');
    CHECK(at != NULL && sscanf(at, ") %c %d %d %d", &state, &ppid, &pgrp, &session) == 4 && state == 'R' && ppid == getppid() &&
            pgrp == getpgrp() && session == getsid(0), "stat");
    int fields = 0;
    for (; at != NULL && *at; at++)
        fields += *at == ' ';
    CHECK(fields >= 40, "the fields of stat");
    static const char *const lines[] = {"Name:\t", "\nUmask:\t", "\nState:\tR (running)\n", "\nTgid:\t", "\nPid:\t", "\nPPid:\t",
        "\nTracerPid:\t0\n", "\nUid:\t", "\nGid:\t", "\nFDSize:\t", "\nGroups:\t", "\nVmSize:\t",
        "\nVmRSS:\t", "\nVmData:\t", "\nThreads:\t1\n", "\nSigQ:\t", "\nSigPnd:\t0", "\nSigBlk:\t0", "\nSigIgn:\t", "\nSigCgt:\t",
        "\nCapInh:\t", "\nCapPrm:\t", "\nCapEff:\t", "\nCapBnd:\t", "\nNoNewPrivs:\t", "\nSeccomp:\t",
        "\nCpus_allowed_list:\t", "\nvoluntary_ctxt_switches:\t"};
    at = slurp("/proc/self/status");
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++)
        CHECK(strstr(at, lines[i]) != NULL, lines[i]);
    CHECK((at = strstr(at, "\nPid:\t")) != NULL && atoi(at + 6) == getpid(), "its own id in status");
    pid = getpid();
    snprintf(text, sizeof(text), "/proc/%d/task/%d/comm", pid, pid);
    CHECK(strlen(slurp(text)) > 1, "a thread's name");

    // Every line of maps is a range, and the stack is in one.
    at = slurp("/proc/self/maps");
    unsigned long from, to;
    int inside = 0, broken = 0, stack = strstr(at, "[stack]") != NULL;
    for (char *line = strtok(at, "\n"); line != NULL; line = strtok(NULL, "\n")) {
        char modes[8];
        broken += sscanf(line, "%lx-%lx %4s", &from, &to, modes) != 3 || from >= to || strlen(modes) != 4;
        inside += from <= (unsigned long) &state && (unsigned long) &state < to;
    }
    CHECK(broken == 0 && inside == 1 && stack, "maps");

    static const struct { const char *path, *part; } files[] = {
        {"/proc/filesystems", "nodev\tproc\n"}, {"/proc/self/mounts", " /proc proc "}, {"/proc/self/mountinfo", " - proc "},
        {"/proc/mounts", " / "}, {"/proc/meminfo", "SwapFree:"},
        {"/proc/meminfo", "Buffers:"}, {"/proc/cpuinfo", "processor\t: 0\n"}, {"/proc/stat", "\nbtime "}, {"/proc/stat", "\ncpu0 "}, {"/proc/stat", "\nprocs_running "},
        {"/proc/version", "Linux version "}, {"/proc/uptime", "."}, {"/proc/loadavg", "/"},
        {"/proc/self/limits", "Max open files "}, {"/proc/self/limits", "Max core file size "}, {"/proc/self/cgroup", "::/"},
        {"/proc/net/dev", "    lo:"},
        {"/proc/self/statm", " "}, {"/proc/self/fdinfo/0", "flags:\t"},
        {"/proc/sys/kernel/ostype", "Linux\n"}, {"/proc/sys/kernel/osrelease", "."},
    };
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++)
        CHECK(strstr(slurp(files[i].path), files[i].part) != NULL, files[i].path);
    static const struct { const char *path; long long least; } numbers[] = {
        {"/proc/sys/kernel/pid_max", 1000}, {"/proc/sys/kernel/cap_last_cap", 30},
        {"/proc/sys/kernel/threads-max", 100}, {"/proc/sys/vm/overcommit_memory", 0}, {"/proc/sys/vm/max_map_count", 1000},
        {"/proc/sys/vm/swappiness", 0}, {"/proc/sys/fs/file-max", 1000}, {"/proc/sys/fs/nr_open", 1000},
        {"/proc/sys/fs/pipe-max-size", 65536}, {"/proc/sys/fs/inotify/max_user_watches", 1000},
        {"/proc/sys/fs/inotify/max_user_instances", 16},
        {"/proc/sys/kernel/shmmax", 1000}, {"/proc/self/oom_score_adj", -1000},
        {"/proc/self/oom_score", 0},
        {"/proc/sys/kernel/sched_rt_runtime_us", -1},
    };
    for (size_t i = 0; i < sizeof(numbers) / sizeof(numbers[0]); i++)
        CHECK(number(numbers[i].path) >= numbers[i].least, numbers[i].path);
    CHECK(sysconf(_SC_NPROCESSORS_ONLN) >= 1, "their number");
    // The processors' times, which top and htop show: ten numbers in each line,
    // and those of all together in the first.
    unsigned long long ticks[2][11] = {{0}};
    int shown = 0, whole = 1;
    char *stats = strdup(slurp("/proc/stat")), *rest = NULL;
    for (char *line = strtok_r(stats, "\n", &rest); line != NULL && strncmp(line, "cpu", 3) == 0; line = strtok_r(NULL, "\n", &rest), shown++) {
        unsigned long long t[10];
        whole &= sscanf(line + strcspn(line, " "), "%llu %llu %llu %llu %llu %llu %llu %llu %llu %llu",
                t, t + 1, t + 2, t + 3, t + 4, t + 5, t + 6, t + 7, t + 8, t + 9) == 10;
        for (int i = 0; whole && i < 10; i++)
            ticks[shown > 0][10] += t[i];
    }
    free(stats);
    CHECK(whole && shown == 1 + sysconf(_SC_NPROCESSORS_CONF) && ticks[0][10] > 0, "a line for each processor");
    CHECK(ticks[1][10] >= ticks[0][10] * 98 / 100 && ticks[1][10] <= ticks[0][10] * 102 / 100 + 100, "which add up to the first");
    int fd = open("/proc/self/auxv", O_RDONLY);
    unsigned long pair[2], size = 0;
    while (fd >= 0 && read(fd, pair, sizeof(pair)) == sizeof(pair) && pair[0] != 0)
        if (pair[0] == 6 /* AT_PAGESZ */)
            size = pair[1];
    close(fd);
    CHECK(size == (unsigned long) sysconf(_SC_PAGESIZE), "auxv");

    // statx, which Rust, Node, and ls use.
    struct file_status st, link;
    put("born", "12345");
    CHECK(file_status(AT_FDCWD, "born", 0, 0xfff, &st) == 0 &&
            (st.stx_mask & 0x7ff) == 0x7ff && st.stx_size == 5 && st.stx_nlink == 1 &&
            st.stx_uid == geteuid() && S_ISREG(st.stx_mode) && st.stx_blksize >= 512, "statx");
    stat("born", &a);
    CHECK(st.stx_ino == a.st_ino && st.stx_mtime.tv_sec == a.st_mtim.tv_sec && st.stx_mtime.tv_nsec == a.st_mtim.tv_nsec &&
            st.stx_ctime.tv_sec == a.st_ctim.tv_sec && st.stx_ctime.tv_nsec == a.st_ctim.tv_nsec, "as stat has it");
    CHECK((st.stx_mask & 0x800) && st.stx_btime.tv_sec <= a.st_ctim.tv_sec && st.stx_btime.tv_sec >= a.st_ctim.tv_sec - 5, "when it was made");
    struct timespec past[2] = {{.tv_sec = 1000000000}, {.tv_sec = 1000000000}};
    WORKS(utimensat(AT_FDCWD, "born", past, 0), "an older time");
    CHECK(file_status(AT_FDCWD, "born", 0, 0xfff, &link) == 0 && link.stx_mtime.tv_sec == 1000000000 && (link.stx_mask & 0x800) &&
            ((link.stx_btime.tv_sec == st.stx_btime.tv_sec && link.stx_btime.tv_nsec == st.stx_btime.tv_nsec) ||
                // The file system of a Mac takes the birth back to an older time.
                link.stx_btime.tv_sec == 1000000000), "does not change that");
    struct file_status aged = link;
    CHECK(file_status(AT_FDCWD, "born", 0, 0x7ff, &link) == 0 && !(link.stx_mask & 0x800), "which was not asked for");
    CHECK(file_status(AT_FDCWD, "/proc/self/status", 0, 0xfff, &link) == 0 && !(link.stx_mask & 0x800) && link.stx_btime.tv_sec == 0,
            "a file that was never made");
    fd = open("/dev/shm", O_TMPFILE | O_RDWR, 0600);
    if (fd >= 0)
        CHECK(file_status(fd, "", AT_EMPTY_PATH, 0xfff, &link) == 0 && (link.stx_mask & 0x800) &&
                link.stx_btime.tv_sec >= st.stx_btime.tv_sec - 1, "when one in memory was made");
    close(fd);
    WORKS(symlink("born", "alias"), "a link");
    CHECK(file_status(AT_FDCWD, "alias", AT_SYMLINK_NOFOLLOW, 0xfff, &link) == 0 && S_ISLNK(link.stx_mode) && link.stx_size == 4,
            "statx of a link");
    fd = open("born", O_RDONLY);
    CHECK(file_status(fd, "", AT_EMPTY_PATH, 0x801, &link) == 0 && link.stx_ino == st.stx_ino && (link.stx_mask & 0x800) &&
            link.stx_btime.tv_nsec == aged.stx_btime.tv_nsec, "statx by descriptor");
    FAILS(file_status(fd, "", 0, 1, &link), ENOENT, "without the flag");
    FAILS(file_status(AT_FDCWD, "born", 0x100000, 1, &link), EINVAL, "an unknown flag");
    FAILS(file_status(AT_FDCWD, "born", 0, 0x80000000U, &link), EINVAL, "an unknown field");
    CHECK(file_status(AT_FDCWD, "/dev/null", 0, 0x7ff, &link) == 0 && link.stx_rdev_major == 1 && link.stx_rdev_minor == 3,
            "the device of /dev/null");
    close(fd);
}

static int foreground(int fd) {
    pid_t group = -1;
    return ioctl(fd, TIOCGPGRP, &group) < 0 ? -errno : group;
}

static ssize_t from_terminal(int fd, char *text, size_t size, int ms) {
    size_t used = 0;
    while (used < size - 1 && ready(fd, POLLIN, ms) & POLLIN) {
        ssize_t n = read(fd, text + used, size - 1 - used);
        if (n <= 0)
            break;
        used += n;
    }
    text[used] = 0;
    return used;
}

static void shows(int fd, const char *expected, const char *what) {
    char text[256], clean[1024];
    size_t used = 0;
    from_terminal(fd, text, sizeof(text), 60);
    CHECK(strcmp(text, expected) == 0, what);
    if (strcmp(text, expected) == 0)
        return;
    for (char *c = text; *c; c++)
        used += snprintf(clean + used, sizeof(clean) - used, *c >= 32 && *c < 127 ? "%c" : "\\%03o", (unsigned char) *c);
    clean[used] = 0;
    printf("  got  %s\n", clean);
}

static void type(int fd, const char *text) {
    CHECK(write(fd, text, strlen(text)) == (ssize_t) strlen(text), "type");
}

static void gets_line(int fd, const char *expected, const char *what) {
    char text[256] = "";
    ssize_t n = ready(fd, POLLIN, 1000) & POLLIN ? read(fd, text, sizeof(text) - 1) : -1;
    CHECK(n == (ssize_t) strlen(expected) && memcmp(text, expected, n) == 0, what);
    if (n != (ssize_t) strlen(expected) || memcmp(text, expected, n) != 0)
        printf("  got %zd bytes, %s\n", n, text);
}

// The terminal as a line editor: what cat, sudo, and read get.
static void typing(int master, int slave) {
    struct termios t, old;
    char text[8192];
    WORKS(tcgetattr(slave, &old), "tcgetattr");
    CHECK(old.c_iflag == (ICRNL | IXON) && old.c_oflag == (OPOST | ONLCR) && (old.c_cflag & 0xffff) == 0277 /* B38400 CS8 CREAD */ &&
            old.c_lflag == (ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN), "the first settings");
    CHECK(old.c_cc[VINTR] == 3 && old.c_cc[VEOF] == 4 && old.c_cc[VERASE] == 127 && old.c_cc[VKILL] == 21 && old.c_cc[VWERASE] == 23 &&
            old.c_cc[VSUSP] == 26 && old.c_cc[VMIN] == 1 && old.c_cc[VTIME] == 0, "and characters");
    type(master, "ab\x7f" "c\r");
    shows(master, "ab\b \bc\r\n", "a letter rubbed out");
    gets_line(slave, "ac\n", "the line");
    type(master, "one two  \x17" "2\r");
    shows(master, "one two  \b \b\b \b\b \b\b \b\b \b2\r\n", "a word rubbed out");
    gets_line(slave, "one 2\n", "the line");
    type(master, "wrong\x15right\r");
    shows(master, "wrong\b \b\b \b\b \b\b \b\b \bright\r\n", "a line rubbed out");
    gets_line(slave, "right\n", "the line");
    type(master, "a\x16\x03" "b\r");
    shows(master, "a^\b^Cb\r\n", "a character taken as it is");
    gets_line(slave, "a\x03" "b\n", "the line");
    type(master, "\x01\x7f\t\r");
    shows(master, "^A\b \b\b \b\t\r\n", "a control character rubbed out");
    gets_line(slave, "\t\n", "the line");
    type(master, "par\x04");
    gets_line(slave, "par", "a line ended by control-D");
    type(master, "\x04");
    CHECK(ready(slave, POLLIN, 1000) == POLLIN && read(slave, text, 10) == 0, "the end of the input");
    from_terminal(master, text, sizeof(text), 30);

    int count = -1;
    type(master, "typed");
    nap(20);
    CHECK(ready(slave, POLLIN, 0) == 0 && ioctl(slave, FIONREAD, &count) == 0 && count == 0, "a line that has not ended");
    type(master, "\r");
    nap(20);
    CHECK(ioctl(slave, FIONREAD, &count) == 0 && count == 6 && read(slave, text, 2) == 2 && read(slave, text, 10) == 4, "in two reads");
    from_terminal(master, text, sizeof(text), 30);

    // Letters of several bytes, where the terminal knows of them.
    t = old, t.c_iflag |= IUTF8;
    WORKS(tcsetattr(slave, TCSANOW, &t), "IUTF8");
    type(master, "a\xc3\xa4\x7f\r");
    shows(master, "a\xc3\xa4\b \b\r\n", "a letter of two bytes rubbed out");
    gets_line(slave, "a\n", "the line");

    // A password: no echo but that of the end of the line.
    t = old, t.c_lflag &= ~ECHO, t.c_lflag |= ECHONL;
    WORKS(tcsetattr(slave, TCSAFLUSH, &t), "no echo");
    type(master, "secret\r");
    shows(master, "\r\n", "a hidden line");
    gets_line(slave, "secret\n", "which is read");

    // Single keys (read -n, less, and menus), still echoed and translated.
    t = old, t.c_lflag &= ~ICANON;
    WORKS(tcsetattr(slave, TCSANOW, &t), "single keys");
    type(master, "k\r");
    shows(master, "k\r\n", "their echo");
    CHECK(read(slave, text, 10) == 2 && text[0] == 'k' && text[1] == '\n', "with the end of a line");
    // Waits for a number of bytes and for a time.
    t.c_lflag &= ~ECHO, t.c_cc[VMIN] = 0, t.c_cc[VTIME] = 2;
    WORKS(tcsetattr(slave, TCSANOW, &t), "a time to wait");
    long long start = now_ms();
    CHECK(read(slave, text, 10) == 0 && now_ms() - start >= 150, "nothing comes");
    pid_t pid = fork();
    if (pid == 0) {
        nap(50);
        _exit(write(master, "z", 1) != 1);
    }
    t.c_cc[VTIME] = 50;
    tcsetattr(slave, TCSANOW, &t);
    start = now_ms();
    CHECK(read(slave, text, 10) == 1 && now_ms() - start < 3000, "something comes");
    status_of(pid);
    t.c_cc[VMIN] = 3, t.c_cc[VTIME] = 0;
    tcsetattr(slave, TCSANOW, &t);
    type(master, "12");
    nap(20);
    CHECK(ready(slave, POLLIN, 0) == 0, "two bytes of three");
    int again = open(ttyname(slave), O_RDWR | O_NONBLOCK | O_NOCTTY);
    CHECK(read(again, text, 10) == 2, "taken without a wait");
    FAILS(read(again, text, 10), EAGAIN, "and none left");
    type(master, "345");
    CHECK(ready(slave, POLLIN, 1000) == POLLIN && read(slave, text, 1) == 1 && read(again, text, 10) == 2, "one of three");
    t.c_cc[VMIN] = 0;
    tcsetattr(slave, TCSANOW, &t);
    CHECK(read(slave, text, 10) == 0 && read(again, text, 10) == 0, "no wait at all");

    // Keys typed while a program had the terminal in raw mode are a line for
    // the next one.
    cfmakeraw(&t);
    WORKS(tcsetattr(slave, TCSANOW, &t), "raw");
    type(master, "ahead\n");
    nap(20);
    tcsetattr(slave, TCSANOW, &old);
    CHECK(ready(slave, POLLIN, 1000) == POLLIN && read(slave, text, 64) == 6, "typed ahead");
    CHECK(from_terminal(master, text, sizeof(text), 30) == 0, "without an echo");
    type(master, "half");
    nap(20);
    t.c_cc[VMIN] = 1;
    tcsetattr(slave, TCSANOW, &t);
    CHECK(ready(slave, POLLIN, 1000) == POLLIN && read(slave, text, 64) == 4, "half a line, for a program in raw mode");
    from_terminal(master, text, sizeof(text), 30);
    tcsetattr(slave, TCSANOW, &old);
    type(master, "flushed\r");
    from_terminal(master, text, sizeof(text), 30);
    WORKS(tcflush(slave, TCIFLUSH), "tcflush");
    CHECK(ready(slave, POLLIN, 0) == 0, "drops what was typed");

    // A line longer than the terminal's buffer ends all the same.
    t = old, t.c_lflag &= ~ECHO;
    tcsetattr(slave, TCSANOW, &t);
    memset(text, 'L', 5000);
    text[5000] = '\r';
    pid = fork();
    if (pid == 0) {
        size_t sent = 0;
        while (sent < 5001) {
            ssize_t n = write(master, text + sent, 5001 - sent);
            if (n <= 0)
                _exit(1);
            sent += n;
        }
        _exit(0);
    }
    CHECK(status_of(pid) == 0 && ready(slave, POLLIN, 2000) == POLLIN && read(slave, text, sizeof(text)) == 4096 &&
            text[4095] == '\n' && text[4094] == 'L', "a line of 5000 letters");

    // Output: as the program wrote it, or with a carriage return.
    WORKS(write(slave, "a\nb", 3) != 3, "output");
    shows(master, "a\r\nb", "with a carriage return");
    t.c_oflag &= ~OPOST;
    tcsetattr(slave, TCSADRAIN, &t);
    WORKS(write(slave, "a\nb", 3) != 3, "output");
    shows(master, "a\nb", "as it is");
    WORKS(tcdrain(slave) | tcflow(slave, TCOON), "tcdrain and tcflow");
    close(again);

    // More than fits, without a wait: what was taken is what arrives, and the
    // terminal is writable again once it is read.
    tcsetattr(slave, TCSANOW, &old);
    again = open(ttyname(slave), O_RDWR | O_NONBLOCK | O_NOCTTY);
    static char much[300000], back[700000];
    for (size_t i = 0; i < sizeof(much); i++)
        much[i] = i % 71 == 70 ? '\n' : 'a' + i % 26;
    ssize_t taken = write(again, much, sizeof(much));
    CHECK(taken > 0 && taken < (ssize_t) sizeof(much), "a part of much");
    // Linux moves what was written to the master in the background, which can
    // make room again between the write and the poll: then once more.
    ssize_t more;
    int room = 0;
    for (int i = 0; i < 20; i++) {
        while ((more = write(again, much + taken, sizeof(much) - taken)) > 0)
            taken += more;
        if (more != -1 || errno != EAGAIN || (room = ready(again, POLLOUT, 0)) == 0)
            break;
        nap(10);
    }
    CHECK(more == -1 && errno == EAGAIN && room == 0, "until it is full");
    fcntl(master, F_SETFL, O_NONBLOCK);
    size_t arrived = 0;
    int full = 0;
    while (taken < (ssize_t) sizeof(much) || ready(master, POLLIN, 50) & POLLIN) {
        ssize_t n = read(master, back + arrived, 1000);
        if (n > 0)
            arrived += n;
        else if (errno != EAGAIN)
            break;
        if (taken < (ssize_t) sizeof(much) && ready(again, POLLOUT, 0) & POLLOUT) {
            n = write(again, much + taken, sizeof(much) - taken);
            if (n > 0)
                taken += n;
            else
                full++;
        }
    }
    size_t same = 0, k = 0;
    for (size_t i = 0; i < arrived; i++) {
        if (back[i] == '\r')
            continue;
        same += k < sizeof(much) && back[i] == much[k];
        k++;
    }
    CHECK(same == sizeof(much) && k == sizeof(much) && full < 5, "all of it, once");
    if (same != sizeof(much) || full >= 5)
        printf("  %zu of %zu bytes the same, %d writes refused\n", same, k, full);
    fcntl(master, F_SETFL, 0);
    close(again);
}

static int open_pty(char *name, size_t size) {
    int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC), number = -1;
    CHECK(master >= 0 && ioctl(master, TIOCGPTN, &number) == 0 && number >= 0, "a new terminal");
    int packets = -1;
    CHECK(ioctl(master, TIOCGPKT, &packets) == 0 && packets == 0, "not in packet mode");
    WORKS(grantpt(master), "grantpt");
    snprintf(name, size, "/dev/pts/%d", number);
    FAILS(open(name, O_RDWR | O_NOCTTY), EIO, "its slave before unlockpt");
    WORKS(unlockpt(master), "unlockpt");
    return master;
}

// tmux, sshd, and script: a session on a terminal of its own.
struct reads {
    int fd;
    size_t size;
    ssize_t got;
    int error;
    char text[64];
};

static void *read_once(void *arg) {
    struct reads *r = arg;
    r->got = read(r->fd, r->text, r->size);
    r->error = errno;
    return NULL;
}

// What the settings and the end of a terminal mean for a reader that sleeps.
static void sleeping_readers(void) {
    char name[64];
    int master = open_pty(name, sizeof(name)), slave = open(name, O_RDWR | O_NOCTTY);
    struct termios lines, keys;
    tcgetattr(slave, &lines);
    lines.c_lflag &= ~ECHO;
    WORKS(tcsetattr(slave, TCSANOW, &lines), "no echo");
    keys = lines;
    keys.c_lflag &= ~ICANON;
    keys.c_cc[VMIN] = 1, keys.c_cc[VTIME] = 0;

    // One that waits for a line gets what was typed once keys are read.
    pthread_t thread;
    struct reads r = {.fd = slave, .size = 10};
    pthread_create(&thread, NULL, read_once, &r);
    nap(50);
    type(master, "ab");
    nap(50);
    WORKS(tcsetattr(slave, TCSANOW, &keys), "read keys");
    pthread_join(thread, NULL);
    CHECK(r.got == 2 && memcmp(r.text, "ab", 2) == 0, "a reader that slept as ICANON went off");

    // One that slept before anything was typed goes on in the new way.
    WORKS(tcsetattr(slave, TCSANOW, &lines), "read lines");
    pthread_create(&thread, NULL, read_once, &r);
    nap(50);
    WORKS(tcsetattr(slave, TCSANOW, &keys), "read keys");
    nap(50);
    type(master, "c");
    pthread_join(thread, NULL);
    CHECK(r.got == 1 && r.text[0] == 'c', "a reader that slept before a key was typed");

    // And back: what waits is a line then.
    type(master, "de");
    nap(50);
    WORKS(tcsetattr(slave, TCSANOW, &lines), "read lines");
    CHECK(ready(slave, POLLIN, 1000) & POLLIN && read(slave, r.text, 10) == 2 && memcmp(r.text, "de", 2) == 0,
            "keys that waited as ICANON came on");

    // A line that is too long keeps its end.
    static char much[6000], back[6000];
    memset(much, 'a', sizeof(much));
    CHECK(write(master, much, sizeof(much)) == sizeof(much) && write(master, "\n", 1) == 1, "a long line");
    CHECK(read(slave, back, sizeof(back)) == 4096 && back[4094] == 'a' && back[4095] == '\n', "as much as fits");

    pthread_create(&thread, NULL, read_once, &r);
    nap(50);
    close(master);
    pthread_join(thread, NULL);
    CHECK(r.got == -1 && r.error == EIO, "a reader that slept as the master was closed");
    CHECK(read(slave, back, 1) == 0 && read(slave, back, 0) == 0, "one after it");
    FAILS(write(slave, "", 0), EIO, "a write of nothing");
    FAILS(tcflow(slave, TCOON), EIO, "tcflow");
    FAILS(ioctl(slave, 0x12345, 0), EIO, "an ioctl that is none");
    FAILS(tcsetpgrp(slave, getpgrp()), ENOTTY, "tcsetpgrp");
    close(slave);
}

// A program may hold both ends, and write before it reads.
static void both_ends(void) {
    char name[64];
    int master = open_pty(name, sizeof(name)), slave = open(name, O_RDWR | O_NOCTTY);
    static char out[10000], in[20000];
    for (int round = 0; round < 3; round++) {
        for (size_t i = 0; i < sizeof(out); i++)
            out[i] = 'a' + (i + round) % 26;
        CHECK(write(slave, out, 5000) == 5000, "a write of 5000 bytes that nobody reads yet");
        CHECK(write(slave, out + 5000, 1000) == 1000, "and more");
        size_t got = 0;
        // In uneven pieces, with more written meanwhile.
        for (size_t size = 1; got < 7000; size = size * 3 % 1021 + 1) {
            if (got == 0 && size == 1)
                CHECK(write(slave, out + 6000, 1000) == 1000, "more again");
            ssize_t n = read(master, in + got, size);
            if (n <= 0)
                break;
            got += (size_t) n;
        }
        CHECK(got == 7000 && memcmp(in, out, got) == 0, "all of it arrives");
    }
    // It ends somewhere, and there is room again after a read.
    fcntl(slave, F_SETFL, O_NONBLOCK);
    size_t written = 0;
    ssize_t n;
    while ((n = write(slave, out, sizeof(out))) > 0 && written < 1 << 20)
        written += (size_t) n;
    CHECK(n == -1 && errno == EAGAIN && written >= 5000 && written <= 1 << 17, "a full terminal");
    CHECK(!(ready(slave, POLLOUT, 0) & POLLOUT), "poll of a full terminal");
    size_t back = 0;
    while (back < written && (n = read(master, in, sizeof(in))) > 0)
        back += (size_t) n;
    CHECK(back == written, "what was written");
    CHECK(ready(slave, POLLOUT, 1000) == POLLOUT, "room again");
    close(slave), close(master);
}

// Job control asked for at the master is about the terminal.
static void from_the_master(void) {
    char name[64];
    int master = open_pty(name, sizeof(name));
    int on = 1, off = 0, locked = -1;
    CHECK(ioctl(master, 0x40045431, &on) == 0 && ioctl(master, 0x80045439, &locked) == 0 && locked == 1, "TIOCGPTLCK");
    CHECK(ioctl(master, 0x40045431, &off) == 0 && ioctl(master, 0x80045439, &locked) == 0 && locked == 0, "unlocked");
    pid_t pid = fork();
    if (pid == 0) {
        int before = failures;
        char c;
        setsid();
        FAILS(tcsetpgrp(master, getpid()), ENOTTY, "tcsetpgrp of no terminal of this session");
        int only = open(name, O_WRONLY | O_NOCTTY), slave = open(name, O_RDWR | O_NOCTTY);
        if (geteuid() != 0)
            FAILS(ioctl(only, TIOCSCTTY, 0), EPERM, "take one that cannot be read");
        WORKS(ioctl(master, TIOCSCTTY, 0), "take the terminal by its master");
        CHECK(tcgetsid(slave) == getpid() && foreground(slave) == getpid() && foreground(master) == getpid(), "it is this session's");
        CHECK(open("/dev/tty", O_RDWR) >= 0, "/dev/tty");
        // Another session cannot take it, by either end.
        pid_t other = fork();
        if (other == 0) {
            setsid();
            int bad = ioctl(master, TIOCSCTTY, 0) != -1 || ioctl(slave, TIOCSCTTY, 0) != -1;
            bad |= tcsetpgrp(master, getpid()) != -1 || errno != ENOTTY;
            _exit(bad);
        }
        CHECK(status_of(other) == 0, "another session");
        FAILS(tcsetpgrp(master, 999999), ESRCH, "a group that is not there");
        FAILS(tcsetpgrp(master, getppid()), EPERM, "one of another session");
        FAILS(ioctl(master, TIOCNOTTY), ENOTTY, "TIOCNOTTY of the master");

        // A process that leads no group will do.
        pid_t child = fork();
        if (child == 0) {
            pause();
            _exit(0);
        }
        CHECK(tcsetpgrp(slave, child) == 0 && foreground(slave) == child, "a process that leads no group");
        signal(SIGTTOU, SIG_IGN);
        CHECK(tcsetpgrp(master, getpid()) == 0 && foreground(slave) == getpid(), "tcsetpgrp by the master");
        signal(SIGTTOU, SIG_DFL);
        kill(child, SIGKILL);
        status_of(child);

        FAILS(ioctl(master, 0x40045436, SIGHUP), EINVAL, "TIOCSIG with another signal");
        catch(SIGINT, SA_RESTART);
        seen[SIGINT] = 0;
        WORKS(ioctl(master, 0x40045436, SIGINT), "TIOCSIG");
        for (int i = 0; i < 100 && seen[SIGINT] == 0; i++)
            nap(10);
        CHECK(seen[SIGINT] == 1, "its signal");

        // A background job: what stops it and what does not.
        for (int i = 0; i < 4; i++) {
            child = fork();
            if (child == 0) {
                setpgid(0, 0);
                signal(SIGTTOU, SIG_DFL);
                _exit(i == 0 ? tcdrain(master) != 0 : i == 1 ? tcflow(master, TCOON) != 0 :
                        i == 2 ? read(slave, &c, 0) != 0 : tcdrain(slave) != 0);
            }
            setpgid(child, child);
            int status;
            waitpid(child, &status, WUNTRACED);
            CHECK(i < 2 ? status == 0 : WIFSTOPPED(status) && WSTOPSIG(status) == (i == 2 ? SIGTTIN : SIGTTOU),
                    "a call of a background job");
            if (WIFSTOPPED(status)) {
                kill(child, SIGKILL);
                status_of(child);
            }
        }

        // The signal of a terminal that is given up comes from who gives it.
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGHUP);
        sigprocmask(SIG_BLOCK, &set, NULL);
        siginfo_t info;
        struct timespec limit = {5, 0};
        WORKS(ioctl(slave, TIOCNOTTY), "TIOCNOTTY");
        CHECK(sigtimedwait(&set, &info, &limit) == SIGHUP && info.si_code == SI_USER && info.si_pid == getpid(), "its SIGHUP");
        _exit(failures != before);
    }
    CHECK(status_of(pid) == 0, "job control from the master");
    close(master);
}

static void terminals(void) {
    sleeping_readers();
    both_ends();
    from_the_master();
    char name[64], text[256];
    int master = open_pty(name, sizeof(name));
    int slave = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC), file = open("plain", O_RDWR | O_CREAT, 0600);
    CHECK(slave >= 0 && isatty(slave) && isatty(master) && !isatty(file) && errno == ENOTTY, "isatty");
    CHECK(ttyname(slave) != NULL && strcmp(ttyname(slave), name) == 0, "ttyname");
    int peer = ioctl(master, TIOCGPTPEER, O_RDWR | O_NOCTTY | O_CLOEXEC);
    CHECK(peer >= 0 && ttyname(peer) != NULL && strcmp(ttyname(peer), name) == 0 && fcntl(peer, F_GETFD) == FD_CLOEXEC, "TIOCGPTPEER");
    close(peer);
    struct stat st;
    CHECK(fstat(slave, &st) == 0 && S_ISCHR(st.st_mode) && major(st.st_rdev) == 136 && (st.st_mode & 0600) == 0600, "its node");
    typing(master, slave);
    FAILS(foreground(slave) >= 0 ? 0 : (errno = -foreground(slave), -1), ENOTTY, "not the terminal of this program");
    FAILS(ioctl(slave, TIOCSCTTY, 0), EPERM, "nor can it be: it leads no session");

    int up[2], down[2];
    WORKS(pipe(up) | pipe(down), "pipes");
    pid_t shell = fork();
    if (shell == 0) {
        int before = failures;
        char c;
        close(master), close(up[0]), close(down[1]);
        CHECK(setsid() == getpid() && setsid() == -1 && errno == EPERM, "setsid");
        FAILS(open("/dev/tty", O_RDWR), ENXIO, "a session without a terminal");
        WORKS(ioctl(slave, TIOCSCTTY, 0), "take the terminal");
        CHECK(tcgetsid(slave) == getpid() && foreground(slave) == getpid(), "its session and foreground group");
        int tty = open("/dev/tty", O_RDWR | O_CLOEXEC);
        CHECK(tty >= 0 && isatty(tty) && foreground(tty) == getpid(), "/dev/tty");
        catch(SIGWINCH, SA_RESTART);
        catch(SIGTTOU, SA_RESTART);
        CHECK(write(up[1], "r", 1) == 1 && read(down[0], &c, 1) == 1, "the size changes");
        for (int i = 0; i < 100 && seen[SIGWINCH] == 0; i++)
            nap(10);
        struct winsize size;
        CHECK(seen[SIGWINCH] == 1 && ioctl(tty, TIOCGWINSZ, &size) == 0 && size.ws_row == 40 && size.ws_col == 132 &&
                size.ws_xpixel == 1320, "SIGWINCH and the size");
        CHECK(write(up[1], "r", 1) == 1 && read(down[0], &c, 1) == 1, "the same size again");
        nap(50);
        CHECK(seen[SIGWINCH] == 1, "no signal for it");

        // A job of two processes in the foreground, stopped by control-Z.
        pid_t job = fork();
        if (job == 0) {
            setpgid(0, 0);
            signal(SIGTTOU, SIG_IGN);
            tcsetpgrp(tty, getpid());
            signal(SIGTTOU, SIG_DFL);
            if (fork() == 0) {
                pause();
                _exit(0);
            }
            if (write(up[1], "j", 1) != 1)
                _exit(1);
            pause();
            _exit(0);
        }
        setpgid(job, job);
        int status;
        CHECK(waitpid(job, &status, WUNTRACED) == job && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTSTP, "control-Z");
        CHECK(foreground(tty) == job, "the job is still in the foreground");
        seen[SIGTTOU] = 0;
        errno = 0;
        signal(SIGTTOU, SIG_IGN);
        WORKS(tcsetpgrp(tty, getpgrp()), "the shell takes the terminal back");
        struct termios t;
        WORKS(tcgetattr(tty, &t) | tcsetattr(tty, TCSADRAIN, &t), "and its settings");
        WORKS(kill(-job, SIGCONT), "bg");
        CHECK(waitpid(job, &status, WCONTINUED) == job && WIFCONTINUED(status), "goes on");
        WORKS(tcsetpgrp(tty, job), "fg");
        CHECK(write(up[1], "f", 1) == 1, "tell");
        CHECK(waitpid(job, &status, 0) == job && WIFSIGNALED(status) && WTERMSIG(status) == SIGINT, "control-C");
        WORKS(tcsetpgrp(tty, getpgrp()), "the shell again");
        FAILS(tcsetpgrp(tty, 999999), ESRCH, "a group that is not there");
        // A job in the background that reads the terminal stops.
        job = fork();
        if (job == 0) {
            setpgid(0, 0);
            signal(SIGTTOU, SIG_DFL);
            _exit(read(tty, &c, 1) != 1);
        }
        setpgid(job, job);
        CHECK(waitpid(job, &status, WUNTRACED) == job && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTTIN, "a background read");
        kill(-job, SIGKILL);
        status_of(job);
        // Output of a background job is let through.
        job = fork();
        if (job == 0) {
            setpgid(0, 0);
            _exit(write(tty, "bg", 2) != 2);
        }
        CHECK(status_of(job) == 0, "a background write");

        // The terminal goes away.
        catch(SIGHUP, SA_RESTART);
        ssize_t n;
        CHECK(write(up[1], "h", 1) == 1 && ((n = read(tty, &c, 1)) == 0 || errno == EIO) && n <= 0, "the end of the terminal");
        // Linux wakes the reader first, with EIO, and hangs up after that:
        // from the signal on, a read gives the end of the file.
        for (int i = 0; i < 500 && seen[SIGHUP] == 0; i++)
            nap(10);
        CHECK(seen[SIGHUP] == 1, "SIGHUP");
        CHECK(read(tty, &c, 1) == 0, "the end of the file after it");
        FAILS(write(tty, "x", 1), EIO, "write to it");
        CHECK(ready(slave, POLLIN, 0) & POLLHUP, "poll it");
        CHECK(seen[SIGHUP] == 1, "no second SIGHUP");
        _exit(failures != before);
    }
    close(slave), close(up[1]), close(down[0]);
    char c;
    CHECK(read(up[0], &c, 1) == 1, "the shell");
    struct winsize size = {.ws_row = 40, .ws_col = 132, .ws_xpixel = 1320, .ws_ypixel = 800}, back;
    WORKS(ioctl(master, TIOCSWINSZ, &size), "TIOCSWINSZ");
    CHECK(ioctl(master, TIOCGWINSZ, &back) == 0 && memcmp(&size, &back, sizeof(size)) == 0, "read back");
    CHECK(write(down[1], "g", 1) == 1 && read(up[0], &c, 1) == 1, "seen");
    WORKS(ioctl(master, TIOCSWINSZ, &size), "the same again");
    CHECK(write(down[1], "g", 1) == 1 && read(up[0], &c, 1) == 1 && c == 'j', "a job runs");
    type(master, "\x1a");
    shows(master, "^Z", "the echo of control-Z");
    CHECK(read(up[0], &c, 1) == 1 && c == 'f' && foreground(master) > 0, "the foreground group from outside");
    type(master, "\x03");
    CHECK(read(up[0], &c, 1) == 1 && c == 'h', "the shell is done");
    from_terminal(master, text, sizeof(text), 50);
    CHECK(strcmp(text, "^Cbg") == 0, "what it wrote");
    close(master);
    CHECK(status_of(shell) == 0, "the shell's own checks");

    // The last program on a terminal ends: what it wrote, then the end.
    master = open_pty(name, sizeof(name));
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        slave = open(name, O_RDWR); // which makes it the session's terminal
        _exit(foreground(slave) != getpid() || write(slave, "bye\n", 4) != 4);
    }
    CHECK(status_of(pid) == 0, "opened without O_NOCTTY");
    CHECK(ready(master, POLLIN, 1000) == (POLLIN | POLLHUP), "its last words are there");
    // Linux can hand them over in two pieces.
    size_t words = 0;
    ssize_t piece;
    while ((piece = read(master, text + words, 64)) > 0 && words < 64)
        words += piece;
    CHECK(piece == -1 && errno == EIO, "then nobody is there");
    CHECK(words == 5 && memcmp(text, "bye\r\n", 5) == 0, "its last words");
    CHECK(ready(master, POLLIN, 0) == POLLHUP, "poll tells it too");
    // It works again when another program opens it.
    slave = open(name, O_RDWR | O_NOCTTY);
    CHECK(ready(master, POLLIN, 0) == 0 && write(slave, "x", 1) == 1 && read(master, text, 64) == 1, "opened again");

    // The terminal is closed while a program waits to write to it.
    pid = fork();
    if (pid == 0) {
        close(master);
        static char much[1 << 17];
        ssize_t n;
        while ((n = write(slave, much, sizeof(much))) > 0)
            ;
        _exit(n == -1 && errno == EIO ? 0 : 1);
    }
    nap(150);
    close(master);
    CHECK(status_of(pid) == 0, "a writer whose terminal is closed");
    CHECK(access(name, F_OK) == -1 && errno == ENOENT, "its name is gone");
    close(slave), close(file);

    // A daemon gives its terminal up.
    master = open_pty(name, sizeof(name));
    pid = fork();
    if (pid == 0) {
        setsid();
        slave = open(name, O_RDWR);
        signal(SIGHUP, SIG_IGN);
        int before = failures;
        int tty = open("/dev/tty", O_RDWR);
        WORKS(ioctl(tty, TIOCNOTTY), "TIOCNOTTY");
        FAILS(open("/dev/tty", O_RDWR), ENXIO, "no terminal any more");
        FAILS(ioctl(slave, TIOCNOTTY), ENOTTY, "nor to give up");
        _exit(failures != before);
    }
    CHECK(status_of(pid) == 0, "the daemon's own checks");
    close(master);
}

// A new file in a folder that gives it a group its maker is not in.
struct wanted { uint64_t flags, mode, resolve; };
static void made(const char *dir, int way, mode_t mode, mode_t kept, const char *what) {
    static const char *ways[] = {"creat", "openat2", "O_TMPFILE", "mknod", "mkfifo"};
    char path[256], text[128];
    snprintf(path, sizeof(path), "%s/new", dir);
    int fd = -1, res = 0;
    if (way == 0) {
        fd = res = creat(path, mode);
    } else if (way == 1) {
        struct wanted how = {.flags = O_WRONLY | O_CREAT | O_EXCL, .mode = mode};
        fd = res = syscall(437, AT_FDCWD, path, &how, sizeof(how));
    } else if (way == 2) {
        fd = res = open(dir, O_TMPFILE | O_RDWR, mode);
        if (fd < 0 && errno == EOPNOTSUPP)
            return;
    } else {
        res = mknod(path, (way == 3 ? S_IFREG : S_IFIFO) | mode, 0);
    }
    struct stat st = {0};
    snprintf(text, sizeof(text), "%s of a file with %04o, %s", ways[way], (unsigned) mode, what);
    CHECK(res >= 0 && (fd >= 0 ? fstat(fd, &st) : lstat(path, &st)) == 0 && (st.st_mode & 07777) == kept, text);
    if (res >= 0 && (st.st_mode & 07777) != kept)
        printf("  got %04o in %s\n", (unsigned) st.st_mode & 07777, dir);
    if (fd >= 0)
        close(fd);
    unlink(path);
}
static void groups(void) {
    if (geteuid() != 0)
        return; // Only root can give a folder to another group.
    static const char *places[] = {".", "/dev/shm", "/tmp"};
    for (size_t i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
        char dir[128], plain[128];
        snprintf(dir, sizeof(dir), "%s/setgid.%d", places[i], getpid());
        snprintf(plain, sizeof(plain), "%s/plain.%d", places[i], getpid());
        if (mkdir(dir, 0777) != 0 || mkdir(plain, 0777) != 0)
            continue;
        WORKS(chown(dir, 0, 7) | chmod(dir, 02777) | chmod(plain, 0777), "a folder of another group");
        pid_t pid = fork();
        if (pid == 0) {
            int before = failures;
            WORKS(chdir(places[i]) | setgroups(0, NULL) | setresgid(65534, 65534, 65534) | setresuid(65534, 65534, 65534), "an ordinary user");
            for (int way = 0; way < 5; way++) {
                umask(0);
                made(strrchr(dir, '/') + 1, way, 02777, 0777, "whose group is another");
                made(strrchr(dir, '/') + 1, way, 02767, 02767, "which the group cannot run");
                made(strrchr(plain, '/') + 1, way, 02777, 02777, "in the maker's own group");
                umask(010);
                made(strrchr(dir, '/') + 1, way, 02777, 0767, "whose umask takes the group's execution");
                made(strrchr(dir, '/') + 1, way, 02767, 02767, "which had none, with that umask");
            }
            _exit(failures != before);
        }
        CHECK(status_of(pid) == 0, "new files in a setgid folder");
        pid = fork();
        if (pid == 0) {
            gid_t seven = 7;
            int before = failures;
            WORKS(chdir(places[i]) | setgroups(1, &seven) | setresgid(65534, 65534, 65534) | setresuid(65534, 65534, 65534), "a member");
            umask(010);
            for (int way = 0; way < 5; way++)
                made(strrchr(dir, '/') + 1, way, 02777, 02767, "made by a member of the group");
            _exit(failures != before);
        }
        CHECK(status_of(pid) == 0, "new files of a member");
        rmdir(dir), rmdir(plain);
    }
}

static struct sockaddr_un unix_name(const char *path) {
    struct sockaddr_un name = {.sun_family = AF_UNIX};
    strcpy(name.sun_path, path);
    return name;
}

// recvmsg into size bytes, with the flags the message came with and one
// descriptor, or -1.
static ssize_t take(int fd, void *buf, size_t size, int flags, int *got, int *passed) {
    struct iovec to = {buf, size};
    union { char space[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } control;
    struct msghdr msg = {.msg_iov = &to, .msg_iovlen = 1, .msg_control = &control, .msg_controllen = sizeof(control)};
    ssize_t n = recvmsg(fd, &msg, flags);
    *got = n < 0 ? 0 : msg.msg_flags;
    if (passed != NULL) {
        struct cmsghdr *head = n < 0 ? NULL : CMSG_FIRSTHDR(&msg);
        *passed = -1;
        if (head != NULL && head->cmsg_type == SCM_RIGHTS)
            memcpy(passed, CMSG_DATA(head), sizeof(int));
    }
    return n;
}

// Records of many lengths, each of one byte value: a reader that gets parts of
// two, or a part of one, sees it.
#define RECORDS 1500
static size_t record_size(int i) {
    return i % 7 == 0 ? 0 : i % 50 == 1 ? 150000 : (size_t) i * 37 % 9000 + 1;
}
static void *write_records(void *fd) {
    static char data[2][150000];
    static atomic_int threads;
    char *mine = data[atomic_fetch_add(&threads, 1) % 2];
    for (int i = 0; i < RECORDS; i++) {
        memset(mine, 'a' + i % 26, record_size(i));
        if (send((int) (intptr_t) fd, mine, record_size(i), 0) != (ssize_t) record_size(i))
            return "failed";
    }
    return NULL;
}

// Sockets that keep messages apart: conmon and runc, Rust's spawn, udev, and
// everything that sends datagrams.
static void records(void) {
    static char big[300000];
    int pair[2], flags, passed;
    char text[64];
    WORKS(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair), "a pair that keeps records");
    CHECK(send(pair[0], "hello", 5, 0) == 5 && send(pair[0], "", 0, 0) == 0 && send(pair[0], "xy", 2, 0) == 2 &&
            write(pair[0], "zzz", 3) == 3, "four records");
    int waiting = 0;
    CHECK(ioctl(pair[1], FIONREAD, &waiting) == 0 && waiting == 10, "the bytes in all of them");
    CHECK(recv(pair[1], text, 2, 0) == 2 && memcmp(text, "he", 2) == 0, "the rest of a record is dropped");
    CHECK(take(pair[1], text, 9, 0, &flags, NULL) == 0 && flags == 0, "an empty record");
    CHECK(take(pair[1], text, 1, 0, &flags, NULL) == 1 && text[0] == 'x' && flags == MSG_TRUNC, "a record that was cut");
    CHECK(recv(pair[1], text, 1, MSG_PEEK | MSG_TRUNC) == 3 && recv(pair[1], text, 9, MSG_PEEK) == 3 &&
            read(pair[1], text, 9) == 3 && memcmp(text, "zzz", 3) == 0, "looked at before it is read");
    FAILS(recv(pair[1], text, 9, MSG_DONTWAIT), EAGAIN, "nothing is left");
    struct sockaddr_un nowhere = unix_name("nowhere");
    CHECK(sendto(pair[0], "q", 1, 0, (void *) &nowhere, sizeof(nowhere)) == 1 && recv(pair[1], text, 9, 0) == 1,
            "an address is not looked at");
    FAILS(send(pair[0], "1", 1, MSG_OOB), EOPNOTSUPP, "no urgent records");
    FAILS(send(pair[0], big, sizeof(big), 0), EMSGSIZE, "a record too large");
    struct iovec parts[3] = {{"ab", 2}, {"", 0}, {"cde", 3}}, into[2] = {{text, 1}, {text + 10, 9}};
    CHECK(writev(pair[0], parts, 3) == 5 && readv(pair[1], into, 2) == 5 && text[0] == 'a' && memcmp(text + 10, "bcde", 4) == 0,
            "one record from parts, into parts");

    // Until there is no room: each comes out whole, and there is room again.
    WORKS(fcntl(pair[0], F_SETFL, O_NONBLOCK), "a sender that does not wait");
    int sent = 0, whole = 0;
    ssize_t n;
    for (;; sent++) {
        memset(big, 'a' + sent % 26, 30000);
        if (send(pair[0], big, 30000, 0) != 30000)
            break;
    }
    CHECK(errno == EAGAIN && sent > 2 && sent < 100, "a full socket");
    struct pollfd room = {.fd = pair[0], .events = POLLOUT};
    CHECK(poll(&room, 1, 0) == 0, "is not writable");
    for (; whole < sent; whole++) {
        n = recv(pair[1], big, sizeof(big), MSG_DONTWAIT);
        if (n != 30000 || big[0] != 'a' + whole % 26 || big[n - 1] != big[0] || memcmp(big, big + 1, n - 1) != 0)
            break;
    }
    CHECK(whole == sent, "every record that was sent");
    FAILS(recv(pair[1], text, 9, MSG_DONTWAIT), EAGAIN, "and no more");
    CHECK(poll(&room, 1, 1000) == 1 && send(pair[0], big, 150000, 0) == 150000 && send(pair[0], "e", 1, 0) == 1 &&
            recv(pair[1], text, 3, 0) == 3 && recv(pair[1], text, 3, 0) == 1, "room again");
    WORKS(fcntl(pair[0], F_SETFL, 0), "a sender that waits");

    // A descriptor with a large record.
    int pipes[2];
    WORKS(pipe(pipes), "a pipe");
    union { char space[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } control = {{0}};
    struct iovec from = {big, 100000};
    struct msghdr msg = {.msg_iov = &from, .msg_iovlen = 1, .msg_control = &control, .msg_controllen = sizeof(control)};
    struct cmsghdr *head = CMSG_FIRSTHDR(&msg);
    head->cmsg_level = SOL_SOCKET;
    head->cmsg_type = SCM_RIGHTS;
    head->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(head), &pipes[1], sizeof(int));
    memset(big, 'f', 100000);
    CHECK(sendmsg(pair[0], &msg, 0) == 100000 && send(pair[0], "next", 4, 0) == 4, "a descriptor and a large record");
    memset(big, 0, sizeof(big));
    CHECK(take(pair[1], big, sizeof(big), 0, &flags, &passed) == 100000 && passed >= 0 && big[99999] == 'f' && big[100000] == 0,
            "come together");
    CHECK(write(passed, "p", 1) == 1 && read(pipes[0], text, 1) == 1, "and the descriptor works");
    CHECK(take(pair[1], text, 9, 0, &flags, &passed) == 4 && passed < 0, "the next has none");

    // Two writers that wait, and one reader.
    pthread_t writers[2];
    for (int i = 0; i < 2; i++)
        pthread_create(&writers[i], NULL, write_records, (void *) (intptr_t) pair[0]);
    long total = 0, expected = 0;
    int bad = 0;
    for (int i = 0; i < RECORDS; i++)
        expected += 2 * (long) record_size(i);
    for (int i = 0; i < 2 * RECORDS; i++) {
        n = recv(pair[1], big, sizeof(big), 0);
        if (n < 0 || (n > 1 && memcmp(big, big + 1, n - 1) != 0))
            bad++;
        total += n;
    }
    for (int i = 0; i < 2; i++) {
        void *result;
        pthread_join(writers[i], &result);
        CHECK(result == NULL, "a writer");
    }
    CHECK(bad == 0 && total == expected, "records of two writers stay whole");

    CHECK(send(pair[0], "last", 4, 0) == 4, "sent before the end");
    close(pair[0]);
    CHECK(recv(pair[1], text, 9, 0) == 4 && recv(pair[1], text, 9, 0) == 0 && recv(pair[1], text, 9, 0) == 0, "then the end");
    FAILS(send(pair[1], "1", 1, MSG_NOSIGNAL), EPIPE, "nobody to send to");
    close(pair[1]);
    int alone = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    FAILS(recv(alone, text, 9, 0), ENOTCONN, "not connected");
    FAILS(send(alone, "1", 1, 0), ENOTCONN, "nor to send");
    close(alone);

    // Records over a connection, sent before it is accepted.
    struct sockaddr_un name = unix_name("records");
    int listener = socket(AF_UNIX, SOCK_SEQPACKET, 0), client = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    WORKS(bind(listener, (void *) &name, sizeof(name)), "a name");
    WORKS(listen(listener, 4), "a listener");
    WORKS(connect(client, (void *) &name, sizeof(name)), "a client");
    CHECK(send(client, "one", 3, 0) == 3 && send(client, "two!", 4, 0) == 4, "sent at once");
    int server = accept(listener, NULL, NULL);
    CHECK(server >= 0 && recv(server, text, 9, 0) == 3 && recv(server, text, 9, 0) == 4, "arrive apart");

    // A socket of another type at the name.
    static const int types[] = {SOCK_STREAM, SOCK_DGRAM};
    for (int i = 0; i < 2; i++) {
        int other = socket(AF_UNIX, types[i], 0);
        FAILS(connect(other, (void *) &name, sizeof(name)), EPROTOTYPE, "connect to another type");
        if (types[i] == SOCK_DGRAM)
            FAILS(sendto(other, "1", 1, 0, (void *) &name, sizeof(name)), EPROTOTYPE, "send to another type");
        close(other);
    }
    FAILS(bind(listener, (void *) &name, sizeof(name)), EADDRINUSE, "the same name again");
    FAILS(bind(listener, (void *) &nowhere, sizeof(nowhere)), EINVAL, "a second name");
    FAILS(access("nowhere", F_OK), ENOENT, "is not made");
    close(listener);
    close(client);
    close(server);

    // A name given after the two were connected.
    static const int kinds[] = {SOCK_STREAM, SOCK_SEQPACKET, SOCK_DGRAM};
    for (int i = 0; i < 3; i++) {
        struct sockaddr_un seen;
        char late[16];
        snprintf(late, sizeof(late), "late%d", i);
        name = unix_name(late);
        socklen_t full = offsetof(struct sockaddr_un, sun_path) + strlen(late) + 1, len = sizeof(seen);
        WORKS(socketpair(AF_UNIX, kinds[i], 0, pair), "a pair");
        CHECK(getpeername(pair[1], (void *) &seen, &len) == 0 && len == 2, "no name yet");
        CHECK(send(pair[0], "1", 1, 0) == 1 && (len = sizeof(seen), recvfrom(pair[1], text, 1, 0, (void *) &seen, &len)) == 1 &&
                len == 0, "nor of the sender");
        WORKS(bind(pair[0], (void *) &name, full), "a late name");
        len = sizeof(seen);
        CHECK(getpeername(pair[1], (void *) &seen, &len) == 0 && len == full && strcmp(seen.sun_path, late) == 0, "is the peer's");
        len = sizeof(seen);
        CHECK(send(pair[0], "1", 1, 0) == 1 && recvfrom(pair[1], text, 1, 0, (void *) &seen, &len) == 1 && len == full &&
                strcmp(seen.sun_path, late) == 0, "and the sender's");
        close(pair[0]);
        close(pair[1]);
    }

    // The length of a message that was cut, and nothing past the buffer.
    WORKS(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair), "datagrams");
    memset(big, 'd', 60000);
    CHECK(send(pair[0], big, 60000, 0) == 60000, "a large one");
    char *small = mmap(NULL, 3 * getpagesize(), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(small, 'g', 3 * getpagesize());
    CHECK(recvfrom(pair[1], small, 1000, MSG_PEEK | MSG_TRUNC | MSG_DONTWAIT, NULL, NULL) == 60000 &&
            small[999] == 'd' && small[1000] == 'g' && small[3 * getpagesize() - 1] == 'g', "its length, and what fits");
    memset(small, 'g', 1000);
    CHECK(take(pair[1], small, 1000, MSG_TRUNC, &flags, NULL) == 60000 && flags == MSG_TRUNC &&
            small[999] == 'd' && small[1000] == 'g', "also with recvmsg");
    munmap(small, 3 * getpagesize());
    close(pair[0]);
    close(pair[1]);

    // TCP throws the bytes away instead.
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(at);
    listener = socket(AF_INET, SOCK_STREAM, 0);
    client = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(bind(listener, (void *) &at, len) == 0 && listen(listener, 1) == 0 && getsockname(listener, (void *) &at, &len) == 0 &&
            connect(client, (void *) &at, len) == 0 && (server = accept(listener, NULL, NULL)) >= 0 &&
            send(client, "abc", 3, 0) == 3, "a connection");
    memset(text, 'g', sizeof(text));
    CHECK(recv(server, text, 2, MSG_TRUNC) == 2 && text[0] == 'g' && text[1] == 'g', "two bytes thrown away");
    CHECK(recv(server, text, 9, 0) == 1 && text[0] == 'c', "the third");
    close(listener);
    close(client);
    close(server);

    // A datagram socket shut down for reading.
    at.sin_port = 0;
    int udp = socket(AF_INET, SOCK_DGRAM, 0);
    WORKS(bind(udp, (void *) &at, len), "a port");
    FAILS(shutdown(udp, SHUT_RD), ENOTCONN, "shutdown without a peer");
    CHECK(recv(udp, text, 9, 0) == 0 && take(udp, text, 9, 0, &flags, NULL) == 0 && read(udp, text, 9) == 0,
            "ends the reads all the same");
    FAILS(recv(udp, text, 9, MSG_DONTWAIT), EAGAIN, "but not one that does not wait");
    close(udp);
}

// Each part runs in a process of its own, in a folder of its own, so that one
// that hangs or crashes hides nothing of the others.
static void part(const char *name, void (*run)(void)) {
    pid_t pid = fork();
    if (pid == 0) {
        WORKS(mkdir(name, 0755) | chdir(name), "a folder for the checks");
        failures = 0;
        alarm(30);
        run();
        _exit(failures != 0);
    }
    int status = status_of(pid);
    if (WIFSIGNALED(status))
        printf("FAIL %s ended by signal %d\n", name, WTERMSIG(status));
    else if (status != 0)
        printf("FAIL in %s\n", name);
    failures += status != 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "status") == 0)
        return spawned(argc);
    setvbuf(stdout, NULL, _IOLBF, 0);
    // The parts count descriptors and look at signals: nothing of the caller's.
    signal(SIGPIPE, SIG_DFL);
    for (int fd = 3; fd < 1024; fd++)
        close(fd);
    char dir[] = "/tmp/edges-programs-XXXXXX";
    if (mkdtemp(dir) == NULL || chdir(dir) < 0)
        return 2;
    umask(022);
    static const struct { const char *name; void (*run)(void); } parts[] = {
        {"git", git}, {"sqlite", sqlite}, {"packages", packages}, {"processes", processes}, {"jobserver", jobserver},
        {"loops", loops}, {"watches", watches}, {"agents", agents}, {"network", network}, {"memory", memory}, {"self", self},
        {"terminals", terminals}, {"records", records}, {"groups", groups},
    };
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++)
        if (argc < 2 || strcmp(argv[1], parts[i].name) == 0)
            part(parts[i].name, parts[i].run);
    if (chdir("/") == 0) {
        pid_t pid = fork();
        if (pid == 0) {
            execl("/bin/rm", "rm", "-rf", dir, (char *) NULL);
            _exit(1);
        }
        status_of(pid);
    }
    if (failures == 0)
        printf("edges_programs: ok\n");
    return failures != 0;
}
