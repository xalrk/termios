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
// The calling thread's armed recovery point, or NULL. Kept in a pthread key
// rather than a __thread variable: on Darwin a thread's first access to a
// thread-local can allocate, which the handler must not do on a thread that
// never touched it (a crash inside malloc on a system thread); reading a key
// that was never set is a load.
sigjmp_buf *ish_copy_recovery_get(void);
void ish_copy_recovery_set(sigjmp_buf *env);
// Install once before starting guest threads, in every aarch64 app build.
// Preserve the previous policy for other faults; unmatched native faults
// terminate. Without ISH_JIT, kernel copies, the fetch probe and faults in
// gadget code while a block runs are recovered (gadget replay, as in the
// CLI); with it, only exact native checkpoints, as before.
int ish_app_native_fault_install(void);
#endif
