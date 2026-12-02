#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE // unshare, O_PATH
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <unistd.h>
#if defined(__linux__)
#include <sched.h>
#endif
#include "util/fchdir.h"

#if defined(__APPLE__)
// libsystem_pthread since macOS 10.12 and iOS 10; declared in <pthread.h>
// only by recent SDKs. -1 drops the thread's own directory.
int pthread_fchdir_np(int fd);
#endif

static __thread unsigned thread_cwd_depth;
#if defined(__linux__)
static __thread bool thread_fs_private;
#endif

int thread_cwd_enter(int dirfd, int *saved) {
    *saved = -1;
#if defined(__APPLE__)
    // The first level needs nothing saved: leaving drops the thread's own
    // directory. A nested one comes back to the outer directory.
    if (thread_cwd_depth > 0) {
        *saved = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (*saved < 0)
            return -1;
    }
    if (pthread_fchdir_np(dirfd) < 0) {
        int error = errno;
        if (*saved >= 0)
            close(*saved);
        *saved = -1;
        errno = error;
        return -1;
    }
#elif defined(__linux__)
    if (!thread_fs_private) {
        if (unshare(CLONE_FS) < 0)
            return -1;
        thread_fs_private = true;
    }
    *saved = open(".", O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (*saved < 0)
        return -1;
    if (fchdir(dirfd) < 0) {
        int error = errno;
        close(*saved);
        *saved = -1;
        errno = error;
        return -1;
    }
#else
#error "no per-thread working directory on this host"
#endif
    thread_cwd_depth++;
    return 0;
}

void thread_cwd_leave(int saved) {
    if (thread_cwd_depth > 0)
        thread_cwd_depth--;
#if defined(__APPLE__)
    if (saved < 0) {
        pthread_fchdir_np(-1);
        return;
    }
    if (pthread_fchdir_np(saved) < 0)
        pthread_fchdir_np(-1);
#else
    if (saved < 0)
        return;
    // An O_PATH descriptor of a directory: fchdir cannot fail on it. Only
    // this thread is affected either way.
    if (fchdir(saved) < 0) {
        // stay where we are
    }
#endif
    close(saved);
}

static __thread int fchdir_saved = -1;

int lock_fchdir(int dirfd) {
    return thread_cwd_enter(dirfd, &fchdir_saved);
}

void unlock_fchdir(void) {
    thread_cwd_leave(fchdir_saved);
    fchdir_saved = -1;
}
