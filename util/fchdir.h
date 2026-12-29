#ifndef UTIL_FCHDIR_H
#define UTIL_FCHDIR_H

// Working directories that belong to one thread. The process's working
// directory is never moved: other threads, and native programs running in
// the process, keep resolving relative paths where they did.
//
// thread_cwd_enter gives the calling thread dirfd as its working directory
// (pthread_fchdir_np on Darwin; on Linux the thread's file-system context is
// made its own with unshare(CLONE_FS), once, then fchdir). It returns 0 and
// a token for thread_cwd_leave in *saved, or -1 with errno set and nothing
// changed. Calls nest. thread_cwd_leave puts back the directory the thread
// had before. dirfd may be closed once thread_cwd_enter has returned.
//
// Threads created afterwards by the thread: on Darwin they start in the
// process's working directory (the kernel does not copy the per-thread one);
// on Linux they share the thread's file-system context (CLONE_FS), so they
// see its directory, and its return to the old one.
int thread_cwd_enter(int dirfd, int *saved);
void thread_cwd_leave(int saved);

// Resolve relative names in dirfd on the calling thread until unlock_fchdir:
// for mkfifo and binding long Unix-socket names. Returns 0, or -1 with errno
// set when the thread could not change directory; then unlock_fchdir must not
// be called.
int lock_fchdir(int dirfd);
void unlock_fchdir(void);

#endif
