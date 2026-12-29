#include <sys/stat.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <string.h>
#include "kernel/calls.h"
#include "fs/dev.h"
#include "fs/proc.h"
#include "kernel/ipc.h"
#include "platform/platform.h"

static int proc_show_version(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct uname uts;
    do_uname(&uts);
    proc_printf(buf, "%s version %s %s\n", uts.system, uts.release, uts.version);
    return 0;
}

// Linux gives the time spent waiting for a disk, in interrupts, and for other
// machines apart, which Darwin does not: they are 0 here.
static void show_cpu(struct proc_data *buf, const struct cpu_usage *u) {
    proc_printf(buf, " %"PRIu64" %"PRIu64" %"PRIu64" %"PRIu64" 0 0 0 0 0 0\n", u->user_ticks, u->nice_ticks, u->system_ticks, u->idle_ticks);
}

static void count_threads(unsigned *running, unsigned *threads, int *last) {
    *running = *threads = 0;
    lock(&pids_lock);
    for (dword_t pid = 1; pid <= MAX_PID; pid++) {
        struct task *task = pid_get_task(pid);
        if (task == NULL)
            continue;
        ++*threads;
        if (!proc_task_waits(task))
            ++*running;
    }
    *last = pid_last;
    unlock(&pids_lock);
    if (*running == 0)
        *running = 1;
}

static int proc_show_stat(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    // A guest has a fixed number of processors, the host another. Each of the
    // guest's shows the mean of the host's that fall to it, and the first line
    // is their sum, so that every processor has as much time as has passed.
    #define HOST_CPUS_MAX 256
    struct cpu_usage host[HOST_CPUS_MAX], cpus[PLATFORM_GUEST_CPU_COUNT] = {}, all = {};
    unsigned count = get_cpu_usages(host, HOST_CPUS_MAX);
    if (count == 0) {
        host[0] = get_cpu_usage();
        count = 1;
    }
    for (unsigned i = 0; i < PLATFORM_GUEST_CPU_COUNT; i++) {
        struct cpu_usage *cpu = &cpus[i];
        unsigned share = 0;
        for (unsigned j = i % count; j < count; j += PLATFORM_GUEST_CPU_COUNT, share++) {
            cpu->user_ticks += host[j].user_ticks;
            cpu->nice_ticks += host[j].nice_ticks;
            cpu->system_ticks += host[j].system_ticks;
            cpu->idle_ticks += host[j].idle_ticks;
        }
        all.user_ticks += cpu->user_ticks /= share;
        all.nice_ticks += cpu->nice_ticks /= share;
        all.system_ticks += cpu->system_ticks /= share;
        all.idle_ticks += cpu->idle_ticks /= share;
    }
    proc_printf(buf, "cpu ");
    show_cpu(buf, &all);
    for (unsigned i = 0; i < PLATFORM_GUEST_CPU_COUNT; i++) {
        proc_printf(buf, "cpu%u", i);
        show_cpu(buf, &cpus[i]);
    }

    // calculate btime (boot time in seconds since epoch) by subtracting uptime from current time
    struct uptime_info uptime = get_uptime();
    struct timespec uptime_ts = {.tv_sec = uptime.uptime_ticks, .tv_nsec = 0};
    struct timespec boot_time = timespec_subtract(timespec_now(CLOCK_REALTIME), uptime_ts);
    proc_printf(buf, "btime %ld\n", boot_time.tv_sec);
    unsigned running, threads;
    int last;
    count_threads(&running, &threads, &last);
    proc_printf(buf, "procs_running %u\n", running);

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
    show_kb(buf, "CommitLimit:    ", usage.total / 2);
    show_kb(buf, "Committed_AS:   ", used_bytes);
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

// The flags of the mount itself. For /proc/mounts, which has one list for the
// mount and its file system, readonly is that of either.
static void proc_print_mount_flags(struct proc_data *buf, int flags, bool readonly) {
    static const struct { int flag; const char *name; } names[] = {
        {MS_NOSUID_, "nosuid"}, {MS_NODEV_, "nodev"}, {MS_NOEXEC_, "noexec"}, {MS_NOATIME_, "noatime"},
        {MS_NODIRATIME_, "nodiratime"}, {MS_RELATIME_, "relatime"}, {MS_NOSYMFOLLOW_, "nosymfollow"},
    };
    proc_printf(buf, "%s", readonly ? "ro" : "rw");
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (flags & names[i].flag)
            proc_printf(buf, ",%s", names[i].name);
    }
}

// The mount a mount point lies in: the next mount in the list (which has the
// newest first) whose mount point is the same path or one of its parent
// directories.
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
    int flags;
    bool fs_readonly;
    const char *source; // the mount's own, or a constant
    char *point, *root, *info; // copies: these change while it is mounted
};

static int proc_mount_row_compare(const void *a, const void *b) {
    unsigned x = ((const struct proc_mount_row *) a)->id, y = ((const struct proc_mount_row *) b)->id;
    return x < y ? -1 : x > y;
}

static void proc_mount_rows_free(struct proc_mount_row *rows, size_t count) {
    for (size_t i = 0; i < count; i++) {
        mount_release(rows[i].mount);
        free(rows[i].point);
        free(rows[i].root);
        free(rows[i].info);
    }
    free(rows);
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
    bool complete = rows != NULL;
    if (rows != NULL) {
        struct mount *mount;
        list_for_each_entry(&mounts, mount, mounts) {
            struct proc_mount_row *row = &rows[(*count)++];
            struct mount *origin = mount->origin != NULL ? mount->origin : mount;
            row->mount = mount;
            mount->refcount++;
            row->id = mount->id;
            row->parent = proc_mount_parent(mount)->id;
            row->flags = mount->flags;
            row->fs_readonly = origin->sb_readonly;
            // The root file system's source is the app's own path on the
            // host: name it "rootfs" instead.
            row->source = origin->point[0] == '\0' && strcmp(origin->fs->name, "fake") == 0 ? "rootfs" :
                mount->source[0] != '\0' ? mount->source : "none";
            row->point = strdup(mount->point[0] == '\0' ? "/" : mount->point);
            row->root = strdup(mount->root != NULL && mount->root[0] != '\0' ? mount->root : "/");
            row->info = strdup(origin->info);
            if (row->point == NULL || row->root == NULL || row->info == NULL)
                complete = false;
        }
    }
    unlock(&mounts_lock);
    if (!complete) {
        proc_mount_rows_free(rows, *count);
        return NULL;
    }
    qsort(rows, *count, sizeof(*rows), proc_mount_row_compare);
    return rows;
}

int proc_show_mounts(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    size_t count;
    struct proc_mount_row *rows = proc_mount_rows(&count);
    if (rows == NULL)
        return _ENOMEM;
    for (size_t i = 0; i < count; i++) {
        proc_print_escaped(buf, rows[i].source);
        proc_printf(buf, " ");
        proc_print_escaped(buf, rows[i].point);
        proc_printf(buf, " %s ", rows[i].mount->fs->name);
        proc_print_mount_flags(buf, rows[i].flags, (rows[i].flags & MS_READONLY_) || rows[i].fs_readonly);
        if (rows[i].info[0] != '\0') {
            proc_printf(buf, ",");
            proc_print_escaped(buf, rows[i].info);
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
        struct mount *mount = rows[i].mount->origin != NULL ? rows[i].mount->origin : rows[i].mount;
        struct statbuf stat = {0};
        if (mount->fs->dev != NULL)
            stat.dev = mount->fs->dev(mount);
        else if (mount->fs->stat == NULL || mount->fs->stat(mount, "", &stat) < 0)
            stat.dev = 0;
        proc_printf(buf, "%u %u %d:%d ", rows[i].id, rows[i].parent,
                dev_major(stat.dev), dev_minor(stat.dev));
        proc_print_escaped(buf, rows[i].root);
        proc_printf(buf, " ");
        proc_print_escaped(buf, rows[i].point);
        proc_printf(buf, " ");
        proc_print_mount_flags(buf, rows[i].flags, rows[i].flags & MS_READONLY_);
        proc_printf(buf, " - %s ", mount->fs->name);
        proc_print_escaped(buf, rows[i].source);
        proc_printf(buf, " %s", rows[i].fs_readonly ? "ro" : "rw");
        if (rows[i].info[0] != '\0') {
            proc_printf(buf, ",");
            proc_print_escaped(buf, rows[i].info);
        }
        proc_printf(buf, "\n");
    }
    proc_mount_rows_free(rows, count);
    return 0;
}

// Forward declaration for /proc/net
extern struct proc_children proc_net_children;

static int proc_show_loadavg(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    struct uptime_info uptime = get_uptime();
    uint64_t loads[] = {uptime.load_1m, uptime.load_5m, uptime.load_15m};
    for (int i = 0; i < 3; i++) {
        uint64_t hundredths = (loads[i] * 100 + (1 << 15)) >> 16;
        proc_printf(buf, "%"PRIu64".%02"PRIu64" ", hundredths / 100, hundredths % 100);
    }
    unsigned running, threads;
    int last;
    count_threads(&running, &threads, &last);
    proc_printf(buf, "%u/%u %d\n", running, threads, last);
    return 0;
}

static int proc_show_swaps(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n");
    return 0;
}

// No boot loader gave the kernel a command line.
static int proc_show_cmdline(struct proc_entry *UNUSED(entry), struct proc_data *buf) {
    proc_printf(buf, "\n");
    return 0;
}

static struct proc_children proc_sysvipc_children = PROC_CHILDREN({
    {"msg", .show = ipc_show_msg},
    {"sem", .show = ipc_show_sem},
    {"shm", .show = ipc_show_shm},
});

// in alphabetical order
struct proc_dir_entry proc_root_entries[] = {
    {"cmdline", .show = proc_show_cmdline},
    {"cpuinfo", .show = proc_show_cpuinfo},
    {"ish", S_IFDIR, .children = &proc_ish_children},
    {"filesystems", .show = proc_show_filesystems},
    {"loadavg", .show = proc_show_loadavg},
    {"meminfo", .show = proc_show_meminfo},
    {"mounts", .show = proc_show_mounts},
    {"net", S_IFDIR, .children = &proc_net_children},
    {"self", S_IFLNK, .readlink = proc_readlink_self},
    {"stat", .show = proc_show_stat},
    {"swaps", .show = proc_show_swaps},
    {"sys", S_IFDIR, .children = &proc_sys_children},
    {"sysvipc", S_IFDIR, .children = &proc_sysvipc_children},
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
    dword_t serial = exists ? pid_get(pid)->serial : 0;
    unlock(&pids_lock);
    if (exists)
        *entry = (struct proc_entry) {.meta = &proc_pid, .index = pid + PROC_ROOT_LEN - 1, .pid = pid, .pid_serial = serial};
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
