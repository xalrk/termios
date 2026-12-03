// Runs every entry of insns.S on edge-value inputs and prints Vd and FPSR.
// The output is compared between the real CPU and the guest.
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct entry { void (*fn)(void); uint64_t fp; };
extern const struct entry simdgap_table[];
extern const char simdgap_names[];

typedef struct { uint64_t lo, hi; } vec;

// Load v0, v1, v2, v15, v31, set FPCR/FPSR, call the entry, store v0 and FPSR.
static void run(void (*fn)(void), const vec in[3], uint64_t fpcr, vec *out, uint64_t *fpsr) {
    __asm__ volatile(
        "ldr q0, [%[in]]\n ldr q1, [%[in], #16]\n ldr q2, [%[in], #32]\n"
        "mov v15.16b, v2.16b\n ext v31.16b, v1.16b, v2.16b, #8\n"
        "mrs x10, fpcr\n msr fpcr, %[fpcr]\n msr fpsr, xzr\n"
        "blr %[fn]\n"
        "mrs x11, fpsr\n msr fpcr, x10\n"
        "str q0, [%[out]]\n str x11, [%[fpsr]]\n"
        :
        : [in] "r" (in), [fn] "r" (fn), [fpcr] "r" (fpcr), [out] "r" (out), [fpsr] "r" (fpsr)
        : "x9", "x10", "x11", "x30", "v0", "v1", "v2", "v8", "v9", "v15", "v31", "memory", "cc");
}

static uint64_t rng = 0x2545f4914f6cdd1dull;
static uint64_t next(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

// Fill a vector with lanes of `bits` taken from `vals` starting at `at`.
static vec lanes(const uint64_t *vals, unsigned n, unsigned bits, unsigned at) {
    uint8_t b[16];
    for (unsigned i = 0; i < 128 / bits; i++) {
        uint64_t v = vals[(at + i) % n];
        memcpy(b + i * bits / 8, &v, bits / 8);
    }
    vec r;
    memcpy(&r, b, 16);
    return r;
}

int main(void) {
    enum { SETS = 40 };
    static vec sets[SETS][3];
    unsigned nsets = 0;
    for (unsigned w = 8; w <= 64; w *= 2) {
        uint64_t mask = w == 64 ? UINT64_MAX : (UINT64_C(1) << w) - 1, min = UINT64_C(1) << (w - 1);
        uint64_t vals[] = {0, 1, 2, mask, mask - 1, min, min + 1, min - 1, min - 2,
            min >> 1, (min >> 1) - 1, 0x5555555555555555ull & mask, next() & mask, next() & mask};
        unsigned n = sizeof vals / sizeof vals[0];
        for (unsigned r = 0; r < 5; r++, nsets++)
            for (unsigned k = 0; k < 3; k++)
                sets[nsets][k] = lanes(vals, n, w, r * 3 + k * 5);
    }
    static const uint64_t f32[] = {0, 0x80000000, 0x3f800000, 0xbf800000, 0x7f800000, 0xff800000,
        0x7fc00000, 0x7f800001, 0x00000001, 0x807fffff, 0x7f7fffff, 0x00800000, 0x3f000000,
        0x4f000000, 0xcf000001, 0x5f000000, 0x3fc00000, 0x40200000, 0xc0600000, 0x4effffff};
    static const uint64_t f64[] = {0, 0x8000000000000000ull, 0x3ff0000000000000ull,
        0xbff0000000000000ull, 0x7ff0000000000000ull, 0xfff0000000000000ull, 0x7ff8000000000000ull,
        0x7ff0000000000001ull, 1, 0x800fffffffffffffull, 0x7fefffffffffffffull, 0x0010000000000000ull,
        0x3fe0000000000000ull, 0x41e0000000000000ull, 0xc1e0000000200000ull, 0x43e0000000000000ull,
        0x3ff8000000000000ull, 0x4004000000000000ull, 0xc00c000000000000ull, 0x380fffffe0000000ull};
    for (unsigned r = 0; r < 5; r++, nsets++)
        for (unsigned k = 0; k < 3; k++) sets[nsets][k] = lanes(f32, 20, 32, r * 4 + k * 7);
    for (unsigned r = 0; r < 5; r++, nsets++)
        for (unsigned k = 0; k < 3; k++) sets[nsets][k] = lanes(f64, 20, 64, r * 2 + k * 7);

    // Default, round toward +inf with flush-to-zero, round toward zero with default NaN
    static const uint64_t fpcrs[] = {0, (1u << 22) | (1u << 24), (3u << 22) | (1u << 25)};
    const char *name = simdgap_names;
    unsigned lines = 0;
    for (const struct entry *e = simdgap_table; e->fn; e++, name += strlen(name) + 1) {
        for (unsigned m = 0; m < (e->fp == 1 ? 3u : 1u); m++) {
            for (unsigned s = 0; s < nsets; s++) {
                vec out; uint64_t fpsr;
                run(e->fn, sets[s], fpcrs[m], &out, &fpsr);
                if (e->fp == 2)
                    printf("%s set=%u %016" PRIx64 "%016" PRIx64 "\n", name, s, out.hi, out.lo);
                else
                    printf("%s fpcr=%u set=%u %016" PRIx64 "%016" PRIx64 " fpsr=%" PRIx64 "\n",
                        name, m, s, out.hi, out.lo, fpsr);
                lines++;
            }
        }
    }
    printf("simd-gaps-insns-done entries=%u\n", lines);
    return 0;
}
