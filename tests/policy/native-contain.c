// Tests the file system containment of native programs (app/NativeContain.h)
// on the host: a guest tree and a mounted folder are allowed, and no name,
// relative path, ".." or host link reaches a file outside them; a folder
// mounted read-only can be read and never changes. Also the
// global git excludes file worked out in guest paths, as the guest's rg finds
// it. Runs on Linux and macOS (where the Darwin calls are the app's).
#include "app/NativeContain.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

static unsigned checks;
#define CHECK(condition) do { checks++; if (!(condition)) { \
    fprintf(stderr, "%s:%d: check failed: %s (errno %d)\n", __FILE__, __LINE__, #condition, errno); exit(1); } } while (0)

static char base[NATIVE_CONTAIN_PATH_MAX], root[NATIVE_CONTAIN_PATH_MAX + 16], mount[NATIVE_CONTAIN_PATH_MAX + 16],
    read_only[NATIVE_CONTAIN_PATH_MAX + 16];

static bool within(const char *path, const char *dir) {
    size_t n = strlen(dir);
    return strncmp(path, dir, n) == 0 && (path[n] == '/' || path[n] == '\0');
}

static bool allowed(const char *path) {
    return within(path, root) || within(path, mount) || within(path, read_only);
}

static bool writable(const char *path) {
    char file[NATIVE_CONTAIN_PATH_MAX + 32];
    snprintf(file, sizeof(file), "%s/single", mount); // a file mounted read-only on its own
    return !within(path, read_only) && !within(path, file);
}

static char *at(const char *relative) {
    static char paths[8][NATIVE_CONTAIN_PATH_MAX * 2];
    static unsigned next;
    char *out = paths[next++ % 8];
    snprintf(out, sizeof(paths[0]), "%s/%s", base, relative);
    return out;
}

static void put(const char *relative, const char *text) {
    FILE *file = fopen(at(relative), "w");
    CHECK(file != NULL);
    fputs(text, file);
    fclose(file);
}

static void make_link(const char *target, const char *relative) {
    CHECK(symlink(target, at(relative)) == 0);
}

// open as the program does; returns the descriptor or -1 with errno.
static int open_read(const char *path) {
    return native_contain_openat(AT_FDCWD, path, O_RDONLY | O_CLOEXEC, 0);
}

static void expect_missing_open(const char *path) {
    errno = 0;
    int fd = open_read(path);
    CHECK(fd < 0 && errno == ENOENT);
    struct stat st;
    errno = 0;
    CHECK(native_contain_fstatat(AT_FDCWD, path, &st, 0) < 0 && errno == ENOENT);
}

static void read_back(int fd, const char *want) {
    char buffer[64] = {0};
    CHECK(fd >= 0);
    CHECK(read(fd, buffer, sizeof(buffer) - 1) == (ssize_t) strlen(want));
    CHECK(strcmp(buffer, want) == 0);
    close(fd);
}

static void test_inside(void) {
    read_back(open_read(at("root/home/a.txt")), "inside\n");
    read_back(open_read(at("mount/m.txt")), "mounted\n");
    struct stat st;
    CHECK(native_contain_fstatat(AT_FDCWD, at("root/home"), &st, 0) == 0 && S_ISDIR(st.st_mode));
    CHECK(native_contain_fstatat(AT_FDCWD, at("root/home/a.txt"), &st, AT_SYMLINK_NOFOLLOW) == 0 &&
          S_ISREG(st.st_mode));
    // A link inside that stays inside: followed, and itself seen by lstat.
    CHECK(native_contain_fstatat(AT_FDCWD, at("mount/in"), &st, 0) == 0 && S_ISREG(st.st_mode));
    CHECK(native_contain_fstatat(AT_FDCWD, at("mount/in"), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode));
    char *resolved = native_contain_realpath(at("root/home/../home/a.txt"), NULL);
    CHECK(resolved != NULL && within(resolved, root));
    free(resolved);
    // A missing name inside keeps the system's answer.
    errno = 0;
    CHECK(open_read(at("root/home/nosuch")) < 0 && errno == ENOENT);
    errno = 0;
    CHECK(open_read(at("root/home/a.txt/x")) < 0 && errno == ENOTDIR);
    // Writes inside work.
    int fd = native_contain_openat(AT_FDCWD, at("root/home/new.txt"), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0 && write(fd, "w", 1) == 1);
    close(fd);
    CHECK(native_contain_unlinkat(AT_FDCWD, at("root/home/new.txt"), 0) == 0);
    // The caller's blocking mode is kept.
    fd = open_read(at("root/home/a.txt"));
    CHECK(fd >= 0 && !(fcntl(fd, F_GETFL) & O_NONBLOCK));
    close(fd);
}

// The reported route: core.excludesFile = ~/../../../outside/secret with
// HOME the host path of the guest's home.
static void test_reported_route(void) {
    char path[NATIVE_CONTAIN_PATH_MAX * 2];
    snprintf(path, sizeof(path), "%s/root/home/../../outside/secret", base);
    expect_missing_open(path);
    snprintf(path, sizeof(path), "%s/root/home/../../outside/nosuch", base);
    expect_missing_open(path);
    // Present but unreadable outside: still "missing", not "denied".
    expect_missing_open(at("outside/locked"));
    char *resolved = native_contain_realpath(at("root/home/../../outside/secret"), NULL);
    CHECK(resolved == NULL && errno == ENOENT);
    CHECK(native_contain_realpath(at("outside"), NULL) == NULL);
}

// A relative path with enough "..", from a working directory in the guest.
static void test_relative_dotdot(void) {
    char saved[NATIVE_CONTAIN_PATH_MAX];
    CHECK(getcwd(saved, sizeof(saved)) != NULL);
    CHECK(chdir(at("root/home")) == 0);
    read_back(open_read("a.txt"), "inside\n");
    read_back(open_read("../home/a.txt"), "inside\n");
    expect_missing_open("../../outside/secret");
    expect_missing_open("../../../../../../../../../../../../../etc/passwd");
    expect_missing_open("../..");
    char buffer[16];
    CHECK(native_contain_readlinkat(AT_FDCWD, "../../outside/link", buffer, sizeof(buffer)) < 0 && errno == ENOENT);
    CHECK(native_contain_unlinkat(AT_FDCWD, "../../outside/secret", 0) < 0 && errno == ENOENT);
    CHECK(native_contain_faccessat(AT_FDCWD, "../../outside/secret", R_OK, 0) < 0 && errno == ENOENT);
    CHECK(native_contain_faccessat(AT_FDCWD, "a.txt", R_OK, 0) == 0);
    // Relative to a directory descriptor, as fstatat is called by walkers.
    int dir = native_contain_openat(AT_FDCWD, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    CHECK(dir >= 0);
    struct stat st;
    CHECK(native_contain_fstatat(dir, "a.txt", &st, AT_SYMLINK_NOFOLLOW) == 0);
    errno = 0;
    CHECK(native_contain_fstatat(dir, "../../outside/secret", &st, 0) < 0 && errno == ENOENT);
    CHECK(native_contain_openat(dir, "../../outside/secret", O_RDONLY, 0) < 0 && errno == ENOENT);
    close(dir);
    CHECK(chdir(saved) == 0);
}

// Host links (a mounted folder can hold them) to files and folders outside.
static void test_through_links(void) {
    expect_missing_open(at("mount/L"));
    expect_missing_open(at("mount/D/secret"));
    expect_missing_open(at("mount/R"));
    expect_missing_open(at("mount/X/secret"));
    expect_missing_open(at("mount/locked-link"));
    struct stat st;
    // The link itself is in the folder: lstat sees a link.
    CHECK(native_contain_fstatat(AT_FDCWD, at("mount/L"), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode));
    char buffer[NATIVE_CONTAIN_PATH_MAX];
    ssize_t n = native_contain_readlinkat(AT_FDCWD, at("mount/R"), buffer, sizeof(buffer) - 1);
    CHECK(n > 0);
    buffer[n] = '\0';
    CHECK(strcmp(buffer, "../outside/secret") == 0);
    CHECK(native_contain_openat(AT_FDCWD, at("mount/D"), O_RDONLY | O_DIRECTORY, 0) < 0 && errno == ENOENT);
    CHECK(native_contain_realpath(at("mount/L"), NULL) == NULL && errno == ENOENT);
    // A write through a link creates and truncates nothing outside.
    int fd = native_contain_openat(AT_FDCWD, at("mount/L"), O_WRONLY | O_TRUNC, 0);
    CHECK(fd < 0);
    fd = native_contain_openat(AT_FDCWD, at("mount/D/created"), O_WRONLY | O_CREAT, 0644);
    CHECK(fd < 0 && errno == ENOENT);
    CHECK(access(at("outside/created"), F_OK) != 0);
    read_back(open(at("outside/secret"), O_RDONLY), "secret\n");
    // A dangling link to outside is as missing as a live one.
    expect_missing_open(at("mount/dangling"));
}

#define EXPECT(call, error) do { errno = 0; CHECK((call) < 0 && errno == (error)); } while (0)

// A folder the user mounted read-only: everything in it can be read, and
// nothing in it changes.
static void test_read_only(void) {
    const char *file = "reading/f.txt";
    read_back(open_read(at(file)), "kept\n");
    EXPECT(native_contain_openat(AT_FDCWD, at(file), O_WRONLY, 0), EROFS);
    EXPECT(native_contain_openat(AT_FDCWD, at(file), O_RDWR | O_APPEND, 0), EROFS);
    EXPECT(native_contain_openat(AT_FDCWD, at(file), O_WRONLY | O_CREAT | O_TRUNC, 0644), EROFS);
    EXPECT(native_contain_openat(AT_FDCWD, at(file), O_RDONLY | O_TRUNC, 0), EROFS);
    EXPECT(native_contain_openat(AT_FDCWD, at(file), O_WRONLY | O_CREAT | O_EXCL, 0644), EEXIST);
    EXPECT(native_contain_openat(AT_FDCWD, at("reading/new"), O_WRONLY | O_CREAT, 0644), EROFS);
    EXPECT(native_contain_openat(AT_FDCWD, at("reading/new"), O_RDONLY | O_CREAT, 0644), EROFS);
    EXPECT(native_contain_openat(AT_FDCWD, at("reading/new"), O_WRONLY, 0), ENOENT);
    EXPECT(native_contain_openat(AT_FDCWD, at("reading/below/new"), O_WRONLY | O_CREAT, 0644), EROFS);
    EXPECT(native_contain_openat(AT_FDCWD, at("reading/below"), O_WRONLY, 0), EISDIR);
    // By a link and by a relative name, from a folder that is writable.
    EXPECT(native_contain_openat(AT_FDCWD, at("mount/to-read-only/new"), O_WRONLY | O_CREAT, 0644), EROFS);
    EXPECT(native_contain_openat(AT_FDCWD, at("mount/../reading/f.txt"), O_WRONLY | O_TRUNC, 0), EROFS);
    // What changes nothing works.
    read_back(native_contain_openat(AT_FDCWD, at(file), O_RDONLY | O_CREAT, 0644), "kept\n");
    EXPECT(native_contain_unlinkat(AT_FDCWD, at(file), 0), EROFS);
    EXPECT(native_contain_unlinkat(AT_FDCWD, at("reading/below"), AT_REMOVEDIR), EROFS);
    CHECK(native_contain_faccessat(AT_FDCWD, at(file), R_OK, 0) == 0);
    EXPECT(native_contain_faccessat(AT_FDCWD, at(file), W_OK, 0), EROFS);
    EXPECT(native_contain_faccessat(AT_FDCWD, at("reading"), R_OK | W_OK, 0), EROFS);
    EXPECT(native_contain_faccessat(AT_FDCWD, at("mount/to-read-only"), W_OK, 0), EROFS);
    CHECK(native_contain_faccessat(AT_FDCWD, at("mount/m.txt"), W_OK, 0) == 0);
    char leaf[NAME_MAX + 1];
    EXPECT(native_contain_change(AT_FDCWD, at("reading/new"), leaf, sizeof(leaf)), EROFS);
    int parent = native_contain_change(AT_FDCWD, at("mount/new"), leaf, sizeof(leaf));
    CHECK(parent >= 0 && strcmp(leaf, "new") == 0);
    close(parent);
    // An open file, for the calls that change one by its descriptor.
    int fd = open_read(at(file)), other = open_read(at("mount/m.txt")), ends[2];
    CHECK(pipe(ends) == 0);
    CHECK(native_contain_fd_read_only(fd) && !native_contain_fd_read_only(other));
    close(fd), close(other), close(ends[0]), close(ends[1]);
    // One file of a writable folder.
    EXPECT(native_contain_openat(AT_FDCWD, at("mount/single"), O_WRONLY | O_TRUNC, 0), EROFS);
    EXPECT(native_contain_unlinkat(AT_FDCWD, at("mount/single"), 0), EROFS);
    read_back(open(at("mount/single"), O_RDONLY), "single\n");
    read_back(open(at(file), O_RDONLY), "kept\n");
    CHECK(access(at("reading/new"), F_OK) != 0 && access(at("reading/below"), F_OK) == 0);
    // Truncation where it is allowed.
    fd = native_contain_openat(AT_FDCWD, at("mount/short"), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0 && write(fd, "longer", 6) == 6);
    close(fd);
    fd = native_contain_openat(AT_FDCWD, at("mount/short"), O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0 && write(fd, "s", 1) == 1);
    close(fd);
    read_back(open_read(at("mount/short")), "s");
}

// Out of descriptors, a name is not "missing": rg's ignore files would
// silently drop out. Allowed missing and existing names, reads, writes and
// stats all fail with EMFILE; with one descriptor free the answers are the
// usual ones again.
static void test_descriptor_pressure(void) {
    struct rlimit saved, low;
    CHECK(getrlimit(RLIMIT_NOFILE, &saved) == 0);
    low = saved;
    low.rlim_cur = 64;
    CHECK(setrlimit(RLIMIT_NOFILE, &low) == 0);
    int fillers[64], count = 0;
    for (int fd; count < 64 && (fd = dup(0)) >= 0;)
        fillers[count++] = fd;
    CHECK(count > 0 && count < 64 && dup(0) < 0 && errno == EMFILE);
    const char *names[] = {at("root/home/nosuch"), at("root/home/a.txt"), at("mount/m.txt"), at("root/home")};
    struct stat st;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        errno = 0;
        CHECK(open_read(names[i]) < 0 && errno == EMFILE);
        errno = 0;
        CHECK(native_contain_fstatat(AT_FDCWD, names[i], &st, 0) < 0 && errno == EMFILE);
        errno = 0;
        CHECK(native_contain_fstatat(AT_FDCWD, names[i], &st, AT_SYMLINK_NOFOLLOW) < 0 && errno == EMFILE);
    }
    errno = 0;
    CHECK(native_contain_openat(AT_FDCWD, at("root/home/new.txt"), O_WRONLY | O_CREAT, 0644) < 0 && errno == EMFILE);
    CHECK(access(at("root/home/new.txt"), F_OK) != 0);
    errno = 0;
    CHECK(native_contain_unlinkat(AT_FDCWD, at("root/home/a.txt"), 0) < 0 && errno == EMFILE);
    CHECK(access(at("root/home/a.txt"), F_OK) == 0);
    // One free descriptor: enough for the directory of a missing name.
    close(fillers[--count]);
    errno = 0;
    CHECK(open_read(at("root/home/nosuch")) < 0 && errno == ENOENT);
    errno = 0;
    CHECK(native_contain_fstatat(AT_FDCWD, at("root/home/nosuch"), &st, 0) < 0 && errno == ENOENT);
    expect_missing_open(at("mount/L"));
    while (count > 0)
        close(fillers[--count]);
    CHECK(setrlimit(RLIMIT_NOFILE, &saved) == 0);
    read_back(open_read(at("root/home/a.txt")), "inside\n");
}

static long fake_reader(void *context, const char *path, char *buffer, size_t size) {
    const char *const *files = context;
    for (; files[0] != NULL; files += 2) {
        if (strcmp(files[0], path) == 0) {
            size_t n = strlen(files[1]);
            if (n > size)
                n = size;
            memcpy(buffer, files[1], n);
            return (long) n;
        }
    }
    return -1;
}

static void expect_value(const char *config, const char *want) {
    char out[256];
    bool found = native_git_excludes_value(config, strlen(config), out, sizeof(out));
    if (want == NULL) {
        CHECK(!found);
    } else {
        CHECK(found);
        if (strcmp(out, want) != 0)
            fprintf(stderr, "config %s: got [%s], want [%s]\n", config, out, want);
        CHECK(strcmp(out, want) == 0);
    }
}

static void expect_global(const char *home, const char *xdg, const char *const *files, const char *want) {
    char out[NATIVE_CONTAIN_PATH_MAX];
    bool found = native_git_global_excludes(home, xdg, fake_reader, (void *) files, out, sizeof(out));
    if (want == NULL) {
        CHECK(!found);
    } else {
        CHECK(found);
        if (strcmp(out, want) != 0)
            fprintf(stderr, "global excludes: got [%s], want [%s]\n", out, want);
        CHECK(strcmp(out, want) == 0);
    }
}

static void test_git_excludes(void) {
    expect_value("[core]\n\texcludesFile = ~/.gitignore_global\n", "~/.gitignore_global");
    expect_value("[core]\nEXCLUDESFILE=/a/b\n", "/a/b");
    expect_value("excludesfile = \"/quoted/path\"\n", "/quoted/path");
    expect_value("excludesfile = /trailing\"  \n", "/trailing");
    expect_value("excludesfile = /two words\nexcludesfile = /second\n", "/second");
    expect_value("excludesfile = /x \"\n", "/x");
    expect_value("excludesfile = \"\"\n", "\"");
    expect_value("  excludesfile\n  =\n  /spread\n", "/spread");
    expect_value("# excludesfile = /comment\n", NULL);
    expect_value("myexcludesfile = /prefixed\n", NULL);
    expect_value("excludesfile =\n", NULL);
    expect_value("excludesfile = /bad\xff\n", NULL);
    expect_value("excludesfile = /last-line-no-newline", "/last-line-no-newline");
    expect_value("excludesfile = ~/../../../../escape\n", "~/../../../../escape");

    // HOME's .gitconfig first, "~" as the guest's HOME, then XDG, then the default.
    const char *const home_first[] = {
        "/root/.gitconfig", "[core]\nexcludesfile = ~/../../../x\n",
        "/root/.config/git/config", "excludesfile = /from-xdg\n", NULL};
    expect_global("/root", NULL, home_first, "/root/../../../x");
    const char *const xdg_config[] = {"/cfg/git/config", "excludesfile = ~/g\n", NULL};
    expect_global("/root", "/cfg", xdg_config, "/root/g");
    const char *const home_config[] = {"/root/.config/git/config", "excludesfile = rel/ignore\n", NULL};
    expect_global("/root", "", home_config, "rel/ignore");
    const char *const none[] = {NULL};
    expect_global("/root", NULL, none, "/root/.config/git/ignore");
    expect_global("/root/", "/cfg/", none, "/cfg/git/ignore");
    expect_global(NULL, NULL, none, NULL);
    // Without HOME, "~" stays as written.
    const char *const no_home[] = {"/cfg/git/config", "excludesfile = ~/k\n", NULL};
    expect_global(NULL, "/cfg", no_home, "~/k");
    // Each "~" becomes HOME.
    const char *const tildes[] = {"/h/.gitconfig", "excludesfile = ~/a~b\n", NULL};
    expect_global("/h", NULL, tildes, "/h/a/hb");
}

int main(void) {
    char template[] = "/tmp/native-contain-XXXXXX";
    CHECK(mkdtemp(template) != NULL);
    CHECK(realpath(template, base) != NULL);
    snprintf(root, sizeof(root), "%s/root", base);
    snprintf(mount, sizeof(mount), "%s/mount", base);
    snprintf(read_only, sizeof(read_only), "%s/reading", base);
    CHECK(mkdir(read_only, 0755) == 0 && mkdir(at("reading/below"), 0755) == 0);
    CHECK(mkdir(root, 0755) == 0 && mkdir(at("root/home"), 0755) == 0);
    CHECK(mkdir(mount, 0755) == 0 && mkdir(at("outside"), 0755) == 0);
    put("root/home/a.txt", "inside\n");
    put("mount/m.txt", "mounted\n");
    put("mount/single", "single\n");
    put("reading/f.txt", "kept\n");
    put("outside/secret", "secret\n");
    put("outside/locked", "locked\n");
    CHECK(chmod(at("outside/locked"), 0) == 0);
    make_link(at("outside/secret"), "mount/L");
    make_link(at("outside"), "mount/D");
    make_link("../outside/secret", "mount/R");
    make_link("../outside", "mount/X");
    make_link(at("outside/locked"), "mount/locked-link");
    make_link(at("outside/gone"), "mount/dangling");
    make_link("m.txt", "mount/in");
    make_link("../reading", "mount/to-read-only");
    make_link("secret", "outside/link");
    native_contain_allowed = allowed;
    native_contain_writable = writable;

    test_inside();
    test_reported_route();
    test_relative_dotdot();
    test_through_links();
    test_read_only();
    test_descriptor_pressure();
    test_git_excludes();

    chmod(at("outside/locked"), 0600);
    char command[NATIVE_CONTAIN_PATH_MAX + 16];
    snprintf(command, sizeof(command), "rm -rf '%s'", base);
    if (system(command) != 0)
        fprintf(stderr, "could not remove %s\n", base);
    printf("native-contain: %u checks passed\n", checks);
    return 0;
}
