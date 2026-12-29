// mknod() and mkfifo() on a name that exists fail with EEXIST and leave the
// entry as it was, as on Linux. On the fakefs they used to succeed and write
// the new type, mode and owner over the entry's metadata: a directory became
// a FIFO owned by the caller (and rm -rf could not remove it), and a user who
// could write the parent took over another user's file.
//
//   regress_mknod_exist setup DIR    make the entries, try every call on each
//   regress_mknod_exist verify DIR   in a new process: the entries are as
//                                    recorded, then remove DIR
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

#define MAX_ENTRIES 8
struct record {
    char name[64];
    char path[256];
    mode_t mode;
    uid_t uid;
    gid_t gid;
    dev_t rdev;
    off_t size;
};
static struct record records[MAX_ENTRIES];
static int n_records;

static void remember(const char *name, const char *path) {
    struct stat st;
    if (lstat(path, &st) < 0) {
        printf("  FAIL  lstat %s: %s\n", name, strerror(errno));
        failures++;
        return;
    }
    struct record *r = &records[n_records++];
    snprintf(r->name, sizeof(r->name), "%s", name);
    snprintf(r->path, sizeof(r->path), "%s", path);
    r->mode = st.st_mode;
    r->uid = st.st_uid;
    r->gid = st.st_gid;
    r->rdev = st.st_rdev;
    r->size = S_ISREG(st.st_mode) ? st.st_size : 0;
}

static void compare(const struct record *r, const char *when) {
    char what[512];
    struct stat st;
    int ok = lstat(r->path, &st) == 0 && st.st_mode == r->mode && st.st_uid == r->uid &&
        st.st_gid == r->gid && st.st_rdev == r->rdev &&
        (!S_ISREG(st.st_mode) || st.st_size == r->size);
    snprintf(what, sizeof(what), "%s: %s keeps type, mode, owner and device", when, r->name);
    check(ok, what);
    if (!ok && lstat(r->path, &st) == 0)
        printf("        was %o %u:%u rdev %#llx, now %o %u:%u rdev %#llx\n", (unsigned) r->mode,
            (unsigned) r->uid, (unsigned) r->gid, (unsigned long long) r->rdev,
            (unsigned) st.st_mode, (unsigned) st.st_uid, (unsigned) st.st_gid,
            (unsigned long long) st.st_rdev);
}

static void check_contents(const char *dir, const char *when) {
    char path[256], buf[64], what[128];
    snprintf(path, sizeof(path), "%s/file", dir);
    int fd = open(path, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, buf, sizeof(buf));
    if (fd >= 0)
        close(fd);
    snprintf(what, sizeof(what), "%s: the file keeps its contents", when);
    check(n == 5 && memcmp(buf, "keep\n", 5) == 0, what);
    snprintf(path, sizeof(path), "%s/link", dir);
    n = readlink(path, buf, sizeof(buf));
    snprintf(what, sizeof(what), "%s: the link keeps its target", when);
    check(n == 8 && memcmp(buf, "target-x", 8) == 0, what);
    snprintf(path, sizeof(path), "%s/dir/inner", dir);
    snprintf(what, sizeof(what), "%s: the directory keeps its entry", when);
    check(access(path, F_OK) == 0, what);
}

// Every way to make a node at path; each must fail with EEXIST.
static void try_all(const char *name, const char *path) {
    static const struct { const char *call; mode_t mode; int fifo; } calls[] = {
        {"mkfifo", 0, 1},
        {"mknod(S_IFIFO)", S_IFIFO | 0600, 0},
        {"mknod(S_IFREG)", S_IFREG | 0600, 0},
        {"mknod(S_IFCHR)", S_IFCHR | 0600, 0},
        {"mknod(S_IFSOCK)", S_IFSOCK | 0600, 0},
    };
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        errno = 0;
        int res = calls[i].fifo ? mkfifo(path, 0600) : mknod(path, calls[i].mode, makedev(1, 3));
        int saved = errno;
        char what[256];
        snprintf(what, sizeof(what), "%s over %s: EEXIST", calls[i].call, name);
        check(res == -1 && saved == EEXIST, what);
        if (res != -1 || saved != EEXIST)
            printf("        got %d, %s\n", res, strerror(saved));
    }
}

static void path_in(char *out, size_t size, const char *dir, const char *leaf) {
    snprintf(out, size, "%s/%s", dir, leaf);
}

static int remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) < 0)
        return errno == ENOENT ? 0 : -1;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d == NULL)
            return -1;
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            char child[512];
            snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
            if (remove_tree(child) < 0) {
                closedir(d);
                return -1;
            }
        }
        closedir(d);
        return rmdir(path);
    }
    return unlink(path);
}

static int setup(const char *dir) {
    char path[256];
    if (remove_tree(dir) < 0 || mkdir(dir, 0755) < 0) {
        printf("  FAIL  cannot make %s: %s\n", dir, strerror(errno));
        return 1;
    }
    path_in(path, sizeof(path), dir, "file");
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0640);
    check(fd >= 0 && write(fd, "keep\n", 5) == 5 && close(fd) == 0, "make a regular file");
    remember("regular file", path);
    path_in(path, sizeof(path), dir, "dir");
    check(mkdir(path, 0750) == 0, "make a directory");
    remember("directory", path);
    path_in(path, sizeof(path), dir, "dir/inner");
    check(close(open(path, O_WRONLY | O_CREAT | O_EXCL, 0600)) == 0, "make a file in it");
    path_in(path, sizeof(path), dir, "link");
    check(symlink("target-x", path) == 0, "make a symbolic link");
    remember("symbolic link", path);
    path_in(path, sizeof(path), dir, "fifo");
    check(mkfifo(path, 0604) == 0, "make a FIFO");
    remember("FIFO", path);
    // A device node of our own where the caller may make one, else /dev/null.
    path_in(path, sizeof(path), dir, "dev");
    if (mknod(path, S_IFCHR | 0620, makedev(1, 5)) == 0) {
        remember("device node", path);
    } else {
        struct stat st;
        if (lstat("/dev/null", &st) == 0 && S_ISCHR(st.st_mode))
            remember("device node /dev/null", "/dev/null");
        else
            printf("  note  no device node to try (mknod: %s)\n", strerror(errno));
    }

    // Another user's file in a directory everyone may write.
    int other = 0;
    path_in(path, sizeof(path), dir, "shared");
    check(mkdir(path, 0777) == 0 && chmod(path, 0777) == 0, "make a shared directory");
    path_in(path, sizeof(path), dir, "shared/theirs");
    check(close(open(path, O_WRONLY | O_CREAT | O_EXCL, 0644)) == 0, "make a file in it");
    struct stat st;
    if (geteuid() == 0 && chown(path, 1234, 1234) == 0 && lstat(path, &st) == 0 && st.st_uid == 1234)
        other = 1;
    else
        printf("  note  no second user here: the owner case runs as the same user\n");
    remember("another user's file", path);

    for (int i = 0; i < n_records; i++)
        try_all(records[i].name, records[i].path);
    if (other) {
        pid_t pid = fork();
        if (pid == 0) {
            if (setgid(4321) < 0 || setuid(4321) < 0)
                _exit(2);
            int bad = 0;
            if (!(mkfifo(path, 0600) == -1 && errno == EEXIST))
                bad = 1;
            if (!(mknod(path, S_IFREG | 0600, 0) == -1 && errno == EEXIST))
                bad = 1;
            _exit(bad);
        }
        int status = -1;
        waitpid(pid, &status, 0);
        check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "another user's mkfifo and mknod over the file: EEXIST");
    }
    for (int i = 0; i < n_records; i++)
        compare(&records[i], "after the calls");
    check_contents(dir, "after the calls");

    char record_path[256];
    path_in(record_path, sizeof(record_path), dir, "record");
    FILE *f = fopen(record_path, "w");
    check(f != NULL && fwrite(records, sizeof(records[0]), n_records, f) == (size_t) n_records &&
        fclose(f) == 0, "write the record");
    printf("mknod-exist: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}

static int verify(const char *dir) {
    char record_path[256];
    path_in(record_path, sizeof(record_path), dir, "record");
    FILE *f = fopen(record_path, "r");
    if (f != NULL) {
        n_records = fread(records, sizeof(records[0]), MAX_ENTRIES, f);
        fclose(f);
    }
    check(n_records > 0, "read the record");
    for (int i = 0; i < n_records; i++)
        compare(&records[i], "in a new process");
    check_contents(dir, "in a new process");
    check(remove_tree(dir) == 0, "remove the whole tree");
    check(access(dir, F_OK) == -1 && errno == ENOENT, "the tree is gone");
    printf("mknod-exist: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "setup") == 0)
        return setup(argv[2]);
    if (argc == 3 && strcmp(argv[1], "verify") == 0)
        return verify(argv[2]);
    fprintf(stderr, "usage: %s setup|verify DIR\n", argv[0]);
    return 2;
}
