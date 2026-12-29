// Files that change hands while a call looks at them: a bind mount's source, a
// name swapped during a call on attributes, a program whose start fails, a
// deleted file opened again.
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(ok, what) do { if (!(ok)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)
#define FAILS(call, code, what) do { errno = 0; long r_ = (long) (call); \
    CHECK(r_ == -1 && errno == (code), what); } while (0)
#define WORKS(call, what) CHECK((call) == 0, what)

#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE 2
#endif

static void put(const char *path, const char *text) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t) strlen(text))
        CHECK(0, path);
    close(fd);
}

static int holds(const char *path, const char *text) {
    char buf[64];
    int fd = open(path, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, buf, sizeof(buf));
    close(fd);
    return n == (ssize_t) strlen(text) && memcmp(buf, text, n) == 0;
}

static double now(void) {
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return time.tv_sec + time.tv_nsec / 1e9;
}

static int copy_self(const char *path) {
    char buf[65536];
    int in = open("/proc/self/exe", O_RDONLY), out = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    ssize_t n;
    while ((n = read(in, buf, sizeof(buf))) > 0)
        if (write(out, buf, n) != n)
            return -1;
    close(in);
    return close(out);
}

static pid_t as_user(void) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0 && (setgid(1000) < 0 || setuid(1000) < 0))
        _exit(99);
    return pid;
}

static int ends_with(pid_t pid) {
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
}

// What a bind mount shows is the file it was made of. Linux keeps it when the
// name goes to another file; a system that finds it by its name may refuse
// that (EBUSY) but not show the other one.
static int done_or_busy(long result) {
    return result == 0 || errno == EBUSY;
}

static void bind_sources(void) {
    mkdir("own", 0755);
    chown("own", 1000, 1000);
    put("own/file", "first");
    chown("own/file", 1000, 1000);
    put("shown", "");
    WORKS(mount("own/file", "shown", NULL, MS_BIND, NULL), "bind a user's file");
    WORKS(rename("own/file", "own/moved"), "rename the file");
    CHECK(holds("shown", "first"), "shown under its new name");
    WORKS(rename("own/moved", "own/file"), "rename it back");
    WORKS(rename("own/file", "own/file"), "rename it to its own name");
    WORKS(link("own/file", "own/second"), "another name for it");
    WORKS(rename("own/second", "own/file"), "rename one name of it to the other");
    unlink("own/second");
    CHECK(holds("shown", "first"), "still shown");
    pid_t pid = as_user();
    if (pid == 0) {
        put("own/other", "second");
        WORKS(syscall(SYS_renameat2, AT_FDCWD, "own/other", AT_FDCWD, "own/file", RENAME_EXCHANGE), "exchange");
        CHECK(holds("shown", "first"), "shown after an exchange");
        WORKS(syscall(SYS_renameat2, AT_FDCWD, "own/other", AT_FDCWD, "own/file", RENAME_EXCHANGE), "and back");
        CHECK(done_or_busy(rename("own/other", "own/file")), "rename another over it");
        CHECK(holds("shown", "first"), "shown after that");
        CHECK(done_or_busy(unlink("own/file")), "unlink it");
        put("own/new", "third");
        CHECK(done_or_busy(rename("own/new", "own/file")), "make another of that name");
        CHECK(holds("shown", "first"), "shown after that too");
        FAILS(unlink("own/missing"), ENOENT, "unlink what is missing");
        FAILS(rename("own/missing", "own/file"), ENOENT, "rename what is missing over it");
        fflush(stdout);
        _exit(failures);
    }
    CHECK(ends_with(pid) == 0, "the user's part");
    WORKS(umount("shown"), "umount");
    unlink("own/file");
    CHECK(access("own/file", F_OK) < 0, "removed once unmounted");

    mkdir("own/dir", 0755);
    mkdir("own/dir/below", 0755);
    mkdir("point", 0755);
    WORKS(mount("own/dir/below", "point", NULL, MS_BIND, NULL), "bind a directory");
    FAILS(rmdir("own/dir"), ENOTEMPTY, "rmdir above it");
    FAILS(unlink("own/dir/below"), EISDIR, "unlink of it");
    CHECK(done_or_busy(rmdir("own/dir/below")), "rmdir of it");
    mkdir("own/dir/below", 0755);
    put("own/dir/below/later", "later");
    // Whether that is the directory it was made of or not.
    struct stat a, b;
    stat("point", &a), stat("own/dir/below", &b);
    CHECK((access("point/later", F_OK) == 0) == (a.st_ino == b.st_ino), "a directory made in its place");
    WORKS(rename("own/dir", "own/renamed"), "rename the one above");
    CHECK(access("point", F_OK) == 0, "shown after that");
    WORKS(umount("point"), "umount the directory");
}

// The same while bind mounts are made of a name that changes all the time.
static void bind_races(void) {
    put("own/a", "one");
    chown("own/a", 1000, 1000);
    pid_t pid = as_user();
    if (pid == 0) {
        for (double end = now() + 30; now() < end;) {
            put("own/b", "two");
            rename("own/b", "own/a");
            unlink("own/a");
            put("own/b", "one");
            rename("own/b", "own/a");
        }
        _exit(0);
    }
    int changed = 0, made = 0;
    for (double end = now() + 3; now() < end;) {
        if (mount("own/a", "shown", NULL, MS_BIND, NULL) < 0)
            continue;
        made++;
        struct stat a = {0}, b = {0};
        int there = stat("shown", &a) == 0;
        sched_yield();
        for (int i = 0; i < 5; i++)
            there = there && stat("shown", &b) == 0 && a.st_ino == b.st_ino;
        changed += !there;
        umount("shown");
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    CHECK(made > 0, "bind mounts of a changing name");
    if (changed != 0)
        printf("%d of %d changed\n", changed, made);
    CHECK(changed == 0, "each shows one file");
}

// A user swaps a file of their own and one of root's, which they may neither
// read nor write, during calls on the attributes of the name.
static void xattr_races(const char *what) {
    mkdir("swap", 0755);
    put("swap/mine", "");
    put("swap/root", "");
    if (setxattr("swap/mine", "user.who", "mine", 4, 0) < 0) {
        printf("no user attributes on %s: not checked\n", what);
        return;
    }
    setxattr("swap/root", "user.who", "root", 4, 0);
    chmod("swap/root", 0600);
    chown("swap/mine", 1000, 1000);
    chown("swap", 1000, 1000);
    pid_t pid = as_user();
    if (pid == 0) {
        while (syscall(SYS_renameat2, AT_FDCWD, "swap/mine", AT_FDCWD, "swap/root", RENAME_EXCHANGE) == 0)
            ;
        _exit(1);
    }
    pid_t reader = as_user();
    if (reader == 0) {
        int seen = 0, own = 0;
        for (double end = now() + 3; now() < end;) {
            char value[8];
            if (getxattr("swap/mine", "user.who", value, sizeof(value)) == 4) {
                seen += memcmp(value, "root", 4) == 0;
                own++;
            }
            setxattr("swap/mine", "user.new", "x", 1, 0);
            removexattr("swap/mine", "user.new");
        }
        if (seen != 0)
            printf("%d of %d were root's\n", seen, own);
        CHECK(own > 0, "the user's own attribute");
        CHECK(seen == 0, "the attribute of root's file stays unread");
        fflush(stdout);
        _exit(failures);
    }
    CHECK(ends_with(reader) == 0, what);
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    char value[8];
    const char *root = getxattr("swap/mine", "user.who", value, 8) == 4 && memcmp(value, "root", 4) == 0 ?
        "swap/mine" : "swap/root";
    CHECK(getxattr(root, "user.who", value, sizeof(value)) == 4 && memcmp(value, "root", 4) == 0, "root's attribute");
    FAILS(getxattr(root, "user.new", value, sizeof(value)), ENODATA, "root's file has no other");
}

// A program whose arguments do not fit on its stack: the old program is gone
// by then, so the process ends, and the interpreter may be written to again.
static void failed_start(void) {
    WORKS(copy_self("interpreter"), "make an interpreter");
    struct {
        Elf64_Ehdr header;
        Elf64_Phdr parts[2];
        char interpreter[16];
    } program = {0};
    int self = open("/proc/self/exe", O_RDONLY);
    CHECK(read(self, &program.header, sizeof(program.header)) == sizeof(program.header), "read a header");
    close(self);
    program.header.e_type = ET_DYN;
    program.header.e_entry = 0;
    program.header.e_phoff = offsetof(__typeof__(program), parts);
    program.header.e_phnum = 2;
    program.header.e_shoff = program.header.e_shnum = program.header.e_shstrndx = 0;
    strcpy(program.interpreter, "interpreter");
    program.parts[0] = (Elf64_Phdr) {.p_type = PT_INTERP, .p_offset = offsetof(__typeof__(program), interpreter),
        .p_filesz = sizeof("interpreter"), .p_memsz = sizeof("interpreter"), .p_align = 1};
    program.parts[1] = (Elf64_Phdr) {.p_type = PT_LOAD, .p_flags = PF_R | PF_X, .p_filesz = sizeof(program),
        .p_memsz = sizeof(program), .p_align = 65536};
    int fd = open("program", O_WRONLY | O_CREAT | O_TRUNC, 0755);
    CHECK(write(fd, &program, sizeof(program)) == sizeof(program), "make a program");
    close(fd);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        static char *argv[7001], *envp[] = {NULL};
        for (int i = 0; i < 7000; i++)
            argv[i] = "abc";
        struct rlimit limit = {65536, 65536}, none = {0, 0};
        setrlimit(RLIMIT_CORE, &none);
        setrlimit(RLIMIT_STACK, &limit);
        signal(SIGSEGV, SIG_IGN);
        execve("program", argv, envp);
        _exit(errno == E2BIG ? 0 : 1);
    }
    int status = ends_with(pid);
    CHECK(status == -SIGSEGV || status == -SIGKILL || status == 0, "a program without room for its arguments");
    fd = open("interpreter", O_WRONLY);
    CHECK(fd >= 0, "write to its interpreter afterwards");
    close(fd);
}

static pid_t start_fd(int fd, const char *arg, int in, int out) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        char *argv[] = {"edges", (char *) arg, NULL}, *envp[] = {NULL};
        dup2(in, 0);
        dup2(out, 1);
        for (int i = 3; i < 64; i++)
            if (i != fd)
                close(i);
        syscall(SYS_execveat, fd, "", argv, envp, AT_EMPTY_PATH);
        _exit(errno == ETXTBSY ? 26 : 1);
    }
    return pid;
}

// A program without a name, opened again by its descriptor.
static void nameless(void) {
    int memory = syscall(SYS_memfd_create, "program", 0), self = open("/proc/self/exe", O_RDONLY);
    char buf[65536], name[64], c;
    ssize_t n;
    off_t size = 0;
    while ((n = read(self, buf, sizeof(buf))) > 0)
        size += write(memory, buf, n);
    close(self);
    snprintf(name, sizeof(name), "/proc/self/fd/%d", memory);
    int writer = open(name, O_RDWR);
    CHECK(writer >= 0, "open it again for writing");
    CHECK(ends_with(start_fd(memory, "exit", 0, 1)) == 26, "start it while it is open for writing");
    close(writer);
    CHECK(ends_with(start_fd(memory, "exit", 0, 1)) == 7, "start it once that is closed");
    int in[2], out[2];
    if (pipe(in) < 0 || pipe(out) < 0)
        return;
    pid_t pid = start_fd(memory, "wait", in[0], out[1]);
    close(out[1]);
    CHECK(read(out[0], &c, 1) == 1, "it runs");
    FAILS(open(name, O_RDWR), ETXTBSY, "open it for writing while it runs");
    FAILS(open(name, O_RDWR | O_TRUNC), ETXTBSY, "truncate it at open while it runs");
    struct stat st;
    CHECK(fstat(memory, &st) == 0 && st.st_size == size, "its size after that");
    close(in[1]);
    CHECK(ends_with(pid) == 0, "it ends as if nothing was");
    close(in[0]), close(out[0]);
    writer = open(name, O_WRONLY | O_TRUNC);
    CHECK(writer >= 0 && fstat(memory, &st) == 0 && st.st_size == 0, "truncate it afterwards");
    close(writer);
    close(memory);
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "exit") == 0)
        return 7;
    if (argc > 1 && strcmp(argv[1], "wait") == 0) {
        char c = 'r';
        write(1, &c, 1);
        read(0, &c, 1);
        return 0;
    }
    alarm(100);
    umask(022);
    char base[] = "/tmp/edges-review-XXXXXX";
    if (mkdtemp(base) == NULL || chmod(base, 0755) < 0 || chdir(base) < 0) {
        perror(base);
        return 1;
    }
    if (geteuid() == 0) {
        // In a mount namespace of its own where there are such.
        unshare(CLONE_NEWNS);
        WORKS(mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL), "make all mounts private");
        bind_sources();
        bind_races();
        xattr_races("the root file system");
        mkdir("t", 0755);
        WORKS(mount(NULL, "t", "tmpfs", 0, NULL), "mount a tmpfs");
        WORKS(chdir("t"), "chdir to it");
        bind_sources();
        bind_races();
        xattr_races("a tmpfs");
        WORKS(chdir(base), "chdir back");
        WORKS(umount("t"), "umount the tmpfs");
    } else {
        puts("not root: mounts and attributes are not checked");
    }
    nameless();
    failed_start(); // last: a program left without its memory may never end
    char remove[64];
    snprintf(remove, sizeof(remove), "rm -rf %s", base);
    chdir("/");
    system(remove);
    if (failures == 0)
        puts("edges_review: ok");
    return failures != 0;
}
