// Runs integer data-processing instructions under 16 states each and prints,
// for every encoding, a hash of X0, X1, SP and NZCV afterwards. The output of
// a real CPU and of the guest must be the same (run-sweep.sh).
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define STUBS 4096
#define WORDS 8
static uint32_t (*code)[WORDS];
static uint32_t queued[STUBS][5];
static unsigned count;

struct state { uint64_t x[4], sp, nzcv; };
static struct state states[16];

static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint64_t next(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

// Runs a stub with X0-X3, SP and NZCV as in s, which gets X0, X1, SP and NZCV.
void run_stub(void *stub, struct state *s);
__asm__(".text\n.globl run_stub\nrun_stub:\n"
        "stp x29, x30, [sp, #-48]!\nstp x19, x20, [sp, #16]\nstr x21, [sp, #32]\n"
        "mov x19, sp\nmov x20, x1\nmov x9, x0\n"
        "ldp x0, x1, [x20]\nldp x2, x3, [x20, #16]\nldp x10, x11, [x20, #32]\n"
        "mov sp, x10\nmsr nzcv, x11\nblr x9\n"
        "mrs x11, nzcv\nmov x10, sp\nmov sp, x19\n"
        "stp x0, x1, [x20]\nstp x10, x11, [x20, #32]\n"
        "ldp x19, x20, [sp, #16]\nldr x21, [sp, #32]\nldp x29, x30, [sp], #48\nret\n");

static void flush(void) {
    memset(code, 0, STUBS * sizeof(*code));
    for (unsigned i = 0; i < count; i++) {
        unsigned n = 0;
        while (n < 5 && queued[i][n] != 0) {
            code[i][n] = queued[i][n];
            n++;
        }
        code[i][n] = 0xd65f03c0; // ret
    }
    __builtin___clear_cache((char *) code, (char *) (code + STUBS));
    for (unsigned i = 0; i < count; i++) {
        uint64_t hash = 0xcbf29ce484222325ull;
        for (int s = 0; s < 16; s++) {
            struct state now = states[s];
            run_stub(code[i], &now);
            uint64_t got[4] = {now.x[0], now.x[1], now.sp, now.nzcv};
            for (int k = 0; k < 4; k++)
                hash = (hash ^ got[k]) * 0x100000001b3ull, hash ^= hash >> 29;
        }
        for (int n = 0; n < 5 && queued[i][n] != 0; n++)
            printf("%08x ", queued[i][n]);
        printf("%016llx\n", (unsigned long long) hash);
    }
    memset(queued, 0, sizeof(queued));
    count = 0;
}

static void many(const uint32_t *insns, int n) {
    memcpy(queued[count], insns, n * sizeof(*insns));
    if (++count == STUBS)
        flush();
}
static void one(uint32_t insn) { many(&insn, 1); }

// Registers for an encoding: the usual X0 = X1 op X2, or a case where one is
// the same as another or number 31.
static uint32_t regs(unsigned which) {
    static const uint8_t r[][3] = {{0, 1, 2}, {1, 1, 2}, {0, 31, 2}, {0, 1, 31}, {31, 1, 2}, {0, 1, 1}, {0, 0, 1}, {0, 31, 31}};
    return r[which & 7][0] | r[which & 7][1] << 5 | r[which & 7][2] << 16;
}

static int bitmask_ok(uint32_t sf, uint32_t n, uint32_t imms) {
    uint32_t v = n << 6 | (~imms & 0x3f);
    if ((!sf && n) || v < 2)
        return 0;
    uint32_t levels = (1u << (31 - __builtin_clz(v))) - 1;
    return (imms & levels) != levels;
}

int main(void) {
    static const uint64_t values[] = {0, 1, 0xffffffffffffffffull, 0x8000000000000000ull, 0x7fffffffffffffffull,
        0x80000000, 0x7fffffff, 0xffffffff, 0x123456789abcdef0ull, 0xfedcba9876543210ull, 0x100000000ull, 0x80};
    for (int s = 0; s < 16; s++) {
        for (int k = 0; k < 4; k++)
            states[s].x[k] = s < 6 ? next() : values[(s * 5 + k * 3) % 12];
        // The guest keeps 48 bits of SP: stay inside them.
        states[s].sp = (next() & 0x3ffffffffff0ull) + 0x100000000000ull;
        states[s].nzcv = (uint64_t) s << 28;
    }
    code = mmap((void *) 0x600000000ull, STUBS * sizeof(*code), PROT_READ | PROT_WRITE | PROT_EXEC,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (code == MAP_FAILED) {
        perror("mmap");
        return 1;
    }

    for (uint32_t top = 0; top < 8; top++) // add and subtract, immediate
        for (uint32_t sh = 0; sh < 2; sh++)
            for (int k = 0; k < 12; k++) {
                uint32_t imm = k == 0 ? 0 : k == 1 ? 1 : k == 2 ? 0xfff : k == 3 ? 0x800 : next() & 0xfff;
                for (int r = 0; r < 4; r++) {
                    // to SP only from SP, whose value stays in range
                    static const uint8_t pairs[4][2] = {{0, 1}, {1, 1}, {0, 31}, {31, 31}};
                    if (r == 3 && !(top & 1) && !(top & 4))
                        continue; // a 32-bit SP
                    one(top << 29 | 0x11000000u | sh << 22 | imm << 10 | pairs[r][1] << 5 | pairs[r][0]);
                }
                if (top & 1)
                    one(top << 29 | 0x11000000u | sh << 22 | imm << 10 | 1 << 5 | 31);
            }
    for (uint32_t top = 0; top < 8; top++) // logical, immediate
        for (uint32_t f = 0; f < 8192; f++)
            if (bitmask_ok(top >> 2, f >> 12, f & 0x3f) && (f < 4096 || next() % 3 == 0)) {
                uint32_t r = next() % 3;
                if (r == 2 && (top & 3) != 3)
                    r = 0;
                one(top << 29 | 0x12000000u | f << 10 | (r == 1 ? 31 : 1) << 5 | (r == 2 ? 31 : 0));
            }
    for (int k = 0; k < 6000; k++) { // move wide, alone and in rows
        uint32_t row[5], n = 1 + next() % 5, sf = next() & 1;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t opc = i == 0 && next() % 4 ? (next() & 1) * 2 : 3, w = next() % 8 ? sf : !sf;
            uint32_t rd = next() % 8 ? 0 : 1, imm = next() % 4 ? next() & 0xffff : (next() & 1) * 0xffff;
            if (next() % 32 == 0)
                rd = 31;
            row[i] = w << 31 | opc << 29 | 0x12800000u | (uint32_t) (next() & (w ? 3 : 1)) << 21 | imm << 5 | rd;
        }
        many(row, n);
    }
    for (uint32_t top = 0; top < 8; top++) // bit fields
        for (uint32_t f = 0; (top & 3) != 3 && f < 4096; f++)
            if (top >> 2 || !(f & 0x820))
                one(top << 29 | 0x13000000u | (top >> 2) << 22 | f << 10 |
                    (next() % 8 ? regs(0) : next() % 2 ? regs(1) : next() % 2 ? regs(2) : regs(4)) % 0x400);
    for (uint32_t sf = 0; sf < 2; sf++) // extract
        for (uint32_t s = 0; s < (sf ? 64 : 32); s++)
            for (int r = 0; r < 8; r++)
                one(sf << 31 | 0x13800000u | sf << 22 | s << 10 | regs(r));
    for (uint32_t top = 0; top < 8; top++) // logical and add, shifted register
        for (uint32_t t = 0; t < 8; t++)
            for (uint32_t s = 0; s < (top >> 2 ? 64 : 32); s++)
                for (int r = 0; r < 3; r++) {
                    uint32_t rr = regs(r == 0 ? 0 : next());
                    one(top << 29 | 0x0a000000u | t << 21 | s << 10 | rr);
                    if (t < 3)
                        one(top << 29 | 0x0b000000u | t << 22 | s << 10 | rr);
                }
    for (uint32_t top = 0; top < 8; top++) // without a shift, every register case
        for (int r = 0; r < 8; r++) {
            one(top << 29 | 0x0a000000u | regs(r)), one(top << 29 | 0x0a200000u | regs(r));
            one(top << 29 | 0x0b000000u | regs(r)), one(top << 29 | 0x1a000000u | regs(r));
            for (uint32_t x = 0; x < 40; x++) { // extended register
                uint32_t rr = regs(r);
                if ((rr & 31) == 31 && !(top & 1))
                    continue;
                one(top << 29 | 0x0b200000u | (x / 5) << 13 | (x % 5) << 10 | rr);
            }
        }
    for (uint32_t top = 0; top < 4; top++) // compare on a condition, select
        for (uint32_t c = 0; c < 16; c++) {
            for (uint32_t f = 0; f < 32; f++)
                one((top >> 1) << 31 | (top & 1) << 30 | 0x3a400000u | (f & 16) << 7 | c << 12 | (f & 15) |
                    1 << 5 | (f & 16 ? (uint32_t) (next() & 31) : next() % 4 ? 2 : 31) << 16);
            one((top >> 1) << 31 | (top & 1) << 30 | 0x3a400000u | c << 12 | 31 << 5 | 2 << 16 | 5);
            for (int r = 0; r < 8; r++)
                one(top << 30 | 0x1a800000u | c << 12 | regs(r)), one(top << 30 | 0x1a800400u | c << 12 | regs(r));
        }
    for (uint32_t sf = 0; sf < 2; sf++)
        for (int r = 0; r < 8; r++) {
            for (uint32_t op = 2; op < 12; op++) // two sources
                if (op < 4 || op >= 8)
                    one(sf << 31 | 0x1ac00000u | op << 10 | regs(r));
            for (uint32_t op = 0; op < 6; op++) // one source
                if (sf || op != 3)
                    one(sf << 31 | 0x5ac00000u | op << 10 | (regs(r) & 0x3ff));
            for (uint32_t op = 0; op < 16; op++) // three sources
                if ((op & 7) == 0 || (sf && ((op & 7) == 1 || (op & 7) == 5 || op == 2 || op == 6)))
                    for (uint32_t ra = 3; ra < 32; ra += 28)
                        one(sf << 31 | 0x1b000000u | (op & 7) << 21 | (op >> 3) << 15 |
                            ((op & 3) == 2 ? 31 : ra) << 10 | regs(r));
        }
    for (int k = 0; k < 400; k++) { // addresses of code
        uint32_t row[2] = {(uint32_t) next() & 0x60ffffe0u, 0x91000000u | ((uint32_t) next() & 0xfff) << 10};
        row[0] |= 0x10000000u | (uint32_t) (next() & 1) << 31;
        many(row, 1 + k % 2);
    }
    // Two instructions that may be taken together, and flags left for later.
    static const uint32_t firsts[] = {0xeb02003fu, 0x6b02003fu, 0xf100043fu, 0x7100043fu, 0xf2400c3fu, 0x72001c3fu,
        0xea02003fu, 0x6a02003fu, 0xab020020u, 0x6b020020u, 0x8b020020u, 0x4b020020u, 0xd3410c20u, 0x13017c20u};
    for (unsigned a = 0; a < sizeof(firsts) / sizeof(*firsts); a++)
        for (uint32_t c = 0; c < 16; c++) {
            many((uint32_t[]) {firsts[a], 0x9a820020u | c << 12}, 2);
            many((uint32_t[]) {firsts[a], 0x1a9f07e0u | c << 12}, 2);
            many((uint32_t[]) {firsts[a], 0xfa420020u | c << 12, 0x5a820400u | (c ^ 5) << 12}, 3);
        }
    // Conditional branches, alone and after what sets the flags: the branch
    // skips the move or not.
    static const uint32_t skipped = 0xd28000e0u, last = 0x91000421u; // mov x0, #7; add x1, x1, #1
    for (uint32_t c = 0; c < 16; c++) {
        many((uint32_t[]) {0x54000040u | c, skipped, last}, 3);
        for (unsigned a = 0; a < sizeof(firsts) / sizeof(*firsts); a++)
            for (uint32_t rd = 0; rd < 32; rd += rd ? 30 : 1)
                many((uint32_t[]) {(firsts[a] & ~31u) | rd, 0x54000040u | c, skipped, last}, 4);
        for (uint32_t top = 0; top < 8; top++)
            for (int r = 0; r < 8; r++) {
                uint32_t rr = regs(r), imm = (next() & 0xfff) << 10 | (uint32_t) (next() % 8 == 0) << 22;
                many((uint32_t[]) {top << 29 | 0x0b000000u | rr, 0x54000040u | c, skipped, last}, 4);
                many((uint32_t[]) {top << 29 | 0x0a000000u | rr, 0x54000040u | c, skipped, last}, 4);
                if (top & 1)
                    many((uint32_t[]) {top << 29 | 0x11000000u | imm | (rr & 0x3ff), 0x54000040u | c, skipped, last}, 4);
                if ((top & 3) == 3)
                    many((uint32_t[]) {top << 29 | 0x12000000u | (r * 5 + c) << 16 | r << 10 | (rr & 0x3ff),
                                       0x54000040u | c, skipped, last}, 4);
            }
    }
    for (uint32_t nz = 0; nz < 2; nz++)
        for (int r = 0; r < 3; r++) {
            uint32_t rt = r == 0 ? 0 : r == 1 ? 1 : 31;
            many((uint32_t[]) {0x34000040u | nz << 24 | rt, skipped, last}, 3);
            many((uint32_t[]) {0xb4000040u | nz << 24 | rt, skipped, last}, 3);
            for (uint32_t bit = 0; bit < 64; bit++)
                many((uint32_t[]) {(bit >> 5) << 31 | 0x36000040u | nz << 24 | (bit & 31) << 19 | rt, skipped, last}, 3);
        }
    flush();
    return 0;
}
