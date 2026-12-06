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

int vdso_symbol(const char *name) {
    struct elf_header64 *header = (void *) vdso_data;
    struct prg_header64 *ph = (void *) ((char *) header + header->prghead_off);

    // find the PT_DYNAMIC section
    struct dyn_ent64 *dyn = NULL;
    for (int i = 0; i < header->phent_count; i++) {
        if (ph[i].type == PT_DYNAMIC) {
            dyn = (void *) ((char *) header + ph[i].offset);
            break;
        }
    }
    if (dyn == NULL)
        goto fail;

    // grab pointers to the symbols and the strings
    char *strings = NULL;
    struct elf_sym64 *syms = NULL;
    uint32_t *hash = NULL;
    for (; dyn->tag != DT_NULL; dyn++) {
        void *p = (char *) header + dyn->val;
        if (dyn->tag == DT_STRTAB)
            strings = p;
        else if (dyn->tag == DT_SYMTAB)
            syms = p;
        else if (dyn->tag == DT_HASH)
            hash = p;
    }
    if (strings == NULL || syms == NULL || hash == NULL)
        goto fail;

    // conveniently enough, the hashtable includes the number of symbols, which doesn't seeem to be anywhere else
    // https://flapenguin.me/2017/04/24/elf-lookup-dt-hash/
    int num_syms = hash[1];
    for (int i = 0; i < num_syms; i++) {
        char *sym_name = strings + syms[i].name;
        if (strcmp(name, sym_name) == 0)
            return (addr_t) syms[i].value;
    }
    return 0; // symbol not found

fail:
    return 0;
}
