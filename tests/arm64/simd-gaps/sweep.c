// Runs every stub from gen-stubs under two input states and prints, per
// encoding, "ILL" or Vd (v16), X16, FPSR and NZCV after each run.
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern char stubs[];
extern const uint32_t encs[];
extern const uint32_t nencs;
void run_stub(void *stub, const void *in, void *out);

static sigjmp_buf jump;
static void on_sigill(int sig) { (void) sig; siglongjmp(jump, 1); }

struct in { uint8_t v[32][16]; uint64_t x17, x16, nzcv, pad; };
struct out { uint8_t q[16]; uint64_t x16, fpsr, nzcv; };

static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint64_t next(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

int main(int argc, char **argv) {
    static struct in ins[2];
    unsigned from = argc > 1 ? (unsigned) strtoul(argv[1], 0, 0) : 0;
    unsigned to = argc > 2 ? (unsigned) strtoul(argv[2], 0, 0) : nencs;
    if (to > nencs) to = nencs;
    for (int r = 0; r < 32; r++)
        for (int b = 0; b < 16; b += 8) { uint64_t x = next(); memcpy(&ins[0].v[r][b], &x, 8); }
    ins[0].x17 = next(); ins[0].x16 = next(); ins[0].nzcv = 0x60000000;
    // Second state: lanes with saturation limits and FP special values
    static const uint64_t special[] = {0x8000000000000000ull, 0x7fffffffffffffffull, 0,
        0xffffffffffffffffull, 0x8080808080808080ull, 0x7f7f7f7f7f7f7f7full, 0x80007fff80017ffeull,
        0x7fffffff80000000ull, 0x7ff8000000000000ull, 0x7ff0000000000000ull, 1,
        0x7fc000007f800000ull, 0x3ff0000000000000ull, 0x4f0000004effffffull, 0xbf800000c3000000ull,
        0x00800000807fffffull};
    for (int r = 0; r < 32; r++)
        for (int b = 0; b < 2; b++) memcpy(&ins[1].v[r][b * 8], &special[(r * 2 + b) & 15], 8);
    ins[1].x17 = 0x8000000000000000ull; ins[1].x16 = 1; ins[1].nzcv = 0x90000000;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigill;
    sa.sa_flags = SA_NODEFER;
    sigaction(SIGILL, &sa, 0);
    for (unsigned i = from; i < to; i++) {
        printf("%08x", encs[i]);
        for (int s = 0; s < 2; s++) {
            struct out o;
            memset(&o, 0, sizeof o);
            if (sigsetjmp(jump, 1)) { printf(" ILL"); break; }
            run_stub(stubs + 8 * i, &ins[s], &o);
            uint64_t lo, hi;
            memcpy(&lo, o.q, 8); memcpy(&hi, o.q + 8, 8);
            printf(" %016llx%016llx:%llx:%llx:%llx", (unsigned long long) hi, (unsigned long long) lo,
                (unsigned long long) o.x16, (unsigned long long) o.fpsr, (unsigned long long) o.nzcv);
        }
        printf("\n");
    }
    return 0;
}
