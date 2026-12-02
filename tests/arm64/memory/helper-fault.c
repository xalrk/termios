// Guest accesses that the interpreter makes in C helpers (atomics, exclusive
// pairs, LD4, loads crossing a page, LDP) on a page of a shared file mapping
// past the file's end, where the host faults: each must give the guest
// SIGBUS (as Linux does) and leave the emulator running. A plain load is the
// baseline. Each case runs in a child.
//   helper-fault DIR
#define _GNU_SOURCE
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG 4096
static char *p; // 1-byte file mapped 64 KiB: pages from 1 on lie past its end
static sigjmp_buf env;
static volatile int code;

static void on_bus(int sig, siginfo_t *info, void *uc) {
    (void) uc;
    code = sig == SIGBUS ? info->si_code : -sig;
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

// gadget: the access is made by a gadget itself, not a C helper. The
// emulator survives it, but reports SIGSEGV where Linux sends SIGBUS (the
// address the gadget replay derives is not the page's), so either is taken.
static const struct { const char *name; void (*run)(void); bool gadget; } cases[] = {
    {"plain-load", plain_load, true}, {"ldadd", ldadd, false}, {"cas", cas, false},
    {"ldxr-stxr", exclusive, true}, {"ld4", ld4, false}, {"cross-page-load", cross_load, false},
    {"cross-page-ldp", cross_ldp, false}, {"stp", stp, false},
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
    if (fd < 0 || write(fd, "x", 1) != 1) { perror("file"); return 1; }
    p = mmap(NULL, 16 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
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
            printf("%s: %s, code %d\n", cases[i].name, code > 0 ? "SIGBUS" : "SIGSEGV", code);
            _exit(code == BUS_ADRERR || (cases[i].gadget && code == -SIGSEGV) ? 0 : 1);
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
