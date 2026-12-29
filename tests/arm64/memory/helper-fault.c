// Guest accesses on a page of a shared file mapping past the file's end,
// where the host faults, made by the gadgets themselves (a plain load, LDXR,
// STP) or in C helpers (every atomic operation at every width, CAS, CASP,
// LDXP, LD4 and ST4, loads and stores crossing a page, DC ZVA), whose guest
// accesses go through the recoverable accessors of emu/tlb_access.S: each
// must give the guest SIGBUS (BUS_ADRERR) at the faulting address, as Linux
// does, and leave the emulator running. Each case runs in a child.
//   helper-fault DIR
#define _GNU_SOURCE
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG 4096
// A file of three pages and a byte, mapped from its last page on: the pages
// from 1 on lie past its end, and past the end of its last 16 KB, which a host
// with pages of that size (the iPhone) has as zeros.
#define SKIP (3 * PG)
static char *p;
static sigjmp_buf env;
static volatile int code;
static char *volatile fault_at;

static void on_bus(int sig, siginfo_t *info, void *uc) {
    (void) uc;
    code = sig == SIGBUS ? info->si_code : -sig;
    fault_at = info->si_addr;
    siglongjmp(env, 1);
}

static void plain_load(void) { (void) *(volatile uint64_t *) (p + 2 * PG); }
static void ldadd(void) {
    uint32_t old;
    __asm__ volatile(".arch_extension lse\n ldadd %w1, %w0, [%2]" : "=&r"(old) : "r"(1), "r"(p + 2 * PG) : "memory");
}
static void cas(void) {
    uint32_t value = 0;
    __asm__ volatile(".arch_extension lse\n cas %w0, %w1, [%2]" : "+&r"(value) : "r"(1), "r"(p + 2 * PG) : "memory");
}
static void exclusive(void) {
    uint32_t value, status;
    __asm__ volatile("ldxr %w0, [%2]\n add %w0, %w0, #1\n stxr %w1, %w0, [%2]"
                     : "=&r"(value), "=&r"(status) : "r"(p + 2 * PG) : "memory");
}
static void ld4(void) {
    __asm__ volatile("ld4 {v0.16b, v1.16b, v2.16b, v3.16b}, [%0]" : : "r"(p + 2 * PG) : "v0", "v1", "v2", "v3", "memory");
}
static void cross_load(void) {
    uint64_t value;
    __asm__ volatile("ldr %0, [%1]" : "=r"(value) : "r"(p + PG - 3) : "memory");
}
static void cross_ldp(void) {
    uint64_t a, b;
    __asm__ volatile("ldp %0, %1, [%2]" : "=r"(a), "=r"(b) : "r"(p + PG - 8) : "memory");
}
static void stp(void) {
    __asm__ volatile("stp %0, %0, [%1]" : : "r"((uint64_t) 7), "r"(p + 3 * PG) : "memory");
}
static void st4(void) {
    __asm__ volatile("st4 {v0.16b, v1.16b, v2.16b, v3.16b}, [%0]" : : "r"(p + 2 * PG) : "v0", "v1", "v2", "v3", "memory");
}
static void cross_store(void) {
    __asm__ volatile("str %0, [%1]" : : "r"((uint64_t) 7), "r"(p + PG - 3) : "memory");
}
static void dc_zva(void) { __asm__ volatile("dc zva, %0" : : "r"(p + 2 * PG) : "memory"); }
static void ldxp64(void) {
    uint64_t a, b;
    __asm__ volatile("ldxp %0, %1, [%2]" : "=&r"(a), "=&r"(b) : "r"(p + 2 * PG) : "memory");
}
static void ldxp32(void) {
    uint32_t a, b;
    __asm__ volatile("ldxp %w0, %w1, [%2]" : "=&r"(a), "=&r"(b) : "r"(p + 2 * PG) : "memory");
}
static void casp64(void) {
    register uint64_t s0 __asm__("x4") = 0, s1 __asm__("x5") = 0, t0 __asm__("x6") = 1, t1 __asm__("x7") = 2;
    __asm__ volatile(".arch_extension lse\n casp x4, x5, x6, x7, [%4]"
                     : "+r"(s0), "+r"(s1), "+r"(t0), "+r"(t1) : "r"(p + 2 * PG) : "memory");
}
static void casp32(void) {
    register uint64_t s0 __asm__("x4") = 0, s1 __asm__("x5") = 0, t0 __asm__("x6") = 1, t1 __asm__("x7") = 2;
    __asm__ volatile(".arch_extension lse\n casp w4, w5, w6, w7, [%4]"
                     : "+r"(s0), "+r"(s1), "+r"(t0), "+r"(t1) : "r"(p + 2 * PG) : "memory");
}

// Every LSE read-modify-write and CAS at every width: each is its own
// instruction in the accessors' fix-up table.
#define RMW(fn, insn, w)                                                        \
    static void fn(void) {                                                      \
        uint64_t old;                                                           \
        __asm__ volatile(".arch_extension lse\n " insn " %" w "1, %" w "0, [%2]"  \
                         : "=&r"(old) : "r"((uint64_t) 1), "r"(p + 2 * PG) : "memory"); \
    }
#define CAS(fn, insn, w)                                                        \
    static void fn(void) {                                                      \
        uint64_t expected = 0;                                                  \
        __asm__ volatile(".arch_extension lse\n " insn " %" w "0, %" w "1, [%2]"  \
                         : "+&r"(expected) : "r"((uint64_t) 1), "r"(p + 2 * PG) : "memory"); \
    }
#define RMW_OPS(X) X(ldadd) X(ldclr) X(ldeor) X(ldset) X(ldsmax) X(ldsmin) X(ldumax) X(ldumin) X(swp)
#define DEFINE_WIDTHS(op) RMW(op##_8, #op "alb", "w") RMW(op##_16, #op "h", "w") RMW(op##_32, #op "l", "w") RMW(op##_64, #op, "x")
RMW_OPS(DEFINE_WIDTHS)
CAS(cas_8, "casb", "w") CAS(cas_16, "casalh", "w") CAS(cas_32, "casa", "w") CAS(cas_64, "casl", "x")
#define RMW_CASES(op) {#op " 8-bit", op##_8, 2 * PG, 2 * PG}, {#op " 16-bit", op##_16, 2 * PG, 2 * PG}, \
    {#op " 32-bit", op##_32, 2 * PG, 2 * PG}, {#op " 64-bit", op##_64, 2 * PG, 2 * PG},

// Where the fault may be reported, as offsets from p: the access itself, or
// for an access that crosses into the bad page, anywhere from its start to
// that page's first byte. Runtimes (Go, JavaScriptCore) read si_addr.
static const struct { const char *name; void (*run)(void); long lo, hi; } cases[] = {
    {"plain-load", plain_load, 2 * PG, 2 * PG}, {"ldadd", ldadd, 2 * PG, 2 * PG},
    {"cas", cas, 2 * PG, 2 * PG}, {"ldxr-stxr", exclusive, 2 * PG, 2 * PG},
    {"ld4", ld4, 2 * PG, 2 * PG}, {"cross-page-load", cross_load, PG - 3, PG},
    {"cross-page-ldp", cross_ldp, PG - 8, PG}, {"stp", stp, 3 * PG, 3 * PG + 15},
    {"st4", st4, 2 * PG, 2 * PG}, {"cross-page-store", cross_store, PG - 3, PG},
    {"dc-zva", dc_zva, 2 * PG, 2 * PG}, {"ldxp 64-bit", ldxp64, 2 * PG, 2 * PG},
    {"ldxp 32-bit", ldxp32, 2 * PG, 2 * PG}, {"casp 64-bit", casp64, 2 * PG, 2 * PG},
    {"casp 32-bit", casp32, 2 * PG, 2 * PG}, {"cas 8-bit", cas_8, 2 * PG, 2 * PG},
    {"cas 16-bit", cas_16, 2 * PG, 2 * PG}, {"cas 32-bit", cas_32, 2 * PG, 2 * PG},
    {"cas 64-bit", cas_64, 2 * PG, 2 * PG},
    RMW_OPS(RMW_CASES)
};

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc != 2) {
        fprintf(stderr, "usage: helper-fault DIR\n");
        return 2;
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/helper-fault-file", argv[1]);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || ftruncate(fd, SKIP) != 0 || pwrite(fd, "x", 1, SKIP) != 1) { perror("file"); return 1; }
    p = mmap(NULL, 16 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, SKIP);
    if (p == MAP_FAILED) { perror("mmap"); return 1; }
    int failed = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        pid_t pid = fork();
        if (pid == 0) {
            struct sigaction sa = {0};
            sa.sa_sigaction = on_bus;
            sa.sa_flags = SA_SIGINFO;
            sigaction(SIGBUS, &sa, NULL);
            sigaction(SIGSEGV, &sa, NULL);
            if (sigsetjmp(env, 1) == 0) {
                cases[i].run();
                printf("%s: no fault\n", cases[i].name);
                _exit(1);
            }
            long at = fault_at - p;
            printf("%s: %s, code %d, at p%+ld\n", cases[i].name, code > 0 ? "SIGBUS" : "SIGSEGV", code, at);
            _exit(code == BUS_ADRERR && at >= cases[i].lo && at <= cases[i].hi ? 0 : 1);
        }
        int status = 0;
        waitpid(pid, &status, 0);
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            printf("FAIL %s: status %#x\n", cases[i].name, status);
            failed++;
        }
    }
    unlink(path);
    if (failed) {
        printf("helper-fault-failed\n");
        return 1;
    }
    printf("helper-fault-ok\n");
    return 0;
}
