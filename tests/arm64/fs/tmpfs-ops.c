// What a tmpfs does: unlink, rmdir, rename, link, symlink, mknod (FIFO,
// device, socket), truncate, chmod/chown/utimens, a file used after its
// unlink, shared and private mmap, flock, statfs, link counts, sizes and
// directory entry types. Each step prints a line; run-tmpfs-ops.sh runs this
// natively (under sudo) and in the guest and compares the two transcripts.
// Needs root. Usage: tmpfs-ops DIR (DIR is created and a tmpfs mounted on it).
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <unistd.h>

static char base[200];
static int failures;

static const char *P(const char *rel) {
    static char bufs[4][400];
    static int which;
    char *b = bufs[which++ % 4];
    snprintf(b, sizeof(bufs[0]), "%s/%s", base, rel);
    return b;
}

static const char *E(int r) {
    if (r >= 0)
        return "ok";
    switch (errno) {
    case EPERM: return "EPERM";
    case ENOENT: return "ENOENT";
    case EEXIST: return "EEXIST";
    case EISDIR: return "EISDIR";
    case ENOTDIR: return "ENOTDIR";
    case ENOTEMPTY: return "ENOTEMPTY";
    case EINVAL: return "EINVAL";
    case EBUSY: return "EBUSY";
    case ENXIO: return "ENXIO";
    case EACCES: return "EACCES";
    case EWOULDBLOCK: return "EWOULDBLOCK";
    case EXDEV: return "EXDEV";
    case EBADF: return "EBADF";
    case ELOOP: return "ELOOP";
    default: return strerror(errno);
    }
}

#define SHOW(label, r) printf("%-28s %s\n", label, E(r))
#define EXPECT(cond, ...) do { if (!(cond)) { failures++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const char *type_name(mode_t m) {
    if (S_ISREG(m)) return "reg";
    if (S_ISDIR(m)) return "dir";
    if (S_ISLNK(m)) return "lnk";
    if (S_ISFIFO(m)) return "fifo";
    if (S_ISSOCK(m)) return "sock";
    if (S_ISCHR(m)) return "chr";
    if (S_ISBLK(m)) return "blk";
    return "?";
}

// Blocks are left out for a sparse file: Linux allocates the pages of a
// tmpfs file as they are written, the guest's tmpfs counts its whole size.
static void show_stat_sparse(const char *label, const char *path) {
    struct stat st;
    if (lstat(path, &st) < 0) {
        printf("%-28s %s\n", label, E(-1));
        return;
    }
    printf("%-28s %s mode=%04o nlink=%lu size=%lld\n", label, type_name(st.st_mode),
           (unsigned) (st.st_mode & 07777), (unsigned long) st.st_nlink, (long long) st.st_size);
}

static void show_stat(const char *label, const char *path) {
    struct stat st;
    if (lstat(path, &st) < 0) {
        printf("%-28s %s\n", label, E(-1));
        return;
    }
    printf("%-28s %s mode=%04o nlink=%lu size=%lld blocks=%lld\n", label, type_name(st.st_mode),
           (unsigned) (st.st_mode & 07777), (unsigned long) st.st_nlink, (long long) st.st_size,
           (long long) st.st_blocks);
}

static void write_file(const char *path, const char *text) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    EXPECT(fd >= 0, "open %s: %s", path, strerror(errno));
    if (fd < 0)
        return;
    EXPECT(write(fd, text, strlen(text)) == (ssize_t) strlen(text), "write %s", path);
    close(fd);
}

static void show_content(const char *label, const char *path) {
    char buf[64] = {0};
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        printf("%-28s %s\n", label, E(-1));
        return;
    }
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    printf("%-28s \"%.*s\"\n", label, (int) (n > 0 ? n : 0), buf);
}

static void links_and_unlink(void) {
    write_file(P("a"), "hello");
    show_stat("file", P("a"));
    SHOW("link a b", link(P("a"), P("b")));
    show_stat("link: a", P("a"));
    SHOW("link onto existing", link(P("a"), P("b")));
    SHOW("link missing", link(P("nothing"), P("c")));
    SHOW("unlink a", unlink(P("a")));
    show_stat("after unlink: b", P("b"));
    show_content("b content", P("b"));
    SHOW("unlink a again", unlink(P("a")));
    SHOW("mkdir d", mkdir(P("d"), 0755));
    show_stat("dir d", P("d"));
    show_stat("root", base);
    SHOW("mkdir d again", mkdir(P("d"), 0755));
    SHOW("link a dir", link(P("d"), P("d2")));
    SHOW("unlink a dir", unlink(P("d")));
    SHOW("unlink below a file", unlink(P("b/x")));
    write_file(P("d/f"), "x");
    SHOW("rmdir non-empty", rmdir(P("d")));
    SHOW("rmdir a file", rmdir(P("b")));
    SHOW("rmdir missing", rmdir(P("nothing")));
    SHOW("unlink d/f", unlink(P("d/f")));
    SHOW("rmdir d", rmdir(P("d")));
    show_stat("root after rmdir", base);
    SHOW("unlink b", unlink(P("b")));
}

static void renames(void) {
    write_file(P("r1"), "one");
    write_file(P("r2"), "two");
    SHOW("rename over a file", rename(P("r1"), P("r2")));
    show_content("r2 content", P("r2"));
    SHOW("old name gone", access(P("r1"), F_OK));
    SHOW("rename missing", rename(P("r1"), P("r3")));
    mkdir(P("s1"), 0755);
    mkdir(P("s2"), 0755);
    SHOW("rename across dirs", rename(P("r2"), P("s1/moved")));
    show_content("s1/moved content", P("s1/moved"));
    mkdir(P("s1/sub"), 0755);
    show_stat("s1 with sub", P("s1"));
    SHOW("rename dir across", rename(P("s1/sub"), P("s2/sub")));
    show_stat("s1 after", P("s1"));
    show_stat("s2 after", P("s2"));
    SHOW("rename dir into itself", rename(P("s2"), P("s2/sub/inner")));
    mkdir(P("empty"), 0755);
    SHOW("rename dir over empty", rename(P("s2"), P("empty")));
    show_stat("root after dir rename", base);
    SHOW("rename dir over non-empty", rename(P("s1"), P("empty")));
    SHOW("rename dir over file", rename(P("s1"), P("s1/moved")));
    SHOW("rename file over dir", rename(P("s1/moved"), P("empty")));
    SHOW("link for same-file rename", link(P("s1/moved"), P("hard")));
    SHOW("rename onto own hard link", rename(P("s1/moved"), P("hard")));
    show_stat("both names stay", P("s1/moved"));
    SHOW("rename to same name", rename(P("hard"), P("hard")));
    SHOW("cleanup", unlink(P("hard")) | unlink(P("s1/moved")) | rmdir(P("s1")) |
         rmdir(P("empty/sub")) | rmdir(P("empty")));
}

static void symlinks(void) {
    write_file(P("target"), "pointed");
    SHOW("symlink", symlink("target", P("ln")));
    show_stat("symlink", P("ln"));
    char buf[64] = {0};
    ssize_t n = readlink(P("ln"), buf, sizeof(buf));
    printf("%-28s %zd \"%.*s\"\n", "readlink", n, (int) (n > 0 ? n : 0), buf);
    n = readlink(P("ln"), buf, 3);
    printf("%-28s %zd\n", "readlink short buffer", n);
    SHOW("readlink a file", readlink(P("target"), buf, sizeof(buf)));
    show_content("through the link", P("ln"));
    SHOW("symlink existing", symlink("x", P("ln")));
    SHOW("dangling symlink", symlink("nowhere", P("dangling")));
    SHOW("open dangling", open(P("dangling"), O_RDONLY));
    SHOW("open nofollow", open(P("ln"), O_RDONLY | O_NOFOLLOW));
    SHOW("unlink link", unlink(P("ln")) | unlink(P("dangling")));
    show_content("target stays", P("target"));
    unlink(P("target"));
}

static void special_files(void) {
    SHOW("mkfifo", mkfifo(P("fifo"), 0600));
    show_stat("fifo", P("fifo"));
    SHOW("fifo write, no reader", open(P("fifo"), O_WRONLY | O_NONBLOCK));
    int r = open(P("fifo"), O_RDONLY | O_NONBLOCK);
    SHOW("fifo read end", r);
    int w = open(P("fifo"), O_WRONLY | O_NONBLOCK);
    SHOW("fifo write end", w);
    if (r >= 0 && w >= 0) {
        EXPECT(write(w, "pipe", 4) == 4, "fifo write");
        char buf[8] = {0};
        ssize_t n = read(r, buf, sizeof(buf));
        printf("%-28s %zd \"%.*s\"\n", "fifo read", n, (int) (n > 0 ? n : 0), buf);
        close(w);
        n = read(r, buf, sizeof(buf));
        printf("%-28s %zd\n", "fifo eof", n);
    }
    if (r >= 0) close(r);
    SHOW("mknod chr 1:3", mknod(P("null"), S_IFCHR | 0666, makedev(1, 3)));
    show_stat("chr", P("null"));
    struct stat st;
    if (stat(P("null"), &st) == 0)
        printf("%-28s %u:%u\n", "rdev", major(st.st_rdev), minor(st.st_rdev));
    int fd = open(P("null"), O_RDWR);
    SHOW("open chr", fd);
    if (fd >= 0) {
        printf("%-28s %zd\n", "write chr", write(fd, "x", 1));
        char c;
        printf("%-28s %zd\n", "read chr", read(fd, &c, 1));
        close(fd);
    }
    SHOW("mknod reg", mknod(P("plain"), S_IFREG | 0644, 0));
    show_stat("mknod reg", P("plain"));
    SHOW("mknod existing", mknod(P("plain"), S_IFIFO | 0644, 0));

    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", P("sock"));
    SHOW("bind unix socket", bind(s, (struct sockaddr *) &addr, sizeof(addr)));
    SHOW("listen", listen(s, 1));
    show_stat("socket", P("sock"));
    int c = socket(AF_UNIX, SOCK_STREAM, 0);
    SHOW("connect", connect(c, (struct sockaddr *) &addr, sizeof(addr)));
    int a = accept(s, NULL, NULL);
    SHOW("accept", a);
    if (a >= 0) {
        EXPECT(write(c, "sock", 4) == 4, "socket write");
        char buf[8] = {0};
        ssize_t n = read(a, buf, sizeof(buf));
        printf("%-28s %zd \"%.*s\"\n", "socket read", n, (int) (n > 0 ? n : 0), buf);
        close(a);
    }
    close(c);
    close(s);
    SHOW("open socket", open(P("sock"), O_RDONLY));
}

static void truncation_and_attrs(void) {
    write_file(P("t"), "hello world");
    SHOW("truncate grow", truncate(P("t"), 10000));
    show_stat_sparse("grown", P("t"));
    int fd = open(P("t"), O_RDONLY);
    char buf[16];
    memset(buf, 'z', sizeof(buf));
    ssize_t n = pread(fd, buf, 4, 9000);
    printf("%-28s %zd %d%d%d%d\n", "zeros after grow", n, buf[0], buf[1], buf[2], buf[3]);
    SHOW("ftruncate read-only fd", ftruncate(fd, 0));
    close(fd);
    fd = open(P("t"), O_RDWR);
    SHOW("ftruncate shrink", ftruncate(fd, 3));
    close(fd);
    show_stat("shrunk", P("t"));
    show_content("shrunk content", P("t"));
    SHOW("truncate a dir", truncate(base, 0));
    SHOW("truncate negative", truncate(P("t"), -1));

    SHOW("chmod", chmod(P("t"), 04751));
    show_stat("after chmod", P("t"));
    SHOW("chown", chown(P("t"), 1234, 5678));
    struct stat st;
    stat(P("t"), &st);
    printf("%-28s uid=%u gid=%u mode=%04o\n", "after chown", st.st_uid, st.st_gid, (unsigned) (st.st_mode & 07777));
    struct timespec times[2] = {{1000000000, 123}, {1100000000, 456}};
    SHOW("utimensat", utimensat(AT_FDCWD, P("t"), times, 0));
    stat(P("t"), &st);
    printf("%-28s %lld.%ld %lld.%ld\n", "times", (long long) st.st_atim.tv_sec, st.st_atim.tv_nsec,
           (long long) st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
    struct timespec omit[2] = {{0, UTIME_OMIT}, {1200000000, 0}};
    SHOW("utimensat omit atime", utimensat(AT_FDCWD, P("t"), omit, 0));
    stat(P("t"), &st);
    printf("%-28s %lld.%ld %lld.%ld\n", "times", (long long) st.st_atim.tv_sec, st.st_atim.tv_nsec,
           (long long) st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
    struct timespec now[2] = {{0, UTIME_NOW}, {0, UTIME_NOW}};
    SHOW("utimensat now", utimensat(AT_FDCWD, P("t"), now, 0));
    stat(P("t"), &st);
    printf("%-28s %s\n", "mtime now", st.st_mtim.tv_sec > 1500000000 ? "yes" : "no");

    fd = open(P("app"), O_WRONLY | O_CREAT | O_APPEND, 0644);
    EXPECT(write(fd, "ab", 2) == 2, "append");
    lseek(fd, 0, SEEK_SET);
    EXPECT(write(fd, "cd", 2) == 2, "append");
    close(fd);
    show_content("O_APPEND", P("app"));
    unlink(P("app"));
    unlink(P("t"));
}

static void unlinked_but_open(void) {
    int fd = open(P("ghost"), O_RDWR | O_CREAT, 0600);
    EXPECT(write(fd, "data", 4) == 4, "write ghost");
    SHOW("unlink open file", unlink(P("ghost")));
    struct stat st;
    fstat(fd, &st);
    printf("%-28s nlink=%lu size=%lld\n", "fstat after unlink", (unsigned long) st.st_nlink, (long long) st.st_size);
    char buf[16] = {0};
    ssize_t n = pread(fd, buf, sizeof(buf), 0);
    printf("%-28s %zd \"%.*s\"\n", "read after unlink", n, (int) (n > 0 ? n : 0), buf);
    EXPECT(pwrite(fd, "more", 4, 4) == 4, "write after unlink");
    fstat(fd, &st);
    printf("%-28s size=%lld\n", "grows after unlink", (long long) st.st_size);
    char link[64], path[PATH_MAX] = {0};
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    n = readlink(link, path, sizeof(path) - 1);
    printf("%-28s %s\n", "fd link says deleted", n > 0 && strstr(path, " (deleted)") ? "yes" : "no");
    SHOW("name is free", access(P("ghost"), F_OK));
    write_file(P("ghost"), "new");
    n = pread(fd, buf, sizeof(buf), 0);
    printf("%-28s %zd \"%.*s\"\n", "old file unchanged", n, (int) (n > 0 ? n : 0), buf);
    close(fd);
    unlink(P("ghost"));

    // A directory removed while it is the working directory.
    mkdir(P("gone"), 0755);
    int dfd = open(P("gone"), O_RDONLY | O_DIRECTORY);
    SHOW("rmdir open dir", rmdir(P("gone")));
    fstat(dfd, &st);
    printf("%-28s nlink=%lu\n", "removed dir", (unsigned long) st.st_nlink);
    SHOW("create in removed dir", openat(dfd, "x", O_CREAT | O_WRONLY, 0600));
    close(dfd);
}

static void mappings(void) {
    int fd = open(P("m"), O_RDWR | O_CREAT, 0600);
    EXPECT(ftruncate(fd, 8192) == 0, "ftruncate m");
    EXPECT(pwrite(fd, "before", 6, 0) == 6, "pwrite m");
    char *shared = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    SHOW("mmap shared", shared == MAP_FAILED ? -1 : 0);
    if (shared == MAP_FAILED) {
        close(fd);
        return;
    }
    printf("%-28s \"%.6s\"\n", "map sees file", shared);
    memcpy(shared + 4096, "mapped", 6);
    char buf[8] = {0};
    pread(fd, buf, 6, 4096);
    printf("%-28s \"%s\"\n", "read sees map write", buf);
    EXPECT(pwrite(fd, "pwrite", 6, 100) == 6, "pwrite");
    printf("%-28s \"%.6s\"\n", "map sees write", shared + 100);
    char *private = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    SHOW("mmap private", private == MAP_FAILED ? -1 : 0);
    if (private != MAP_FAILED) {
        printf("%-28s \"%.6s\"\n", "private sees file", private + 4096);
        memcpy(private, "PRIVAT", 6);
        pread(fd, buf, 6, 0);
        printf("%-28s \"%s\"\n", "file keeps own bytes", buf);
        munmap(private, 8192);
    }
    // Unlinked while mapped: the mapping keeps working.
    SHOW("unlink mapped file", unlink(P("m")));
    close(fd);
    memcpy(shared, "still!", 6);
    printf("%-28s \"%.6s\"\n", "map after unlink+close", shared);
    SHOW("umount while mapped", umount(base));
    munmap(shared, 8192);
}

static void flocks(void) {
    write_file(P("lock"), "");
    int a = open(P("lock"), O_RDWR), b = open(P("lock"), O_RDWR);
    SHOW("flock ex", flock(a, LOCK_EX));
    SHOW("flock ex nb, held", flock(b, LOCK_EX | LOCK_NB));
    SHOW("flock sh nb, held", flock(b, LOCK_SH | LOCK_NB));
    SHOW("flock un", flock(a, LOCK_UN));
    SHOW("flock sh", flock(a, LOCK_SH));
    SHOW("flock sh second", flock(b, LOCK_SH | LOCK_NB));
    SHOW("flock ex nb, shared", flock(b, LOCK_EX | LOCK_NB));
    close(a);
    SHOW("flock ex after close", flock(b, LOCK_EX | LOCK_NB));
    close(b);
    unlink(P("lock"));
}

static void listing(void) {
    mkdir(P("l"), 0755);
    write_file(P("l/file"), "x");
    mkdir(P("l/dir"), 0755);
    symlink("file", P("l/link"));
    mkfifo(P("l/fifo"), 0600);
    mknod(P("l/chr"), S_IFCHR | 0600, makedev(1, 3));
    DIR *d = opendir(P("l"));
    char seen[16][300];
    int count = 0;
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL && count < 16) {
        const char *t = e->d_type == DT_REG ? "reg" : e->d_type == DT_DIR ? "dir" : e->d_type == DT_LNK ? "lnk" :
            e->d_type == DT_FIFO ? "fifo" : e->d_type == DT_CHR ? "chr" : "?";
        snprintf(seen[count++], sizeof(seen[0]), "%s=%s", e->d_name, t);
    }
    if (d) closedir(d);
    // Order differs between kernels: sort.
    qsort(seen, count, sizeof(seen[0]), (int (*)(const void *, const void *)) strcmp);
    printf("%-28s", "getdents");
    for (int i = 0; i < count; i++)
        printf(" %s", seen[i]);
    printf("\n");
    show_stat("listed dir", P("l"));

    // Removing entries while a listing is under way.
    for (int i = 0; i < 40; i++) {
        char name[32];
        snprintf(name, sizeof(name), "l/dir/n%02d", i);
        write_file(P(name), "");
    }
    d = opendir(P("l/dir"));
    int before = 0, after = 0;
    while (before < 10 && readdir(d) != NULL)
        before++;
    for (int i = 0; i < 40; i++) {
        char name[32];
        snprintf(name, sizeof(name), "l/dir/n%02d", i);
        unlink(P(name));
    }
    while (readdir(d) != NULL)
        after++;
    rewinddir(d);
    int again = 0;
    while (readdir(d) != NULL)
        again++;
    closedir(d);
    printf("%-28s %s, rewound %d\n", "listing while removing", before + after <= 42 ? "bounded" : "too many", again);
    SHOW("cleanup", unlink(P("l/file")) | rmdir(P("l/dir")) | unlink(P("l/link")) | unlink(P("l/fifo")) |
         unlink(P("l/chr")) | rmdir(P("l")));
}

static void fs_info(void) {
    struct statfs sf;
    SHOW("statfs", statfs(base, &sf));
    printf("%-28s type=%#lx bsize=%ld namelen=%ld\n", "statfs", (unsigned long) sf.f_type, (long) sf.f_bsize,
           (long) sf.f_namelen);
    write_file(P("big"), "");
    int fd = open(P("big"), O_WRONLY);
    char block[4096] = {1};
    for (int i = 0; i < 64; i++)
        EXPECT(write(fd, block, sizeof(block)) == (ssize_t) sizeof(block), "write big");
    close(fd);
    struct statfs after;
    statfs(base, &after);
    printf("%-28s %s\n", "statfs counts the file", sf.f_bfree - after.f_bfree >= 64 ? "yes" : "no");
    unlink(P("big"));
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: tmpfs-ops DIR\n");
        return 2;
    }
    umask(022);
    snprintf(base, sizeof(base), "%s/tmpfs-ops-mnt", argv[1]);
    mkdir(base, 0755);
    if (mount("none", base, "tmpfs", 0, "mode=0755") < 0) {
        printf("mount: %s\n", strerror(errno));
        return 1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    show_stat("new tmpfs root", base);
    links_and_unlink();
    renames();
    symlinks();
    special_files();
    truncation_and_attrs();
    unlinked_but_open();
    mappings();
    flocks();
    listing();
    fs_info();
    unlink(P("null"));
    unlink(P("plain"));
    unlink(P("sock"));
    unlink(P("fifo"));
    DIR *d = opendir(base);
    int left = 0;
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
            printf("left over: %s\n", e->d_name), left++;
    if (d) closedir(d);
    // Leave something behind: the unmount frees it.
    write_file(P("kept"), "kept");
    link(P("kept"), P("kept2"));
    mkdir(P("kd"), 0755);
    symlink("kept", P("kd/ln"));
    mkfifo(P("kd/fifo"), 0600);
    SHOW("umount", umount(base));
    rmdir(base);
    if (failures || left) {
        printf("tmpfs-ops-failed failures=%d left=%d\n", failures, left);
        return 1;
    }
    printf("tmpfs-ops-done\n");
    return 0;
}
