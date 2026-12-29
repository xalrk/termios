// Names that change while others look at them, and what a program gets at
// its start: an answer about a file is never from before a change that has
// returned to any program.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
#define CHECK(ok, what) do { if (!(ok)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)
#define FAILS(call, code, what) do { errno = 0; long r_ = (long) (call); \
    CHECK(r_ == -1 && errno == (code), what); } while (0)

static void make(const char *path, const char *text) {
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t) strlen(text))
        CHECK(0, path);
    close(fd);
}

// What a file holds, read through dir.
static const char *text_at(int dir, const char *path) {
    static char text[64];
    int fd = openat(dir, path, O_RDONLY);
    if (fd < 0)
        return "";
    ssize_t n = read(fd, text, sizeof(text) - 1);
    text[n < 0 ? 0 : n] = '\0';
    close(fd);
    return text;
}

static int there(int dir, const char *path) {
    struct stat st;
    return fstatat(dir, path, &st, AT_SYMLINK_NOFOLLOW) == 0;
}

// Runs f in another process.
static void elsewhere(void (*f)(void)) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        failures = 0;
        f();
        fflush(stdout);
        _exit(failures != 0);
    }
    int status = -1;
    waitpid(pid, &status, 0);
    if (status != 0)
        failures++;
}

static char base[] = "/tmp/edges-start-XXXXXX";

static void move_top(void) { CHECK(rename("top", "moved") == 0, "rename a directory above"); }
static void move_back(void) { CHECK(rename("moved", "top") == 0, "rename it back"); }
static void swap_files(void) { CHECK(rename("top/mid/b", "top/mid/a") == 0, "rename over a file"); }

// A directory above moves: descriptors and the working directory go with it,
// the old names lead nowhere, also those looked at just before.
static void moves(void) {
    char path[256], want[256];
    mkdir("top", 0755), mkdir("top/mid", 0755), mkdir("top/mid/low", 0755);
    make("top/mid/a", "a"), make("top/mid/b", "b"), make("top/mid/low/c", "c");
    int mid = open("top/mid", O_RDONLY | O_DIRECTORY), low = open("top/mid/low", O_PATH | O_DIRECTORY);
    for (int i = 0; i < 3; i++) {
        CHECK(there(AT_FDCWD, "top/mid/low/c") && !there(AT_FDCWD, "moved/mid/low/c"), "before the move");
        CHECK(there(mid, "low/c") && there(low, "c") && there(low, "../a"), "by descriptor before the move");
        elsewhere(move_top);
        CHECK(!there(AT_FDCWD, "top/mid/low/c") && !there(AT_FDCWD, "top") && there(AT_FDCWD, "moved/mid/low/c"),
            "after the move");
        CHECK(there(mid, "low/c") && there(low, "c") && there(low, "../a"), "by descriptor after the move");
        // Another directory in its place is not the one that is open.
        mkdir("top", 0755), mkdir("top/mid", 0755);
        make("top/mid/a", "other");
        CHECK(strcmp(text_at(mid, "a"), "a") == 0, "the open directory, not the new one of its name");
        int here = open(".", O_RDONLY | O_DIRECTORY);
        CHECK(fchdir(low) == 0 && getcwd(path, sizeof(path)) != NULL, "work in a moved directory");
        snprintf(want, sizeof(want), "%s/moved/mid/low", base);
        CHECK(strcmp(path, want) == 0, "getcwd after the move");
        CHECK(fchdir(here) == 0, "and back");
        close(here);
        unlink("top/mid/a"), rmdir("top/mid"), rmdir("top");
        elsewhere(move_back);
    }
    CHECK(strcmp(text_at(mid, "a"), "a") == 0, "a file before it is replaced");
    elsewhere(swap_files);
    CHECK(strcmp(text_at(mid, "a"), "b") == 0 && strcmp(text_at(AT_FDCWD, "top/mid/a"), "b") == 0, "and after it");
    CHECK(!there(mid, "b") && !there(AT_FDCWD, "top/mid/b"), "its old name");

    // A name that was not there.
    CHECK(!there(mid, "new"), "no such name yet");
    make("top/mid/new", "new");
    CHECK(strcmp(text_at(mid, "new"), "new") == 0, "a new name");
    CHECK(link("top/mid/new", "top/mid/twin") == 0 && unlink("top/mid/new") == 0, "another name for it");
    struct stat st = {0};
    CHECK(!there(mid, "new") && fstatat(mid, "twin", &st, 0) == 0 && st.st_nlink == 1, "one of its names removed");
    int open_twin = open("top/mid/twin", O_RDWR);
    CHECK(unlink("top/mid/twin") == 0 && fstat(open_twin, &st) == 0 && st.st_nlink == 0 && S_ISREG(st.st_mode),
        "an open file without a name");
    CHECK(fchmod(open_twin, 0600) == 0 && fstat(open_twin, &st) == 0 && (st.st_mode & 07777) == 0600, "its mode");
    make("top/mid/twin", "2");
    CHECK(fstat(open_twin, &st) == 0 && st.st_size == 3 && (st.st_mode & 07777) == 0600, "not the new file's");
    close(open_twin), unlink("top/mid/twin");
    make("top/mid/x", "x"), make("top/mid/y", "y");
    int open_y = open("top/mid/y", O_RDONLY);
    CHECK(rename("top/mid/x", "top/mid/y") == 0 && fstat(open_y, &st) == 0 && st.st_nlink == 0, "replaced while open");
    close(open_y), unlink("top/mid/y");

    // Links and types in the middle of a path.
    CHECK(symlink("mid", "top/way") == 0 && strcmp(text_at(AT_FDCWD, "top/way/low/c"), "c") == 0, "through a link");
    CHECK(unlink("top/way") == 0, "remove the link");
    make("top/way", "file");
    FAILS(open("top/way/low/c", O_RDONLY), ENOTDIR, "through a file");
    FAILS(open("top/mid", O_CREAT, 0644), EISDIR, "O_CREAT on a directory");
    unlink("top/way"), mkdir("top/way", 0755), mkdir("top/way/low", 0755);
    make("top/way/low/c", "way");
    CHECK(strcmp(text_at(AT_FDCWD, "top/way/low/c"), "way") == 0, "through a directory");
    unlink("top/way/low/c"), rmdir("top/way/low"), rmdir("top/way");

    // A directory is removed while it is open.
    int gone = open("top/mid/low", O_RDONLY | O_DIRECTORY);
    unlink("top/mid/low/c");
    CHECK(!there(gone, "c") && rmdir("top/mid/low") == 0, "remove an open directory");
    mkdir("top/mid/low", 0755);
    make("top/mid/low/c", "again");
    CHECK(!there(gone, "c") && !there(low, "c"), "the new one of its name is another");
    FAILS(openat(gone, "d", O_CREAT | O_WRONLY, 0644), ENOENT, "nothing is made in it");
    CHECK(!there(AT_FDCWD, "top/mid/low/d"), "nor in the new one");
    close(gone), close(low), close(mid);
    unlink("top/mid/low/c"), rmdir("top/mid/low"), unlink("top/mid/a"), rmdir("top/mid"), rmdir("top");
}

static void close_dir(void) { CHECK(chmod("dir", 0) == 0, "close a directory"); }
static void open_dir(void) { CHECK(chmod("dir", 0711) == 0, "open it"); }

// Permission on the way is what it is now, for a user as for its descriptors.
static void permissions(void) {
    if (getuid() == 0)
        CHECK(chown(".", 1000, 1000) == 0 && setgid(1000) == 0 && setuid(1000) == 0, "become a user");
    mkdir("dir", 0755), mkdir("dir/in", 0755);
    make("dir/in/f", "f");
    int in = open("dir/in", O_RDONLY | O_DIRECTORY), dir = open("dir", O_RDONLY | O_DIRECTORY);
    for (int i = 0; i < 5; i++) {
        CHECK(there(AT_FDCWD, "dir/in/f") && there(dir, "in/f"), "an open way");
        elsewhere(close_dir);
        FAILS(open("dir/in/f", O_RDONLY), EACCES, "a closed way");
        FAILS(faccessat(dir, "in/f", F_OK, 0), EACCES, "a closed way from a descriptor");
        FAILS(unlink("dir/in/f"), EACCES, "remove by a closed way");
        FAILS(open("dir/none", O_CREAT | O_WRONLY, 0644), EACCES, "make by a closed way");
        CHECK(there(in, "f"), "past the closed part");
        elsewhere(open_dir);
    }
    CHECK(chmod("dir/in", 0555) == 0, "a directory not to be changed");
    if (getuid() != 0) {
        FAILS(unlink("dir/in/f"), EACCES, "remove from it");
        FAILS(open("dir/in/g", O_CREAT | O_WRONLY, 0644), EACCES, "make in it");
        FAILS(rename("dir/in/f", "dir/f"), EACCES, "move out of it");
    }
    CHECK(chmod("dir/in", 0755) == 0 && chmod("dir/in/f", 0) == 0, "a file closed to all");
    if (getuid() != 0)
        FAILS(open("dir/in/f", O_RDONLY), EACCES, "open it");
    close(in), close(dir);
    unlink("dir/in/f"), rmdir("dir/in"), rmdir("dir");
}

// Paths that lead through what is missing or no directory.
static void missing(void) {
    struct stat st;
    mkdir("d", 0755), mkdir("d/in", 0755);
    make("d/b", "b"), make("a", "a");
    CHECK(symlink("a", "l") == 0 && symlink("d", "way") == 0 && symlink("none", "lost") == 0 && symlink("l", "ll") == 0,
        "make links");
    for (int i = 0; i < 2; i++) { // looked up before, too
        FAILS(open("d/e/../b", O_RDWR), ENOENT, "back out of what is missing");
        FAILS(stat("none/..", &st), ENOENT, "the directory of what is missing");
        FAILS(stat("none/.", &st), ENOENT, "a missing directory itself");
        FAILS(stat("none/x/../..", &st), ENOENT, "back out of what is missing in it");
        FAILS(stat("none/x/../../a", &st), ENOENT, "and on from there");
        FAILS(stat("none/x/..", &st), ENOENT, "back to it");
        FAILS(mkdir("none/.", 0755), ENOENT, "make a directory by its dot");
        FAILS(stat("a/..", &st), ENOTDIR, "back out of a file");
        FAILS(stat("a/", &st), ENOTDIR, "a file with a slash");
        FAILS(stat("l/", &st), ENOTDIR, "a link to a file with a slash");
        FAILS(lstat("l/", &st), ENOTDIR, "the link itself with a slash");
        FAILS(lstat("ll/", &st), ENOTDIR, "a link to that link with a slash");
        FAILS(chmod("l/", 0644), ENOTDIR, "chmod a link to a file with a slash");
        FAILS(stat("lost/", &st), ENOENT, "a link to nothing with a slash");
        CHECK(lstat("way/", &st) == 0 && S_ISDIR(st.st_mode), "a link to a directory with a slash");
        CHECK(lstat("way", &st) == 0 && S_ISLNK(st.st_mode), "without one");
        CHECK(stat("way/../a", &st) == 0 && stat("d/in/../../a", &st) == 0 && stat("way/in/../b", &st) == 0,
            "back out of what is there");
    }
    FAILS(unlink("d/e/../b"), ENOENT, "remove by way of what is missing");
    FAILS(rename("none/../a", "c"), ENOENT, "rename by way of what is missing");
    mkdir("d/e", 0755);
    CHECK(stat("d/e/../b", &st) == 0 && rmdir("d/e") == 0, "once it is there");
    FAILS(stat("d/e/../b", &st), ENOENT, "and once it is gone");
    CHECK(mkdir("made/", 0755) == 0 && rmdir("made/") == 0, "make and remove a directory with a slash");
    unlink("l"), unlink("ll"), unlink("way"), unlink("lost"), unlink("a"), unlink("d/b");
    rmdir("d/in"), rmdir("d");
}

// What a user can do in the working directory w, in d, both open to all,
// once root (or the user who has made it) has closed one of them.
static int closed_work(void) {
    char away[320];
    snprintf(away, sizeof(away), "%s/away", base);
    struct stat st;
    // Nothing is looked up in w, but the paths from the root work.
    FAILS(stat("f", &st), EACCES, "a name in a closed working directory");
    FAILS(stat(".", &st), EACCES, "itself");
    FAILS(stat("..", &st), EACCES, "the one above");
    FAILS(chdir("."), EACCES, "go to it");
    FAILS(chdir(".."), EACCES, "go up from it");
    FAILS(stat("./f", &st), EACCES, "a name by way of itself");
    FAILS(open("f", O_RDONLY), EACCES, "open a file in it");
    FAILS(open("new", O_CREAT | O_WRONLY, 0644), EACCES, "make a file in it");
    FAILS(mkdir("new", 0755), EACCES, "make a directory in it");
    FAILS(symlink("x", "new"), EACCES, "make a link in it");
    FAILS(rename("f", "g"), EACCES, "rename in it");
    FAILS(chmod("f", 0600), EACCES, "chmod in it");
    FAILS(unlink("f"), EACCES, "remove from it");
    CHECK(stat("/", &st) == 0 && stat(away, &st) == 0, "paths from the root");
    int fd = open(away, O_RDONLY);
    CHECK(fd >= 0, "open one of them");
    close(fd);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        execl("/proc/self/exe", "edges_start", "nothing", (char *) NULL);
        _exit(1);
    }
    int status = -1;
    waitpid(pid, &status, 0);
    CHECK(status == 0, "start a program there");
    CHECK(chdir(base) == 0, "leave it");
    return failures;
}

static int closed_above(void) {
    struct stat st;
    CHECK(stat("f", &st) == 0 && stat(".", &st) == 0 && stat("..", &st) == 0, "below a closed directory");
    CHECK(stat("near", &st) == 0, "by a link in the same directory");
    FAILS(stat("../other", &st), EACCES, "a name in a closed directory above");
    FAILS(stat("../../away", &st), EACCES, "past it");
    FAILS(stat("up/other", &st), EACCES, "by a link that leads up");
    FAILS(stat("../w/f", &st), EACCES, "down again");
    return failures;
}

static void working_directory(void) {
    int root = getuid() == 0;
    static const mode_t modes[] = {02770, 0, 0666, 0700};
    CHECK(chmod(base, 0755) == 0 && mkdir("d", 0755) == 0 && mkdir("d/w", 0755) == 0, "make directories");
    make("away", "a"), make("d/w/f", "f"), make("d/other", "o");
    CHECK(symlink("..", "d/w/up") == 0 && symlink("f", "d/w/near") == 0, "make links");
    for (int i = 0; i < 8; i++) {
        const char *closed = i < 4 ? "d/w" : "d";
        if (!root && (modes[i % 4] & 0100))
            continue; // the user who runs this owns them
        int go[2], here[2];
        if (pipe(go) < 0 || pipe(here) < 0)
            return;
        CHECK(chmod("d", 0777) == 0 && chmod("d/w", 0777) == 0, "open them");
        fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) {
            struct stat st;
            char c = 'x';
            failures = 0;
            CHECK(chdir("d/w") == 0 && (!root || (setgroups(0, NULL) == 0 && setgid(1000) == 0 && setuid(1000) == 0)),
                "become a user");
            CHECK(stat("f", &st) == 0 && stat(".", &st) == 0 && stat("../other", &st) == 0 && stat("up/other", &st) == 0,
                "while they are open");
            if (write(here[1], &c, 1) != 1 || read(go[0], &c, 1) != 1)
                _exit(1);
            int failed = i < 4 ? closed_work() : closed_above();
            fflush(stdout);
            _exit(failed != 0);
        }
        char c;
        if (read(here[0], &c, 1) != 1)
            CHECK(0, "wait for the user");
        CHECK(chmod(closed, modes[i % 4]) == 0 && write(go[1], &c, 1) == 1, "close one");
        int status = -1;
        waitpid(pid, &status, 0);
        if (status != 0) {
            printf("FAIL in %s of mode %o\n", closed, (unsigned) modes[i % 4]);
            failures++;
        }
        close(go[0]), close(go[1]), close(here[0]), close(here[1]);
    }
    chmod("d", 0755), chmod("d/w", 0755);
    unlink("away"), unlink("d/w/f"), unlink("d/other"), unlink("d/w/up"), unlink("d/w/near");
    CHECK(rmdir("d/w") == 0 && rmdir("d") == 0, "nothing else was made");
}

// The names of a directory have the numbers stat tells, also when it moves
// while it is read.
static void listing(void) {
    char name[64];
    mkdir("list", 0755);
    for (int i = 0; i < 300; i++) {
        snprintf(name, sizeof(name), "list/n%d", i);
        make(name, "");
    }
    DIR *dir = opendir("list");
    struct dirent *entry;
    struct stat st;
    int count = 0, wrong = 0;
    while (dir != NULL && (entry = readdir(dir)) != NULL) {
        if (count++ == 5)
            CHECK(rename("list", "listed") == 0, "move a directory that is read");
        if (strcmp(entry->d_name, "..") != 0 &&
                (fstatat(dirfd(dir), entry->d_name, &st, 0) < 0 || st.st_ino != entry->d_ino))
            wrong++;
    }
    CHECK(count == 302 && wrong == 0, "the numbers of a directory's names");
    closedir(dir);
    for (int i = 0; i < 300; i++) {
        snprintf(name, sizeof(name), "listed/n%d", i);
        unlink(name);
    }
    CHECK(rmdir("listed") == 0, "nothing is left in it");
}

static volatile int stop;
static void *replace(void *arg) {
    (void) arg;
    for (int i = 0; i < 1500; i++) {
        make("race.new", i % 2 ? "one" : "two");
        rename("race.new", "race");
        if (i % 3 == 0) {
            unlink("race");
            make("race", "one");
        }
    }
    stop = 1;
    return NULL;
}

// A file opened while its name goes to others is one of them, whole.
static void race(void) {
    make("race", "one");
    pthread_t thread;
    if (pthread_create(&thread, NULL, replace, NULL) != 0)
        return;
    long bad = 0, opened = 0;
    while (!stop) {
        int fd = open("race", O_RDONLY);
        struct stat st;
        if (fd < 0) {
            bad += errno != ENOENT;
            continue;
        }
        opened++;
        bad += fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || (st.st_mode & 0777) != 0644 || st.st_nlink > 1;
        close(fd);
    }
    pthread_join(thread, NULL);
    CHECK(bad == 0 && opened > 0, "open a name that is replaced");
    unlink("race");
}

static int run(char **argv, char **envp) {
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        execve("/proc/self/exe", argv, envp);
        _exit(errno == EFAULT ? 100 : errno == E2BIG ? 101 : 102);
    }
    int status = -1;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// The strings of a new program: many, long, across pages, at a page's end.
static void arguments(void) {
    long page = sysconf(_SC_PAGESIZE);
    static char *argv[402], *envp[202], text[400][40];
    argv[0] = "edges_start";
    argv[1] = "args";
    for (int i = 2; i < 400; i++) {
        snprintf(text[i], sizeof(text[i]), i % 7 == 0 ? "" : "argument-%d", i);
        argv[i] = text[i];
    }
    char *edge = mmap(NULL, page * 3, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    munmap(edge + page * 2, page);
    memset(edge, 'e', page * 2 - 1);
    argv[400] = edge + page - 700; // over a page's end, to the end of what is mapped
    envp[0] = "EDGES_ARGS=400";
    static char env[200][300];
    for (int i = 1; i < 200; i++) {
        snprintf(env[i], sizeof(env[i]), "VARIABLE_%d=%0*d", i, i, i);
        envp[i] = env[i];
    }
    CHECK(run(argv, envp) == 7, "the strings of a program");
    edge[page * 2 - 1] = 'e';
    CHECK(run(argv, envp) == 100, "one that runs into nothing");
    argv[400] = NULL;
    size_t most = 32 * page;
    char *big = malloc(most + 1);
    memset(big, 'b', most);
    big[most] = '\0';
    argv[2] = big;
    if (page == 4096)
        CHECK(run(argv, envp) == 101, "one that is too long");
    big[most - 1] = '\0';
    CHECK(run(argv, envp) == 8, "the longest one");
    free(big);
}

static int started(int argc, char **argv, char **envp) {
    long page = sysconf(_SC_PAGESIZE);
    if (argc == 400 && strlen(argv[2]) == (size_t) (32 * page - 1))
        return 8;
    char want[320];
    if (argc != 401 || strlen(argv[400]) != (size_t) (page + 699) || argv[401] != NULL)
        return 1;
    for (int i = 2; i < 400; i++) {
        snprintf(want, sizeof(want), i % 7 == 0 ? "" : "argument-%d", i);
        if (strcmp(argv[i], want) != 0)
            return 2;
    }
    for (int i = 1; i < 200; i++) {
        snprintf(want, sizeof(want), "VARIABLE_%d=%0*d", i, i, i);
        if (envp[i] == NULL || strcmp(envp[i], want) != 0)
            return 3;
    }
    static char zeros[100000];
    for (size_t i = 0; i < sizeof(zeros); i++)
        if (zeros[i] != 0)
            return 4;
    return 7;
}

// The memory of a child: its own, the parent's, wiped, or not there.
static void memory(void) {
    size_t page = sysconf(_SC_PAGESIZE), size = 5 << 20; // more than two tables
    char *own = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char *shared = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (size_t i = 0; i < size; i += page)
        own[i] = 1, shared[i] = 1;
    char *hole = own + (size / page / 2) * page;
    char *wiped = hole + 16 * page;
    munmap(own + 3 * page, page);
    int no_fork = madvise(hole, 2 * page, MADV_DONTFORK), wipe = madvise(wiped, 2 * page, MADV_WIPEONFORK);
    CHECK(no_fork == 0 && wipe == 0, "madvise for a fork");
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        int bad = 0;
        for (size_t i = 0; i < size; i += page) {
            char *p = own + i;
            shared[i] = 2;
            if (p == own + 3 * page || (p >= hole && p < hole + 2 * page))
                continue;
            bad |= *p != (p >= wiped && p < wiped + 2 * page ? 0 : 1);
            *p = 2;
        }
        unsigned char in;
        bad |= mincore(hole, page, &in) == 0 || mincore(own + 3 * page, page, &in) == 0;
        _exit(bad);
    }
    int status = -1;
    waitpid(pid, &status, 0);
    CHECK(status == 0, "what a child finds in its memory");
    int bad = 0;
    for (size_t i = 0; i < size; i += page)
        bad |= shared[i] != 2 || (i != 3 * page && own[i] != 1);
    CHECK(!bad, "what it leaves in the parent's");
    munmap(own, size), munmap(shared, size);
}

int main(int argc, char **argv, char **envp) {
    if (argc > 1 && strcmp(argv[1], "args") == 0)
        return started(argc, argv, envp);
    if (argc > 1 && strcmp(argv[1], "nothing") == 0)
        return 0;
    if (mkdtemp(base) == NULL || chdir(base) < 0) {
        perror(base);
        return 1;
    }
    moves();
    missing();
    working_directory();
    listing();
    race();
    arguments();
    memory();
    elsewhere(permissions);
    CHECK(chdir("/") == 0 && rmdir(base) == 0, "nothing is left behind");
    if (failures == 0)
        printf("edges_start: ok\n");
    return failures != 0;
}
