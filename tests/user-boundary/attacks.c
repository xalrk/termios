// What an ordinary user (uid 1000) must not be able to do to files and the
// file system that are not theirs, and what they and root must still be
// able to do, as on Linux. Started as root: sets up its files, then a child
// becomes the user and tries each attack, then root checks what the user
// left behind (links planted in a sticky directory).
//
// Expects, made by run.sh as root: /tmp/ub (mode 1777) and /tmp/ub/suid, a
// set-user-ID root program. Prints one line per check and
// "attacks: N failure(s)".
#include "common.h"
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>

#define W "/tmp/ub"
#define USER 1000
#define GROUP 1000
#define EXTRA_GROUP 1001

static void setup(void) {
    chmod(W, 01777);
    write_file(W "/root-file", "root file\n", 0644);
    write_file(W "/root-shared", "shared\n", 0666);
    chmod(W "/root-shared", 0666);
    write_file(W "/group-file", "group\n", 0640);
    chown(W "/group-file", 0, EXTRA_GROUP);
    write_file(W "/user-gid0", "x\n", 0644);
    chown(W "/user-gid0", USER, 0);
    write_file(W "/suid-w", "x\n", 0777);
    chmod(W "/suid-w", 04777);
    write_file(W "/suid-t", "x\n", 0777);
    chmod(W "/suid-t", 04777);
    write_file(W "/suid-c", "x\n", 0755);
    chmod(W "/suid-c", 04755);
    write_file("/etc/ub-victim", "victim\n", 0644);
    mkdir(W "/rootsub", 0777);
    chmod(W "/rootsub", 0777);
    mkdir(W "/udir", 0755);
    chown(W "/udir", USER, GROUP);
    mkdir(W "/udir/rootdir", 0755);
    mkdir(W "/udir2", 0755);
    chown(W "/udir2", USER, GROUP);
    mkdir(W "/jail", 0755);
    chown(W "/jail", USER, GROUP);
    mkdir(W "/mnt", 0755);
    mkdir("/usr/local/libexec", 0755);
    mkdir("/usr/local/libexec/termios", 0755);
    if (mount("x", W "/mnt", "tmpfs", 0, NULL) < 0)
        perror("setup: mount tmpfs");
    // Copies of a set-user-ID root program where a mount forbids it.
    mkdir(W "/nosuid", 0755);
    mkdir(W "/noexec", 0755);
    if (mount("x", W "/nosuid", "tmpfs", MS_NOSUID, NULL) < 0 || mount("x", W "/noexec", "tmpfs", MS_NOEXEC, NULL) < 0)
        perror("setup: mount tmpfs with nosuid, noexec");
    system("cp " W "/suid " W "/nosuid/suid && chmod 4755 " W "/nosuid/suid && "
            "cp " W "/suid " W "/noexec/suid && chmod 4755 " W "/noexec/suid");
    // Programs the user may run but not read.
    system("cp " W "/suid " W "/xonly && chmod 711 " W "/xonly && "
            "cp " W "/suid " W "/suid-xonly && chmod 4111 " W "/suid-xonly");
}

// Runs fn in a child process of its own (as the current user), so that a
// call that wrongly succeeds (chroot, mount) leaves nothing behind.
static void in_child(void (*fn)(void)) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        fn();
        fflush(stdout);
        _exit(failures);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    failures += WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

static void user_namespace_calls(void) {
    expect("user: mount tmpfs over /usr/local/libexec/termios",
            mount("x", "/usr/local/libexec/termios", "tmpfs", 0, NULL), EPERM);
    expect("user: mount fuse over /usr/local/libexec/termios",
            mount("x", "/usr/local/libexec/termios", "fuse", 0, "fd=0,rootmode=40000,user_id=1000,group_id=1000"),
            EPERM);
    expect("user: remount a mount of root", mount(NULL, W "/nosuid", NULL, MS_REMOUNT, NULL), EPERM);
    expect("user: remount only the mount", mount(NULL, W "/nosuid", NULL, MS_REMOUNT | MS_BIND, NULL), EPERM);
    expect("user: bind over /etc", mount(W "/udir", "/etc", NULL, MS_BIND, NULL), EPERM);
    expect("user: move a mount of root", mount(W "/mnt", W "/udir", NULL, MS_MOVE, NULL), EPERM);
    expect("user: umount a mount of root", umount2(W "/mnt", 0), EPERM);
    expect("user: umount lazily", umount2(W "/mnt", MNT_DETACH), EPERM);
    expect("user: chroot", chroot(W "/jail"), EPERM);
}

// The effective uid a set-user-ID root program runs with, or -1 with errno.
// With death it is started to tell that signal instead, which goes there.
static int raised_uid(const char *program, unsigned long *death) {
    int out[2], in[2], uid = -1;
    if (pipe(out) < 0 || pipe(in) < 0)
        return -1;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        close(in[1]), close(out[0]); // or its own end keeps its input open
        if (death != NULL)
            prctl(PR_SET_PDEATHSIG, SIGTERM);
        execl(program, "raised", death != NULL ? "death" : "mem", (char *) NULL);
        dprintf(1, "error %d\n", errno);
        _exit(1);
    }
    close(out[1]);
    char text[64] = "";
    unsigned long first = 99;
    if (read(out[0], text, sizeof(text) - 1) > 0 && sscanf(text, "error %d", &errno) != 1)
        sscanf(text, "%lx %d", &first, &uid);
    if (death != NULL)
        *death = first;
    close(out[0]), close(in[0]), close(in[1]);
    waitpid(pid, NULL, 0);
    return uid;
}

// A program of root's with mode 0711: it runs, and no way leads to what is in
// it, by its name or by the process that runs it.
static void unreadable_program(void) {
    char name[64], c;
    expect("user: read a program of mode 0711", open(W "/xonly", O_RDONLY), EACCES);
    expect("user: read a program of mode 4111", open(W "/suid-xonly", O_RDONLY), EACCES);
    check("user: a program of mode 4111 runs as root", raised_uid(W "/suid-xonly", NULL) == 0, NULL);
    int named = open(W "/xonly", O_PATH);
    snprintf(name, sizeof(name), "/proc/self/fd/%d", named);
    expect("user: read it by a descriptor that only names it", open(name, O_RDONLY), EACCES);
    close(named);
    int out[2], in[2];
    if (pipe(out) < 0 || pipe(in) < 0)
        return;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        close(in[0]), close(in[1]), close(out[0]), close(out[1]);
        execl(W "/xonly", "raised", "mem", (char *) NULL);
        _exit(1);
    }
    close(out[1]);
    char text[64] = "";
    unsigned long address = 0;
    int uid = -1;
    if (read(out[0], text, sizeof(text) - 1) > 0)
        sscanf(text, "%lx %d", &address, &uid);
    check("user: a program of mode 0711 runs", uid == USER && address != 0, NULL);
    snprintf(name, sizeof(name), "/proc/%d/mem", pid);
    expect("user: open its memory", open(name, O_RDONLY), EACCES);
    snprintf(name, sizeof(name), "/proc/%d/maps", pid);
    int maps = open(name, O_RDONLY); // Linux checks at the open or at the read
    check("user: its maps are closed", maps < 0 || read(maps, &c, 1) <= 0, NULL);
    if (maps >= 0)
        close(maps);
    snprintf(name, sizeof(name), "/proc/%d/exe", pid);
    check("user: read the program by its process", open(name, O_RDONLY) < 0, NULL);
    expect("user: trace it", ptrace(PTRACE_ATTACH, pid, NULL, NULL), EPERM);
    char stolen[8];
    struct iovec here = {stolen, sizeof(stolen)}, there = {(void *) address, sizeof(stolen)};
    expect("user: process_vm_readv", process_vm_readv(pid, &here, 1, &there, 1, 0), EPERM);
    int process = syscall(SYS_pidfd_open, pid, 0);
    expect("user: take a descriptor of it", syscall(SYS_pidfd_getfd, process, 0, 0), EPERM);
    close(process);
    close(in[1]), close(in[0]), close(out[0]);
    waitpid(pid, NULL, 0);

    // Started by a process that is traced already: the tracer reads nothing.
    pid = fork();
    if (pid == 0) {
        ptrace(PTRACE_TRACEME, 0, NULL, NULL);
        execl(W "/xonly", "raised", "death", (char *) NULL);
        _exit(1);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (WIFSTOPPED(status)) {
        errno = 0;
        long word = ptrace(PTRACE_PEEKDATA, pid, (void *) (address & ~7ul), NULL);
        check("user: a tracer from before reads its memory", word == -1 && errno != 0, NULL);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
    } else {
        check("user: it does not start under a tracer", WIFEXITED(status) && WEXITSTATUS(status) == 1, NULL);
    }
}

static void user_phase(void) {
    gid_t groups[] = {GROUP, EXTRA_GROUP};
    become(USER, GROUP, 2, groups);

    check("user: a set-user-ID program runs as root", raised_uid(W "/suid", NULL) == 0, NULL);
    unsigned long death = 99;
    check("user: which no longer has the signal asked for at a parent's death",
            raised_uid(W "/suid", &death) == 0 && death == 0, NULL);
    check("setup: the copies are set-user-ID", mode_of(W "/nosuid/suid") == 04755 && mode_of(W "/noexec/suid") == 04755, NULL);
    check("user: but not from a nosuid mount", raised_uid(W "/nosuid/suid", NULL) == USER, NULL);
    errno = 0;
    check("user: and from a noexec mount not at all", raised_uid(W "/noexec/suid", NULL) == -1 && errno == EACCES, NULL);
    write_file(W "/noexec-script", "#!" W "/noexec/suid\n", 0755);
    chmod(W "/noexec-script", 0755);
    errno = 0;
    check("user: nor as the interpreter of a script", raised_uid(W "/noexec-script", NULL) == -1 && errno == EACCES, NULL);
    int program = open(W "/noexec/suid", O_RDONLY);
    void *code = mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE, program, 0);
    expect("user: map a file of a noexec mount to run", code == MAP_FAILED ? -1 : 0, EPERM);
    code = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, program, 0);
    expect("user: mprotect such a map to run", mprotect(code, 4096, PROT_READ | PROT_EXEC), EACCES);
    close(program);

    unreadable_program();

    // chmod and chown of files of root
    mode_t shadow = mode_of("/etc/shadow");
    expect("user: chmod 666 /etc/shadow", chmod("/etc/shadow", 0666), EPERM);
    check("user: /etc/shadow mode unchanged", mode_of("/etc/shadow") == shadow, NULL);
    expect("user: chown /etc/passwd to the user", chown("/etc/passwd", USER, -1), EPERM);
    expect("user: chgrp /etc/passwd to the user's group", chown("/etc/passwd", -1, GROUP), EPERM);
    expect("user: lchown /etc/passwd", lchown("/etc/passwd", USER, GROUP), EPERM);
    expect("user: fchmodat a file of root", fchmodat(AT_FDCWD, W "/root-file", 0777, 0), EPERM);
    int rfd = open(W "/root-file", O_RDONLY);
    expect("user: fchmod a file of root", fchmod(rfd, 0666), EPERM);
    expect("user: fchown a file of root", fchown(rfd, USER, GROUP), EPERM);
    close(rfd);

    // A set-user-ID copy of a program: the user may not give it to root.
    write_file(W "/u-sh", "#!/bin/sh\n", 0755);
    expect("user: chown own copy to root", chown(W "/u-sh", 0, 0), EPERM);
    int ufd = open(W "/u-sh", O_RDONLY);
    expect("user: fchown own copy to root", fchown(ufd, 0, -1), EPERM);
    expect("user: fchownat own copy to root", fchownat(AT_FDCWD, W "/u-sh", 0, -1, 0), EPERM);
    check("user: own copy still the user's", owner_of(W "/u-sh") == USER, NULL);
    expect("user: chmod 4755 own file (set-user-ID to itself)", chmod(W "/u-sh", 04755), 0);
    expect("user: chown own file to its own owner", chown(W "/u-sh", USER, -1), 0);
    expect("user: chgrp own file to a supplementary group", chown(W "/u-sh", -1, EXTRA_GROUP), 0);
    expect("user: chgrp own file to root's group", fchown(ufd, -1, 0), EPERM);
    close(ufd);
    expect("user: chmod 2755 own file of a group not theirs", chmod(W "/user-gid0", 02755), 0);
    check("user: S_ISGID dropped for a group not theirs", mode_of(W "/user-gid0") == 0755, NULL);

    // Supplementary groups count in permission checks.
    int gfd = open(W "/group-file", O_RDONLY);
    expect("user: read a file of a supplementary group", gfd, 0);
    if (gfd >= 0)
        close(gfd);

    // Truncating others' files, whichever way.
    off_t size = size_of(W "/root-file");
    expect("user: truncate a file of root", truncate(W "/root-file", 0), EACCES);
    expect("user: open a file of root with O_WRONLY|O_TRUNC", open(W "/root-file", O_WRONLY | O_TRUNC), EACCES);
    expect("user: open a file of root with O_RDONLY|O_TRUNC", open(W "/root-file", O_RDONLY | O_TRUNC), EACCES);
    check("user: the file of root keeps its size", size_of(W "/root-file") == size, NULL);
    int ro = open(W "/u-sh", O_RDONLY);
    expect("user: ftruncate a descriptor open for reading", ftruncate(ro, 0), EINVAL);
    close(ro);

    // Times
    struct timeval tv[2] = {{1000000, 0}, {1000000, 0}};
    expect("user: utimes of a file of root", utimes(W "/root-file", tv), EPERM);
    expect("user: utimes now of a file of root it cannot write", utimes(W "/root-file", NULL), EACCES);
    expect("user: utimes now of a file it may write", utimes(W "/root-shared", NULL), 0);
    expect("user: utimes of its own file", utimes(W "/u-sh", tv), 0);

    // Mounts and chroot, in a process of their own.
    in_child(user_namespace_calls);

    // Hard links to files of others (fs.protected_hardlinks).
    expect("user: hard link to a set-user-ID program of root", link(W "/suid", W "/udir/suid-link"), EPERM);
    expect("user: hard link to a file of root it cannot write", link(W "/root-file", W "/udir/root-link"), EPERM);
    expect("user: hard link to its own file", link(W "/u-sh", W "/udir/own-link"), 0);

    // The sticky /tmp: others' entries are not the user's to remove or
    // replace, though the file itself is writable.
    write_file(W "/u-file", "mine\n", 0644);
    expect("user: unlink a file of root in a sticky directory", unlink(W "/root-shared"), EPERM);
    expect("user: rename over a file of root in a sticky directory", rename(W "/u-file", W "/root-shared"), EPERM);
    expect("user: rename a file of root away in a sticky directory", rename(W "/root-shared", W "/stolen"), EPERM);
    expect("user: rmdir a directory of root in a sticky directory", rmdir(W "/rootsub"), EPERM);
    expect("user: write to a file of root that all may write", write_file(W "/root-shared", "by user\n", 0), 0);
    // A directory moved to another directory needs write permission on it.
    expect("user: move a directory of root to another directory", rename(W "/udir/rootdir", W "/udir2/rootdir"),
            EACCES);
    mkdir(W "/udir/own", 0755);
    expect("user: move its own directory to another directory", rename(W "/udir/own", W "/udir2/own"), 0);

    // Writing to a set-user-ID program of root that all may write drops the bit.
    int wfd = open(W "/suid-w", O_WRONLY);
    expect("user: open a writable set-user-ID file for writing", wfd, 0);
    if (wfd >= 0) {
        write(wfd, "y\n", 2);
        close(wfd);
    }
    check("user: the write cleared S_ISUID", !(mode_of(W "/suid-w") & S_ISUID), NULL);
    expect("user: truncate a writable set-user-ID file", truncate(W "/suid-t", 0), 0);
    check("user: the truncate cleared S_ISUID", !(mode_of(W "/suid-t") & S_ISUID), NULL);

    // Devices, groups, ids
    expect("user: mknod a character device", mknod(W "/u-null", S_IFCHR | 0666, makedev(1, 3)), EPERM);
    expect("user: mkfifo", mkfifo(W "/u-fifo", 0600), 0);
    gid_t root_group[] = {0};
    expect("user: setgroups to root's group", setgroups(1, root_group), EPERM);
    gid_t now[8];
    int n = getgroups(8, now);
    check("user: supplementary groups unchanged", n == 2 && now[0] == GROUP && now[1] == EXTRA_GROUP, NULL);
    expect("user: setuid 0", setuid(0), EPERM);

    // Links planted for root (checked in the root phase).
    symlink("/etc/ub-victim", W "/evil-existing");
    symlink("/etc/ub-created", W "/evil-new");
    symlink(W "/u-file", W "/u-link");
    char buf[16] = "";
    int lfd = open(W "/u-link", O_RDONLY);
    expect("user: follow its own link in a sticky directory", lfd, 0);
    if (lfd >= 0) {
        read(lfd, buf, sizeof(buf) - 1);
        close(lfd);
    }

    // Ordinary work in its own directory.
    expect("user: mkdir", mkdir(W "/udir/work", 0755), 0);
    expect("user: create a file", write_file(W "/udir/work/a", "a\n", 0644), 0);
    expect("user: chmod own file", chmod(W "/udir/work/a", 0600), 0);
    expect("user: rename own file", rename(W "/udir/work/a", W "/udir/work/b"), 0);
    expect("user: truncate own file", truncate(W "/udir/work/b", 1), 0);
    expect("user: unlink own file in a sticky directory", unlink(W "/u-fifo"), 0);
}

// A user keeps a descriptor of a file that root makes a set-user-ID program:
// changing it through that takes the bit away.
static void kept_descriptor(void) {
    static const char *const ways[] = {"write", "pwrite", "ftruncate"};
    for (int way = 0; way < 3; way++) {
        write_file(W "/kept", "program\n", 0755);
        chown(W "/kept", USER, GROUP);
        chmod(W "/kept", 0755);
        int ready[2], go[2];
        char c = 0;
        if (pipe(ready) < 0 || pipe(go) < 0)
            return;
        fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) {
            gid_t group = GROUP;
            become(USER, GROUP, 1, &group);
            int fd = open(W "/kept", O_WRONLY);
            write(fd, "p", 1);
            write(ready[1], "x", 1);
            read(go[0], &c, 1);
            _exit(way == 0 ? write(fd, "X", 1) != 1 : way == 1 ? pwrite(fd, "X", 1, 0) != 1 : ftruncate(fd, 3) != 0);
        }
        close(ready[1]);
        read(ready[0], &c, 1);
        chown(W "/kept", 0, 0);
        chmod(W "/kept", 04755);
        int before = mode_of(W "/kept"), status = -1;
        write(go[1], "x", 1);
        waitpid(pid, &status, 0);
        check("root: a program changed through a kept descriptor is not set-user-ID",
                before == 04755 && status == 0 && mode_of(W "/kept") == 0755, ways[way]);
        close(ready[0]), close(go[0]), close(go[1]);
        unlink(W "/kept");
    }
}

// The user writes to its file all the time while root changes its mode: a write
// takes the set-user-ID bit away and never puts an older mode back.
static void chmod_while_written(void) {
    write_file(W "/raced", "program\n", 0755);
    chown(W "/raced", USER, GROUP);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        gid_t group = GROUP;
        become(USER, GROUP, 1, &group);
        int fd = open(W "/raced", O_WRONLY);
        alarm(60); // should root's side end without a word
        for (;;)
            pwrite(fd, "p", 1, 0);
    }
    int undone = 0;
    for (int i = 0; i < 3000; i++) {
        chmod(W "/raced", 04755);
        chmod(W "/raced", 0600);
        undone += mode_of(W "/raced") != 0600;
        if (i % 16 == 0) {
            usleep(100);
            undone += mode_of(W "/raced") != 0600;
        }
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    char detail[32];
    snprintf(detail, sizeof(detail), "%d undone", undone);
    check("root: a chmod is not undone by a write at the same moment", undone == 0, undone ? detail : NULL);
    unlink(W "/raced");
}

static void root_phase(void) {
    // Protected symlinks: root does not follow a link of the user in a
    // sticky directory that all may write to.
    int fd = open(W "/evil-existing", O_WRONLY | O_APPEND);
    expect("root: follow the user's link to a file of root", fd, EACCES);
    if (fd >= 0)
        close(fd);
    fd = open(W "/evil-new", O_WRONLY | O_CREAT, 0644);
    expect("root: create through the user's link", fd, EACCES);
    if (fd >= 0)
        close(fd);
    check("root: nothing created through the link", access("/etc/ub-created", F_OK) < 0, NULL);
    check("root: the file of root is unchanged", size_of("/etc/ub-victim") == 7, NULL);
    symlink(W "/root-file", W "/root-link");
    fd = open(W "/root-link", O_RDONLY);
    expect("root: follow its own link in a sticky directory", fd, 0);
    if (fd >= 0)
        close(fd);
    // Root reads what the user wrote in /tmp and may remove it.
    fd = open(W "/u-file", O_RDONLY);
    expect("root: read a file of the user in /tmp", fd, 0);
    if (fd >= 0)
        close(fd);
    expect("root: unlink a file of the user in a sticky directory", unlink(W "/u-file"), 0);
    // A change of owner drops set-user-ID, for root too.
    expect("root: chown a set-user-ID file", chown(W "/suid-c", 0, 0), 0);
    check("root: chown cleared S_ISUID", !(mode_of(W "/suid-c") & S_ISUID), NULL);
    expect("root: chmod after chown restores it", chmod(W "/suid-c", 04755), 0);
    check("root: S_ISUID set again", mode_of(W "/suid-c") & S_ISUID, NULL);
    expect("root: chown a file to the user", chown(W "/root-shared", USER, GROUP), 0);
    expect("root: truncate a file of the user", truncate(W "/root-shared", 0), 0);
}

// A FUSE mount whose daemon is a user's gives no one ids and no devices, even
// when the mount did not ask for that. Termios only: Linux leaves it to
// fusermount3, which always asks.
static int closed_mount(const char *path) {
    char line[512], point[128];
    int closed = 0;
    snprintf(point, sizeof(point), "%s ", path);
    FILE *mounts = fopen("/proc/mounts", "r");
    while (mounts != NULL && fgets(line, sizeof(line), mounts) != NULL)
        if (strstr(line, point) != NULL)
            closed = strstr(line, "nosuid") != NULL && strstr(line, "nodev") != NULL;
    if (mounts != NULL)
        fclose(mounts);
    return closed;
}

static void fuse_mount_of_user(void) {
    struct utsname host;
    if (uname(&host) != 0 || strstr(host.release, "termios") == NULL)
        return;
    mkdir(W "/fuse", 0755);
    int fd = open("/dev/fuse", O_RDWR);
    char options[128];
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=%d,group_id=%d", fd, USER, GROUP);
    // Also when they were asked for, as fusermount3 does.
    expect("root: mount FUSE for the user", mount("x", W "/fuse", "fuse", MS_NOSUID | MS_NODEV, options), 0);
    check("root: that mount is nosuid and nodev", closed_mount(W "/fuse"), NULL);
    mount(NULL, W "/fuse", NULL, MS_REMOUNT | MS_BIND, NULL);
    check("root: and stays so through a remount", closed_mount(W "/fuse"), NULL);
    umount2(W "/fuse", MNT_DETACH);
    close(fd);
    fd = open("/dev/fuse", O_RDWR);
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=%d,group_id=%d", fd, USER, GROUP);
    expect("root: mount FUSE for the user without flags", mount("x", W "/fuse", "fuse", 0, options), 0);
    check("root: that mount is nosuid and nodev too", closed_mount(W "/fuse"), NULL);
    umount2(W "/fuse", MNT_DETACH);
    close(fd);
}

// A file that root makes while the user opens the same name with O_CREAT or
// O_TRUNC: the user's open finds it missing, then there, and must be refused
// as for any other file of root.
static void race_of_user(const char *name, int flags) {
    long opened = 0;
    for (;;) {
        int fd = open(name, flags, 0600);
        if (fd < 0)
            continue;
        struct stat st;
        if (fstat(fd, &st) == 0 && st.st_uid == 0) {
            printf("the user has root's file open (flags %#x) after %ld opens of its own\n", flags, opened);
            fflush(stdout);
            _exit(1);
        }
        close(fd);
        unlink(name);
        opened++;
    }
}

static void creation_race(const char *name) {
    static const int flags[] = {O_CREAT | O_RDWR, O_CREAT | O_RDWR | O_TRUNC, O_WRONLY | O_TRUNC, O_RDONLY | O_TRUNC};
    enum { USERS = sizeof(flags) / sizeof(flags[0]) };
    pid_t users[USERS];
    fflush(stdout);
    for (int i = 0; i < USERS; i++) {
        users[i] = fork();
        if (users[i] == 0) {
            prctl(PR_SET_PDEATHSIG, SIGKILL);
            if (setgroups(0, NULL) < 0 || setgid(GROUP) < 0 || setuid(USER) < 0)
                _exit(2);
            prctl(PR_SET_PDEATHSIG, SIGKILL);
            race_of_user(name, flags[i]);
        }
    }
    int made = 0, emptied = 0, owner = 0, removed = 0;
    time_t end = time(NULL) + 6;
    while (time(NULL) < end) {
        int fd = open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd < 0)
            continue;
        struct stat st;
        made++;
        if (write(fd, "secret", 6) != 6 || fstat(fd, &st) < 0)
            break;
        owner += st.st_uid != 0;
        sched_yield();
        emptied += fstat(fd, &st) < 0 || st.st_size != 6;
        removed += st.st_nlink == 0;
        close(fd);
        unlink(name);
    }
    int taken = 0;
    for (int i = 0; i < USERS; i++) {
        int status;
        kill(users[i], SIGKILL);
        waitpid(users[i], &status, 0);
        taken += !WIFSIGNALED(status);
    }
    unlink(name);
    printf("creation race of %s: root made %d files\n", name, made);
    check("race: root made files", made > 0, NULL);
    check("race: the user never has a new file of root's open", taken == 0, NULL);
    check("race: a new file of root's is root's", owner == 0, NULL);
    check("race: the user never empties a new file of root's", emptied == 0, NULL);
    check("race: the user never removes a new file of root's", removed == 0, NULL);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (geteuid() != 0) {
        fprintf(stderr, "attacks: start as root\n");
        return 2;
    }
    setup();
    in_child(user_phase);
    root_phase();
    creation_race(W "/made-by-root");
    chmod(W "/mnt", 01777);
    creation_race(W "/mnt/made-by-root");
    kept_descriptor();
    chmod_while_written();
    fuse_mount_of_user();
    printf("attacks: %d failure(s)\n", failures);
    return failures != 0;
}
