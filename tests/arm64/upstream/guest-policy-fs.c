// Actual mount(2) and /proc/ish/defaults paths with test-only app policies:
// guest realfs mounts outside an allowed directory are refused, mounts the
// app makes are not checked, guests change only writable defaults, and realfs
// never follows a host symbolic link (one swapped in after the guest path walk).
#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "kernel/init.h"
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/memory.h"
#include "fs/real.h"
#include "fs/path.h"
#include "fs/proc.h"
#include "fs/proc/ish.h"

#define GUEST_STRINGS_PAGE 0x100
#define GUEST_STRINGS_PAGES 16

static char allowed[PATH_MAX];
static unsigned policy_calls;
static char policy_path[PATH_MAX];

static int test_mount_policy(const char *host_path) {
    policy_calls++;
    snprintf(policy_path, sizeof(policy_path), "%s", host_path);
    size_t n = strlen(allowed);
    if (strncmp(host_path, allowed, n) == 0 && (host_path[n] == '\0' || host_path[n] == '/'))
        return 0;
    return _EPERM;
}

static addr_t next_string = GUEST_STRINGS_PAGE << PAGE_BITS;
static addr_t guest_string(const char *text) {
    addr_t address = next_string;
    assert(user_write(address, text, strlen(text) + 1) == 0);
    next_string += strlen(text) + 1;
    assert(next_string < (GUEST_STRINGS_PAGE + GUEST_STRINGS_PAGES) << PAGE_BITS);
    return address;
}

static int guest_mount(const char *source, const char *point, const char *type) {
    return (int) sys_mount(guest_string(source), guest_string(point), guest_string(type), 0, 0);
}

static int guest_umount(const char *point) {
    return (int) sys_umount2(guest_string(point), 0);
}

static void host_path(char *out, const char *base, const char *name) {
    assert(snprintf(out, PATH_MAX, "%s/%s", base, name) < PATH_MAX);
}

static void expect_file(const char *path, const char *want) {
    struct fd *fd = generic_open(path, O_RDONLY_, 0);
    assert(!IS_ERR(fd));
    char buffer[64] = {0};
    ssize_t n = fd->ops->read != NULL ? fd->ops->read(fd, buffer, sizeof(buffer) - 1) :
            fd->ops->pread(fd, buffer, sizeof(buffer) - 1, 0);
    assert(n == (ssize_t) strlen(want) && strcmp(buffer, want) == 0);
    fd_close(fd);
}

// --- Stand-ins for the app's user defaults ---

static char *keys[] = {"Font Size", "Boot Command", NULL};
static unsigned set_calls, remove_calls;
static char last_set[64], last_value[64];
static bool set_result = true;

static char **test_all_keys(void) {
    char **copy = calloc(3, sizeof(char *));
    for (int i = 0; keys[i] != NULL; i++)
        copy[i] = strdup(keys[i]);
    return copy;
}
static char *test_friendly_name(const char *name) {
    if (strcmp(name, "Font Size") == 0)
        return strdup("font_size");
    if (strcmp(name, "Boot Command") == 0)
        return strdup("boot_command");
    return NULL;
}
static char *test_underlying_name(const char *name) {
    if (strcmp(name, "font_size") == 0)
        return strdup("Font Size");
    if (strcmp(name, "boot_command") == 0)
        return strdup("Boot Command");
    return NULL;
}
static bool test_get(const char *name, char **buffer, size_t *size) {
    *buffer = strdup(strcmp(name, "Boot Command") == 0 ? "[\"/sbin/init\"]\n" : "12\n");
    *size = strlen(*buffer);
    return true;
}
static bool test_set(const char *name, char *buffer, size_t size) {
    set_calls++;
    snprintf(last_set, sizeof(last_set), "%s", name);
    snprintf(last_value, sizeof(last_value), "%.*s", (int) size, buffer);
    return set_result;
}
static bool test_remove(const char *name) {
    remove_calls++;
    snprintf(last_set, sizeof(last_set), "%s", name);
    return true;
}
static bool test_writable(const char *name) {
    return strcmp(name, "Font Size") == 0;
}

static ssize_t write_default(const char *path, const char *text) {
    struct fd *fd = generic_open(path, O_WRONLY_, 0);
    assert(!IS_ERR(fd));
    ssize_t n = fd->ops->pwrite(fd, text, strlen(text), 0);
    fd_close(fd);
    return n;
}

static void test_mounts(const char *base) {
    char path[PATH_MAX], denied[PATH_MAX], inner[PATH_MAX];
    host_path(path, base, "allowed");
    assert(realpath(path, allowed) != NULL);
    host_path(denied, base, "denied");
    host_path(inner, base, "allowed/inner");

    // Without a policy (the command-line build) every directory mounts.
    realfs_guest_mount_policy = NULL;
    assert(guest_mount(denied, "/mnt/a", "real") == 0);
    expect_file("/mnt/a/secret", "secret");
    assert(guest_umount("/mnt/a") == 0);

    realfs_guest_mount_policy = test_mount_policy;
    assert(guest_mount(allowed, "/mnt/a", "real") == 0 && policy_calls == 1);
    expect_file("/mnt/a/inner/value", "allowed");
    assert(guest_umount("/mnt/a") == 0);
    assert(guest_mount(inner, "/mnt/a", "real") == 0);
    assert(guest_umount("/mnt/a") == 0);

    // Denied directly, through "..", through a symlink and relative to the
    // host working directory.
    assert(guest_mount(denied, "/mnt/a", "real") == _EPERM);
    host_path(path, base, "allowed/../denied");
    assert(guest_mount(path, "/mnt/a", "real") == _EPERM);
    host_path(path, base, "allowed/escape");
    assert(guest_mount(path, "/mnt/a", "real") == _EPERM);
    char denied_real[PATH_MAX];
    assert(realpath(denied, denied_real) != NULL && strcmp(policy_path, denied_real) == 0);
    char cwd[PATH_MAX];
    assert(getcwd(cwd, sizeof(cwd)) != NULL && chdir(base) == 0);
    assert(guest_mount("denied", "/mnt/a", "real") == _EPERM);
    assert(guest_mount("/", "/mnt/a", "real") == _EPERM);
    assert(chdir(cwd) == 0);
    struct statbuf stat;
    assert(generic_statat(AT_PWD, "/mnt/a/secret", &stat, true) == _ENOENT);

    // Other filesystem types and the app's own mounts are not checked.
    unsigned calls = policy_calls;
    assert(guest_mount("tmpfs", "/mnt/t", "tmpfs") == 0); // tmpfs cannot be unmounted
    assert(do_mount(&realfs, denied, "/mnt/b", "", 0) == 0);
    expect_file("/mnt/b/secret", "secret");
    assert(do_umount("/mnt/b") == 0);
    assert(policy_calls == calls);
    assert(!realfs_mounting_for_guest);
    realfs_guest_mount_policy = NULL;
}

// --- Lock order between refused mounts and exiting processes ---
//
// A refused guest mount calls the policy with mounts_lock held; the exit of a
// thread group (do_exit_group's stuck-thread path, do_exit) takes pids_lock
// and then releases descriptors, which takes mounts_lock. A policy, or the
// mount path before it, that took pids_lock would deadlock with that.

static bool race_done;
static unsigned exit_rounds;

static void *exiting_group(void *arg) {
    (void) arg;
    char point[] = "/mnt/b";
    while (!__atomic_load_n(&race_done, __ATOMIC_ACQUIRE)) {
        lock(&pids_lock);
        struct mount *mount = mount_find(point);
        mount_release(mount);
        unlock(&pids_lock);
        __atomic_add_fetch(&exit_rounds, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

static int refusing_policy(const char *host_path) {
    (void) host_path;
    policy_calls++;
    return _EPERM;
}

static void test_refused_mount_lock_order(const char *base) {
    char denied[PATH_MAX];
    host_path(denied, base, "denied");
    // The strings once: the guest page holds a limited number.
    addr_t source = guest_string(denied), point = guest_string("/mnt/a"), type = guest_string("real");
    realfs_guest_mount_policy = refusing_policy;
    unsigned calls = policy_calls;
    pthread_t threads[4];
    for (int i = 0; i < 4; i++)
        assert(pthread_create(&threads[i], NULL, exiting_group, NULL) == 0);
    alarm(120); // a deadlock ends the test instead of hanging the job
    for (int i = 0; i < 3000; i++)
        assert((int) sys_mount(source, point, type, 0, 0) == _EPERM);
    __atomic_store_n(&race_done, true, __ATOMIC_RELEASE);
    for (int i = 0; i < 4; i++)
        assert(pthread_join(threads[i], NULL) == 0);
    alarm(0);
    assert(policy_calls - calls == 3000 && exit_rounds > 0);
    assert(!realfs_mounting_for_guest);
    realfs_guest_mount_policy = NULL;
}

static bool host_exists(const char *base, const char *name) {
    char path[PATH_MAX];
    host_path(path, base, name);
    struct stat info;
    return lstat(path, &info) == 0;
}

static void test_host_links(const char *base) {
    char allowed_dir[PATH_MAX];
    host_path(allowed_dir, base, "allowed");
    assert(do_mount(&realfs, allowed_dir, "/mnt/b", "", 0) == 0);
    struct mount *mount = mount_find("/mnt/b/escape");
    assert(mount != NULL && mount->fs == &realfs);

    // Plain paths still work.
    struct fd *fd = realfs.open(mount, "/inner/value", O_RDONLY_, 0);
    assert(!IS_ERR(fd));
    fd_close(fd);
    struct statbuf guest_stat;
    assert(realfs.stat(mount, "/inner/value", &guest_stat) == 0);
    assert(realfs.stat(mount, "/escape", &guest_stat) == 0 && S_ISLNK(guest_stat.mode)); // the link itself
    char target[64];
    assert(realfs.readlink(mount, "/escape", target, sizeof(target)) == (ssize_t) strlen("../denied"));

    // "escape" is a host link to the denied directory, as if swapped in
    // after the guest walk: every operation through it or on it refuses.
    assert(PTR_ERR(realfs.open(mount, "/escape/secret", O_RDONLY_, 0)) == _ELOOP);
    assert(PTR_ERR(realfs.open(mount, "/escape", O_RDONLY_, 0)) == _ELOOP);
    assert(PTR_ERR(realfs.open(mount, "/escape/created", O_WRONLY_ | O_CREAT_, 0644)) == _ELOOP);
    assert(realfs.stat(mount, "/escape/secret", &guest_stat) == _ELOOP);
    assert(realfs.mkdir(mount, "/escape/dir", 0755) == _ELOOP);
    assert(realfs.unlink(mount, "/escape/secret") == _ELOOP);
    assert(realfs.rename(mount, "/inner/value", "/escape/moved") == _ELOOP);
    assert(realfs.link(mount, "/inner/value", "/escape/linked") == _ELOOP);
    assert(realfs.symlink(mount, "x", "/escape/made") == _ELOOP);
    assert(realfs.setattr(mount, "/escape/secret", make_attr(mode, 0777)) == _ELOOP);
    assert(realfs.setattr(mount, "/escape/secret", make_attr(size, 0)) == _ELOOP);
    assert(realfs.readlink(mount, "/escape/secret", target, sizeof(target)) == _ELOOP);
    assert(!host_exists(base, "denied/created") && !host_exists(base, "denied/dir") &&
            !host_exists(base, "denied/moved") && !host_exists(base, "denied/linked") &&
            !host_exists(base, "denied/made") && host_exists(base, "denied/secret"));
    assert(host_exists(base, "allowed/inner/value"));
    char secret[PATH_MAX];
    host_path(secret, base, "denied/secret");
    struct stat info;
    assert(stat(secret, &info) == 0 && info.st_size == (off_t) strlen("secret") && (info.st_mode & 0777) != 0777);
    mount_release(mount);
    assert(do_umount("/mnt/b") == 0);
}

static void test_defaults(void) {
    get_all_defaults_keys = test_all_keys;
    get_friendly_name = test_friendly_name;
    get_underlying_name = test_underlying_name;
    get_user_default = test_get;
    set_user_default = test_set;
    remove_user_default = test_remove;
    assert(do_mount(&procfs, "proc", "/proc", "", 0) == 0);

    // No filter: every key is read-only for the guest.
    user_default_guest_writable = NULL;
    assert(write_default("/proc/ish/.defaults/Font Size", "14") == _EACCES);
    assert(generic_unlinkat(AT_PWD, "/proc/ish/.defaults/Font Size") == _EACCES);
    assert(set_calls == 0 && remove_calls == 0);

    user_default_guest_writable = test_writable;
    assert(write_default("/proc/ish/.defaults/Font Size", "14") == 2);
    assert(set_calls == 1 && strcmp(last_set, "Font Size") == 0 && strcmp(last_value, "14") == 0);
    assert(write_default("/proc/ish/.defaults/Boot Command", "[\"/bin/sh\"]") == _EACCES);
    assert(write_default("/proc/ish/defaults/boot_command", "[\"/bin/sh\"]") == _EACCES);
    assert(set_calls == 1);
    set_result = false;
    assert(write_default("/proc/ish/.defaults/Font Size", "x") == _EIO);
    set_result = true;

    assert(generic_unlinkat(AT_PWD, "/proc/ish/.defaults/Boot Command") == _EACCES);
    assert(generic_unlinkat(AT_PWD, "/proc/ish/defaults/boot_command") == _EACCES);
    assert(remove_calls == 0);
    assert(generic_unlinkat(AT_PWD, "/proc/ish/defaults/font_size") == 0);
    assert(remove_calls == 1 && strcmp(last_set, "Font Size") == 0);

    // Reads are unchanged.
    expect_file("/proc/ish/.defaults/Boot Command", "[\"/sbin/init\"]\n");
    assert(do_umount("/proc") == 0);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    setvbuf(stdout, NULL, _IONBF, 0);
    char root[PATH_MAX];
    host_path(root, argv[1], "root");
    assert(mount_root(&realfs, root) == 0 && become_first_process() == 0);
    assert(pt_map_nothing(current->mem, GUEST_STRINGS_PAGE, GUEST_STRINGS_PAGES, P_READ | P_WRITE) == 0);
    puts("guest-policy-fs: mounts");
    test_mounts(argv[1]);
    puts("guest-policy-fs: refused mounts while groups exit");
    test_refused_mount_lock_order(argv[1]);
    puts("guest-policy-fs: host links");
    test_host_links(argv[1]);
    puts("guest-policy-fs: defaults");
    test_defaults();
    puts("guest-policy-fs-ok mount-policy/lock-order/host-links/defaults-allow-list");
    return 0;
}
