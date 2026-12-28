#include <sys/utsname.h>
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>
#include "kernel/calls.h"
#include "platform/platform.h"

#define SYSINFO_DEBUG 0

// Programs parse the version number (glibc, Node.js, Go, Python feature
// checks); the suffix names the project, as a distribution kernel's does.
#define UNAME_RELEASE "4.20.69-termios"

const char *uname_version = "Block Emulation";
const char *uname_hostname_override = NULL;

// sethostname(2) and setdomainname(2)
static lock_t names_lock = LOCK_INITIALIZER;
static char set_hostname[UNAME_LENGTH], set_domainname[UNAME_LENGTH];
static bool hostname_set, domainname_set;

void do_uname(struct uname *uts) {
    struct utsname real_uname;
    uname(&real_uname);
    const char *hostname = real_uname.nodename;
    if (uname_hostname_override)
        hostname = uname_hostname_override;

    memset(uts, 0, sizeof(struct uname));
    strcpy(uts->system, "Linux");
    // The host's name or the user's setting can be longer than the field:
    // cut it there, as Linux cuts a name at 64 characters.
    snprintf(uts->hostname, sizeof(uts->hostname), "%s", hostname);
    snprintf(uts->release, sizeof(uts->release), "%s", UNAME_RELEASE);
    snprintf(uts->version, sizeof(uts->version), "%s %s %s", uname_version, __DATE__, __TIME__);
    strcpy(uts->arch, "aarch64");
    strcpy(uts->domain, "(none)");
    // Names set from inside go before the app's.
    lock(&names_lock);
    if (hostname_set)
        strcpy(uts->hostname, set_hostname);
    if (domainname_set)
        strcpy(uts->domain, set_domainname);
    unlock(&names_lock);
}

static int name_set(char *name, bool *set, const char *value, size_t length) {
    if (!superuser())
        return _EPERM;
    if (length >= UNAME_LENGTH)
        return _EINVAL;
    lock(&names_lock);
    memset(name, 0, UNAME_LENGTH);
    memcpy(name, value, length);
    *set = true;
    unlock(&names_lock);
    return 0;
}

int uname_set_hostname(const char *name, size_t length) {
    return name_set(set_hostname, &hostname_set, name, length);
}

int uname_set_domainname(const char *name, size_t length) {
    return name_set(set_domainname, &domainname_set, name, length);
}

dword_t sys_uname(addr_t uts_addr) {
    struct uname uts;
    do_uname(&uts);
    if (user_put(uts_addr, uts))
        return _EFAULT;
    return 0;
}

static int_t name_from_user(addr_t addr, int_t length, int (*set)(const char *, size_t)) {
    char name[UNAME_LENGTH];
    if (!superuser())
        return _EPERM;
    if (length < 0 || length >= UNAME_LENGTH)
        return _EINVAL;
    if (user_read(addr, name, length))
        return _EFAULT;
    return set(name, length);
}

int_t sys_sethostname(addr_t name_addr, int_t length) {
    STRACE("sethostname(%#llx, %d)", (unsigned long long) name_addr, length);
    return name_from_user(name_addr, length, uname_set_hostname);
}

int_t sys_setdomainname(addr_t name_addr, int_t length) {
    STRACE("setdomainname(%#llx, %d)", (unsigned long long) name_addr, length);
    return name_from_user(name_addr, length, uname_set_domainname);
}

static void sysinfo_specific(struct sys_info *info) {
    struct platform_sysinfo host_info = platform_get_sysinfo();
    uint64_t host_mem_unit = host_info.mem_unit ? host_info.mem_unit : 1;
    info->procs = host_info.procs;

    // Cap reported RAM to avoid musl/V8 allocating enormous arenas.
    // Must be consistent with MEMINFO_MAX_RAM in fs/proc/root.c.
    // Go runtime needs ~1.1GB for page summaries; 4GB gives headroom.
#define GUEST_MAX_RAM (4ULL * 1024 * 1024 * 1024)
    uint64_t total_bytes = host_info.totalram * host_mem_unit;
    if (total_bytes > GUEST_MAX_RAM)
        total_bytes = GUEST_MAX_RAM;
    info->totalram = total_bytes;
    info->sharedram = host_info.sharedram * host_mem_unit;
    info->totalswap = host_info.totalswap * host_mem_unit;
    info->freeswap = host_info.freeswap * host_mem_unit;
    info->totalhigh = host_info.totalhigh * host_mem_unit;
    info->freehigh = host_info.freehigh * host_mem_unit;
    info->mem_unit = 1;

    // Report realistic free memory based on anon_page_count.
    // Without this, freeram=0 makes runtimes think memory is exhausted.
#if ANON_MMAP_LIMIT_PAGES > 0
    extern _Atomic long anon_page_count;
    long used_pages = atomic_load(&anon_page_count);
    uint64_t used_bytes = (uint64_t)(used_pages > 0 ? used_pages : 0) * 4096;
    info->freeram = used_bytes < total_bytes ? total_bytes - used_bytes : 0;
#else
    info->freeram = total_bytes / 2;  // fallback: report 50% free
#endif
}

dword_t sys_sysinfo(addr_t info_addr) {
    struct sys_info info = {0};
    struct uptime_info uptime = get_uptime();
    info.uptime = uptime.uptime_ticks;
    info.loads[0] = uptime.load_1m;
    info.loads[1] = uptime.load_5m;
    info.loads[2] = uptime.load_15m;
    sysinfo_specific(&info);

    // glibc static binaries sometimes call sysinfo with the __stack_chk_guard address
    // as the buffer. This is a quirk of glibc's raise()/abort() implementation.
    // The canary address is typically in .data.rel.ro section.
    // We detect this by checking if the address is in that range and preserving
    // the first 8 bytes (the canary value).
    //
    // Known canary address: 0x613870 for busybox-static (glibc)
    // Check if this looks like a canary address by seeing if we'd overwrite
    // a value that looks like a canary (high entropy, low byte is 0)
    uint64_t existing_value = 0;
    if (user_get(info_addr, existing_value) == 0) {
        // Check if this looks like a canary: non-zero, low byte is 0
        if (existing_value != 0 && (existing_value & 0xFF) == 0) {
            // Write sysinfo data starting AFTER the canary (skip first 8 bytes)
            // This means info.uptime won't be written, which is acceptable
            if (user_write(info_addr + 8, ((char*)&info) + 8, sizeof(info) - 8))
                return _EFAULT;
            return 0;
        }
    }

    if (user_put(info_addr, info))
        return _EFAULT;
    return 0;
}
