#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kernel/elf.h"
#include "kernel/vdso.h"
#include "kernel/memory.h"

// The VDSO binary is included at compile time
// The include path is set by meson to point to the correct arch-specific directory
__asm__(".data\n"
        ".global vdso_data\n"
        "vdso_data:\n"
        ".incbin \"libvdso.so.elf\"\n"
        ".skip "str(VDSO_PAGES)" * (1 << 12) - (. - vdso_data)\n");

// Read and execute, as on Linux: system calls may read it like any code.
// Copy-on-write: one copy in the app serves every process, so a guest write
// (after mprotect adds PROT_WRITE, or through ptrace) gets a private copy of
// the page, as Linux gives one, and never reaches the app's copy.
int vdso_map(struct mem *mem, page_t page) {
    int err = pt_map(mem, page, sizeof(vdso_data) >> PAGE_BITS, (void *) vdso_data, 0,
        P_READ | P_EXEC | P_COW);
    if (err < 0)
        return err;
    mem_pt(mem, page)->data->name = "[vdso]";
    return 0;
}

// Copies len bytes at offset off of the vDSO blob to out, if they lie inside
// it. The blob has no alignment in the app's data, hence the copy.
static bool blob_read(void *out, uint64_t off, size_t len) {
    if (off > sizeof(vdso_data) || len > sizeof(vdso_data) - off)
        return false;
    memcpy(out, vdso_data + off, len);
    return true;
}

// The value of the dynamic symbol name in the blob, or 0. Every offset read
// from the blob is checked against its size.
static addr_t blob_symbol(const char *name) {
    struct elf_header64 header;
    if (!blob_read(&header, 0, sizeof(header)) || memcmp(&header.magic, "\177ELF", 4) != 0)
        return 0;

    // find the PT_DYNAMIC section
    uint64_t dyn_off = 0;
    bool found = false;
    for (unsigned i = 0; i < header.phent_count && !found; i++) {
        struct prg_header64 ph;
        if (!blob_read(&ph, header.prghead_off + (uint64_t) i * sizeof(ph), sizeof(ph)))
            return 0;
        if (ph.type == PT_DYNAMIC) {
            dyn_off = ph.offset;
            found = true;
        }
    }
    if (!found)
        return 0;

    // grab the offsets of the symbols, the strings and the hash table
    uint64_t strings = 0, syms = 0, hash = 0;
    for (;; dyn_off += sizeof(struct dyn_ent64)) {
        struct dyn_ent64 dyn;
        if (!blob_read(&dyn, dyn_off, sizeof(dyn)))
            return 0;
        if (dyn.tag == DT_NULL)
            break;
        if (dyn.tag == DT_STRTAB)
            strings = dyn.val;
        else if (dyn.tag == DT_SYMTAB)
            syms = dyn.val;
        else if (dyn.tag == DT_HASH)
            hash = dyn.val;
    }
    if (strings == 0 || syms == 0 || hash == 0)
        return 0;

    // conveniently enough, the hashtable includes the number of symbols, which doesn't seeem to be anywhere else
    // https://flapenguin.me/2017/04/24/elf-lookup-dt-hash/
    uint32_t num_syms;
    if (!blob_read(&num_syms, hash + sizeof(uint32_t), sizeof(num_syms)))
        return 0;
    size_t name_len = strlen(name) + 1;
    for (uint32_t i = 0; i < num_syms; i++) {
        struct elf_sym64 sym;
        if (!blob_read(&sym, syms + (uint64_t) i * sizeof(sym), sizeof(sym)))
            return 0;
        uint64_t at = strings + sym.name;
        if (at <= sizeof(vdso_data) && name_len <= sizeof(vdso_data) - at &&
                memcmp(vdso_data + at, name, name_len) == 0)
            return (addr_t) sym.value;
    }
    return 0; // symbol not found
}

// The signal trampolines, found once at start-up in the blob linked into the
// app. Signal delivery never parses the blob again.
static const char *const trampoline_names[] = {"__kernel_sigreturn", "__kernel_rt_sigreturn"};
static addr_t trampolines[sizeof(trampoline_names) / sizeof(trampoline_names[0])];

__attribute__((constructor)) static void find_trampolines(void) {
    for (size_t i = 0; i < sizeof(trampolines) / sizeof(trampolines[0]); i++) {
        addr_t value = blob_symbol(trampoline_names[i]);
        // A trampoline is code inside the mapped pages.
        trampolines[i] = value < sizeof(vdso_data) ? value : 0;
    }
}

int vdso_symbol(const char *name) {
    for (size_t i = 0; i < sizeof(trampolines) / sizeof(trampolines[0]); i++)
        if (strcmp(name, trampoline_names[i]) == 0)
            return (int) trampolines[i];
    return 0;
}
