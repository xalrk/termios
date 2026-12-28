#ifndef KERNEL_IPC_H
#define KERNEL_IPC_H

#include <stdint.h>
#include "fs/proc.h"

// The limits of System V IPC and POSIX message queues, Linux's defaults.
#define IPC_MSGMNI 32000
extern _Atomic int ipc_msgmni, ipc_shmmni; // as set in /proc/sys/kernel
#define IPC_MSGMAX 8192
#define IPC_MSGMNB 16384
#define IPC_SEMMNI 32000
#define IPC_SEMMSL 32000
#define IPC_SEMMNS (IPC_SEMMNI * IPC_SEMMSL)
#define IPC_SEMOPM 500
#define IPC_SHMMNI 4096
#define IPC_SHMMAX (UINT64_MAX - (UINT64_C(1) << 24))
#define MQ_HARD_MAXMSG 65536
#define MQ_HARD_MSGSIZE (16 * 1024 * 1024)

// /proc/sys/kernel/{msg,sem,shm}_next_id: the id the next object made gets if
// it is free, then -1 again.
extern _Atomic int ipc_msg_next_id, ipc_sem_next_id, ipc_shm_next_id;

// /proc/sys/fs/mqueue
extern _Atomic int mq_msg_default, mq_msg_max, mq_msgsize_default, mq_msgsize_max, mq_queues_max;

// /proc/sysvipc
int ipc_show_msg(struct proc_entry *entry, struct proc_data *buf);
int ipc_show_sem(struct proc_entry *entry, struct proc_data *buf);
int ipc_show_shm(struct proc_entry *entry, struct proc_data *buf);

#endif
