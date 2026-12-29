#include <mach/mach.h>
#include <dispatch/dispatch.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/fcntl.h>
#include <pthread.h>
#include <malloc/malloc.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <stdatomic.h>
#include <limits.h>
#include <stdio.h>
#include <CommonCrypto/CommonCrypto.h>
#include <CommonCrypto/CommonRandom.h>
#include "debug.h"
#include "platform/platform.h"

// mach_host_self() increments the send-right refcount on each call. Caching the
// right avoids leaking refs when guests poll /proc/stat or /proc/meminfo.
static mach_port_t cached_host_self(void) {
    static mach_port_t host = MACH_PORT_NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        host = mach_host_self();
    });
    return host;
}

struct cpu_usage get_cpu_usage() {
    host_cpu_load_info_data_t load = {};
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    if (host_statistics(cached_host_self(), HOST_CPU_LOAD_INFO, (host_info_t) &load, &count) != KERN_SUCCESS)
        return (struct cpu_usage) {};
    return (struct cpu_usage) {
        .user_ticks = load.cpu_ticks[CPU_STATE_USER],
        .system_ticks = load.cpu_ticks[CPU_STATE_SYSTEM],
        .idle_ticks = load.cpu_ticks[CPU_STATE_IDLE],
        .nice_ticks = load.cpu_ticks[CPU_STATE_NICE],
    };
}

unsigned get_cpu_usages(struct cpu_usage *usages, unsigned max) {
    natural_t count = 0;
    processor_info_array_t info = NULL;
    mach_msg_type_number_t size = 0;
    if (host_processor_info(cached_host_self(), PROCESSOR_CPU_LOAD_INFO, &count, &info, &size) != KERN_SUCCESS)
        return 0;
    const struct processor_cpu_load_info *load = (const struct processor_cpu_load_info *) info;
    if (count > max)
        count = max;
    for (natural_t i = 0; i < count; i++)
        usages[i] = (struct cpu_usage) {
            .user_ticks = load[i].cpu_ticks[CPU_STATE_USER],
            .system_ticks = load[i].cpu_ticks[CPU_STATE_SYSTEM],
            .idle_ticks = load[i].cpu_ticks[CPU_STATE_IDLE],
            .nice_ticks = load[i].cpu_ticks[CPU_STATE_NICE],
        };
    vm_deallocate(mach_task_self(), (vm_address_t) info, size * sizeof(*info));
    return count;
}

struct mem_usage get_mem_usage() {
    static struct mem_usage last_good;
    host_basic_info_data_t basic = {};
    vm_statistics64_data_t vm = {};
    mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
    kern_return_t status = host_info(cached_host_self(), HOST_BASIC_INFO, (host_info_t) &basic, &count);
    if (status == KERN_SUCCESS) {
        count = HOST_VM_INFO64_COUNT;
        status = host_statistics64(cached_host_self(), HOST_VM_INFO64, (host_info_t) &vm, &count);
    }
    if (status != KERN_SUCCESS) {
        printk("WARNING: get_mem_usage: Mach host statistics failed (%d)\n", status);
        if (last_good.total != 0)
            return last_good;
        uint64_t total = 0;
        size_t size = sizeof(total);
        if (sysctlbyname("hw.memsize", &total, &size, NULL, 0) != 0 || total == 0)
            total = 4ULL * 1024 * 1024 * 1024;
        return (struct mem_usage) {
            .total = total,
            .free = total / 4,
            .active = total / 4,
            .inactive = total / 4,
        };
    }

    last_good = (struct mem_usage) {
        .total = basic.max_mem,
        .free = vm.free_count * vm_page_size,
        .active = vm.active_count * vm_page_size,
        .inactive = vm.inactive_count * vm_page_size,
    };
    return last_good;
}

struct uptime_info get_uptime() {
    uint64_t kern_boottime[2];
    size_t size = sizeof(kern_boottime);
    sysctlbyname("kern.boottime", &kern_boottime, &size, NULL, 0);
    struct timeval now;
    gettimeofday(&now, NULL);

    struct {
        uint32_t ldavg[3];
        long scale;
    } vm_loadavg;
    size = sizeof(vm_loadavg);
    sysctlbyname("vm.loadavg", &vm_loadavg, &size, NULL, 0);

    // linux wants the scale to be 16 bits
    for (int i = 0; i < 3; i++) {
        if (FSHIFT < 16)
            vm_loadavg.ldavg[i] <<= 16 - FSHIFT;
        else
            vm_loadavg.ldavg[i] >>= FSHIFT - 16;
    }

    struct uptime_info uptime = {
        .uptime_ticks = now.tv_sec - kern_boottime[0],
        .load_1m = vm_loadavg.ldavg[0],
        .load_5m = vm_loadavg.ldavg[1],
        .load_15m = vm_loadavg.ldavg[2],
    };
    return uptime;
}

struct platform_sysinfo platform_get_sysinfo(void) {
    struct mem_usage mem = get_mem_usage();
    return (struct platform_sysinfo) {
        .totalram = mem.total,
        .freeram = mem.free,
        .mem_unit = 1,
    };
}

bool platform_thread_cpu_time(pthread_t thread, struct platform_cpu_time *out) {
    *out = (struct platform_cpu_time) {0};
    // Not a new right: the port pthread_mach_thread_np gives is not released.
    mach_port_t port = pthread_mach_thread_np(thread);
    thread_basic_info_data_t info = {};
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    kern_return_t status = KERN_INVALID_ARGUMENT;
    if (port != MACH_PORT_NULL)
        status = thread_info(port, THREAD_BASIC_INFO, (thread_info_t) &info, &count);
    if (status == KERN_SUCCESS) {
        out->user_ns = (uint64_t) info.user_time.seconds * 1000000000 +
            (uint64_t) info.user_time.microseconds * 1000;
        out->system_ns = (uint64_t) info.system_time.seconds * 1000000000 +
            (uint64_t) info.system_time.microseconds * 1000;
        return true;
    }
    static bool reported;
    if (!__atomic_exchange_n(&reported, true, __ATOMIC_RELAXED))
        printk("WARNING: thread_info(THREAD_BASIC_INFO) failed (%d, port %u); CPU times may read as zero\n",
                status, port);
    // The caller's own thread has a clock that does not split user and
    // system time: all of it counts as user time.
    struct timespec ts;
    if (pthread_equal(thread, pthread_self()) && clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) {
        out->user_ns = (uint64_t) ts.tv_sec * 1000000000 + ts.tv_nsec;
        return true;
    }
    return false;
}

int platform_fd_get_path(int fd, char *out, size_t out_size) {
    if (out_size == 0)
        return -1;
    char tmp[MAXPATHLEN];
    if (fcntl(fd, F_GETPATH, tmp) < 0)
        return -1;
    strlcpy(out, tmp, out_size);
    return strlen(tmp) < out_size ? 0 : -1;
}

uint64_t platform_stat_atime_sec(const struct stat *st) { return st->st_atimespec.tv_sec; }
uint64_t platform_stat_mtime_sec(const struct stat *st) { return st->st_mtimespec.tv_sec; }
uint64_t platform_stat_ctime_sec(const struct stat *st) { return st->st_ctimespec.tv_sec; }
long platform_stat_atime_nsec(const struct stat *st) { return st->st_atimespec.tv_nsec; }
long platform_stat_mtime_nsec(const struct stat *st) { return st->st_mtimespec.tv_nsec; }
long platform_stat_ctime_nsec(const struct stat *st) { return st->st_ctimespec.tv_nsec; }

int platform_get_random_bytes(char *buf, size_t len) {
    return CCRandomGenerateBytes(buf, len) == kCCSuccess ? 0 : -1;
}

const char *platform_temp_dir(void) {
    const char *dir = getenv("TMPDIR");
    return dir != NULL && dir[0] != '\0' ? dir : "/tmp";
}

// A file in the process's temporary directory (an iOS app may write only
// its own, which TMPDIR names), removed at once: only the descriptor stays.
int platform_create_shared_memory_fd(size_t size) {
    const char *dir = platform_temp_dir();
    size_t length = strlen(dir);
    while (length > 1 && dir[length - 1] == '/')
        length--;
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%.*s/termios-shm-XXXXXX", (int) length, dir) >= (int) sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int fd = mkstemp(path);
    if (fd < 0)
        return -1;
    unlink(path);
    if (ftruncate(fd, (off_t) size) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

void platform_set_thread_name(const char *name) {
    pthread_setname_np(name);
}

// Ask Darwin malloc zones to drop thread-local caches after guest thread
// groups exit; this is a host memory-pressure hint, not guest semantics. It
// comes a little later and on another thread: the threads that ended are still
// giving back their stacks and caches, and the program that ended waits for
// none of it. (It slept 50 ms here, and every program with threads took that
// much longer to end.) One request serves all that end meanwhile.
static atomic_bool relief_due;
static void relieve_memory_pressure(void *UNUSED(context)) {
    atomic_store(&relief_due, false);
    malloc_zone_pressure_relief(NULL, 0);
}
void platform_release_thread_memory_pressure(void) {
    if (atomic_exchange(&relief_due, true))
        return;
    dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC),
            dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), NULL, relieve_memory_pressure);
}

bool platform_birth_time(const struct stat *st, int UNUSED(dir), const char *UNUSED(name), struct timespec *birth) {
    // Volumes that do not keep it say 0 or -1.
    *birth = st->st_birthtimespec;
    return birth->tv_sec > 0;
}
