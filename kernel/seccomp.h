#ifndef KERNEL_SECCOMP_H
#define KERNEL_SECCOMP_H

#include "misc.h"

struct task;
struct cpu_state;
struct seccomp_filter;

#define SECCOMP_MODE_STRICT_ 1
#define SECCOMP_MODE_FILTER_ 2

int_t sys_seccomp(dword_t op, dword_t flags, addr_t args_addr);
int seccomp_set_strict(void);
int seccomp_set_filter(dword_t flags, addr_t args_addr);

// Asked before each system call of a task with a seccomp mode. False: the call
// is not made, and x0 and the pending signals are as it leaves them. Does not
// return when the call ends the thread.
bool seccomp_allows(struct cpu_state *cpu);

// A new task gets what current has. pids_lock held, in the same hold as it
// joins its process.
void seccomp_inherit(struct task *task);
// pids_lock held, for a task that makes no more calls.
void seccomp_drop(struct task *task);
unsigned seccomp_filter_count(struct task *task);

#endif
