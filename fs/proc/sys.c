// /proc/sys: what programs read of the kernel's settings.
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include "kernel/calls.h"
#include "kernel/ipc.h"
#include "kernel/memory.h"
#include "kernel/random.h"
#include "fs/fd.h"
#include "fs/inode.h"
#include "fs/proc.h"

// /proc/sys/kernel: the same strings as uname(2) and /proc/version.
static int proc_show_osrelease(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct uname uts;
    do_uname(&uts);
    proc_printf(buf, "%s\n", uts.release);
    return 0;
}

static int proc_show_ostype(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct uname uts;
    do_uname(&uts);
    proc_printf(buf, "%s\n", uts.system);
    return 0;
}

static int proc_show_kernel_version(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct uname uts;
    do_uname(&uts);
    proc_printf(buf, "%s\n", uts.version);
    return 0;
}

// A name of at most 64 characters written over the old one (sethostname).
static ssize_t proc_name_write(struct proc_data *buf, off_t off, int (*set)(const char *, size_t)) {
    if (off != 0)
        return _EINVAL;
    size_t length = 0;
    while (length < buf->size && buf->data[length] != '\n' && buf->data[length] != '\0')
        length++;
    int err = set(buf->data, length);
    return err < 0 ? err : (ssize_t) buf->size;
}

static ssize_t proc_write_hostname(struct proc_entry *UNUSED(entry), struct proc_data *buf, off_t off) {
    return proc_name_write(buf, off, uname_set_hostname);
}

static ssize_t proc_write_domainname(struct proc_entry *UNUSED(entry), struct proc_data *buf, off_t off) {
    return proc_name_write(buf, off, uname_set_domainname);
}

static int proc_show_domainname(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct uname uts;
    do_uname(&uts);
    proc_printf(buf, "%s\n", uts.domain);
    return 0;
}

static int proc_show_hostname(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct uname uts;
    do_uname(&uts);
    proc_printf(buf, "%s\n", uts.hostname);
    return 0;
}

// /proc/sys/kernel/random: uuid is a new random (version 4) UUID at each
// read; boot_id is one, fixed for the life of the emulator.
static void proc_print_uuid(struct proc_data *buf, const unsigned char b[16]) {
    proc_printf(buf, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x\n",
            b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
            b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

static int proc_new_uuid(unsigned char b[16]) {
    if (get_random((char *) b, 16) != 0)
        return _EIO;
    b[6] = (b[6] & 0x0f) | 0x40;
    b[8] = (b[8] & 0x3f) | 0x80;
    return 0;
}

static int proc_show_uuid(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    unsigned char b[16];
    int err = proc_new_uuid(b);
    if (err < 0)
        return err;
    proc_print_uuid(buf, b);
    return 0;
}

static int proc_show_boot_id(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    static lock_t boot_id_lock = LOCK_INITIALIZER;
    static unsigned char boot_id[16];
    static bool boot_id_set;
    int err = 0;
    lock(&boot_id_lock);
    if (!boot_id_set) {
        err = proc_new_uuid(boot_id);
        boot_id_set = err == 0;
    }
    unsigned char b[16];
    memcpy(b, boot_id, sizeof(b));
    unlock(&boot_id_lock);
    if (err < 0)
        return err;
    proc_print_uuid(buf, b);
    return 0;
}

static struct proc_children proc_sys_kernel_random_children = PROC_CHILDREN({
    {"boot_id", .show = proc_show_boot_id},
    {"uuid", .show = proc_show_uuid},
});

// Kept and shown, and nothing more: memory is never promised beyond what the
// app may use, and the number of mappings has no limit of its own.
static _Atomic int overcommit_memory = 0;
static _Atomic int overcommit_ratio = 50;

// Settings that are one number. Those that change nothing here can be read
// only, or take their own value again (programs put back what they read).
struct sysctl {
    const char *name;
    int64_t value;            // when var is NULL
    _Atomic int *var;
    int min, max;
};

static struct sysctl sysctls[] = {
    // kernel
    {"auto_msgmni", 0},
    {"cap_last_cap", 40},
    {"core_uses_pid", 0},
    {"msg_next_id", .var = &ipc_msg_next_id, .min = -1, .max = INT_MAX},
    {"msgmax", IPC_MSGMAX},
    {"msgmnb", IPC_MSGMNB},
    {"msgmni", .var = &ipc_msgmni, .min = 0, .max = IPC_MSGMNI},
    {"ngroups_max", MAX_GROUPS},
    {"ns_last_pid", .var = &pid_last, .min = 0, .max = MAX_PID},
    {"overflowgid", 65534},
    {"overflowuid", 65534},
    {"pid_max", MAX_PID},
    {"randomize_va_space", 0},
    {"sched_rr_timeslice_ms", .var = &sched_rr_timeslice_ms, .min = INT_MIN, .max = INT_MAX},
    {"sem_next_id", .var = &ipc_sem_next_id, .min = -1, .max = INT_MAX},
    {"shm_next_id", .var = &ipc_shm_next_id, .min = -1, .max = INT_MAX},
    {"shmmni", .var = &ipc_shmmni, .min = 0, .max = 1 << 15},
    {"shm_rmid_forced", 0},
    {"tainted", 0},
    {"threads-max", MAX_PID},
    // vm
    {"max_map_count", .var = &max_map_count, .min = 0, .max = INT_MAX},
    {"mmap_min_addr", 65536},
    {"overcommit_memory", .var = &overcommit_memory, .min = 0, .max = 2},
    {"overcommit_ratio", .var = &overcommit_ratio, .min = 0, .max = INT_MAX},
    {"swappiness", 60},
    {"vfs_cache_pressure", 100},
    // fs
    {"file-max", INT_MAX},
    {"lease-break-time", .var = &lease_break_time, .min = 0, .max = INT_MAX},
    {"nr_open", .var = &nr_open, .min = 64, .max = NR_OPEN_MAX},
    {"overflowgid", 65534},
    {"overflowuid", 65534},
    {"pipe-user-pages-hard", 0},
    {"pipe-user-pages-soft", .var = &pipe_pages_soft, .min = 0, .max = INT_MAX},
    {"pipe-max-size", .var = &pipe_size_max, .min = 4096, .max = PIPE_SIZE_MAX_},
    // fs/mqueue
    {"msg_default", .var = &mq_msg_default, .min = 1, .max = MQ_HARD_MAXMSG},
    {"msg_max", .var = &mq_msg_max, .min = 1, .max = MQ_HARD_MAXMSG},
    {"msgsize_default", .var = &mq_msgsize_default, .min = 128, .max = MQ_HARD_MSGSIZE},
    {"msgsize_max", .var = &mq_msgsize_max, .min = 128, .max = MQ_HARD_MSGSIZE},
    {"queues_max", .var = &mq_queues_max, .min = 0, .max = INT_MAX},
};

static struct sysctl *sysctl_for(struct proc_entry *entry) {
    for (size_t i = 0; i < sizeof(sysctls) / sizeof(sysctls[0]); i++) {
        if (strcmp(sysctls[i].name, entry->meta->name) == 0)
            return &sysctls[i];
    }
    return NULL;
}

static int sysctl_show(struct proc_entry *entry, struct proc_data *buf) {
    struct sysctl *ctl = sysctl_for(entry);
    if (ctl == NULL)
        return _EIO;
    proc_printf(buf, "%lld\n", ctl->var != NULL ? (long long) atomic_load(ctl->var) : (long long) ctl->value);
    return 0;
}

static ssize_t sysctl_write(struct proc_entry *entry, struct proc_data *buf, off_t off) {
    struct sysctl *ctl = sysctl_for(entry);
    char text[32];
    if (ctl == NULL || off != 0 || buf->size >= sizeof(text))
        return _EINVAL;
    memcpy(text, buf->data, buf->size);
    text[buf->size] = '\0';
    char *end;
    errno = 0;
    long long value = strtoll(text, &end, 10);
    if (end == text || errno != 0)
        return _EINVAL;
    while (*end == '\n' || *end == ' ' || *end == '\t')
        end++;
    if (*end != '\0')
        return _EINVAL;
    if (ctl->var == NULL)
        return value == ctl->value ? (ssize_t) buf->size : _EINVAL;
    if (value < ctl->min || value > ctl->max)
        return _EINVAL;
    // As on Linux, nothing or less puts the default back.
    if (ctl->var == &sched_rr_timeslice_ms && value <= 0)
        value = RR_TIMESLICE_MS;
    atomic_store(ctl->var, (int) value);
    return buf->size;
}

#define SYSCTL(name) {name, S_IFREG | 0644, .show = sysctl_show, .pwrite = sysctl_write}
#define SYSCTL_RO(name) {name, .show = sysctl_show}

static int proc_show_core_pattern(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "core\n");
    return 0;
}

static int proc_show_printk(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "4\t4\t1\t7\n");
    return 0;
}

static int proc_show_sem(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "%d\t%d\t%d\t%d\n", IPC_SEMMSL, IPC_SEMMNS, IPC_SEMOPM, IPC_SEMMNI);
    return 0;
}

static int proc_show_shmmax(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "%llu\n", (unsigned long long) IPC_SHMMAX);
    return 0;
}

static int proc_show_file_nr(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "0\t0\t%d\n", INT_MAX);
    return 0;
}

// in alphabetical order
static struct proc_children proc_sys_kernel_children = PROC_CHILDREN({
    SYSCTL_RO("auto_msgmni"),
    SYSCTL_RO("cap_last_cap"),
    {"core_pattern", .show = proc_show_core_pattern},
    SYSCTL("core_uses_pid"),
    {"domainname", S_IFREG | 0644, .show = proc_show_domainname, .pwrite = proc_write_domainname},
    {"hostname", S_IFREG | 0644, .show = proc_show_hostname, .pwrite = proc_write_hostname},
    SYSCTL("msg_next_id"),
    SYSCTL("msgmax"),
    SYSCTL("msgmnb"),
    SYSCTL("msgmni"),
    SYSCTL_RO("ngroups_max"),
    SYSCTL("ns_last_pid"),
    {"osrelease", .show = proc_show_osrelease},
    {"ostype", .show = proc_show_ostype},
    SYSCTL("overflowgid"),
    SYSCTL("overflowuid"),
    SYSCTL("pid_max"),
    {"printk", .show = proc_show_printk},
    {"random", S_IFDIR, .children = &proc_sys_kernel_random_children},
    SYSCTL("randomize_va_space"),
    SYSCTL("sched_rr_timeslice_ms"),
    {"sem", .show = proc_show_sem},
    SYSCTL("sem_next_id"),
    SYSCTL("shm_next_id"),
    SYSCTL("shm_rmid_forced"),
    {"shmall", .show = proc_show_shmmax},
    {"shmmax", .show = proc_show_shmmax},
    SYSCTL("shmmni"),
    SYSCTL("tainted"),
    SYSCTL("threads-max"),
    {"version", .show = proc_show_kernel_version},
});

static struct proc_children proc_sys_vm_children = PROC_CHILDREN({
    SYSCTL("max_map_count"),
    SYSCTL("mmap_min_addr"),
    SYSCTL("overcommit_memory"),
    SYSCTL("overcommit_ratio"),
    SYSCTL("swappiness"),
    SYSCTL("vfs_cache_pressure"),
});

static struct proc_children proc_sys_fs_mqueue_children = PROC_CHILDREN({
    SYSCTL("msg_default"),
    SYSCTL("msg_max"),
    SYSCTL("msgsize_default"),
    SYSCTL("msgsize_max"),
    SYSCTL("queues_max"),
});

static struct proc_children proc_sys_fs_children = PROC_CHILDREN({
    SYSCTL("file-max"),
    {"file-nr", .show = proc_show_file_nr},
    {"inotify", S_IFDIR, .children = &proc_sys_fs_inotify_children},
    SYSCTL("lease-break-time"),
    {"mqueue", S_IFDIR, .children = &proc_sys_fs_mqueue_children},
    SYSCTL("nr_open"),
    SYSCTL("overflowgid"),
    SYSCTL("overflowuid"),
    SYSCTL("pipe-max-size"),
    SYSCTL("pipe-user-pages-hard"),
    SYSCTL("pipe-user-pages-soft"),
});

struct proc_children proc_sys_children = PROC_CHILDREN({
    {"fs", S_IFDIR, .children = &proc_sys_fs_children},
    {"kernel", S_IFDIR, .children = &proc_sys_kernel_children},
    {"vm", S_IFDIR, .children = &proc_sys_vm_children},
});
