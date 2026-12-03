// Writes an assembly file with one "instruction; ret" stub per encoding.
//   gen-stubs all      every encoding with bits 27:25 = 111 (SIMD and FP data
//                      processing), with Rd = 16 and Rn = 17 and all other
//                      fields enumerated (2^19 encodings)
//   gen-stubs list     the encodings read from stdin, one hex word per line
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    size_t n = 0, cap = 1 << 19;
    uint32_t *enc = malloc(cap * sizeof *enc);
    if (!enc) return 1;
    if (!strcmp(argv[1], "all")) {
        for (uint32_t hi = 0; hi < 16; hi++)
            for (uint32_t mid = 0; mid < (1u << 15); mid++)
                enc[n++] = (hi << 28) | (7u << 25) | (mid << 10) | (17u << 5) | 16u;
    } else {
        char line[64];
        while (fgets(line, sizeof line, stdin) && n < cap)
            enc[n++] = (uint32_t) strtoul(line, NULL, 16);
    }
    printf(".text\n.balign 16\n.globl stubs\nstubs:\n");
    for (size_t i = 0; i < n; i++) printf(".inst 0x%08x\nret\n", enc[i]);
    printf(".section .rodata\n.balign 4\n.globl encs\nencs:\n");
    for (size_t i = 0; i < n; i++) printf(".word 0x%08x\n", enc[i]);
    printf(".globl nencs\nnencs: .word %zu\n", n);
    free(enc);
    return 0;
}
