// Guest memory accesses for the C memory helpers that gadgets call
// (emu/tlb.c): loads, stores, copies, atomic read-modify-write and
// compare-and-swap at each width, through a host pointer that the TLB gave.
//
// A page of a shared file mapping that lies past the file's end, or whose
// file was truncated meanwhile (by another guest thread, process or app),
// has no host memory, and touching it raises SIGBUS or SIGSEGV on the host.
// Each instruction here that touches guest memory is listed in a fix-up
// table (ish_access_fixups). The fault handlers call ish_fetch_fault_fixup
// (emu/tlb.c), which finds the faulting PC in the table and resumes at
// ish_access_fault, which returns false. Nothing is armed per call: an
// accessor costs a call and its access.
//
// Rules for code in this file: every function is a leaf that keeps lr and
// sp, so that ish_access_fault can return for it; only listed instructions
// touch guest memory; the other memory instructions write the caller's own
// buffers. Accessors return true (1) on success and false (0) on a fault.
#if defined(__aarch64__)

#if defined(__APPLE__)
#define NAME(x) _##x
#define N %%
#else
#define NAME(x) x
#define N ;
#endif

.arch_extension lse

.macro fixups_section
#if defined(__APPLE__)
    .pushsection __DATA,__ish_fixups
#else
    .pushsection .data.rel.ro.ish_fixups,"aw"
#endif
.endm

// The one instruction it wraps may fault on its guest access.
#define GUARD(...) 9998: __VA_ARGS__ N fixups_section N .quad 9998b N .popsection

.macro acc_func name
    .globl \name
#if !defined(__APPLE__)
    .type \name, %function
#endif
    .p2align 2
\name\():
.endm

fixups_section
    .p2align 3
    .globl NAME(ish_access_fixups)
NAME(ish_access_fixups):
.popsection

.text

// The fault return of every accessor: the guest access did not happen.
acc_func NAME(ish_access_fault)
    clrex
    mov w0, #0
    ret

// bool ish_loadN(const void *guest, uintN_t *out)
.macro acc_load bits, ld, st, r
acc_func NAME(ish_load\bits)
    GUARD(\ld \r\()2, [x0])
    \st \r\()2, [x1]
    mov w0, #1
    ret
.endm
acc_load 8, ldrb, strb, w
acc_load 16, ldrh, strh, w
acc_load 32, ldr, str, w
acc_load 64, ldr, str, x

// bool ish_storeN(void *guest, uintN_t value)
.macro acc_store bits, st, r
acc_func NAME(ish_store\bits)
    GUARD(\st \r\()1, [x0])
    mov w0, #1
    ret
.endm
acc_store 8, strb, w
acc_store 16, strh, w
acc_store 32, str, w
acc_store 64, str, x

// bool ish_copy_in(void *dst, const void *guest, size_t n)
acc_func NAME(ish_copy_in)
    cmp x2, #8
    b.lo 2f
1:  GUARD(ldr x3, [x1], #8)
    str x3, [x0], #8
    sub x2, x2, #8
    cmp x2, #8
    b.hs 1b
2:  cbz x2, 4f
3:  GUARD(ldrb w3, [x1], #1)
    strb w3, [x0], #1
    subs x2, x2, #1
    b.ne 3b
4:  mov w0, #1
    ret

// bool ish_copy_out(void *guest, const void *src, size_t n)
acc_func NAME(ish_copy_out)
    cmp x2, #8
    b.lo 2f
1:  ldr x3, [x1], #8
    GUARD(str x3, [x0], #8)
    sub x2, x2, #8
    cmp x2, #8
    b.hs 1b
2:  cbz x2, 4f
3:  ldrb w3, [x1], #1
    GUARD(strb w3, [x0], #1)
    subs x2, x2, #1
    b.ne 3b
4:  mov w0, #1
    ret

// bool ish_zero(void *guest, size_t n)
acc_func NAME(ish_zero)
    cmp x1, #8
    b.lo 2f
1:  GUARD(str xzr, [x0], #8)
    sub x1, x1, #8
    cmp x1, #8
    b.hs 1b
2:  cbz x1, 4f
3:  GUARD(strb wzr, [x0], #1)
    subs x1, x1, #1
    b.ne 3b
4:  mov w0, #1
    ret

// bool ish_rmwN_lse(void *guest, uint64_t value, unsigned op, uint64_t *old)
// op: 0 add, 1 clr, 2 eor, 3 set, 4 smax, 5 smin, 6 umax, 7 umin, 8 swp
// (the caller checks the range). One LSE instruction, acquire and release.
// *old gets the previous value, zero-extended.
.macro rmw_lse bits, sfx, r
acc_func NAME(ish_rmw\bits\()_lse)
    adr x4, 7f
    ubfiz x5, x2, #3, #32
    add x4, x4, x5
    br x4
7:  GUARD(ldadd\sfx \r\()1, \r\()5, [x0])
    b 8f
    GUARD(ldclr\sfx \r\()1, \r\()5, [x0])
    b 8f
    GUARD(ldeor\sfx \r\()1, \r\()5, [x0])
    b 8f
    GUARD(ldset\sfx \r\()1, \r\()5, [x0])
    b 8f
    GUARD(ldsmax\sfx \r\()1, \r\()5, [x0])
    b 8f
    GUARD(ldsmin\sfx \r\()1, \r\()5, [x0])
    b 8f
    GUARD(ldumax\sfx \r\()1, \r\()5, [x0])
    b 8f
    GUARD(ldumin\sfx \r\()1, \r\()5, [x0])
    b 8f
    GUARD(swp\sfx \r\()1, \r\()5, [x0])
8:  str x5, [x3]
    mov w0, #1
    ret
.endm
rmw_lse 8, alb, w
rmw_lse 16, alh, w
rmw_lse 32, al, w
rmw_lse 64, al, x

// The same with exclusive pairs, for hosts without LSE (ARMv8.0). sxt and
// uxt extend a value of the width to the register (mov for full width).
// Each operation is a 32-byte slot of the jump table.
.macro rmw_llsc bits, ld, st, r, sxt, uxt
acc_func NAME(ish_rmw\bits\()_llsc)
    \uxt \r\()9, \r\()1
    \sxt \r\()10, \r\()1
    adr x4, 7f
    ubfiz x5, x2, #5, #32
    add x4, x4, x5
    br x4
    .balign 32
7:  GUARD(\ld \r\()5, [x0])
    add \r\()6, \r\()5, \r\()9
    GUARD(\st w7, \r\()6, [x0])
    cbnz w7, 7b
    b 8f
    .balign 32
1:  GUARD(\ld \r\()5, [x0])
    bic \r\()6, \r\()5, \r\()9
    GUARD(\st w7, \r\()6, [x0])
    cbnz w7, 1b
    b 8f
    .balign 32
2:  GUARD(\ld \r\()5, [x0])
    eor \r\()6, \r\()5, \r\()9
    GUARD(\st w7, \r\()6, [x0])
    cbnz w7, 2b
    b 8f
    .balign 32
3:  GUARD(\ld \r\()5, [x0])
    orr \r\()6, \r\()5, \r\()9
    GUARD(\st w7, \r\()6, [x0])
    cbnz w7, 3b
    b 8f
    .balign 32
4:  GUARD(\ld \r\()5, [x0])
    \sxt \r\()8, \r\()5
    cmp \r\()8, \r\()10
    csel \r\()6, \r\()5, \r\()9, gt
    GUARD(\st w7, \r\()6, [x0])
    cbnz w7, 4b
    b 8f
    .balign 32
5:  GUARD(\ld \r\()5, [x0])
    \sxt \r\()8, \r\()5
    cmp \r\()8, \r\()10
    csel \r\()6, \r\()5, \r\()9, lt
    GUARD(\st w7, \r\()6, [x0])
    cbnz w7, 5b
    b 8f
    .balign 32
6:  GUARD(\ld \r\()5, [x0])
    cmp \r\()5, \r\()9
    csel \r\()6, \r\()5, \r\()9, hi
    GUARD(\st w7, \r\()6, [x0])
    cbnz w7, 6b
    b 8f
    .balign 32
9:  GUARD(\ld \r\()5, [x0])
    cmp \r\()5, \r\()9
    csel \r\()6, \r\()5, \r\()9, lo
    GUARD(\st w7, \r\()6, [x0])
    cbnz w7, 9b
    b 8f
    .balign 32
10: GUARD(\ld \r\()5, [x0])
    GUARD(\st w7, \r\()9, [x0])
    cbnz w7, 10b
8:  str x5, [x3]
    mov w0, #1
    ret
.endm
rmw_llsc 8, ldaxrb, stlxrb, w, sxtb, uxtb
rmw_llsc 16, ldaxrh, stlxrh, w, sxth, uxth
rmw_llsc 32, ldaxr, stlxr, w, mov, mov
rmw_llsc 64, ldaxr, stlxr, x, mov, mov

// bool ish_casN_lse(void *guest, uint64_t expected, uint64_t desired, uint64_t *old)
// Strong compare-and-swap, acquire and release; *old gets the value found,
// zero-extended. The swap happened when *old equals expected at the width.
.macro cas_lse bits, sfx, r
acc_func NAME(ish_cas\bits\()_lse)
    mov \r\()5, \r\()1
    GUARD(cas\sfx \r\()5, \r\()2, [x0])
    str x5, [x3]
    mov w0, #1
    ret
.endm
cas_lse 8, alb, w
cas_lse 16, alh, w
cas_lse 32, al, w
cas_lse 64, al, x

.macro cas_llsc bits, ld, st, r, uxt
acc_func NAME(ish_cas\bits\()_llsc)
    \uxt \r\()9, \r\()1
1:  GUARD(\ld \r\()5, [x0])
    cmp \r\()5, \r\()9
    b.ne 2f
    GUARD(\st w6, \r\()2, [x0])
    cbnz w6, 1b
    b 3f
2:  clrex
3:  str x5, [x3]
    mov w0, #1
    ret
.endm
cas_llsc 8, ldaxrb, stlxrb, w, uxtb
cas_llsc 16, ldaxrh, stlxrh, w, uxth
cas_llsc 32, ldaxr, stlxr, w, mov
cas_llsc 64, ldaxr, stlxr, x, mov

// bool ish_cas128_lse(void *guest, uint64_t expected_lo, uint64_t expected_hi,
//                     uint64_t desired_lo, uint64_t desired_hi, uint64_t old[2])
// A 16-byte aligned quadword; lo is the lower address.
acc_func NAME(ish_cas128_lse)
    mov x6, x1
    mov x7, x2
    mov x8, x3
    mov x9, x4
    GUARD(caspal x6, x7, x8, x9, [x0])
    stp x6, x7, [x5]
    mov w0, #1
    ret

acc_func NAME(ish_cas128_llsc)
1:  GUARD(ldaxp x6, x7, [x0])
    cmp x6, x1
    ccmp x7, x2, #0, eq
    b.ne 2f
    GUARD(stlxp w8, x3, x4, [x0])
    cbnz w8, 1b
    b 3f
2:  clrex
3:  stp x6, x7, [x5]
    mov w0, #1
    ret

fixups_section
    .globl NAME(ish_access_fixups_end)
NAME(ish_access_fixups_end):
.popsection

#endif
