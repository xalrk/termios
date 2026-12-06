// Host-linked: the vDSO's pages are the app's own data, mapped into every
// process. A guest write to a vDSO made writable gets a private copy and
// leaves the app's bytes as they were; MADV_DONTNEED on it touches only that
// copy; taking the vDSO's access away and giving it back (PROT_NONE, then
// PROT_READ or PROT_EXEC) never changes the host protection of the app's
// page; the signal trampolines are the ones found in the app's bytes.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel/calls.h"
#include "kernel/init.h"
#include "kernel/memory.h"
#include "kernel/task.h"
#include "kernel/vdso.h"
#include "fs/real.h"

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static addr_t map_vdso(void) {
    write_wrlock(&current->mem->lock);
    page_t page = pt_find_hole(current->mem, VDSO_PAGES);
    assert(page != BAD_PAGE);
    assert(vdso_map(current->mem, page) == 0);
    write_wrunlock(&current->mem->lock);
    return page << PAGE_BITS;
}

// A store of the byte already there, to every host page under the app's
// copy: a host page left without write access ends the test with SIGSEGV.
static void touch_app_pages(void) {
    for (size_t off = 0; off < sizeof(vdso_data); off += 512) {
        volatile char *p = (volatile char *) (uintptr_t) (vdso_data + off);
        *p = *p;
    }
    volatile char *last = (volatile char *) (uintptr_t) (vdso_data + sizeof(vdso_data) - 1);
    *last = *last;
}

int main(void) {
    alarm(60);
    char root[] = "/tmp/host-vdso-private-XXXXXX";
    assert(mkdtemp(root) != NULL);
    assert(!mount_root(&realfs, root) && !become_first_process());

    static char saved[sizeof(vdso_data)];
    memcpy(saved, vdso_data, sizeof(vdso_data));
    int rt = vdso_symbol("__kernel_rt_sigreturn");
    if (memcmp(vdso_data, "\177ELF", 4) == 0)
        check(rt > 0 && (size_t) rt < sizeof(vdso_data), "the rt_sigreturn trampoline is inside the vDSO");
    else
        printf("note: this build has no vDSO image\n");

    // Written after mprotect: a private copy.
    addr_t a = map_vdso(), b = map_vdso();
    size_t len = sizeof(vdso_data);
    check(sys_mprotect(a, len, P_READ | P_WRITE) == 0, "mprotect(vDSO, PROT_READ|PROT_WRITE)");
    char junk[64];
    memset(junk, 0xa5, sizeof(junk));
    check(user_write(a, junk, sizeof(junk)) == 0 && user_write(a + len - sizeof(junk), junk, sizeof(junk)) == 0,
        "stores into the writable vDSO succeed");
    char back[64];
    check(user_read(a, back, sizeof(back)) == 0 && memcmp(back, junk, sizeof(junk)) == 0,
        "they read back in that mapping");
    check(memcmp(vdso_data, saved, sizeof(saved)) == 0, "the app's vDSO bytes are unchanged");
    check(user_read(b, back, sizeof(back)) == 0 && memcmp(back, saved, sizeof(back)) == 0,
        "another mapping of the vDSO reads the original bytes");
    check(vdso_symbol("__kernel_rt_sigreturn") == rt, "the trampoline offset is unchanged");

    // MADV_DONTNEED on the written copy.
    check(sys_madvise(a, len, 4) == 0, "madvise(MADV_DONTNEED) on the written vDSO");
    check(memcmp(vdso_data, saved, sizeof(saved)) == 0, "the app's vDSO bytes are still unchanged");

    // Access taken away and given back on a mapping still on the app's page.
    static const int sequence[] = {0, P_READ, 0, P_EXEC, 0, P_READ | P_EXEC};
    for (size_t i = 0; i < sizeof(sequence) / sizeof(sequence[0]); i++) {
        char what[96];
        snprintf(what, sizeof(what), "mprotect(vDSO, %#x)", sequence[i]);
        check(sys_mprotect(b, len, sequence[i]) == 0, what);
        touch_app_pages();
    }
    check(1, "the app's pages under the vDSO stay writable");
    check(user_read(b, back, sizeof(back)) == 0 && memcmp(back, saved, sizeof(back)) == 0,
        "that mapping still reads the original bytes");

    char cmd[sizeof(root) + 16];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    if (system(cmd) != 0)
        fprintf(stderr, "could not remove %s\n", root);
    if (failures) {
        printf("vdso-private: %d failure(s)\n", failures);
        return 1;
    }
    puts("vdso-private-ok");
    return 0;
}
