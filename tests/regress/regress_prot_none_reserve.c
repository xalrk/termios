// PROT_NONE reservations must not depend on the host backing them. Go's
// runtime reserves its page summaries with PROT_NONE mmaps and dies at
// startup if one is refused. iSH backs a PROT_NONE mapping below 256 MB with
// a host mmap of the same size, which fails once host address space runs out
// (run_kernel_fixes.sh runs this under a host address-space limit); it now
// falls back to a lazy reservation.
//
//   regress_prot_none_reserve        reserve 24 x 128 MB, use a page of each
//   regress_prot_none_reserve wait   sleep, so the runner can size the limit
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define CHUNK (128UL << 20)
#define CHUNKS 24

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "wait") == 0) {
        sleep(2);
        return 0;
    }
    int failures = 0;
    char *chunks[CHUNKS];
    int made = 0;
    for (int i = 0; i < CHUNKS; i++) {
        chunks[i] = mmap(NULL, CHUNK, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (chunks[i] == MAP_FAILED)
            break;
        made++;
    }
    printf("  %s  %d of %d PROT_NONE reservations of 128 MB\n", made == CHUNKS ? "PASS" : "FAIL", made, CHUNKS);
    if (made != CHUNKS)
        failures++;
    int used = 0;
    for (int i = 0; i < made; i++) {
        char *p = chunks[i] + CHUNK / 2;
        if (mprotect(p, 4096, PROT_READ | PROT_WRITE) == 0) {
            p[0] = (char) i;
            p[4095] = (char) (i + 1);
            if (p[0] == (char) i && p[4095] == (char) (i + 1))
                used++;
        }
    }
    printf("  %s  a page in the middle of each made usable with mprotect\n", used == made ? "PASS" : "FAIL");
    if (used != made)
        failures++;
    int freed = 0;
    for (int i = 0; i < made; i++)
        freed += munmap(chunks[i], CHUNK) == 0;
    printf("  %s  all unmapped\n", freed == made ? "PASS" : "FAIL");
    if (freed != made)
        failures++;
    printf("prot-none-reserve: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
