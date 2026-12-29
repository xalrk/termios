// A SIGBUS handler that removes the cause of the fault (it extends the
// mapped file) and returns: the faulting instruction must then run exactly
// once, and the instructions before it in the same block must not run
// again, as on Linux. JavaScriptCore, Go and other runtimes resume this way
// after fixing a mapping.
//
// Each case is one straight-line block: a counter in memory incremented
// right before the access, the access to a page of a shared file mapping
// that lies past the file's end, and a second counter right after it. The
// handler records si_code, si_addr and the saved PC, extends the file and
// returns. Each case runs in a child.
//   fault-resume DIR
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#define PG 4096
// The mapping starts two pages into the file, so that the first page past the
// file's end is also the first of a page of 16 KB: a host with such pages
// (the iPhone) has the rest of the file's last one as zeros.
#define SKIP (2 * PG)
static int fd;
static char *p;  // the file mapped 16 pages; it is cut to 2 pages per case
static volatile uint64_t counters[2];
static volatile int signals, seen_code;
static volatile uintptr_t seen_addr, seen_pc;

static void on_bus(int sig, siginfo_t *info, void *context) {
    (void) sig;
    ucontext_t *uc = context;
    signals++;
    seen_code = info->si_code;
    seen_addr = (uintptr_t) info->si_addr;
    seen_pc = (uintptr_t) uc->uc_mcontext.pc;
    if (ftruncate(fd, SKIP + 16 * PG) != 0)
        _exit(3);
}

struct regs { uint64_t x12, x13, x14, x15; };

// PRE runs between the first counter and the access; LABEL marks the
// access, where the handler must see the PC.
#define CASE(fn, label, pre, insn)                                              \
    __attribute__((noinline)) static void fn(char *addr, struct regs *r) {      \
        register volatile uint64_t *x8 __asm__("x8") = counters;                \
        register char *x11 __asm__("x11") = addr;                               \
        register uint64_t x12 __asm__("x12") = r->x12, x13 __asm__("x13") = r->x13; \
        register uint64_t x14 __asm__("x14") = r->x14, x15 __asm__("x15") = r->x15; \
        __asm__ volatile(".arch_extension lse\n"                                \
                         "ldr x9, [x8]\n add x9, x9, #1\n str x9, [x8]\n"        \
                         pre "\n"                                               \
                         ".globl " #label "\n" #label ":\n"                     \
                         insn "\n"                                              \
                         "ldr x10, [x8, #8]\n add x10, x10, #1\n str x10, [x8, #8]\n" \
                         : "+r"(x11), "+r"(x12), "+r"(x13), "+r"(x14), "+r"(x15) \
                         : "r"(x8)                                              \
                         : "x9", "x10", "v0", "v1", "v2", "v3", "memory", "cc"); \
        r->x12 = x12; r->x13 = x13; r->x14 = x14; r->x15 = x15;                 \
    }

CASE(c_ldr64, fr_ldr64, "", "ldr x12, [x11]")
CASE(c_ldr32, fr_ldr32, "", "ldr w12, [x11]")
CASE(c_ldrb, fr_ldrb, "", "ldrb w12, [x11]")
CASE(c_str64, fr_str64, "", "str x12, [x11]")
CASE(c_ldp, fr_ldp, "", "ldp x12, x13, [x11]")
CASE(c_stp, fr_stp, "", "stp x12, x13, [x11]")
CASE(c_add_ldr, fr_add_ldr, "add x11, x11, #8", "ldr x12, [x11]")
CASE(c_ldr_cbz, fr_ldr_cbz, "", "ldr x12, [x11]\n cbz x12, 1f\n 1:")
CASE(c_ldadd, fr_ldadd, "", "ldadd w12, w13, [x11]")
CASE(c_swp, fr_swp, "", "swp x12, x13, [x11]")
CASE(c_cas, fr_cas, "", "cas w12, w13, [x11]")
CASE(c_casp, fr_casp, "", "casp x12, x13, x14, x15, [x11]")
CASE(c_ldxr, fr_ldxr, "", "ldxr w12, [x11]\n add w12, w12, #1\n stxr w13, w12, [x11]")
CASE(c_ld4, fr_ld4, "", "ld4 {v0.16b, v1.16b, v2.16b, v3.16b}, [x11]")
CASE(c_st4, fr_st4, "", "st4 {v0.16b, v1.16b, v2.16b, v3.16b}, [x11]")
CASE(c_cross_ldr, fr_cross_ldr, "", "ldr x12, [x11]")
CASE(c_cross_str, fr_cross_str, "", "str x12, [x11]")
CASE(c_dc_zva, fr_dc_zva, "", "dc zva, x11")

extern char fr_ldr64[], fr_ldr32[], fr_ldrb[], fr_str64[], fr_ldp[], fr_stp[], fr_add_ldr[], fr_ldr_cbz[],
    fr_ldadd[], fr_swp[], fr_cas[], fr_casp[], fr_ldxr[], fr_ld4[], fr_st4[],
    fr_cross_ldr[], fr_cross_str[], fr_dc_zva[];

// ADRP+LDR, which the interpreter fuses into one gadget: the ADRP's page
// offset depends on where the code and the mapping are, so this case is
// assembled at run time into a page of its own, as the others' text.
static char *adrp_code;
#define ADRP_LDR_AT 16  // offset of the LDR in adrp_code
static void c_adrp_ldr(char *addr, struct regs *r) {
    r->x12 = ((uint64_t (*)(volatile uint64_t *)) (void *) adrp_code)(counters);
    (void) addr;
}
static int build_adrp_ldr(char *target) {
    char *code = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED)
        return -1;
    int64_t pages = (int64_t) ((uintptr_t) target >> 12) - (int64_t) (((uintptr_t) code + 12) >> 12);
    uint32_t words[] = {
        0xf9400009, 0x91000529, 0xf9000009,  // ldr x9, [x0]; add x9, x9, #1; str x9, [x0]
        0x90000000 | (uint32_t) (pages & 3) << 29 | (uint32_t) ((pages >> 2) & 0x7ffff) << 5 | 11,  // adrp x11, target
        0xf940016c,                          // ldr x12, [x11]
        0xf940040a, 0x9100054a, 0xf900040a,  // ldr x10, [x0, #8]; add x10, x10, #1; str x10, [x0, #8]
        0xaa0c03e0, 0xd65f03c0,              // mov x0, x12; ret
    };
    memcpy(code, words, sizeof(words));
    if (mprotect(code, PG, PROT_READ | PROT_EXEC) != 0)  // the host syncs its instruction cache
        return -1;
    adrp_code = code;
    return 0;
}

static uint64_t word(const char *at) {
    uint64_t value;
    memcpy(&value, at, 8);
    return value;
}

enum check { NONE, R12_ZERO, R12_R13_ZERO, MEM_IS_R12, MEM_IS_R12_R13, MEM_ONE, MEM_SEVEN, MEM_PAIR,
             EXCLUSIVE, CROSS_LOAD, CROSS_STORE };
static const struct {
    const char *name;
    void (*run)(char *, struct regs *);
    const char *label;
    long offset;    // from p, of the access (the case may move x11 first)
    long lo, hi;    // where si_addr may be, from p
    struct regs in;
    enum check check;
} cases[] = {
    {"ldr64", c_ldr64, fr_ldr64, 2 * PG, 2 * PG, 2 * PG, {0x5555}, R12_ZERO},
    {"ldr32", c_ldr32, fr_ldr32, 2 * PG, 2 * PG, 2 * PG, {0x5555}, R12_ZERO},
    {"ldrb", c_ldrb, fr_ldrb, 2 * PG, 2 * PG, 2 * PG, {0x55}, R12_ZERO},
    {"str64", c_str64, fr_str64, 2 * PG, 2 * PG, 2 * PG, {0x1122334455667788}, MEM_IS_R12},
    {"ldp", c_ldp, fr_ldp, 2 * PG, 2 * PG, 2 * PG + 15, {0x5555, 0x6666}, R12_R13_ZERO},
    {"stp", c_stp, fr_stp, 2 * PG, 2 * PG, 2 * PG + 15, {0x1111, 0x2222}, MEM_IS_R12_R13},
    {"add-ldr (fused)", c_add_ldr, fr_add_ldr, 2 * PG - 8, 2 * PG, 2 * PG, {0x5555}, R12_ZERO},
    {"ldr-cbz (fused)", c_ldr_cbz, fr_ldr_cbz, 2 * PG, 2 * PG, 2 * PG, {0x5555}, R12_ZERO},
    {"adrp-ldr (fused)", c_adrp_ldr, NULL, 2 * PG, 2 * PG, 2 * PG, {0x5555}, R12_ZERO},
    {"ldadd", c_ldadd, fr_ldadd, 2 * PG, 2 * PG, 2 * PG, {1, 0x5555}, MEM_ONE},
    {"swp", c_swp, fr_swp, 2 * PG, 2 * PG, 2 * PG, {7, 0x5555}, MEM_SEVEN},
    {"cas", c_cas, fr_cas, 2 * PG, 2 * PG, 2 * PG, {0, 7}, MEM_SEVEN},
    {"casp", c_casp, fr_casp, 2 * PG, 2 * PG, 2 * PG + 15, {0, 0, 7, 8}, MEM_PAIR},
    {"ldxr-stxr", c_ldxr, fr_ldxr, 2 * PG, 2 * PG, 2 * PG, {0x5555, 0x5555}, EXCLUSIVE},
    {"ld4", c_ld4, fr_ld4, 2 * PG, 2 * PG, 2 * PG + 63, {0}, NONE},
    {"st4", c_st4, fr_st4, 2 * PG, 2 * PG, 2 * PG + 63, {0}, NONE},
    {"cross-page ldr", c_cross_ldr, fr_cross_ldr, 2 * PG - 3, 2 * PG - 3, 2 * PG, {0x5555}, CROSS_LOAD},
    {"cross-page str", c_cross_str, fr_cross_str, 2 * PG - 3, 2 * PG - 3, 2 * PG, {0x1122334455667788}, CROSS_STORE},
    {"dc zva", c_dc_zva, fr_dc_zva, 2 * PG, 2 * PG, 2 * PG + 63, {0}, NONE},
};

static int run_case(size_t i) {
    char *base = p;
    uintptr_t label = cases[i].label ? (uintptr_t) cases[i].label : (uintptr_t) adrp_code + ADRP_LDR_AT;
    if (ftruncate(fd, SKIP + 2 * PG) != 0) {
        perror("ftruncate");
        return 1;
    }
    memset(p + PG, 0xab, PG);  // the page before the one past the end
    struct regs r = cases[i].in;
    counters[0] = counters[1] = 0;
    cases[i].run(base + cases[i].offset, &r);
    long at = (long) (seen_addr - (uintptr_t) base);
    char *page = base + 2 * PG;
    int ok = signals == 1 && counters[0] == 1 && counters[1] == 1 && seen_code == BUS_ADRERR &&
             at >= cases[i].lo && at <= cases[i].hi && seen_pc == label;
    switch (cases[i].check) {
        case NONE: break;
        case R12_ZERO: ok &= r.x12 == 0; break;
        case R12_R13_ZERO: ok &= r.x12 == 0 && r.x13 == 0; break;
        case MEM_IS_R12: ok &= word(page) == cases[i].in.x12; break;
        case MEM_IS_R12_R13: ok &= word(page) == cases[i].in.x12 && word(page + 8) == cases[i].in.x13; break;
        case MEM_ONE: ok &= word(page) == 1 && r.x13 == 0; break;
        case MEM_SEVEN: ok &= word(page) == 7; break;
        case MEM_PAIR: ok &= word(page) == 7 && word(page + 8) == 8 && r.x12 == 0 && r.x13 == 0; break;
        case EXCLUSIVE: ok &= r.x13 == 0 ? word(page) == 1 : word(page) == 0; break;
        case CROSS_LOAD: ok &= r.x12 == 0xababab; break;
        case CROSS_STORE: ok &= word(page - 3) == cases[i].in.x12; break;
    }
    printf("%s: %d signal(s), before %llu, after %llu, code %d, at p%+ld, pc %s, x12 %#llx, page %#llx: %s\n",
           cases[i].name, signals, (unsigned long long) counters[0], (unsigned long long) counters[1],
           seen_code, at, seen_pc == label ? "exact" : "WRONG",
           (unsigned long long) r.x12, (unsigned long long) word(page), ok ? "ok" : "FAIL");
    return ok ? 0 : 1;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc != 2) {
        fprintf(stderr, "usage: fault-resume DIR\n");
        return 2;
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/fault-resume-file", argv[1]);
    fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || ftruncate(fd, SKIP + 2 * PG) != 0) {
        perror("file");
        return 1;
    }
    p = mmap(NULL, 16 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, SKIP);
    if (p == MAP_FAILED || build_adrp_ldr(p + 2 * PG) != 0) {
        perror("mmap");
        return 1;
    }
    int failed = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        pid_t pid = fork();
        if (pid == 0) {
            struct sigaction sa = {0};
            sa.sa_sigaction = on_bus;
            sa.sa_flags = SA_SIGINFO;
            sigaction(SIGBUS, &sa, NULL);
            _exit(run_case(i));
        }
        int status = 0;
        waitpid(pid, &status, 0);
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            if (!WIFEXITED(status))
                printf("%s: the child ended with status %#x\n", cases[i].name, status);
            failed++;
        }
    }
    unlink(path);
    if (failed) {
        printf("fault-resume-failed %d\n", failed);
        return 1;
    }
    printf("fault-resume-ok\n");
    return 0;
}
