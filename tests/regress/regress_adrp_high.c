// ADR and ADRP give all 64 bits of their result. Code below 4 GB that
// takes a page a long way back (a JIT's constant, a negative offset) gets
// an address that wraps round to the top of the address space, as on
// hardware. iSH's ADR/ADRP gadgets (and the fused ADRP+ADD) kept 48 bits.
// Each case runs a few instructions written to a page at a fixed low
// address and prints what X0 came back as; the expected value is worked
// out here from the encoding, as the hardware does it.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define CODE_BASE 0x200000UL
#define RET 0xd65f03c0u

static int failures;

static uint32_t adr(int rd, int64_t imm, int page) {
    uint32_t imm21 = (uint32_t) imm & 0x1fffff;
    return (page ? 0x90000000u : 0x10000000u) | ((imm21 & 3) << 29) | ((imm21 >> 2) << 5) | (uint32_t) rd;
}

static uint32_t add_imm(int rd, int rn, uint32_t imm12) {
    return 0x91000000u | (imm12 << 10) | ((uint32_t) rn << 5) | (uint32_t) rd;
}

static uint32_t mov(int rd, int rm) {
    return 0xaa0003e0u | ((uint32_t) rm << 16) | (uint32_t) rd; // orr xd, xzr, xm
}

struct snippet {
    const char *what;
    uint32_t insn[4];
    uint64_t expect;
};

int main(void) {
    uint32_t *code = mmap((void *) CODE_BASE, 0x1000, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (code != (uint32_t *) CODE_BASE) {
        printf("no page at %#lx\n", CODE_BASE);
        return 2;
    }
    // Each snippet sits at CODE_BASE + 16 * k.
    struct snippet s[] = {
        {"adr x0, -0x80000", {adr(0, -0x80000, 0), RET}, 0},
        {"adrp x0, -4 GB", {adr(0, -0x100000, 1), RET}, 0},
        {"adrp x3, -4 GB; add x3, x3, #0x123", {adr(3, -0x100000, 1), add_imm(3, 3, 0x123), mov(0, 3), RET}, 0},
        {"adrp x0, -0x201 pages; add x0, x0, #0xfff", {adr(0, -0x201, 1), add_imm(0, 0, 0xfff), RET}, 0},
        {"adrp x0, +0x10 pages; add x0, x0, #8", {adr(0, 0x10, 1), add_imm(0, 0, 8), RET}, 0},
        {"adrp x0, -0x200 pages", {adr(0, -0x200, 1), RET}, 0},
        {"adrp x0, -0x201 pages", {adr(0, -0x201, 1), RET}, 0},
        {"adrp x7, -0x201 pages (then mov)", {adr(7, -0x201, 1), mov(0, 7), RET}, 0},
    };
    int n = sizeof(s) / sizeof(s[0]);
    for (int k = 0; k < n; k++) {
        uint64_t pc = CODE_BASE + 16 * k;
        uint32_t first = s[k].insn[0];
        int64_t imm = (int64_t) ((((first >> 5) & 0x7ffff) << 2) | ((first >> 29) & 3)) << 43 >> 43;
        uint64_t target = (first & 0x80000000u) ? (pc & ~0xfffULL) + (uint64_t) (imm << 12) : pc + (uint64_t) imm;
        uint32_t second = s[k].insn[1];
        if ((second & 0xffc00000u) == 0x91000000u)
            target += (second >> 10) & 0xfff;
        s[k].expect = target;
        memcpy(code + 4 * k, s[k].insn, sizeof(s[k].insn));
    }
    __builtin___clear_cache((char *) code, (char *) code + 0x1000);
    if (mprotect(code, 0x1000, PROT_READ | PROT_EXEC) != 0)
        return 2;
    for (int k = 0; k < n; k++) {
        uint64_t (*fn)(void) = (uint64_t (*)(void)) (uintptr_t) (CODE_BASE + 16 * k);
        uint64_t got = fn();
        int ok = got == s[k].expect;
        printf("  %s  %-40s %#018llx%s\n", ok ? "PASS" : "FAIL", s[k].what, (unsigned long long) got,
                ok ? "" : " (want another)");
        if (!ok) {
            printf("        want %#018llx\n", (unsigned long long) s[k].expect);
            failures++;
        }
    }
    printf("adrp-high: %d failure(s)\n", failures);
    return failures != 0;
}
