#include <string.h>
#include "kernel/calls.h"
#include "kernel/task.h"
#include "kernel/personality.h"

pid_t_ sys_getpid() {
    STRACE("getpid()");
    return current->tgid;
}
pid_t_ sys_gettid() {
    STRACE("gettid()");
    return current->pid;
}
pid_t_ sys_getppid() {
    STRACE("getppid()");
    pid_t_ ppid;
    lock(&pids_lock);
    if (current->parent != NULL)
        ppid = current->parent->tgid; // the parent process, not the thread that forked
    else
        ppid = 0;
    unlock(&pids_lock);
    return ppid;
}

dword_t sys_getuid32() {
    STRACE("getuid32()");
    return current->uid;
}
dword_t sys_getuid() {
    STRACE("getuid()");
    return current->uid & 0xffff;
}

dword_t sys_geteuid32() {
    STRACE("geteuid32()");
    return current->euid;
}
dword_t sys_geteuid() {
    STRACE("geteuid()");
    return current->euid & 0xffff;
}

// Called before the effective or file system ids change: what the process
// holds from its old ids stays closed to others with the new ones, until it
// runs a new program (not_dumpable), and the signal asked for at its
// parent's death is forgotten, as on Linux.
static void ids_change(uid_t_ euid, uid_t_ fsuid, uid_t_ egid, uid_t_ fsgid) {
    if (euid == current->euid && fsuid == current->fsuid && egid == current->egid && fsgid == current->fsgid)
        return;
    lock(&pids_lock); // who looks at the ids holds it
    current->group->not_dumpable = true;
    current->pdeathsig = 0;
    unlock(&pids_lock);
}
static void uids_change(uid_t_ euid, uid_t_ fsuid) {
    ids_change(euid, fsuid, current->egid, current->fsgid);
}
static void gids_change(uid_t_ egid, uid_t_ fsgid) {
    ids_change(current->euid, current->fsuid, egid, fsgid);
}

int_t sys_setuid(uid_t_ uid) {
    STRACE("setuid(%d)", uid);
    if (!superuser() && uid != current->uid && uid != current->suid)
        return _EPERM;
    uids_change(uid, uid);
    if (superuser())
        current->uid = current->suid = uid;
    current->euid = current->fsuid = uid;
    return 0;
}

dword_t sys_setresuid(uid_t_ ruid, uid_t_ euid, uid_t_ suid) {
    STRACE("setresuid(%d, %d, %d)", ruid, euid, suid);
    if (!superuser()) {
        if (ruid != (uid_t) -1 && ruid != current->uid && ruid != current->euid && ruid != current->suid)
            return _EPERM;
        if (euid != (uid_t) -1 && euid != current->uid && euid != current->euid && euid != current->suid)
            return _EPERM;
        if (suid != (uid_t) -1 && suid != current->uid && suid != current->euid && suid != current->suid)
            return _EPERM;
    }

    uid_t_ new_euid = euid != (uid_t_) -1 ? euid : current->euid;
    uids_change(new_euid, new_euid);
    if (ruid != (uid_t) -1)
        current->uid = ruid;
    if (euid != (uid_t) -1)
        current->euid = euid;
    if (suid != (uid_t) -1)
        current->suid = suid;
    current->fsuid = current->euid;
    return 0;
}

int_t sys_getresuid(addr_t ruid_addr, addr_t euid_addr, addr_t suid_addr) {
    STRACE("getresuid(%#x, %#x, %#x)", ruid_addr, euid_addr, suid_addr);
    if (user_put(ruid_addr, current->uid))
        return _EFAULT;
    if (user_put(euid_addr, current->euid))
        return _EFAULT;
    if (user_put(suid_addr, current->suid))
        return _EFAULT;
    return 0;
}

// The saved id follows the effective one when the real id is set, or when the
// effective id is set to something else than the real one was: a program that
// gave its privilege up with setreuid(uid, uid) cannot take it back.
int_t sys_setreuid(uid_t_ ruid, uid_t_ euid) {
    STRACE("setreuid(%d, %d)", ruid, euid);
    uid_t_ old_ruid = current->uid;
    if (!superuser()) {
        if (ruid != (uid_t_) -1 && ruid != current->uid && ruid != current->euid)
            return _EPERM;
        if (euid != (uid_t_) -1 && euid != current->uid && euid != current->euid && euid != current->suid)
            return _EPERM;
    }
    uid_t_ new_euid = euid != (uid_t_) -1 ? euid : current->euid;
    uids_change(new_euid, new_euid);
    if (ruid != (uid_t_) -1)
        current->uid = ruid;
    if (euid != (uid_t_) -1)
        current->euid = euid;
    if (ruid != (uid_t_) -1 || (euid != (uid_t_) -1 && euid != old_ruid))
        current->suid = current->euid;
    current->fsuid = current->euid;
    return 0;
}

dword_t sys_getgid32() {
    STRACE("getgid32()");
    return current->gid;
}
dword_t sys_getgid() {
    STRACE("getgid()");
    return current->gid & 0xffff;
}

dword_t sys_getegid32() {
    STRACE("getegid32()");
    return current->egid;
}
dword_t sys_getegid() {
    STRACE("getegid()");
    return current->egid & 0xffff;
}

int_t sys_setgid(uid_t_ gid) {
    STRACE("setgid(%d)", gid);
    if (!superuser() && gid != current->gid && gid != current->sgid)
        return _EPERM;
    gids_change(gid, gid);
    if (superuser())
        current->gid = current->sgid = gid;
    current->egid = current->fsgid = gid;
    return 0;
}

dword_t sys_setresgid(uid_t_ rgid, uid_t_ egid, uid_t_ sgid) {
    STRACE("setresgid(%d, %d, %d)", rgid, egid, sgid);
    if (!superuser()) {
        if (rgid != (uid_t) -1 && rgid != current->gid && rgid != current->egid && rgid != current->sgid)
            return _EPERM;
        if (egid != (uid_t) -1 && egid != current->gid && egid != current->egid && egid != current->sgid)
            return _EPERM;
        if (sgid != (uid_t) -1 && sgid != current->gid && sgid != current->egid && sgid != current->sgid)
            return _EPERM;
    }

    uid_t_ new_egid = egid != (uid_t_) -1 ? egid : current->egid;
    gids_change(new_egid, new_egid);
    if (rgid != (uid_t) -1)
        current->gid = rgid;
    if (egid != (uid_t) -1)
        current->egid = egid;
    if (sgid != (uid_t) -1)
        current->sgid = sgid;
    current->fsgid = current->egid;
    return 0;
}

int_t sys_getresgid(addr_t rgid_addr, addr_t egid_addr, addr_t sgid_addr) {
    STRACE("getresgid(%#x, %#x, %#x)", rgid_addr, egid_addr, sgid_addr);
    if (user_put(rgid_addr, current->gid))
        return _EFAULT;
    if (user_put(egid_addr, current->egid))
        return _EFAULT;
    if (user_put(sgid_addr, current->sgid))
        return _EFAULT;
    return 0;
}

int_t sys_setregid(uid_t_ rgid, uid_t_ egid) {
    STRACE("setregid(%d, %d)", rgid, egid);
    uid_t_ old_rgid = current->gid;
    if (!superuser()) {
        if (rgid != (uid_t_) -1 && rgid != current->gid && rgid != current->egid)
            return _EPERM;
        if (egid != (uid_t_) -1 && egid != current->gid && egid != current->egid && egid != current->sgid)
            return _EPERM;
    }
    uid_t_ new_egid = egid != (uid_t_) -1 ? egid : current->egid;
    gids_change(new_egid, new_egid);
    if (rgid != (uid_t_) -1)
        current->gid = rgid;
    if (egid != (uid_t_) -1)
        current->egid = egid;
    if (rgid != (uid_t_) -1 || (egid != (uid_t_) -1 && egid != old_rgid))
        current->sgid = current->egid;
    current->fsgid = current->egid;
    return 0;
}

// setfsuid and setfsgid return the previous id and never fail: an id the
// caller may not take, or -1, leaves it unchanged.
dword_t sys_setfsuid(uid_t_ fsuid) {
    STRACE("setfsuid(%d)", fsuid);
    uid_t_ old = current->fsuid;
    if (fsuid != (uid_t_) -1 && (superuser() || fsuid == current->uid || fsuid == current->euid ||
            fsuid == current->suid || fsuid == current->fsuid)) {
        uids_change(current->euid, fsuid);
        current->fsuid = fsuid;
    }
    return old;
}

dword_t sys_setfsgid(uid_t_ fsgid) {
    STRACE("setfsgid(%d)", fsgid);
    uid_t_ old = current->fsgid;
    if (fsgid != (uid_t_) -1 && (superuser() || fsgid == current->gid || fsgid == current->egid ||
            fsgid == current->sgid || fsgid == current->fsgid)) {
        gids_change(current->egid, fsgid);
        current->fsgid = fsgid;
    }
    return old;
}

int_t sys_getgroups(dword_t size, addr_t list) {
    STRACE("getgroups(%d, %#x)", size, list);
    if (size == 0)
        return current->ngroups;
    if (size < current->ngroups)
        return _EINVAL;
    for (unsigned i = 0; i < current->ngroups; i++)
        STRACE(" %d", current->groups[i]);
    if (user_write(list, current->groups, current->ngroups * sizeof(uid_t_)))
        return _EFAULT;
    return current->ngroups;
}

int_t sys_setgroups(dword_t size, addr_t list) {
    STRACE("setgroups(%d, %#x)", size, list);
    // Root only, as on Linux: a group is a permission.
    if (!superuser())
        return _EPERM;
    if (size > 65536)
        return _EINVAL;
    if (size > MAX_GROUPS)
        return user_accessible(list, size * sizeof(uid_t_), false) < size * sizeof(uid_t_) ? _EFAULT : _EINVAL;
    uid_t_ groups[MAX_GROUPS];
    if (size != 0 && user_read(list, groups, size * sizeof(uid_t_)))
        return _EFAULT;
    for (unsigned i = 0; i < size; i++)
        STRACE(" %d", groups[i]);
    memcpy(current->groups, groups, size * sizeof(uid_t_));
    current->ngroups = size;
    return 0;
}

// Capabilities follow the user ids, as nothing else grants or checks them:
// permitted while one of the ids is 0, effective while the effective id is.
uint64_t task_cap_permitted(struct task *task) {
    if (task->uid != 0 && task->euid != 0 && task->suid != 0)
        return 0;
    return CAP_FULL_SET_ & ~task->cap_perm_dropped;
}
// An ambient capability goes when it is no longer permitted and inheritable,
// so a program without root has none.
uint64_t task_cap_ambient(struct task *task) {
    return task->cap_ambient & task_cap_permitted(task) & task->cap_inheritable;
}
uint64_t task_cap_effective(struct task *task) {
    if (task->euid != 0)
        return 0;
    return task_cap_permitted(task) & ~task->cap_eff_dropped;
}

#define CAP_VERSION_1_ 0x19980330
#define CAP_VERSION_2_ 0x20071026
#define CAP_VERSION_3_ 0x20080522

struct cap_header_ {
    dword_t version;
    int_t pid;
};
struct cap_data_ {
    dword_t effective;
    dword_t permitted;
    dword_t inheritable;
};

// Reads the header and finds the number of data elements its version has. An
// unknown version is answered with the preferred one and _EINVAL.
static int cap_read_header(addr_t header_addr, struct cap_header_ *header, unsigned *elements) {
    if (user_get(header_addr, *header))
        return _EFAULT;
    switch (header->version) {
        case CAP_VERSION_1_:
            *elements = 1;
            return 0;
        case CAP_VERSION_2_:
        case CAP_VERSION_3_:
            *elements = 2;
            return 0;
    }
    dword_t version = CAP_VERSION_3_;
    if (user_put(header_addr, version))
        return _EFAULT;
    return _EINVAL;
}

int_t sys_capget(addr_t header_addr, addr_t data_addr) {
    STRACE("capget(%#llx, %#llx)", (unsigned long long) header_addr, (unsigned long long) data_addr);
    struct cap_header_ header;
    unsigned elements;
    int err = cap_read_header(header_addr, &header, &elements);
    if (err < 0)
        return data_addr == 0 && err == _EINVAL ? 0 : err; // asking for the version
    if (header.pid < 0)
        return _EINVAL;
    lock(&pids_lock);
    struct task *task = header.pid == 0 ? current : pid_get_task(header.pid);
    if (task == NULL) {
        unlock(&pids_lock);
        return _ESRCH;
    }
    uint64_t effective = task_cap_effective(task);
    uint64_t permitted = task_cap_permitted(task);
    uint64_t inheritable = task->cap_inheritable;
    unlock(&pids_lock);
    if (data_addr == 0)
        return 0;
    struct cap_data_ data[2];
    for (unsigned i = 0; i < 2; i++) {
        data[i].effective = effective >> (32 * i);
        data[i].permitted = permitted >> (32 * i);
        data[i].inheritable = inheritable >> (32 * i);
    }
    return user_write(data_addr, data, elements * sizeof(data[0])) ? _EFAULT : 0;
}

int_t sys_capset(addr_t header_addr, addr_t data_addr) {
    STRACE("capset(%#llx, %#llx)", (unsigned long long) header_addr, (unsigned long long) data_addr);
    struct cap_header_ header;
    unsigned elements;
    int err = cap_read_header(header_addr, &header, &elements);
    if (err < 0)
        return err;
    // Only the caller's own.
    if (header.pid != 0 && header.pid != current->pid)
        return _EPERM;
    struct cap_data_ data[2] = {0};
    if (user_read(data_addr, data, elements * sizeof(data[0])))
        return _EFAULT;
    uint64_t effective = 0, permitted = 0, inheritable = 0;
    for (unsigned i = 0; i < elements; i++) {
        effective |= (uint64_t) data[i].effective << (32 * i);
        permitted |= (uint64_t) data[i].permitted << (32 * i);
        inheritable |= (uint64_t) data[i].inheritable << (32 * i);
    }
    effective &= CAP_FULL_SET_;
    permitted &= CAP_FULL_SET_;
    inheritable &= CAP_FULL_SET_;
    uint64_t had = task_cap_permitted(current);
    if (permitted & ~had)
        return _EPERM;
    if (effective & ~permitted)
        return _EPERM;
    // Adding an inheritable one needs CAP_SETPCAP, or having it permitted;
    // one outside the bounding set cannot be added.
    uint64_t added = inheritable & ~current->cap_inheritable;
    if ((added & ~had && !(task_cap_effective(current) & (1 << 8))) || (added & current->cap_bset_dropped))
        return _EPERM;
    if (had != 0)
        current->cap_perm_dropped = CAP_FULL_SET_ & ~permitted;
    if (current->euid == 0)
        current->cap_eff_dropped = CAP_FULL_SET_ & ~effective;
    current->cap_inheritable = inheritable;
    current->cap_ambient = task_cap_ambient(current);
    return 0;
}

// minimal version according to Linux sys/personality.h
int_t sys_personality(dword_t persona) {
    STRACE("personality(%#x)", persona);
    // Get the personality
    if (persona == 0xffffffff)
        return current->group->personality;

    // Kept and reported. None of it changes anything here: addresses are
    // never randomized, and there is one execution domain.
    dword_t old = current->group->personality;
    current->group->personality = persona;
    return old;
}
