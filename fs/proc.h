#ifndef FS_PROC_H
#define FS_PROC_H

#include "fs/stat.h"
#include "misc.h"

struct proc_entry {
    struct proc_dir_entry *meta;
    unsigned long index;
    char **child_names;
    char *name;
    pid_t_ pid;
    // Which holder of the number a /proc/PID directory is (struct pid), as a
    // later process may get the same one.
    dword_t pid_serial;
    sdword_t fd; // typedef might not have been read yet
    // The address space an open /proc/PID/mem is bound to (retained), as on
    // Linux: after the process runs a new program the descriptor no longer
    // reaches it.
    struct mm *mm;
};

struct proc_data {
    char *data;
    size_t size;
    size_t capacity;
};

struct proc_dir_entry {
    const char *name;
    mode_t_ mode;
    
    // file with dynamic name
    void (*getname)(struct proc_entry *entry, char *buf);

    // file with custom show data function
    int (*show)(struct proc_entry *entry, struct proc_data *data);
    // a read that goes on where another ended sees the same data, not the
    // rest of newer data: a line would be cut by a change in between
    bool kept;
    
    // file with a custom write function
    int (*update)(struct proc_entry *entry, struct proc_data *data);
    
    // called when the file is opened; may refuse it or fill in the entry
    int (*open)(struct proc_entry *entry);

    // file with custom pread functionality
    ssize_t (*pread)(struct proc_entry *entry, struct proc_data *data, off_t off);
    
    // file with custom pwrite functionality
    ssize_t (*pwrite)(struct proc_entry *entry, struct proc_data *data, off_t off);

    // file with custom seek semantics; position contains the raw signed offset bits
    int (*seek)(struct proc_entry *entry, qword_t *position, off_t_ off, int whence);

    // symlink
    int (*readlink)(struct proc_entry *entry, char *buf);
    
    // remove
    int (*unlink)(struct proc_entry *entry);

    // directory with static list
    struct proc_children *children;

    // directory with dynamic contents
    bool (*readdir)(struct proc_entry *entry, unsigned long *index, struct proc_entry *next_entry);

    struct proc_dir_entry *parent;
    int inode;
};

struct proc_children {
    size_t count;
    struct proc_dir_entry entries[];
};

#define PROC_CHILDREN(...) { .count = sizeof((struct proc_dir_entry[])__VA_ARGS__) / sizeof(struct proc_dir_entry), .entries = __VA_ARGS__ }

extern struct proc_dir_entry proc_root;
extern struct proc_dir_entry proc_pid;
extern const struct fd_ops procfs_fdops;
// Something was mounted or unmounted: tells who polls a table of mounts. No
// locks held.
void proc_mounts_changed(void);
struct fd;
// Whether fd is such a table, the one regular file epoll takes.
bool proc_fd_is_mounts(struct fd *fd);
// Whether fd is a file of /proc.
bool proc_fd_is_file(struct fd *fd);
struct task;
bool proc_task_waits(struct task *task);
struct mm;
// The pages an address space has now, as VmRSS counts them. Without wait, 0
// when it is being changed.
uint64_t mm_resident_pages(struct mm *mm, bool wait);
extern struct proc_dir_entry proc_pid_fdinfo; // a file of /proc/PID/fdinfo
extern struct proc_dir_entry proc_tid_fdinfo; // and of /proc/PID/task/TID/fdinfo
extern struct proc_children proc_ish_children;
extern struct proc_children proc_sys_fs_inotify_children; // kernel/fsnotify.c
extern struct proc_children proc_sys_children;

// /proc/filesystems, fs/mount.c
int proc_show_filesystems(struct proc_entry *entry, struct proc_data *buf);

// /proc/mounts and /proc/PID/mountinfo, also shown under each PID.
int proc_show_mounts(struct proc_entry *entry, struct proc_data *buf);
int proc_show_mountinfo(struct proc_entry *entry, struct proc_data *buf);

// Resolve root names without enumerating every PID up to the requested one.
bool proc_root_lookup(const char *name, struct proc_entry *entry);

mode_t_ proc_entry_mode(struct proc_entry *entry);
void proc_entry_getname(struct proc_entry *entry, char *buf);
int proc_entry_stat(struct proc_entry *entry, struct statbuf *stat);
void proc_entry_cleanup(struct proc_entry *entry);

void free_string_array(char **array);

bool proc_dir_read(struct proc_entry *entry, unsigned long *index, struct proc_entry *next_entry);

void proc_buf_append(struct proc_data *buf, const void *data, size_t size);
void proc_printf(struct proc_data *buf, const char *format, ...);

#endif
