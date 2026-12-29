// The standard descriptors of an app terminal session (create_stdio, as
// app/TerminalViewController.m sets them up for a new pty): the session's
// first process must hold the pty slave itself, opened by its path, so that
// readlink(/proc/self/fd/0) and ttyname(3) name /dev/pts/N, fstat matches a
// stat of that path, the pty is the session's controlling terminal and
// /dev/tty opens it. Runs the kernel side on a small fakefs root:
//   session-stdio FAKEFS_DATA
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "kernel/init.h"
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/tty.h"
#include "fs/devices.h"
#include "fs/path.h"
#define ISH_INTERNAL
#include "fs/fake.h"
#undef ISH_INTERNAL

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %d: %s\n", __LINE__, #cond); failures++; } } while (0)

static int discard_write(struct tty *tty, const void *buf, size_t len, bool blocking) {
    (void) tty; (void) buf; (void) blocking;
    return (int) len;
}
static const struct tty_driver_ops terminal_ops = {.write = discard_write};
static struct tty_driver terminal_driver = {.ops = &terminal_ops};

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    assert(argc == 2);
    assert(mount_root(&fakefs, argv[1]) == 0 && become_first_process() == 0);
    assert(do_mount(&procfs, "proc", "/proc", "", 0) == 0);
    assert(do_mount(&devptsfs, "devpts", "/dev/pts", "", 0) == 0);

    // What the app does for a new terminal session.
    struct tty *tty = pty_open_fake(&terminal_driver);
    assert(!IS_ERR(tty));
    assert(become_new_init_child() == 0);
    char name[64];
    snprintf(name, sizeof(name), "/dev/pts/%d", tty->num);
    int err = create_stdio(name, TTY_PSEUDO_SLAVE_MAJOR, tty->num);
    CHECK(err == 0);
    tty_release(tty);

    for (int i = 0; i < 3; i++) {
        struct fd *fd = current->files->files[i];
        CHECK(fd != NULL && fd->tty == tty);
        CHECK(fd != NULL && S_ISCHR(fd->type));
        char path[MAX_PATH] = "";
        if (fd != NULL && generic_getpath(fd, path) < 0)
            strcpy(path, "(none)");
        char link[MAX_PATH] = "", proc[64];
        snprintf(proc, sizeof(proc), "/proc/self/fd/%d", i);
        ssize_t n = generic_readlinkat(AT_PWD, proc, link, sizeof(link) - 1);
        if (n >= 0)
            link[n] = '\0';
        printf("fd %d: path %s, %s -> %s\n", i, path, proc, n >= 0 ? link : "(error)");
        CHECK(strcmp(path, name) == 0);
        CHECK(n >= 0 && strcmp(link, name) == 0);
        // ttyname(3) compares fstat of the descriptor with stat of the name.
        struct statbuf by_fd = {0}, by_name = {0};
        CHECK(fd != NULL && fd->mount != NULL && fd->mount->fs->fstat(fd, &by_fd) == 0);
        CHECK(generic_statat(AT_PWD, name, &by_name, true) == 0);
        CHECK(by_fd.rdev == by_name.rdev && by_fd.inode == by_name.inode);
    }
    // One descriptor shared by 0-2, as before.
    CHECK(current->files->files[0] == current->files->files[1] &&
          current->files->files[1] == current->files->files[2]);
    // The pty is the controlling terminal of the session the process leads.
    CHECK(current->group->sid == current->pid);
    CHECK(current->group->tty == tty);
    CHECK(tty->session == current->pid);
    // /dev/tty is it.
    struct fd *dev_tty = generic_open("/dev/tty", O_RDWR_, 0);
    CHECK(!IS_ERR(dev_tty) && dev_tty->tty == tty);
    if (!IS_ERR(dev_tty))
        fd_close(dev_tty);
    // The terminal counts the session's one open description (plus nothing
    // left over from a first open that was closed again).
    CHECK(tty->open_fds == 1);

    if (failures) {
        printf("session-stdio-failed\n");
        return 1;
    }
    printf("session-stdio-ok\n");
    return 0;
}
