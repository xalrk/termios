// The few kernel symbols kernel/fsnotify.c and util/sync.c use, for building
// the inotify core without the rest of the emulator: on hosts where the
// emulator itself does not build (the macOS runner) and for quick local runs
// of the unit tests. The real implementations are in fs/ and kernel/.
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel/fs.h"
#include "kernel/task.h"
#include "fs/fd.h"
#include "fs/inode.h"
#include "fs/poll.h"
#include "fs/proc.h"

__thread struct task *current;
atomic_ulong harness_poll_wakeups;

void mount_retain(struct mount *mount) {
    __atomic_add_fetch(&mount->refcount, 1, __ATOMIC_SEQ_CST);
}

void mount_release(struct mount *mount) {
    __atomic_sub_fetch(&mount->refcount, 1, __ATOMIC_SEQ_CST);
}

// No guest has files open in these tests.
bool inode_in_use(struct mount *mount, ino_t ino) {
    (void) mount;
    (void) ino;
    return false;
}

void inode_name_gone(struct mount *mount, ino_t ino, ino_t dir, const char *name) {
    (void) mount;
    (void) ino;
    (void) dir;
    (void) name;
}

bool inode_gone_name(struct inode_data *inode, struct gone_name *out) {
    (void) inode;
    (void) out;
    return false;
}

bool is_adhoc_fd(struct fd *fd) {
    (void) fd;
    return true;
}

void poll_wakeup(struct fd *fd, int events) {
    (void) fd;
    (void) events;
    atomic_fetch_add(&harness_poll_wakeups, 1);
}

// F_NOTIFY's signals: not part of these tests.
void fd_async_note(struct fd *fd, int events) {
    (void) fd;
    (void) events;
}

int fd_async_set_directory(struct fd *fd, fd_t f, bool on) {
    (void) fd;
    (void) f;
    (void) on;
    return 0;
}

int fd_owner_set(struct fd *fd, int who, bool is_thread, bool force) {
    (void) fd;
    (void) who;
    (void) is_thread;
    (void) force;
    return 0;
}

void proc_printf(struct proc_data *buf, const char *format, ...) {
    char line[512];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (n <= 0)
        return;
    char *data = realloc(buf->data, buf->size + n + 1);
    if (data == NULL)
        return;
    memcpy(data + buf->size, line, n + 1);
    buf->data = data;
    buf->size += n;
    buf->capacity = buf->size + 1;
}

void ish_printk(const char *msg, ...) {
    va_list args;
    va_start(args, msg);
    vfprintf(stderr, msg, args);
    va_end(args);
}
