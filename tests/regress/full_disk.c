// Fills the disk that the guest's files are on, then makes, renames, links, and
// removes names, and looks whether each is as its call said. For a file system
// of its own with a small size: run_full_disk.sh. "list" prints the names, to
// be compared after a restart.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { NAMES = 6000, FILLS = 9 };
static struct { char type; int mode; } names[NAMES]; // type 0: not there
static int failures, refused;
#define CHECK(ok, ...) do { \
        if (!(ok) && failures++ < 30) { \
            int error = errno; \
            printf("FAIL " __VA_ARGS__); \
            printf(" (errno %d)\n", error); \
        } \
    } while (0)

static const char *name_of(int i) {
    static char text[4][40];
    static int at;
    at = (at + 1) % 4;
    snprintf(text[at], sizeof(text[at]), "/full/names/n%d", i);
    return text[at];
}
static const char *fill_name(int number) {
    static char name[40];
    snprintf(name, sizeof(name), "/full/fill%d", number);
    return name;
}

// Writes until nothing more goes in, down to single bytes.
static void fill(int number) {
    static char block[65536];
    int fd = open(fill_name(number), O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0)
        return;
    for (size_t size = sizeof(block); size > 0; size /= 16)
        while (write(fd, block, size) > 0)
            continue;
    close(fd);
}

static void look(int i) {
    struct stat st;
    int res = lstat(name_of(i), &st);
    if (names[i].type == 0) {
        CHECK(res < 0 && errno == ENOENT, "n%d is there", i);
        return;
    }
    CHECK(res == 0, "n%d is not there", i);
    if (res < 0)
        return;
    mode_t type = names[i].type == 'f' ? S_IFREG : names[i].type == 'd' ? S_IFDIR : names[i].type == 'l' ? S_IFLNK : S_IFIFO;
    CHECK((st.st_mode & S_IFMT) == type, "n%d has type %o", i, st.st_mode & S_IFMT);
    CHECK(names[i].type == 'l' || (int) (st.st_mode & 07777) == names[i].mode, "n%d has mode %o", i, st.st_mode & 07777);
}

// What a call that may lack space said: true when it was done.
static bool done(int res, const char *call, int i) {
    if (res >= 0)
        return true;
    CHECK(errno == ENOSPC, "%s n%d", call, i);
    refused++;
    return false;
}

static int next_there(int from) {
    for (int i = from; i < NAMES; i++)
        if (names[i].type != 0)
            return i;
    return -1;
}

static void change_names(int first, int count) {
    for (int i = first; i < first + count; i++) {
        int mode = 0600 | (i / 8 % 8) << 3, fd, old;
        switch (i % 8) {
            case 0: case 1:
                fd = open(name_of(i), O_WRONLY | O_CREAT | O_EXCL, mode);
                if (done(fd, "open", i)) {
                    names[i].type = 'f', names[i].mode = mode;
                    close(fd);
                }
                break;
            case 2:
                if (done(mkdir(name_of(i), mode), "mkdir", i))
                    names[i].type = 'd', names[i].mode = mode;
                break;
            case 3:
                if (done(symlink("x", name_of(i)), "symlink", i))
                    names[i].type = 'l';
                break;
            case 4:
                if (done(mkfifo(name_of(i), mode), "mkfifo", i))
                    names[i].type = 'p', names[i].mode = mode;
                break;
            case 5:
                if (done(link("/full/one", name_of(i)), "link", i))
                    names[i].type = 'f', names[i].mode = 0640;
                break;
            case 6:
                old = next_there(i > 200 ? i - 200 : 0);
                if (old < 0)
                    break;
                if (done(rename(name_of(old), name_of(i)), "rename", i)) {
                    names[i] = names[old];
                    names[old].type = 0;
                }
                look(old);
                break;
            case 7:
                old = next_there(i / 2);
                if (old < 0)
                    break;
                CHECK((names[old].type == 'd' ? rmdir : unlink)(name_of(old)) == 0, "remove n%d", old);
                names[old].type = 0;
                look(old);
                break;
        }
        look(i);
        if (i % 40 == 0)
            fill(FILLS);
    }
}

static int by_name(const struct dirent **a, const struct dirent **b) {
    return strcmp((*a)->d_name, (*b)->d_name);
}
static int list(bool show) {
    struct dirent **all;
    int count = scandir("/full/names", &all, NULL, by_name), there = 0;
    for (int i = 0; i < count; i++) {
        if (all[i]->d_name[0] == '.')
            continue;
        char name[300];
        struct stat st = {0};
        snprintf(name, sizeof(name), "/full/names/%s", all[i]->d_name);
        CHECK(lstat(name, &st) == 0, "%s is listed and not there", name);
        if (show)
            printf("%s %o %d %d\n", name, st.st_mode, (int) st.st_nlink, (int) st.st_uid);
        there++;
    }
    return there;
}

static void look_at_all(void) {
    int there = 0;
    for (int i = 0; i < NAMES; i++) {
        look(i);
        there += names[i].type != 0;
    }
    int listed = list(false);
    CHECK(listed == there, "%d names are listed, %d are there", listed, there);
}

int main(int argc, char **argv) {
    static char block[65536];
    umask(0);
    if (argc > 1 && !strcmp(argv[1], "list")) {
        list(true);
        return failures != 0;
    }
    CHECK(mkdir("/full", 0755) == 0 && mkdir("/full/names", 0755) == 0, "mkdir");
    close(open("/full/one", O_WRONLY | O_CREAT, 0640));
    // These are given back below: 18 MiB.
    for (int i = 0; i < FILLS; i++) {
        int fd = open(fill_name(i), O_WRONLY | O_CREAT, 0644);
        for (int n = 0; n < 32; n++)
            CHECK(write(fd, block, sizeof(block)) == sizeof(block), "write %s", fill_name(i));
        close(fd);
    }
    fill(FILLS);
    change_names(0, 4000);
    printf("on the full disk %d of 4000 were refused\n", refused);
    look_at_all();

    // With space again everything works again.
    for (int i = 0; i < FILLS; i++)
        CHECK(unlink(fill_name(i)) == 0, "remove %s", fill_name(i));
    for (int i = 4000; i < 4040; i++) {
        int fd = open(name_of(i), O_WRONLY | O_CREAT | O_EXCL, 0600);
        CHECK(fd >= 0, "open n%d with space again", i);
        names[i].type = fd >= 0 ? 'f' : 0, names[i].mode = 0600;
        close(fd);
        look(i);
    }
    // And the disk is left full.
    fill(FILLS);
    change_names(4040, 200);
    look_at_all();
    if (failures == 0)
        printf("full_disk: ok\n");
    else
        printf("full_disk: %d failures\n", failures);
    return failures != 0;
}
