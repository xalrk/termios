#include <sys/stat.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <string.h>
#include "kernel/calls.h"
#include "fs/dev.h"
#include "fs/proc.h"
#include "kernel/random.h"
#include "platform/platform.h"

static int proc_show_version(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct uname uts;
    do_uname(&uts);
    proc_printf(buf, "%s version %s %s\n", uts.system, uts.release, uts.version);
    return 0;
}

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

// in alphabetical order
static struct proc_children proc_sys_kernel_children = PROC_CHILDREN({
    {"hostname", .show = proc_show_hostname},
    {"osrelease", .show = proc_show_osrelease},
    {"ostype", .show = proc_show_ostype},
    {"random", S_IFDIR, .children = &proc_sys_kernel_random_children},
    {"version", .show = proc_show_kernel_version},
});

static int proc_show_stat(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct cpu_usage usage = get_cpu_usage();
    proc_printf(buf, "cpu  %"PRIu64" %"PRIu64" %"PRIu64" %"PRIu64"\n", usage.user_ticks, usage.nice_ticks, usage.system_ticks, usage.idle_ticks);

    // calculate btime (boot time in seconds since epoch) by subtracting uptime from current time
    struct uptime_info uptime = get_uptime();
    struct timespec uptime_ts = {.tv_sec = uptime.uptime_ticks, .tv_nsec = 0};
    struct timespec boot_time = timespec_subtract(timespec_now(CLOCK_REALTIME), uptime_ts);
    proc_printf(buf, "btime %ld\n", boot_time.tv_sec);

    return 0;
}

static int proc_show_cpuinfo(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    unsigned cpus = PLATFORM_GUEST_CPU_COUNT;
    for (unsigned i = 0; i < cpus; i++) {
        proc_printf(buf, "processor\t: %u\n", i);
        proc_printf(buf, "BogoMIPS\t: 48.00\n");
        // Keep /proc/cpuinfo aligned with AT_HWCAP: report only the conservative
        // baseline until optional crypto/LSE helpers are coverage-clean.
        proc_printf(buf, "Features\t: fp asimd evtstrm\n");
        proc_printf(buf, "CPU implementer\t: 0x00\n");
        proc_printf(buf, "CPU architecture: 8\n");
        proc_printf(buf, "CPU variant\t: 0x0\n");
        proc_printf(buf, "CPU part\t: 0x000\n");
        proc_printf(buf, "CPU revision\t: 0\n");
        proc_printf(buf, "\n");
    }
    return 0;
}

static void show_kb(struct proc_data *buf, const char *name, uint64_t value) {
    proc_printf(buf, "%s%8"PRIu64" kB\n", name, value / 1024);
}

static int proc_show_meminfo(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct mem_usage usage = get_mem_usage();
    // Cap reported memory to match sys_sysinfo limit.
    // Reporting full host RAM (e.g. 24GB) causes V8 to set heap_size_limit=4GB
    // which exhausts the emulator's limited address space.
    #define MEMINFO_MAX_RAM (4ULL * 1024 * 1024 * 1024)
    if (usage.total > MEMINFO_MAX_RAM)
        usage.total = MEMINFO_MAX_RAM;
#if ANON_MMAP_LIMIT_PAGES > 0
    extern _Atomic long anon_page_count;
    long used_pages = atomic_load(&anon_page_count);
    uint64_t used_bytes = (uint64_t)(used_pages > 0 ? used_pages : 0) * 4096;
    usage.free = used_bytes < usage.total ? usage.total - used_bytes : 0;
#else
    uint64_t used_bytes = 0;
    if (usage.free > MEMINFO_MAX_RAM)
        usage.free = MEMINFO_MAX_RAM;
#endif
    show_kb(buf, "MemTotal:       ", usage.total);
    show_kb(buf, "MemFree:        ", usage.free);
    show_kb(buf, "MemShared:      ", 0);
    // a bunch of fields busybox top expects to see.
    // tmpfs pages; they share the cap (and MemFree) with anonymous pages.
    long shmem_pages = atomic_load(&shmem_page_count);
    uint64_t shmem_bytes = (uint64_t) (shmem_pages > 0 ? shmem_pages : 0) * 4096;
    show_kb(buf, "Shmem:          ", shmem_bytes);
    show_kb(buf, "Buffers:        ", 0);
    show_kb(buf, "Cached:         ", 0);
    show_kb(buf, "SwapTotal:      ", 0);
    show_kb(buf, "SwapFree:       ", 0);
    show_kb(buf, "Dirty:          ", 0);
    show_kb(buf, "Writeback:      ", 0);
    // Written anonymous pages of all guest processes (the anonymous page
    // cap's counter), like Linux's system-wide AnonPages.
    show_kb(buf, "AnonPages:      ", used_bytes > shmem_bytes ? used_bytes - shmem_bytes : 0);
    show_kb(buf, "Mapped:         ", 0);
    show_kb(buf, "Slab:           ", 0);
    return 0;
}

static int proc_show_uptime(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    // To the hundredth of a second, as on Linux: programs time things with
    // it (BusyBox ash, which has no clock variable, does).
    struct timespec ts;
#if defined(CLOCK_BOOTTIME)
    clockid_t clock = CLOCK_BOOTTIME;
#else
    clockid_t clock = CLOCK_MONOTONIC;
#endif
    if (clock_gettime(clock, &ts) < 0) {
        struct uptime_info uptime_info = get_uptime();
        ts.tv_sec = uptime_info.uptime_ticks;
        ts.tv_nsec = 0;
    }
    unsigned long seconds = (unsigned long) ts.tv_sec, hundredths = (unsigned long) (ts.tv_nsec / 10000000);
    proc_printf(buf, "%lu.%02lu %lu.%02lu\n", seconds, hundredths, seconds, hundredths);
    return 0;
}

static int proc_readlink_self(struct proc_entry *UNUSED(entry), char *buf) {
    sprintf(buf, "%d/", current->pid);
    return 0;
}

static void proc_print_escaped(struct proc_data *buf, const char *str) {
    for (size_t i = 0; str[i]; i++) {
        switch (str[i]) {
            case '\t': case '\n': case ' ': case '\\':
                proc_printf(buf, "\\%03o", str[i]);
                break;
            default:
                proc_printf(buf, "%c", str[i]);
        }
    }
}

#define proc_printf_comma(buf, at_start, format, ...) do { \
    proc_printf((buf), "%s" format, *(at_start) ? "" : ",", ##__VA_ARGS__); \
    *(at_start) = false; \
} while (0)

static void proc_print_mount_flags(struct proc_data *buf, struct mount *mount) {
    bool at_start = true;
    proc_printf_comma(buf, &at_start, "%s", mount->flags & MS_READONLY_ ? "ro" : "rw");
    if (mount->flags & MS_NOSUID_)
        proc_printf_comma(buf, &at_start, "nosuid");
    if (mount->flags & MS_NODEV_)
        proc_printf_comma(buf, &at_start, "nodev");
    if (mount->flags & MS_NOEXEC_)
        proc_printf_comma(buf, &at_start, "noexec");
}

// The mount a mount point lies in: the next mount in the list (which is
// sorted by decreasing length of mount point, newest first among equals)
// whose mount point is the same path or one of its parent directories.
static struct mount *proc_mount_parent(struct mount *mount) {
    const char *point = mount->point;
    for (struct list *l = mount->mounts.next; l != &mounts; l = l->next) {
        struct mount *other = list_entry(l, struct mount, mounts);
        size_t n = strlen(other->point);
        if (strncmp(point, other->point, n) == 0 && (point[n] == '/' || point[n] == '\0'))
            return other;
    }
    return mount;
}

struct proc_mount_row {
    struct mount *mount;
    unsigned id, parent;
};

static int proc_mount_row_compare(const void *a, const void *b) {
    unsigned x = ((const struct proc_mount_row *) a)->id, y = ((const struct proc_mount_row *) b)->id;
    return x < y ? -1 : x > y;
}

// The mount table in the order the mounts were made, as Linux lists it. Each
// mount is retained, so that it stays alive while the caller works without
// mounts_lock (file systems may take it themselves); release with
// proc_mount_rows_free.
static struct proc_mount_row *proc_mount_rows(size_t *count) {
    lock(&mounts_lock);
    size_t capacity = list_size(&mounts);
    struct proc_mount_row *rows = calloc(capacity ? capacity : 1, sizeof(*rows));
    *count = 0;
    if (rows != NULL) {
        struct mount *mount;
        list_for_each_entry(&mounts, mount, mounts) {
            rows[*count].mount = mount;
            rows[*count].id = mount->id;
            rows[*count].parent = proc_mount_parent(mount)->id;
            mount->refcount++;
            (*count)++;
        }
    }
    unlock(&mounts_lock);
    if (rows != NULL)
        qsort(rows, *count, sizeof(*rows), proc_mount_row_compare);
    return rows;
}

static void proc_mount_rows_free(struct proc_mount_row *rows, size_t count) {
    for (size_t i = 0; i < count; i++)
        mount_release(rows[i].mount);
    free(rows);
}

// The root file system's source is the app's own path on the host: name it
// "rootfs" instead.
static const char *proc_mount_source(struct mount *mount) {
    if (mount->point[0] == '\0' && strcmp(mount->fs->name, "fake") == 0)
        return "rootfs";
    return mount->source[0] != '\0' ? mount->source : "none";
}

int proc_show_mounts(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    size_t count;
    struct proc_mount_row *rows = proc_mount_rows(&count);
    if (rows == NULL)
        return _ENOMEM;
    for (size_t i = 0; i < count; i++) {
        struct mount *mount = rows[i].mount;
        proc_print_escaped(buf, proc_mount_source(mount));
        proc_printf(buf, " ");
        proc_print_escaped(buf, mount->point[0] == '\0' ? "/" : mount->point);
        proc_printf(buf, " %s ", mount->fs->name);
        proc_print_mount_flags(buf, mount);
        if (strcmp(mount->info, "") != 0) {
            proc_printf(buf, ",");
            proc_print_escaped(buf, mount->info);
        }
        proc_printf(buf, " 0 0\n");
    }
    proc_mount_rows_free(rows, count);
    return 0;
}

// Linux's mountinfo format: mount id, parent id, major:minor, root of the
// mount within its file system, mount point, mount options, optional fields
// (none: there is no mount propagation), a hyphen, file system type, source
// and super block options.
int proc_show_mountinfo(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    size_t count;
    struct proc_mount_row *rows = proc_mount_rows(&count);
    if (rows == NULL)
        return _ENOMEM;
    for (size_t i = 0; i < count; i++) {
        struct mount *mount = rows[i].mount;
        struct statbuf stat = {0};
        if (mount->fs->dev != NULL)
            stat.dev = mount->fs->dev(mount);
        else if (mount->fs->stat == NULL || mount->fs->stat(mount, "", &stat) < 0)
            stat.dev = 0;
        const char *point = mount->point[0] == '\0' ? "/" : mount->point;
        proc_printf(buf, "%u %u %d:%d / ", rows[i].id, rows[i].parent,
                dev_major(stat.dev), dev_minor(stat.dev));
        proc_print_escaped(buf, point);
        proc_printf(buf, " ");
        proc_print_mount_flags(buf, mount);
        proc_printf(buf, " - %s ", mount->fs->name);
        proc_print_escaped(buf, proc_mount_source(mount));
        proc_printf(buf, " %s", mount->flags & MS_READONLY_ ? "ro" : "rw");
        if (strcmp(mount->info, "") != 0) {
            proc_printf(buf, ",");
            proc_print_escaped(buf, mount->info);
        }
        proc_printf(buf, "\n");
    }
    proc_mount_rows_free(rows, count);
    return 0;
}

// Forward declaration for /proc/net
extern struct proc_children proc_net_children;
static struct proc_children proc_sys_children = PROC_CHILDREN({
    {"fs", S_IFDIR, .children = &proc_sys_fs_children},
    {"kernel", S_IFDIR, .children = &proc_sys_kernel_children},
});

// in alphabetical order
struct proc_dir_entry proc_root_entries[] = {
    {"cpuinfo", .show = proc_show_cpuinfo},
    {"ish", S_IFDIR, .children = &proc_ish_children},
    {"meminfo", .show = proc_show_meminfo},
    {"mounts", .show = proc_show_mounts},
    {"net", S_IFDIR, .children = &proc_net_children},
    {"self", S_IFLNK, .readlink = proc_readlink_self},
    {"stat", .show = proc_show_stat},
    {"sys", S_IFDIR, .children = &proc_sys_children},
    {"uptime", .show = proc_show_uptime},
    {"version", .show = proc_show_version},
};
#define PROC_ROOT_LEN sizeof(proc_root_entries)/sizeof(proc_root_entries[0])

bool proc_root_lookup(const char *name, struct proc_entry *entry) {
    // Static entries (including self) retain their original identity/index.
    for (size_t i = 0; i < PROC_ROOT_LEN; i++) {
        if (!strcmp(name, proc_root_entries[i].name)) {
            *entry = (struct proc_entry) {.meta = &proc_root_entries[i], .index = i};
            return true;
        }
    }
    // Match exactly the decimal names emitted by proc_pid_getname. Reject
    // signs, leading zeroes and overflow before touching the PID table.
    if (name[0] < '1' || name[0] > '9')
        return false;
    dword_t pid = 0;
    for (const char *p = name; *p; p++) {
        if (*p < '0' || *p > '9' || pid > (MAX_PID - (*p - '0')) / 10)
            return false;
        pid = pid * 10 + (*p - '0');
    }
    // A zombie keeps its directory until it is reaped, as on Linux.
    lock(&pids_lock);
    bool exists = pid_get_task_zombie(pid) != NULL;
    unlock(&pids_lock);
    if (exists)
        *entry = (struct proc_entry) {.meta = &proc_pid, .index = pid + PROC_ROOT_LEN - 1, .pid = pid};
    return exists;
}

static bool proc_root_readdir(struct proc_entry *UNUSED(entry), unsigned long *index, struct proc_entry *next_entry) {
    if (*index < PROC_ROOT_LEN) {
        *next_entry = (struct proc_entry) {&proc_root_entries[*index], *index, NULL, NULL, 0, 0};
        (*index)++;
        return true;
    }

    pid_t_ pid = *index - PROC_ROOT_LEN;
    if (pid <= MAX_PID) {
        lock(&pids_lock);
        // Processes only, as on Linux: a thread's id is found by name
        // (/proc/TID) but not listed, or ps would show each thread as a
        // process of its own.
        struct task *task;
        do {
            pid++;
        } while (pid <= MAX_PID && ((task = pid_get_task_zombie(pid)) == NULL || task->pid != task->tgid));
        unlock(&pids_lock);
        if (pid > MAX_PID)
            return false;
        *next_entry = (struct proc_entry) {&proc_pid, .pid = pid};
        *index = pid + PROC_ROOT_LEN;
        return true;
    }

    return false;
}

struct proc_dir_entry proc_root = {NULL, S_IFDIR, .readdir = proc_root_readdir};
