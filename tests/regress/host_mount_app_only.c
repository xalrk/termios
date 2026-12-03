// Host-linked: mount(2) from a guest program refuses the file system types
// only the app may mount ("ios" and "ios-unsafe", whose mount presents the
// Files folder picker, and any type registered with FS_APP_ONLY) with EPERM,
// before the type's mount callback runs and without holding mounts_lock.
// Other registered types still reach their callback, and the app's own path,
// do_mount, still mounts the refused types. Stand-in types play the part of
// the app's: their mount callback only counts its calls.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/init.h"
#include "fs/real.h"
#include "kernel/task.h"

static int mount_calls;
static int standin_mount(struct mount *UNUSED(mount)) {
    mount_calls++;
    // Nothing gets mounted: the test only needs to see the call.
    return _ENOSPC;
}
static struct fd *standin_open(struct mount *UNUSED(mount), const char *UNUSED(path), int UNUSED(flags), int UNUSED(mode)) {
    return ERR_PTR(_ENOENT);
}
static int standin_stat(struct mount *UNUSED(mount), const char *UNUSED(path), struct statbuf *UNUSED(stat)) {
    return _ENOENT;
}
static int standin_fstat(struct fd *UNUSED(fd), struct statbuf *UNUSED(stat)) {
    return _EBADF;
}
#define STANDIN(var, type) \
    static const struct fs_ops var = { \
        .name = type, .mount = standin_mount, .open = standin_open, \
        .stat = standin_stat, .fstat = standin_fstat, \
    }
STANDIN(ios_standin, "ios");
STANDIN(ios_unsafe_standin, "ios-unsafe");
STANDIN(app_only_standin, "standin-app-only");
STANDIN(guest_standin, "standin-guest");

static addr_t strings;
static addr_t guest_string(const char *s) {
    static size_t used;
    addr_t at = strings + used;
    assert(used + strlen(s) + 1 <= 4096);
    assert(!user_write(at, s, strlen(s) + 1));
    used += strlen(s) + 1;
    return at;
}

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static void guest_mount(const char *type, int want_err, int want_calls) {
    int before = mount_calls;
    int err = (int_t) sys_mount(guest_string("x"), guest_string("/tmp"), guest_string(type), 0, 0);
    char what[200];
    snprintf(what, sizeof(what), "guest mount -t %s: error %d (want %d), mount callback run %d time(s) (want %d)",
        type, err, want_err, mount_calls - before, want_calls);
    check(err == want_err && mount_calls - before == want_calls, what);
    // Not held on return, so nothing a type's mount does can stall lookups.
    bool free = trylock(&mounts_lock) == 0;
    if (free)
        unlock(&mounts_lock);
    check(free, "mounts_lock is free afterwards");
}

int main(void) {
    alarm(10);
    assert(!mount_root(&realfs, "/") && !become_first_process());
    // PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS
    strings = sys_mmap64(0, 4096, 3, 0x22, -1, 0);
    assert(strings < (addr_t) -4096);

    fs_register(&ios_standin);
    fs_register(&ios_unsafe_standin);
#ifdef FS_APP_ONLY // absent before the refusal existed; the cases above still run
    fs_register_flags(&app_only_standin, FS_APP_ONLY);
#endif
    fs_register(&guest_standin);

    guest_mount("ios", _EPERM, 0);
    guest_mount("ios-unsafe", _EPERM, 0);
#ifdef FS_APP_ONLY
    guest_mount("standin-app-only", _EPERM, 0);
#endif
    guest_mount("standin-guest", _ENOSPC, 1);

    // The app mounts saved and picked folders with do_mount directly.
    int before = mount_calls;
    lock(&mounts_lock);
    int err = do_mount(&ios_standin, "x", "/tmp", "", 0);
    unlock(&mounts_lock);
    check(err == _ENOSPC && mount_calls == before + 1, "app do_mount of ios reaches the mount callback");

    if (failures) {
        printf("mount-app-only: %d failure(s)\n", failures);
        return 1;
    }
    puts("mount-app-only-ok");
    return 0;
}
