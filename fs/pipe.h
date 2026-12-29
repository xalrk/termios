#ifndef FS_PIPE_H
#define FS_PIPE_H
#include <sys/stat.h>
#include "fs/fd.h"
#include "fs/real.h"

// Pipes made by pipe2(2). They live in this kernel (fs/pipe.c), not in the
// host's: a host pipe on Darwin cannot be opened again by name, looked into
// (tee), given back what was read from it (a splice whose write failed),
// resized, or made to keep packets apart. FIFOs opened by path, and pipes
// the app hands to a program as its standard input or output, are the host's.
struct pipe;
extern const struct fd_ops pipe_fdops;

// The pipe fd is an end of, or NULL for anything else, a host's pipe too.
static inline struct pipe *fd_pipe(struct fd *fd) {
    return fd->ops == &pipe_fdops ? fd->pipe.pipe : NULL;
}

// A FIFO opened by path, or a pipe the app gave a program. fakefs has its own
// copy of the operations for host files, with the same poll.
static inline bool fd_is_host_pipe(struct fd *fd) {
    return fd->ops->poll == realfs_poll && fd->real_fd >= 0 && (S_ISFIFO(fd->type) || (fd->type == 0 && S_ISFIFO(fd->stat.mode)));
}

// A new open file description of the pipe fd is an end of, with the access
// the flags ask for, as an open of /proc/PID/fd/N makes.
struct fd *pipe_reopen(struct fd *fd, int flags);
// Copies out the status both ends share, or takes over a changed one.
void pipe_get_stat(struct pipe *pipe, struct statbuf *stat);
void pipe_set_stat(struct pipe *pipe, const struct statbuf *stat);
int pipe_get_capacity(struct pipe *pipe);
// fcntl F_SETPIPE_SZ: the capacity it now has, or a negative errno.
int pipe_set_capacity(struct pipe *pipe, dword_t size);
// Whether nothing written to fd, an end of a pipe, can ever be read.
bool pipe_readers_gone(struct fd *fd);

// For kernel/splice.c. None of these is called with a lock held.
//
// Taking: begin waits for data (0 at the end of file) and copies the first
// bytes out, which stay in the pipe; end removes the first count of them.
// Giving: begin waits for room and reserves it, at most size bytes; end puts
// in count bytes, which cannot fail, and gives the rest of the room back.
// In between, others who would take from (or put into) the pipe wait. A begin
// that returned a positive number must be followed by its end.
ssize_t pipe_take_begin(struct pipe *pipe, bool nonblock, void *buf, size_t size);
void pipe_take_end(struct pipe *pipe, size_t count);
ssize_t pipe_give_begin(struct pipe *pipe, bool nonblock, size_t size);
void pipe_give_end(struct pipe *pipe, const void *buf, size_t count);
// Moves (splice), or with keep copies (tee), up to size bytes.
ssize_t pipe_to_pipe(struct pipe *in, struct pipe *out, size_t size, bool nonblock, bool keep);

// A host pipe that carries what is read from fd, for a native program that
// reads its standard input from the host. Stop puts what the program did not
// read back at the front of the pipe. NULL with *err set on failure.
struct pipe_feed;
struct pipe_feed *pipe_feed_start(struct fd *fd, int *host_fd, int *err);
void pipe_feed_stop(struct pipe_feed *feed);

#endif
