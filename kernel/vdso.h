#ifndef KERNEL_VDSO_H
#define KERNEL_VDSO_H

#include "emu/mmu.h"

#define VVAR_PAGES 4
#define VDSO_PAGES 2

extern const char vdso_data[VDSO_PAGES * (1 << 12)] __asm__("vdso_data");
// The offset of a signal trampoline (__kernel_sigreturn,
// __kernel_rt_sigreturn) in the vDSO, or 0.
int vdso_symbol(const char *name);

struct mem;
// Maps the vDSO's pages at page in mem (write lock held).
int vdso_map(struct mem *mem, page_t page);

#endif
