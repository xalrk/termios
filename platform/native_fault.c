// Shared synchronous fault core. OS register access stays in host_context.
#include <stddef.h>
#include <signal.h>
#include <setjmp.h>
#include <pthread.h>
#include "platform/native_fault.h"
#include "platform/host_context_aarch64.h"
#include "asbestos/frame.h"
#ifdef ISH_JIT
#include "asbestos/guest-arm64/jit.h"
#endif
extern __thread volatile sig_atomic_t in_jit;
extern __thread volatile uint64_t jit_saved_pc;
extern __thread volatile uint64_t jit_last_host_fault, jit_last_x7, jit_last_x10;
extern __thread volatile int jit_crash_count;
extern void jit_crash_trampoline(void);
#include "cpu-offsets.h"
_Static_assert(offsetof(struct fiber_frame,cpu)==0,"fault ABI: frame base");
_Static_assert(offsetof(struct cpu_state,pc)==CPU_pc,"fault ABI: pc");
_Static_assert(offsetof(struct cpu_state,segfault_addr)==CPU_segfault_addr,"fault ABI: addr");
_Static_assert(offsetof(struct cpu_state,segfault_was_write)==CPU_segfault_was_write,"fault ABI: write");
_Static_assert(offsetof(struct fiber_frame,jit_exit_sp)==LOCAL_jit_exit_sp,"fault ABI: sp");
_Static_assert(offsetof(struct fiber_frame,jit_saved_pc)==LOCAL_jit_saved_pc,"fault ABI: retry");
// See native_fault.h: the recovery point of a kernel copy (kernel/user.c).
// The recovery point is a __thread variable (a plain load and store when
// copies arm it). A pthread key, set once per thread when the thread first
// arms one, tells the handler that the thread has touched it: reading a key
// never allocates, while a thread's first access to a thread-local can on
// Darwin, which the handler must not do on a thread that never armed one
// (a crash inside malloc on a system thread).
__thread sigjmp_buf *volatile ish_copy_recovery;
__thread bool ish_copy_recovery_marked;
static pthread_key_t copy_recovery_key;
static bool copy_recovery_ready;

__attribute__((constructor)) static void copy_recovery_init(void) {
    copy_recovery_ready = pthread_key_create(&copy_recovery_key, NULL) == 0;
}

void ish_copy_recovery_mark(void) {
    if (copy_recovery_ready)
        pthread_setspecific(copy_recovery_key, (void *) 1);
    ish_copy_recovery_marked = true;
}

// For the handler: the thread's recovery point, without touching a
// thread-local on a thread that never armed one.
static sigjmp_buf *copy_recovery_in_handler(void) {
    if (!copy_recovery_ready || pthread_getspecific(copy_recovery_key) == NULL)
        return NULL;
    return ish_copy_recovery;
}

// Weak: a test that links the fault core without the translator has none.
extern bool ish_fetch_fault_fixup(void *context) __attribute__((weak));

bool ish_user_copy_fault_recover(int sig, void *context) {
    if ((sig == SIGBUS || sig == SIGSEGV) && ish_fetch_fault_fixup != NULL && ish_fetch_fault_fixup(context))
        return true;
    // An armed recovery point means the fault is in its copy, whether or not
    // the copy was reached from translated code (in_jit).
    if (sig != SIGBUS && sig != SIGSEGV)
        return false;
    sigjmp_buf *env = copy_recovery_in_handler();
    if (env == NULL)
        return false;
    ish_copy_recovery = NULL;
    // The handler runs with sig blocked, and the jump does not restore the
    // mask: unblock it, or the next such fault would end the process.
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, sig);
    pthread_sigmask(SIG_UNBLOCK, &set, NULL);
    siglongjmp(*env, 1);
}

// The gadget section (GADGET_TEXT, gadgets.h). Weak on ELF: a test that links
// the fault core without the gadgets has no such section, and no gadget.
#if defined(__APPLE__)
extern const char ish_gadgets_start[] __asm("section$start$__TEXT$__ish_gadgets");
extern const char ish_gadgets_end[] __asm("section$end$__TEXT$__ish_gadgets");
#else
extern const char __start_ish_gadgets[] __attribute__((weak));
extern const char __stop_ish_gadgets[] __attribute__((weak));
#define ish_gadgets_start __start_ish_gadgets
#define ish_gadgets_end __stop_ish_gadgets
#endif

// Whether pc is in gadget code, where x1 is the pinned _cpu register. In a C
// helper a gadget called, x1 is an argument.
bool ish_pc_in_gadgets(uintptr_t pc) {
    uintptr_t start = (uintptr_t) ish_gadgets_start, end = (uintptr_t) ish_gadgets_end;
    return start != 0 && pc >= start && pc < end;
}

void ish_gadget_section(uintptr_t *start, uintptr_t *end) {
    *start = (uintptr_t) ish_gadgets_start;
    *end = (uintptr_t) ish_gadgets_end;
}

#include "emu/tlb.h"
// The guest address of a host fault in gadget code: the TLB holds the entry
// whose host page the access went to. x2, the pinned _tlb register there,
// points at the TLB's entries (entry.S). Read-only and allocation-free;
// false when no entry matches.
static bool gadget_guest_addr(uintptr_t entries, uintptr_t host, uint64_t *guest) {
    if (entries == 0)
        return false;
    const struct tlb *tlb = (const struct tlb *) (entries - offsetof(struct tlb, entries));
    for (unsigned i = 0; i < TLB_SIZE; i++) {
        const struct tlb_entry *entry = &tlb->entries[i];
        if (entry->page == TLB_PAGE_EMPTY)
            continue;
        uint64_t addr = host - entry->data_minus_addr;
        if (TLB_PAGE(addr) == entry->page) {
            *guest = addr;
            return true;
        }
    }
    return false;
}

enum ish_fault_result ish_native_fault_recover(int sig,const siginfo_t *info,
        void *context,int allow_gadget_replay) {
#if defined(__aarch64__)
    if((sig!=SIGSEGV && sig!=SIGBUS) || !context || !info)
        return ISH_FAULT_UNHANDLED;
    ucontext_t *uc=context;
    // Replay trusts x1 as the frame: only in gadget code, never in a C
    // helper (F2): such a fault is not recovered here. Decided from the PC
    // alone, before any thread-local is read: on a thread that never
    // touched this image's thread-locals (a system thread that crashed,
    // perhaps inside malloc), the first access can allocate them.
    bool in_gadgets=allow_gadget_replay && ish_pc_in_gadgets(host_ctx_aarch64_pc(uc));
#ifndef ISH_JIT
    if(!in_gadgets) return ISH_FAULT_UNHANDLED;
#endif
    if(!in_jit) return ISH_FAULT_UNHANDLED;
    int native=0;
#ifdef ISH_JIT
    // Native code is recognised by jit_crash_recover, which reads the
    // thread's active frame (a thread-local) first: in ISH_JIT builds a
    // fault outside gadget code still reads in_jit and that frame.
    native=jit_crash_recover(uc);
    if(native<0) return ISH_FAULT_FATAL;
#endif
    if(!native && !in_gadgets) return ISH_FAULT_UNHANDLED;
    uintptr_t cpu_ptr=host_ctx_aarch64_reg(uc,1);
    uint64_t x7=host_ctx_aarch64_reg(uc,7), x10=host_ctx_aarch64_reg(uc,10);
    // Native recovery validated x1 against dispatch's trusted frame. The CLI
    // gadget fallback deliberately retains its existing pinned-register ABI.
    struct fiber_frame *frame=(struct fiber_frame *)cpu_ptr;
    if(!frame) return ISH_FAULT_FATAL;
    if(!native) {
        // The faulting guest address, which the GPF handler probes and hands
        // to the guest's signal handler: from the host address through the
        // TLB; x7-x10 is only right for some gadgets.
        uint64_t guest;
        if(!gadget_guest_addr(host_ctx_aarch64_reg(uc,2),(uintptr_t)info->si_addr,&guest))
            guest=x7-x10;
        frame->cpu.segfault_addr=guest&0xffffffffffffULL;
        frame->cpu.segfault_was_write=host_ctx_aarch64_fault_was_write(uc,info)!=0;
        frame->cpu.pc=frame->jit_saved_pc ? frame->jit_saved_pc : (uint64_t)jit_saved_pc;
    }
    jit_last_host_fault=(uintptr_t)info->si_addr;
    jit_last_x7=x7; jit_last_x10=x10; jit_crash_count++;
    host_ctx_aarch64_set_sp(uc,frame->jit_exit_sp);
    host_ctx_aarch64_set_pc(uc,(uintptr_t)jit_crash_trampoline);
    return ISH_FAULT_REDIRECTED;
#else
    (void)sig; (void)info; (void)context; (void)allow_gadget_replay;
    return ISH_FAULT_UNHANDLED;
#endif
}
