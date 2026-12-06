#include "platform/native_fault.h"
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include "platform/host_context_aarch64.h"
#if defined(__APPLE__)
#include <os/log.h>
#endif
enum ish_fault_result ish_app_native_fault_recover(int sig,
        const siginfo_t *info,void *context) {
#ifdef ISH_JIT
    return ish_native_fault_recover(sig,info,context,0);
#else
    (void)sig; (void)info; (void)context;
    return ISH_FAULT_UNHANDLED;
#endif
}

// The handler is installed in every aarch64 app build (AppDelegate -boot).
// It recovers what is inert unless it matches: a kernel copy's armed
// per-thread recovery point, the exact-PC fix-up of the ish_fetch_u32 probe
// (ish_user_copy_fault_recover), and, without the native JIT, a fault in
// gadget code while a block runs (gadget replay, as in the CLI). Every other
// fault goes to the previous handler or the default action.
#if defined(__aarch64__)
static struct sigaction previous_segv, previous_bus;
static pthread_once_t install_once = PTHREAD_ONCE_INIT;
static int install_error;

// A copy of the app's stderr made at install, while descriptor 2 is still
// the app's (a native program holds 0-2 during its run).
static int fault_log_fd = -1;

// The file of ish_app_native_fault_log_open, or -1: an app started from the
// Home Screen has /dev/null as stderr.
static _Atomic int fault_file_fd = -1;

static char *put_dec(char *out, uint64_t value) {
    char digits[20];
    int n = 0;
    do {
        digits[n++] = (char) ('0' + value % 10);
        value /= 10;
    } while (value != 0);
    while (n > 0)
        *out++ = digits[--n];
    return out;
}

static char *put_hex(char *out, uint64_t value) {
    *out++ = '0';
    *out++ = 'x';
    int shift = 60;
    while (shift > 0 && ((value >> shift) & 0xf) == 0)
        shift -= 4;
    for (; shift >= 0; shift -= 4)
        *out++ = "0123456789abcdef"[(value >> shift) & 0xf];
    return out;
}

// One line on the app's stderr for a fault nothing here recovers, before the
// previous handler or the default action: the signal, the faulting address,
// the PC and the thread. Only async-signal-safe calls.
static void note_fault(int sig, const siginfo_t *info, void *context) {
    int file_fd = atomic_load(&fault_file_fd);
    if (fault_log_fd < 0 && file_fd < 0)
        return;
    // The file's copy starts with the time, in seconds since 1970.
    char line[192], *stamp = line, *p = line + 24;
    static const char head[] = "Termios: unrecovered host fault: signal ";
    memcpy(p, head, sizeof(head) - 1);
    p += sizeof(head) - 1;
    *p++ = (char) ('0' + sig / 10);
    *p++ = (char) ('0' + sig % 10);
    memcpy(p, " addr ", 6);
    p = put_hex(p + 6, info != NULL ? (uint64_t) (uintptr_t) info->si_addr : 0);
    memcpy(p, " pc ", 4);
    p = put_hex(p + 4, context != NULL ? host_ctx_aarch64_pc(context) : 0);
    uint64_t thread = (uint64_t) (uintptr_t) pthread_self();
#if defined(__APPLE__)
    pthread_threadid_np(NULL, &thread);
#endif
    memcpy(p, " thread ", 8);
    p = put_hex(p + 8, thread);
    *p++ = '\n';
    ssize_t ignored = 0;
    if (fault_log_fd >= 0)
        ignored = write(fault_log_fd, line + 24, (size_t) (p - line - 24));
    if (file_fd >= 0) {
        struct timespec now = {0};
        clock_gettime(CLOCK_REALTIME, &now);
        char when[24], *end = put_dec(when, (uint64_t) now.tv_sec);
        *end++ = ' ';
        stamp = line + 24 - (end - when);
        memcpy(stamp, when, (size_t) (end - when));
        ignored = write(file_fd, stamp, (size_t) (p - stamp));
    }
    (void) ignored;
}

static void default_fault(int sig, const siginfo_t *info) {
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = SIG_DFL;
    sigemptyset(&action.sa_mask);
    sigaction(sig, &action, NULL);
    // Hardware faults re-enter the untouched faulting instruction under the
    // default disposition, preserving its original PC/address in diagnostics.
    // An asynchronous signal needs to be raised again instead.
    if (!info || info->si_code <= 0)
        raise(sig);
}

static void app_fault_handler(int sig, siginfo_t *info, void *context) {
    if (ish_user_copy_fault_recover(sig, context))
        return;
#ifdef ISH_JIT
    enum ish_fault_result result = ish_app_native_fault_recover(sig, info, context);
#else
    // A gadget's own load or store (a mapped page past a file's end):
    // replayed into a guest fault as in the command-line build. Only for a
    // PC in the gadget section, where x1 is the cpu frame, and while a block
    // runs (in_jit); anything else is left to the previous handler.
    enum ish_fault_result result = ish_native_fault_recover(sig, info, context, 1);
#endif
    if (result == ISH_FAULT_REDIRECTED)
        return;
    note_fault(sig, info, context);
    const struct sigaction *previous = sig == SIGBUS ? &previous_bus : &previous_segv;
    if (result == ISH_FAULT_FATAL || previous->sa_handler == SIG_DFL) {
        default_fault(sig, info);
        return;
    }
    if (previous->sa_handler == SIG_IGN) {
        // Ignoring an asynchronous signal is valid; ignoring a hardware fault
        // only re-enters the same failing instruction.
        if (info && info->si_code > 0)
            default_fault(sig, info);
        return;
    }
    if (previous->sa_flags & SA_RESETHAND) {
        struct sigaction action;
        memset(&action, 0, sizeof(action));
        action.sa_handler = SIG_DFL;
        sigemptyset(&action.sa_mask);
        sigaction(sig, &action, NULL);
    }
    if (previous->sa_flags & SA_SIGINFO)
        previous->sa_sigaction(sig, info, context);
    else
        previous->sa_handler(sig);
}

// One line in the app's log at boot: where the linker put the gadget
// section, whether the replay trampoline lies inside it (replay is refused
// for a PC outside it), and how many helper accesses the fix-up table
// lists. A linker that moved or split the section shows up here.
extern void jit_crash_trampoline(void);
extern size_t ish_access_fixup_count(void) __attribute__((weak));
static void log_fault_layout(void) {
#if defined(__APPLE__)
    uintptr_t start, end;
    ish_gadget_section(&start, &end);
    uintptr_t trampoline = (uintptr_t) jit_crash_trampoline;
    unsigned long fixups = ish_access_fixup_count != NULL ? (unsigned long) ish_access_fixup_count() : 0;
    os_log(OS_LOG_DEFAULT, "native fault handler installed: gadget section 0x%{public}lx-0x%{public}lx "
           "(%{public}lu bytes), replay trampoline 0x%{public}lx %{public}s, %{public}lu helper fix-ups",
           (unsigned long) start, (unsigned long) end, (unsigned long) (end - start),
           (unsigned long) trampoline, ish_pc_in_gadgets(trampoline) ? "inside it" : "OUTSIDE it", fixups);
#endif
}

static void install_handler(void) {
    fault_log_fd = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3);
    if (sigaction(SIGSEGV, NULL, &previous_segv) < 0 || sigaction(SIGBUS, NULL, &previous_bus) < 0) {
        install_error = errno;
        return;
    }
    struct sigaction action = previous_segv;
    action.sa_sigaction = app_fault_handler;
    action.sa_flags = (action.sa_flags & (SA_ONSTACK | SA_NODEFER | SA_RESTART)) | SA_SIGINFO;
    if (sigaction(SIGSEGV, &action, NULL) < 0) {
        install_error = errno;
        return;
    }
    action = previous_bus;
    action.sa_sigaction = app_fault_handler;
    action.sa_flags = (action.sa_flags & (SA_ONSTACK | SA_NODEFER | SA_RESTART)) | SA_SIGINFO;
    if (sigaction(SIGBUS, &action, NULL) < 0) {
        install_error = errno;
        sigaction(SIGSEGV, &previous_segv, NULL);
        return;
    }
    log_fault_layout();
}
#endif

#define FAULT_LOG_NAME "host-faults.log"
#define FAULT_LOG_MAX (64 * 1024)

int ish_app_native_fault_log_open(const char *dir) {
#if defined(__aarch64__)
    char path[1024];
    if (dir == NULL || (size_t) snprintf(path, sizeof(path), "%s/" FAULT_LOG_NAME, dir) >= sizeof(path)) {
        errno = EINVAL;
        return -1;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    // Faults are rare and each ends the app; a file that grew this large
    // anyway starts over.
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size > FAULT_LOG_MAX && ftruncate(fd, 0) != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    int old = atomic_exchange(&fault_file_fd, fd);
    if (old >= 0)
        close(old);
    return 0;
#else
    (void) dir;
    errno = ENOTSUP;
    return -1;
#endif
}

int ish_app_native_fault_install(void) {
#if defined(__aarch64__)
    int error = pthread_once(&install_once, install_handler);
    if (error || install_error) {
        errno = error ? error : install_error;
        return -1;
    }
    return 0;
#else
    errno = ENOTSUP;
    return -1;
#endif
}
