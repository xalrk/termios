#ifndef KERNEL_FUTEX_H
#define KERNEL_FUTEX_H

int futex_wake(addr_t uaddr, dword_t val);
// Releases the robust locks the current thread still holds, as its owner having
// died. Called when it ends or loses its memory to an execve.
void futex_exit_robust_list(void);

#endif
