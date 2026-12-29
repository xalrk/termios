// System calls that runtimes probe and iSH does not implement fail with the
// errno a real kernel gives an unprivileged caller (or a kernel without the
// feature), and quietly: run_kernel_fixes.sh checks that iSH prints nothing.
// iSH printed "stub syscall 262" for a Go program's fanotify_init probe.
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

static int failures;

// Each call must return one of the listed results: 0 for success, else a
// positive errno.
static void probe(const char *name, long r, const int *allowed, int n) {
    int got = r >= 0 ? 0 : errno;
    int ok = 0;
    for (int i = 0; i < n; i++)
        ok |= got == allowed[i];
    printf("  %s  %s: %s\n", ok ? "PASS" : "FAIL", name, got ? strerror(got) : "ok");
    if (!ok)
        failures++;
}
#define PROBE(name, call, ...) do { \
        static const int allowed_[] = {__VA_ARGS__}; \
        errno = 0; \
        long r_ = (call); \
        probe(name, r_, allowed_, sizeof allowed_ / sizeof *allowed_); \
    } while (0)

struct perf_attr { uint32_t type, size; uint64_t config, rest[14]; };

int main(void) {
    char buf[256];
    PROBE("fanotify_init", syscall(262, 0, 0), EPERM);
    PROBE("fanotify_mark", syscall(263, -1, 0, 0, -1, NULL), EPERM, EBADF, EINVAL);
    PROBE("bpf", syscall(280, 0, NULL, 0), EPERM, EINVAL);
    PROBE("userfaultfd", syscall(282, 0), EPERM);
    struct perf_attr attr = { .type = 1 /* software */, .size = sizeof attr, .config = 0 /* cpu clock */ };
    PROBE("perf_event_open", syscall(241, &attr, 0, -1, -1, 0), EACCES, EPERM);
    PROBE("getxattr", syscall(8, "/tmp", "user.x", buf, sizeof buf), ENODATA, EOPNOTSUPP);
    PROBE("listxattr", syscall(11, "/tmp", buf, sizeof buf), 0, EOPNOTSUPP);
    PROBE("fgetxattr bad fd", syscall(10, -1, "user.x", buf, sizeof buf), EBADF, EOPNOTSUPP);
    PROBE("mlockall", syscall(230, MCL_CURRENT), 0, ENOMEM, EPERM);
    PROBE("munlockall", syscall(231), 0);
    PROBE("mlock2", syscall(284, buf, sizeof buf, 0), 0, ENOMEM, EPERM);
    PROBE("munlock", syscall(229, buf, sizeof buf), 0);
    PROBE("get_mempolicy", syscall(236, NULL, NULL, 0, NULL, 0), 0, ENOSYS);
    PROBE("sched_getattr", syscall(275, 0, buf, 48, 0), 0, ENOSYS);
    PROBE("epoll_pwait2 bad fd", syscall(441, -1, buf, 1, NULL, NULL, 8), EBADF, ENOSYS);
    PROBE("futex_waitv no waiters", syscall(449, NULL, 0, 0, NULL, 0), EINVAL, ENOSYS);
    PROBE("landlock abi version", syscall(444, NULL, 0, 1), 0, ENOSYS, EOPNOTSUPP);
    PROBE("pidfd_send_signal bad fd", syscall(424, -1, 0, NULL, 0), EBADF, ENOSYS);
    PROBE("cachestat bad fd", syscall(451, -1, NULL, NULL, 0), EBADF, EFAULT, ENOSYS);
    unsigned long aio_ctx = 0;
    PROBE("io_setup", syscall(0, 1, &aio_ctx), 0, ENOSYS);
    if (aio_ctx)
        syscall(1, aio_ctx);
    printf("syscall-probes: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
