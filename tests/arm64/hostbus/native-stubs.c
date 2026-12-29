// Stand-ins for the emulator symbols kernel/hostbus.c uses, so the bus can be
// unit-tested and fuzzed on any host (including under sanitizers) without
// libish. CI also links the same tests against the real libish.a.
#include <errno.h>
#include <stdatomic.h>
#include "kernel/task.h"
#include "kernel/errno.h"
#include "fs/fd.h"
#include "fs/dev.h"
#include "fs/poll.h"

__thread struct task *current = NULL;

atomic_int stub_poll_wakeups;

void poll_wakeup(struct fd *fd, int events) {
    (void) fd;
    (void) events;
    atomic_fetch_add(&stub_poll_wakeups, 1);
}

int dyn_dev_register(struct dev_ops *ops, int type, int major, int minor) {
    (void) ops;
    (void) type;
    (void) major;
    (void) minor;
    return 0;
}

int generic_getpath(struct fd *fd, char *buf) {
    (void) fd;
    (void) buf;
    return _ENOENT;
}

// Linux and glibc share errno numbers on the hosts these tests run on.
int err_map(int err) {
    return -err;
}
