// Fixed-point SIMD conversions: SCVTF, UCVTF, FCVTZS and FCVTZU with #fbits,
// vector (2S, 4S, 2D) and scalar (S, D) forms. Every form runs over a table
// of inputs and FPCR settings and prints the full 128-bit result and the
// FPSR. The output of a native run is compared byte for byte with the output
// of the same static binary under the interpreter.
#include <stdint.h>
#include <stdio.h>

typedef uint64_t (*conv_fn)(const uint64_t *in, uint64_t *out, uint64_t fpcr);

#define OP_v2s(mn, fb) #mn " v0.2s, v0.2s, #" #fb
#define OP_v4s(mn, fb) #mn " v0.4s, v0.4s, #" #fb
#define OP_v2d(mn, fb) #mn " v0.2d, v0.2d, #" #fb
#define OP_ss(mn, fb) #mn " s0, s0, #" #fb
#define OP_sd(mn, fb) #mn " d0, d0, #" #fb

#define DEF(mn, kind, fb)                                                     \
    static uint64_t mn##_##kind##_##fb(const uint64_t *in, uint64_t *out,     \
                                       uint64_t fpcr) {                       \
        uint64_t sr;                                                          \
        __asm__ volatile("msr fpcr, %3\n\t"                                   \
                         "msr fpsr, xzr\n\t"                                  \
                         "ldr q0, [%1]\n\t" OP_##kind(mn, fb) "\n\t"          \
                         "str q0, [%2]\n\t"                                   \
                         "mrs %0, fpsr\n\t"                                   \
                         "msr fpcr, xzr\n\t"                                  \
                         : "=&r"(sr)                                          \
                         : "r"(in), "r"(out), "r"(fpcr)                       \
                         : "v0", "memory");                                   \
        return sr;                                                            \
    }

enum { K_v2s, K_v4s, K_ss, K_v2d, K_sd };

struct entry {
    const char *name;
    conv_fn fn;
    int kind;
    int to_fp;
};

#define FBS(X, mn, kind)                                                      \
    X(mn, kind, 1) X(mn, kind, 2) X(mn, kind, 8) X(mn, kind, 16)              \
    X(mn, kind, 23) X(mn, kind, 24) X(mn, kind, 31) X(mn, kind, 32)
#define FBD(X, mn, kind)                                                      \
    X(mn, kind, 1) X(mn, kind, 2) X(mn, kind, 16) X(mn, kind, 31)             \
    X(mn, kind, 32) X(mn, kind, 52) X(mn, kind, 53) X(mn, kind, 63)           \
    X(mn, kind, 64)
#define ALL(X, mn)                                                            \
    FBS(X, mn, v2s) FBS(X, mn, v4s) FBS(X, mn, ss) FBD(X, mn, v2d)            \
    FBD(X, mn, sd)

ALL(DEF, scvtf)
ALL(DEF, ucvtf)
ALL(DEF, fcvtzs)
ALL(DEF, fcvtzu)

#define TOFP_scvtf 1
#define TOFP_ucvtf 1
#define TOFP_fcvtzs 0
#define TOFP_fcvtzu 0
#define ENT(mn, kind, fb)                                                     \
    {#mn "." #kind "#" #fb, mn##_##kind##_##fb, K_##kind, TOFP_##mn},

static const struct entry entries[] = {
    ALL(ENT, scvtf) ALL(ENT, ucvtf) ALL(ENT, fcvtzs) ALL(ENT, fcvtzu)
};

static const uint32_t int32_in[] = {
    0x00000000, 0x00000001, 0xffffffff, 0x00000002, 0x00000003,
    0x7fffffff, 0x80000000, 0x80000001, 0x00ffffff, 0x01000001,
    0x01000003, 0x12345678, 0xfffffffe, 0x55555555, 0x7fffff80,
    0x7fffffc0, 0xff000001, 0x00010000, 0x0000ffff, 0xaaaaaaab,
};

static const uint64_t int64_in[] = {
    0x0000000000000000ull, 0x0000000000000001ull, 0xffffffffffffffffull,
    0x0000000000000002ull, 0x7fffffffffffffffull, 0x8000000000000000ull,
    0x8000000000000001ull, 0x001fffffffffffffull, 0x0020000000000001ull,
    0x0020000000000003ull, 0x123456789abcdef0ull, 0xfffffffffffffffeull,
    0x00000000ffffffffull, 0x0000000100000000ull, 0x7ffffffffffffc00ull,
    0x7ffffffffffffe00ull, 0xffe0000000000001ull, 0x5555555555555555ull,
};

static const uint32_t f32_in[] = {
    0x00000000, 0x80000000, 0x3f800000, 0xbf800000, 0x3f000000,
    0xbf000000, 0x3effffff, 0x3f000001, 0x3fc00000, 0xbfc00000,
    0x3e800000, 0x00000001, 0x807fffff, 0x00800000, 0x7f800000,
    0xff800000, 0x7fc00000, 0xffc00001, 0x7f800001, 0x4f000000,
    0x4effffff, 0xcf000000, 0xcf000001, 0x4f800000, 0x4f7fffff,
    0x7f7fffff, 0xff7fffff, 0x34000000, 0x2f800000, 0x30000000,
    0x2f7fffff, 0x447a0000, 0xc47a0000, 0x3fffffff, 0x3a83126f,
    0x5f000000,
};

static const uint64_t f64_in[] = {
    0x0000000000000000ull, 0x8000000000000000ull, 0x3ff0000000000000ull,
    0xbff0000000000000ull, 0x3fe0000000000000ull, 0xbfe0000000000000ull,
    0x3fdfffffffffffffull, 0x3fe0000000000001ull, 0x3ff8000000000000ull,
    0xbff8000000000000ull, 0x0000000000000001ull, 0x800fffffffffffffull,
    0x0010000000000000ull, 0x7ff0000000000000ull, 0xfff0000000000000ull,
    0x7ff8000000000000ull, 0xfff8000000000001ull, 0x7ff0000000000001ull,
    0x43e0000000000000ull, 0x43dfffffffffffffull, 0xc3e0000000000000ull,
    0xc3e0000000000001ull, 0x43f0000000000000ull, 0x43efffffffffffffull,
    0x41e0000000000000ull, 0x41dfffffffffffc0ull, 0xc1e0000000000000ull,
    0x41f0000000000000ull, 0x7fefffffffffffffull, 0xffefffffffffffffull,
    0x3bf0000000000000ull, 0x3befffffffffffffull, 0x3cb0000000000000ull,
    0x408f400000000000ull, 0xc08f400000000000ull, 0x3fffffffffffffffull,
    0x3f50624dd2f1a9fcull,
};

// RN, RP, RM, RZ, and FZ (flush-to-zero) with RN.
static const uint64_t fpcr_modes[] = {
    0, 1ull << 22, 2ull << 22, 3ull << 22, 1ull << 24,
};

#define NELEM(a) (sizeof(a) / sizeof((a)[0]))

int main(void) {
    unsigned long lines = 0;
    for (size_t e = 0; e < NELEM(entries); e++) {
        const struct entry *en = &entries[e];
        int wide = en->kind == K_v2d || en->kind == K_sd;
        int lanes;
        switch (en->kind) {
        case K_v2s: lanes = 2; break;
        case K_v4s: lanes = 4; break;
        case K_v2d: lanes = 2; break;
        default: lanes = 1; break;
        }
        size_t count;
        if (wide)
            count = en->to_fp ? NELEM(int64_in) : NELEM(f64_in);
        else
            count = en->to_fp ? NELEM(int32_in) : NELEM(f32_in);
        for (size_t m = 0; m < NELEM(fpcr_modes); m++) {
            for (size_t i = 0; i < count; i += lanes) {
                // Bytes the instruction must clear (upper half of 2S and
                // everything above the scalar) start out nonzero.
                uint64_t in[2] = {0xa5a5a5a5a5a5a5a5ull, 0x5a5a5a5a5a5a5a5aull};
                uint64_t out[2] = {0, 0};
                for (int l = 0; l < lanes; l++) {
                    size_t k = (i + l) % count;
                    if (wide) {
                        in[l] = en->to_fp ? int64_in[k] : f64_in[k];
                    } else {
                        uint64_t v = en->to_fp ? int32_in[k] : f32_in[k];
                        int word = l >> 1, shift = (l & 1) * 32;
                        in[word] = (in[word] & ~(0xffffffffull << shift)) | (v << shift);
                    }
                }
                uint64_t sr = en->fn(in, out, fpcr_modes[m]);
                printf("%s m%zu %016llx%016llx %016llx%016llx %02llx\n", en->name, m,
                       (unsigned long long)in[1], (unsigned long long)in[0],
                       (unsigned long long)out[1], (unsigned long long)out[0],
                       (unsigned long long)(sr & 0x9f));
                lines++;
            }
        }
    }
    printf("fixpt-convert-done forms=%zu lines=%lu\n", NELEM(entries), lines);
    return 0;
}
