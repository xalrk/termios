#ifndef FD_H
#define FD_H
#include <dirent.h>
#include <sys/stat.h>
#include "kernel/memory.h"
#include "util/list.h"
#include "util/sync.h"
#include "util/bits.h"
#include "fs/stat.h"
#include "fs/proc.h"
#include "fs/sockrestart.h"
#include "fs/path.h"

// FIXME almost everything that uses the structs in this file does so without any kind of sane locking

// Whom fcntl F_SETOWN names for the signals about an open file (SIGIO,
// SIGURG), and who asked: the ids at that moment decide who may be signalled,
// as on Linux. Read and written through fs/poll.c's fd_owner functions.
struct fd_owner {
    int id; // a process ID, or minus a process group ID; 0 for none
    dword_t serial; // which holder of that number (struct pid)
    bool is_thread; // F_SETOWN_EX with F_OWNER_TID
    int signal; // F_SETSIG
    uid_t_ uid, euid;
};
struct fd_async;

struct fd {
    atomic_uint refcount;
    // References held by descriptor-passing messages in flight (fs/sock.c),
    // and that collector's mark (scm_lock).
    atomic_uint scm_refs;
    bool scm_gc_candidate;
    unsigned flags;
    struct fd_owner owner;
    // Set while a signal may be sent for the descriptor (fs/poll.c); changed
    // under poll_lock.
    struct fd_async *_Atomic async;
    atomic_bool async_on; // O_ASYNC
    atomic_bool async_full; // a send found no room: room again is news
    // Receives begun and done on a socket with async: an urgent byte may have
    // been taken by one.
    atomic_uint async_reads[2];
    _Atomic uint64_t priv_checked; // fd_priv_written (fs/generic.c)
    mode_t_ type; // just the S_IFMT part, it can't change
    const struct fd_ops *ops;
    struct list poll_fds;
    lock_t poll_lock;
    unsigned long offset;
    // Links this fd into the global pidfd registry (pidfd_open only).
    struct list pidfd_links;

    // fd data
    union {
        // pidfd (pidfd_open): references a process by pid
        struct {
            pid_t_ pid;
            // Set true by pidfd_notify_exit when `pid` becomes a zombie. Read
            // lock-free by pidfd_poll so polling never takes pids_lock (which
            // would create a poll->lock <-> pids_lock ABBA against the exit
            // path that wakes pidfd pollers while holding pids_lock).
            _Atomic bool exited, reaped;
            dword_t serial; // which holder of the number (struct pid)
        } pidfd;
        // tty
        struct {
            struct tty *tty;
            // links together fds pointing to the same tty
            // locked by the tty
            struct list tty_other_fds;
        };
        struct {
            struct poll *poll;
        } epollfd;
        // an end of a pipe (fs/pipe.c)
        struct {
            struct pipe *pipe;
            struct list link; // among the pipe's descriptions
        } pipe;
        struct {
            uint64_t val;
            bool semaphore; // each read takes one
        } eventfd;
        struct {
            struct timer *timer;
            uint64_t expirations;
        } timerfd;
        struct {
            int domain;
            int type;
            int protocol;
            // Connected to a destination fs/net_policy.h might refuse later
            // (a loopback VPN turned on after connect): sends recheck it.
            bool policy_recheck;
            // A bind to the wildcard address that net.listen narrowed to
            // loopback (fs/sock.c): 1 for 0.0.0.0 or ::, 2 for ::ffff:0.0.0.0.
            uint8_t listen_narrowed;
            // shutdown(SHUT_RD or SHUT_RDWR) of a listener (fs/sock.c): how
            // plus 1, so fs/poll.c reports what Linux does for it; else 0.
            uint8_t listen_shut;
            // A connect was interrupted or did not wait; one failed. For a
            // Darwin host (sys_connect).
            bool connecting, connect_failed;
            // Poll has seen the connection of the last attempt.
            bool connection_seen;
            // The peer of a Unix stream was closed with bytes unread, which the
            // next read tells once. Darwin has nothing for it.
            atomic_bool peer_reset;
            // TCP_CORK as the guest set it, 0 or 1, on a Darwin host, which
            // is not given the option (fs/sock.c).
            uint8_t corked;
            // Reachable from the network although net.listen, if off, would
            // not have allowed it (fs/sock.c): 1 bound or listening, 2 an
            // accepted connection on a network address. Such sockets are
            // linked on exposed_link (exposed_lock) and cut off when the
            // permission is switched off; net_revoked is then set on those
            // that stay unusable, and their calls fail with ENETDOWN.
            uint8_t listen_exposed;
            bool net_revoked;
            struct list exposed_link;

            // These are only used as strong references, to keep the inode
            // alive while there is a listener.
            struct inode_data *unix_name_inode;
            struct unix_abstract *unix_name_abstract;
            uint8_t unix_name_len;
            char unix_name[108];
            uint32_t unix_id; // names the host socket file while bound
            bool unix_binding; // a bind() is under way (unix_bound_lock)
            struct list unix_bound_link;
            struct fd *unix_peer; // locked by peer_lock, for simplicity
            bool unix_connected; // it had a peer once, and gets no other
            // A connect() not yet picked up by accept(): its token, sent to
            // the listener, and its link on the pending list (peer_lock).
            uint64_t unix_connect_token;
            struct list unix_pending;
            // Opt-in route-netlink state (socketpair reply endpoint).
            int netlink_peer_fd;
            uint32_t netlink_port, netlink_groups;
            bool netlink_bound;
            struct list netlink_link;
            cond_t unix_got_peer;
            struct ucred_ {
                pid_t_ pid;
                uid_t_ uid;
                uid_t_ gid;
            } unix_cred;
        } socket;

        // See app/Pasteboard.m
        struct {
            // UIPasteboard.changeCount
            uint64_t generation;
            // Buffer for written data
            void* buffer;
            // its capacity
            size_t buffer_cap;
            // length of actual data stored in the buffer
            size_t buffer_len;
            // set by writes; only then is the buffer stored on close or fsync
            bool dirty;
        } clipboard;

        // can fit anything in here
        void *data;
    };
    // fs data
    union {
        struct {
            struct proc_entry entry;
            unsigned dir_index;
            struct proc_data data;
            // Of a table of mounts (fs/proc.c): the last change told of.
            atomic_uint mounts_seen;
            struct list mounts_link;
        } proc;
        struct {
            int num;
        } devpts;
        struct {
            struct tmp_inode *inode;
            struct tmp_dirent *dir_pos; // last entry read (fs/tmp.c)
            int flock;
        } tmpfs;
        void *fs_data;
    };

    // fs/inode data
    struct mount *mount;
    struct mount *bind; // the bind mount it was opened through, if one
    bool writes, writes_inode; // counted as open for writing (fs/generic.c)
    bool reads_inode; // counted as open for reading only
    struct lease *_Atomic lease; // fcntl F_SETLEASE (fs/lock.c), under its lock
    int real_fd; // seeks on this fd require the lock TODO think about making a special lock just for that
    struct realfs_dir *dir; // where it is read (fs/real.c)
    struct inode_data *inode;
    ino_t fake_inode;
    struct fake_place *fake_place; // where a directory is (fs/fake.c)
    // The flock(2) lock fs/lock.c keeps for this open file description
    // (flock_emulated), if any; under its lock.
    struct emul_flock *emul_flock;
    bool emul_flock_exclusive;
    struct statbuf stat; // for adhoc fs
    struct fd_sockrestart sockrestart; // argh
    // FSNOTIFY_FD_* bits and the cached parent entry (kernel/fsnotify.h)
    uint8_t fsnotify_flags;
    struct fsnotify_fd_cache *fsnotify_cache;
    // fcntl F_NOTIFY (kernel/fsnotify.c)
    struct fsnotify_group *_Atomic dnotify;

    // these are used for a variety of things related to the fd
    lock_t lock;
    cond_t cond;
};

typedef sdword_t fd_t;
#define AT_FDCWD_ -100

struct fd *fd_create(const struct fd_ops *ops);
struct fd *fd_retain(struct fd *fd);
int fd_close(struct fd *fd);

int fd_getflags(struct fd *fd);
int fd_setflags(struct fd *fd, int flags);

#define NAME_MAX 255
struct dir_entry {
    qword_t inode;
    byte_t type; // Linux DT_* dirent type, or DT_UNKNOWN when unavailable
    char name[NAME_MAX + 1];
};

static inline byte_t dirent_type_from_mode(mode_t_ mode) {
    if (S_ISREG(mode)) return DT_REG;
    if (S_ISDIR(mode)) return DT_DIR;
    if (S_ISLNK(mode)) return DT_LNK;
    if (S_ISCHR(mode)) return DT_CHR;
    if (S_ISBLK(mode)) return DT_BLK;
    if (S_ISFIFO(mode)) return DT_FIFO;
    if (S_ISSOCK(mode)) return DT_SOCK;
    return DT_UNKNOWN;
}

#define LSEEK_SET 0
#define LSEEK_CUR 1
#define LSEEK_END 2
#define LSEEK_DATA 3
#define LSEEK_HOLE 4

struct fd_ops {
    // Its poll knows POLLIN and POLLOUT, not POLLRDNORM and POLLWRNORM: an
    // eventfd and its like.
    bool poll_plain;
    // required for files
    // TODO make optional for non-files
    ssize_t (*read)(struct fd *fd, void *buf, size_t bufsize);
    ssize_t (*write)(struct fd *fd, const void *buf, size_t bufsize);
    ssize_t (*pread)(struct fd *fd, void *buf, size_t bufsize, off_t off);
    ssize_t (*pwrite)(struct fd *fd, const void *buf, size_t bufsize, off_t off);
    off_t_ (*lseek)(struct fd *fd, off_t_ off, int whence);

    // Reads a directory entry from the stream
    // required for directories
    int (*readdir)(struct fd *fd, struct dir_entry *entry);
    // Return an opaque value representing the current point in the directory stream
    // optional, fd->offset will be used instead
    unsigned long (*telldir)(struct fd *fd);
    // Seek to the location represented by a pointer returned from telldir
    // optional, fd->offset will be used instead
    void (*seekdir)(struct fd *fd, unsigned long ptr);

    // map the file
    int (*mmap)(struct fd *fd, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int flags);
    // For pages mapped with P_FILE_TOUCH: charges the file's page at this
    // byte offset when a mapping first writes it. 0 or a negative errno.
    int (*charge_write)(struct fd *fd, uint64_t offset);

    // fallocate(2) of a range that ends past its start, without a change of
    // the file's size: 0 takes the room for it, FALLOC_FL_PUNCH_HOLE_ makes it
    // a hole, FALLOC_FL_ZERO_RANGE_ zeros. EOPNOTSUPP where it cannot be done:
    // the caller then writes zeros, or leaves the room to later.
    int (*fallocate)(struct fd *fd, int mode, off_t_ offset, off_t_ len);

    // returns a bitmask of operations that won't block
    int (*poll)(struct fd *fd);

    // returns the size needed for the output of ioctl, 0 if the arg is not a
    // pointer, -1 for invalid command
    ssize_t (*ioctl_size)(int cmd);
    // if ioctl_size returns non-zero, arg must point to ioctl_size valid bytes
    int (*ioctl)(struct fd *fd, int cmd, void *arg);

    int (*fsync)(struct fd *fd);
    int (*close)(struct fd *fd);

    // Of a descriptor that is no file (epoll, eventfd): the access mode that
    // F_GETFL shows, and whether lseek does nothing (0) instead of ESPIPE.
    int access;
    bool stays;

    // handle F_GETFL, i.e. return open flags for this fd
    int (*getflags)(struct fd *fd);
    // handle F_SETFL, i.e. set O_NONBLOCK
    int (*setflags)(struct fd *fd, dword_t arg);
};

struct fdtable {
    atomic_uint refcount;
    // Those of the references that keep the table and no longer its files:
    // threads taken out of their process (fdtable_give_up).
    atomic_uint given_up;
    unsigned size;
    struct fd **files;
    bits_t *cloexec;
    // Protected by lock; never wrap a slot's publication identity.
    uint64_t *generation;
    lock_t lock;
};

struct fdtable *fdtable_new(int size);
void fdtable_release(struct fdtable *table);
// For a thread that is taken out of its process and may still be using its
// table: the files are closed once only such threads have it, and the table
// stays until fdtable_release_given_up. Call without pids_lock.
void fdtable_give_up(struct fdtable *table);
void fdtable_release_given_up(struct fdtable *table);
struct fdtable *fdtable_copy(struct fdtable *table);
void fdtable_free(struct fdtable *table);
void fdtable_do_cloexec(struct fdtable *table);
struct fd *fdtable_get(struct fdtable *table, fd_t f);
// A reference to another task's table, or NULL when the task has none or is
// ending. pids_lock held; the table's lock may only be taken once it is
// dropped, as a close holds the table's lock and may then take pids_lock.
struct task;
struct fdtable *fdtable_retain_task(struct task *task);
// Descriptor f of the table with a reference, or NULL. Releases the table.
struct fd *fdtable_take(struct fdtable *table, fd_t f, bool *cloexec);
// Descriptor f of the process pid with a reference, or NULL with *err set, for
// the one who may trace it only: checked with the table locked, so that no
// descriptor a program opens after raising its ids is ever handed out. *exited,
// if given, is looked at under pids_lock: once set, the process is gone.
struct fd *task_fd_take(pid_t_ pid, fd_t f, atomic_bool *exited, bool *cloexec, int *err);
// A write through fd by someone other than root: the file loses its set-user-ID
// and set-group-ID bits, as on Linux. Called before the write and after it.
void fd_priv_written(struct fd *fd);
// The same for a writer without a task, who is known not to be root.
void fd_priv_drop(struct fd *fd);
// Counts a descriptor as open for writing on the mount it was reached through,
// until its last close: EROFS if that is read-only. fd_mount_put is that end.
int fd_write_hold(struct fd *fd);
// The same for an open regular file and its inode, which no program is started
// from then: ETXTBSY if one runs. For a file system that counts them.
int fd_write_hold_file(struct fd *fd);
// Counts a regular file being opened, for reading or writing, and has the
// leases in the way given up, which may wait. For the same file systems.
int fd_hold_file(struct fd *fd, int flags);
void fd_mount_put(struct fd *fd);
// Told of every change of mode, once made.
struct attr;
void fs_priv_changed(struct attr *attr);
// The record locks of one table's descriptors become another's.
void fdtable_move_locks(struct fdtable *from, struct fdtable *to);

// The table's pointer without a reference: another thread's close may free it
// at once. For tests and inspection only; system calls use f_get_retained.
struct fd *f_get(fd_t f);
// Lookup + retain under the table lock. Caller must fd_close() the result.
struct fd *f_get_retained(fd_t f);
// A descriptor reference dropped with fd_close when the variable goes out of
// scope, so that every return of a system call releases what it looked up:
//     struct fd *fd FD_REF = f_get_retained(f);
// NULL and AT_PWD hold nothing. Set the variable to NULL to keep the reference.
static inline void fd_ref_drop(struct fd **fd) {
    if (*fd != NULL && *fd != AT_PWD)
        fd_close(*fd);
}
#define FD_REF __attribute__((cleanup(fd_ref_drop)))
// Pins the publishing table, not the object. Keep an independent fd reference
// until rollback/release. Initialize to zero; release on every successful path.
struct fd_install_token {
    struct fdtable *table;
    fd_t slot;
    uint64_t generation;
    struct fd *expected;
};
fd_t f_install_owned(struct fd *fd, int flags, struct fd_install_token *token);
// Roll back only this publication, and consume the token even on mismatch.
bool f_uninstall(struct fd_install_token *token);
void f_install_release(struct fd_install_token *token);
// steals a reference to the fd, gives it to the table on success and destroys it on error
// flags is checked for O_CLOEXEC and O_NONBLOCK
fd_t f_install(struct fd *fd, int flags);
// 0 if a descriptor is free, else _EMFILE: asked before a call that would
// create or empty a file, which must not happen when the call then fails.
int fd_check_free(void);
int f_close(fd_t f);

// The most a process without CAP_SYS_RESOURCE may ask for a pipe
// (/proc/sys/fs/pipe-max-size), and the most that limit can be set to.
#define PIPE_SIZE_MAX_ 1048576
extern _Atomic int pipe_size_max;
// Pages all pipes may have before a new one gets two only
// (/proc/sys/fs/pipe-user-pages-soft); 0 for no limit.
extern _Atomic int pipe_pages_soft;

#endif
