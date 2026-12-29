#ifndef ISH_NATIVE_FAULT_H
#define ISH_NATIVE_FAULT_H
#include <setjmp.h>
#include <stddef.h>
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
// The bounds of that section, as the linker gave them (0 when absent).
void ish_gadget_section(uintptr_t *start, uintptr_t *end);
// The calling thread's armed recovery point, or NULL (a thread-local; the
// handler reads it only on threads that have armed one: platform/
// native_fault.c).
extern __thread sigjmp_buf *volatile ish_copy_recovery;
extern __thread bool ish_copy_recovery_marked;
void ish_copy_recovery_mark(void);
static inline sigjmp_buf *ish_copy_recovery_get(void) {
    return ish_copy_recovery;
}
static inline void ish_copy_recovery_set(sigjmp_buf *env) {
    if (__builtin_expect(!ish_copy_recovery_marked, 0) && env != NULL)
        ish_copy_recovery_mark();
    ish_copy_recovery = env;
}
// Install once before starting guest threads, in every aarch64 app build.
// Preserve the previous policy for other faults; unmatched native faults
// terminate. Without ISH_JIT, kernel copies, the fetch probe and faults in
// gadget code while a block runs are recovered (gadget replay, as in the
// CLI); with it, only exact native checkpoints, as before.
int ish_app_native_fault_install(void);
// Also append the line written for each unrecovered fault (with the time
// in seconds since 1970 in front) to dir/host-faults.log, which is created
// with mode 0600 and emptied first once past 64 KiB. stderr is /dev/null for
// an app started from the Home Screen. Call at start with a directory the
// owner can read later; a later call replaces the file. 0, or -1 and errno.
int ish_app_native_fault_log_open(const char *dir);
#endif
