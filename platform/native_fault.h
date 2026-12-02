#ifndef ISH_NATIVE_FAULT_H
#define ISH_NATIVE_FAULT_H
#include <setjmp.h>
#include <signal.h>
// Called only from an installed SA_SIGINFO adapter, on the faulting thread.
// No handler installation, allocation, locks or signal-mask changes here.
enum ish_fault_result { ISH_FAULT_UNHANDLED, ISH_FAULT_REDIRECTED, ISH_FAULT_FATAL };
enum ish_fault_result ish_native_fault_recover(int sig, const siginfo_t *info,
        void *context, int allow_gadget_replay);
// App adapter: exact native checkpoints only; does not install itself.
// Caller must fail-stop on FATAL and preserve its previous non-native policy.
enum ish_fault_result ish_app_native_fault_recover(int sig,
        const siginfo_t *info, void *context);
// A kernel copy to or from a guest page backed by a host file (a mapping
// that reaches past the file's end, or a file truncated by another program
// while mapped) can fault on the host. kernel/user.c arms a recovery point
// around such copies; every fault adapter calls this first, and it returns
// only when no copy is armed on this thread (the fault is someone else's).
// It also recovers the translator's instruction fetch and kernel probes
// (ish_fetch_u32, emu/tlb.h): then it returns true, and the handler must
// return at once.
#include <stdbool.h>
bool ish_user_copy_fault_recover(int sig, void *context);
// Whether a host PC lies in the gadget code section (gadgets.h GADGET_TEXT).
#include <stdint.h>
bool ish_pc_in_gadgets(uintptr_t pc);
extern __thread sigjmp_buf *volatile ish_user_copy_recovery;
// Recovery points armed now, on all threads. The handler reads the
// thread-local only while it is not zero: on Darwin a thread's first access
// to a thread-local can allocate, which a crash inside malloc on a thread
// that never touched it (not a guest thread) must not do.
#include <stdatomic.h>
extern atomic_int ish_user_copy_armed;
#define ISH_COPY_ARM(env, saved) do { \
        atomic_fetch_add_explicit(&ish_user_copy_armed, 1, memory_order_relaxed); \
        ish_user_copy_recovery = (env); \
    } while (0)
#define ISH_COPY_DISARM(saved) do { \
        ish_user_copy_recovery = (saved); \
        atomic_fetch_sub_explicit(&ish_user_copy_armed, 1, memory_order_relaxed); \
    } while (0)
// Install once before starting guest threads, in every aarch64 app build.
// Preserve the previous policy for other faults; unmatched native faults
// terminate. Without ISH_JIT, kernel copies, the fetch probe and faults in
// gadget code while a block runs are recovered (gadget replay, as in the
// CLI); with it, only exact native checkpoints, as before.
int ish_app_native_fault_install(void);
#endif
