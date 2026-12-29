#include "util/list.h"
#include "kernel/calls.h"
#include "kernel/task.h"
#include "fs/tty.h"

dword_t sys_setpgid(pid_t_ id, pid_t_ pgid) {
    STRACE("setpgid(%d, %d)", id, pgid);
    int err;
    // Process ids, as on Linux: the caller's process is its leader's id
    // from any of its threads (another thread made a group of its own id).
    if (id == 0)
        id = current->tgid;
    if (pgid == 0)
        pgid = id;
    if (pgid < 0)
        return _EINVAL;
    lock(&pids_lock);
    struct pid *pid = pid_get(id);
    err = _ESRCH;
    if (pid == NULL)
        goto out;
    struct task *task = pid->task;
    if (task == NULL)
        goto out;
    // A thread other than a leader names no process.
    err = _EINVAL;
    if (!task_is_leader(task))
        goto out;
    struct tgroup *tgroup = task->group;

    // you can only change the process group of yourself or a child: of
    // the caller's process, whichever thread forked it
    err = _ESRCH;
    if (tgroup != current->group) {
        if (task->parent == NULL || task->parent->group != current->group)
            goto out;
        err = _EPERM;
        if (tgroup->sid != current->group->sid)
            goto out;
        // A child that runs a program of its own chooses its group itself.
        err = _EACCES;
        if (task->did_exec)
            goto out;
    }
    // a session leader cannot create a process group
    err = _EPERM;
    if (tgroup->sid == tgroup->leader->pid)
        goto out;

    // The list of the group's processes, which kill(-pgid) and the signals
    // of a terminal walk: the one of pgid, which is pid's own only when
    // the process makes a group of its own.
    struct pid *group_pid = pid_get(pgid);
    // you can only join a process group in the same session
    if (id != pgid) {
        // there has to be a process in pgrp that's in the same session as id
        err = _EPERM;
        if (group_pid == NULL || list_empty(&group_pid->pgroup))
            goto out;
        struct tgroup *group_first_tgroup = list_first_entry(&group_pid->pgroup, struct tgroup, pgroup);
        if (tgroup->sid != group_first_tgroup->sid)
            goto out;
    }

    if (tgroup->pgid != pgid) {
        list_remove(&tgroup->pgroup);
        tgroup->pgid = pgid;
        list_add(&group_pid->pgroup, &tgroup->pgroup);
    }

    err = 0;
out:
    unlock(&pids_lock);
    return err;
}

bool pgrp_orphaned_locked(pid_t_ pgid) {
    struct pid *pid = pid_get(pgid);
    if (pid == NULL)
        return true;
    struct tgroup *tgroup;
    list_for_each_entry(&pid->pgroup, tgroup, pgroup) {
        struct task *leader = tgroup->leader;
        struct task *parent = leader->parent;
        if (leader->zombie || parent == NULL || parent->group == NULL || parent->tgid == 1)
            continue;
        if (parent->group->pgid != pgid && parent->group->sid == tgroup->sid)
            return false;
    }
    return true;
}

dword_t sys_setpgrp() {
    return sys_setpgid(0, 0);
}

pid_t_ sys_getpgid(pid_t_ pid) {
    STRACE("getpgid(%d)", pid);
    lock(&pids_lock);
    struct task *task = current;
    if (pid != 0)
        task = pid_get_task_zombie(pid); // until it is waited for
    if (!task) {
        unlock(&pids_lock);
        return _ESRCH;
    }
    pid = task->group->pgid;
    unlock(&pids_lock);
    return pid;
}
pid_t_ sys_getpgrp() {
    return sys_getpgid(0);
}

// Must lock pids_lock and task->group->lock
void task_leave_session(struct task *task) {
    struct tgroup *group = task->group;
    list_remove_safe(&group->session);
    if (group->tty) {
        lock(&ttys_lock);
        // The session's pid is empty, and pid_get NULL, once its leader is
        // reaped and this was the last process of the session: the shell
        // on a pty killed and waited for, then its job reaped.
        struct pid *session = pid_get(group->sid);
        if (session == NULL || list_empty(&session->session)) {
            lock(&group->tty->lock);
            group->tty->session = 0;
            unlock(&group->tty->lock);
        }
        tty_release(group->tty);
        group->tty = NULL;
        unlock(&ttys_lock);
    }
}

// The end of a session leader: as on Linux (disassociate_ctty), every
// process of the session loses the controlling terminal, and the terminal
// its session and foreground group, so that nothing keeps a session id or
// process group id that a new process may get. Caller holds pids_lock.
void session_drop_tty(pid_t_ sid) {
    struct pid *pid = pid_get(sid);
    if (pid == NULL)
        return;
    struct tgroup *tgroup;
    list_for_each_entry(&pid->session, tgroup, session) {
        lock(&tgroup->lock);
        struct tty *tty = tgroup->tty;
        tgroup->tty = NULL;
        unlock(&tgroup->lock);
        if (tty == NULL)
            continue;
        lock(&ttys_lock);
        lock(&tty->lock);
        if (tty->session == sid) {
            tty->session = 0;
            tty->fg_group = 0;
        }
        unlock(&tty->lock);
        tty_release(tty);
        unlock(&ttys_lock);
    }
}

pid_t_ task_setsid(struct task *task) {
    lock(&pids_lock);
    if (task->exiting) { // taken out of its process, which may be gone
        unlock(&pids_lock);
        return _EPERM;
    }
    struct tgroup *group = task->group;
    pid_t_ new_sid = group->leader->pid;
    struct pid *pid = pid_get(new_sid);
    // Also when the process left the group of its id with others still in it.
    if (group->pgid == new_sid || group->sid == new_sid || !list_empty(&pid->pgroup)) {
        unlock(&pids_lock);
        return _EPERM;
    }

    task_leave_session(task);
    // The session and group lists of the process's id, also when another
    // thread than the leader calls this (kill(-pid) looks there).
    list_add(&pid->session, &group->session);
    group->sid = new_sid;

    list_remove_safe(&group->pgroup);
    list_add(&pid->pgroup, &group->pgroup);
    group->pgid = new_sid;

    unlock(&pids_lock);
    return new_sid;
}

dword_t sys_setsid() {
    STRACE("setsid()");
    return task_setsid(current);
}

dword_t sys_getsid(pid_t_ pid) {
    STRACE("getsid(%d)", pid);
    lock(&pids_lock);
    struct task *task = pid == 0 ? current : pid_get_task_zombie(pid);
    pid_t_ sid = task == NULL ? _ESRCH : task->group->sid;
    unlock(&pids_lock);
    return sid;
}

