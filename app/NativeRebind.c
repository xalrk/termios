// Table-driven rebinding of imported symbols in one loaded Mach-O image.
//
// Each symbol pointer section (S_NON_LAZY_SYMBOL_POINTERS, S_LAZY_SYMBOL_POINTERS,
// S_LAZY_DYLIB_SYMBOL_POINTERS) has a matching run of entries in the indirect
// symbol table (LC_DYSYMTAB), starting at section.reserved1. Each entry is an
// index into the symbol table (LC_SYMTAB), whose string gives the imported
// name. The tables live in __LINKEDIT, so their addresses are computed from
// that segment's mapping, not from file offsets alone.
//
// Pointers are written as plain addresses: arm64 only, not arm64e.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP)

#include <stdbool.h>
#include <string.h>
#include <mach/mach.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include "NativeRebind.h"

static vm_prot_t region_protection(uintptr_t address, bool *ok) {
    vm_address_t region = (vm_address_t) address;
    vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t info_count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    kern_return_t kr = vm_region_64(mach_task_self(), &region, &size, VM_REGION_BASIC_INFO_64,
            (vm_region_info_t) &info, &info_count, &object);
    *ok = kr == KERN_SUCCESS && region <= address;
    return *ok ? info.protection : VM_PROT_NONE;
}

static struct native_rebinding *find_rebinding(const char *symbol,
        struct native_rebinding *rebindings, size_t count) {
    // Mach-O symbol names carry a leading underscore for C names.
    if (symbol[0] != '_')
        return NULL;
    for (size_t i = 0; i < count; i++) {
        if (strcmp(symbol + 1, rebindings[i].name) == 0)
            return &rebindings[i];
    }
    return NULL;
}

struct symbol_tables {
    const struct nlist_64 *symbols;
    uint32_t nsyms;
    const char *strings;
    uint32_t strsize;
};

static struct native_rebinding *match_slot(uint32_t index, const struct symbol_tables *tables,
        struct native_rebinding *rebindings, size_t count) {
    if (index & (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS))
        return NULL;
    if (index >= tables->nsyms)
        return NULL;
    uint32_t strx = tables->symbols[index].n_un.n_strx;
    if (strx == 0 || strx >= tables->strsize)
        return NULL;
    return find_rebinding(tables->strings + strx, rebindings, count);
}

static int rebind_section(const struct section_64 *section, intptr_t slide,
        const struct symbol_tables *tables, const uint32_t *indirect, uint32_t nindirect,
        struct native_rebinding *rebindings, size_t count) {
    uint64_t slots_count = section->size / sizeof(void *);
    if (section->reserved1 > nindirect || slots_count > nindirect - section->reserved1)
        return -1;
    void **slots = (void **) (uintptr_t) (slide + (intptr_t) section->addr);
    const uint32_t *entries = indirect + section->reserved1;

    bool any = false;
    for (uint64_t i = 0; i < slots_count && !any; i++)
        any = match_slot(entries[i], tables, rebindings, count) != NULL;
    if (!any)
        return 0;

    // __DATA_CONST is made read-only after dyld applies fixups. Make a private
    // writable copy of the pages for the write, then put the protection back.
    uintptr_t page_mask = (uintptr_t) vm_page_size - 1;
    uintptr_t start = (uintptr_t) slots & ~page_mask;
    uintptr_t end = ((uintptr_t) (slots + slots_count) + page_mask) & ~page_mask;
    bool known;
    vm_prot_t old_protection = region_protection(start, &known);
    bool writable = known && (old_protection & VM_PROT_WRITE);
    if (!writable) {
        if (!known)
            old_protection = VM_PROT_READ;
        if (vm_protect(mach_task_self(), start, end - start, FALSE,
                VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS)
            return -1;
    }
    for (uint64_t i = 0; i < slots_count; i++) {
        struct native_rebinding *rebinding = match_slot(entries[i], tables, rebindings, count);
        if (rebinding == NULL)
            continue;
        if (rebinding->original != NULL && *rebinding->original == NULL &&
                slots[i] != rebinding->replacement)
            *rebinding->original = slots[i];
        slots[i] = rebinding->replacement;
        rebinding->matched++;
    }
    if (!writable)
        vm_protect(mach_task_self(), start, end - start, FALSE, old_protection);
    return 0;
}

int native_rebind_image(const struct mach_header_64 *header, intptr_t slide,
        struct native_rebinding *rebindings, size_t count) {
    if (header == NULL || header->magic != MH_MAGIC_64)
        return -1;
    const struct segment_command_64 *linkedit = NULL;
    const struct symtab_command *symtab = NULL;
    const struct dysymtab_command *dysymtab = NULL;
    const struct load_command *command = (const struct load_command *) (header + 1);
    for (uint32_t i = 0; i < header->ncmds; i++) {
        if (command->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *segment = (const struct segment_command_64 *) command;
            if (strncmp(segment->segname, SEG_LINKEDIT, sizeof(segment->segname)) == 0)
                linkedit = segment;
        } else if (command->cmd == LC_SYMTAB) {
            symtab = (const struct symtab_command *) command;
        } else if (command->cmd == LC_DYSYMTAB) {
            dysymtab = (const struct dysymtab_command *) command;
        }
        command = (const struct load_command *) ((const char *) command + command->cmdsize);
    }
    if (linkedit == NULL || symtab == NULL || dysymtab == NULL || dysymtab->nindirectsyms == 0)
        return -1;

    uintptr_t linkedit_base = (uintptr_t) slide + (uintptr_t) linkedit->vmaddr - (uintptr_t) linkedit->fileoff;
    const struct symbol_tables tables = {
        .symbols = (const struct nlist_64 *) (linkedit_base + symtab->symoff),
        .nsyms = symtab->nsyms,
        .strings = (const char *) (linkedit_base + symtab->stroff),
        .strsize = symtab->strsize,
    };
    const uint32_t *indirect = (const uint32_t *) (linkedit_base + dysymtab->indirectsymoff);

    // Count what the image imports, so a caller can tell an import that is
    // reached some other way (and was not rewritten) from one that is absent.
    for (uint32_t i = 0; i < tables.nsyms; i++) {
        const struct nlist_64 *symbol = &tables.symbols[i];
        uint32_t strx = symbol->n_un.n_strx;
        if ((symbol->n_type & N_STAB) || (symbol->n_type & N_TYPE) != N_UNDF || !(symbol->n_type & N_EXT) ||
                strx == 0 || strx >= tables.strsize)
            continue;
        struct native_rebinding *rebinding = find_rebinding(tables.strings + strx, rebindings, count);
        if (rebinding != NULL)
            rebinding->imported++;
    }

    int result = 0;
    command = (const struct load_command *) (header + 1);
    for (uint32_t i = 0; i < header->ncmds; i++) {
        if (command->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *segment = (const struct segment_command_64 *) command;
            const struct section_64 *sections = (const struct section_64 *) (segment + 1);
            for (uint32_t j = 0; j < segment->nsects; j++) {
                uint32_t type = sections[j].flags & SECTION_TYPE;
                if (type != S_NON_LAZY_SYMBOL_POINTERS && type != S_LAZY_SYMBOL_POINTERS &&
                        type != S_LAZY_DYLIB_SYMBOL_POINTERS)
                    continue;
                if (rebind_section(&sections[j], slide, &tables, indirect,
                        dysymtab->nindirectsyms, rebindings, count) < 0)
                    result = -1;
            }
        }
        command = (const struct load_command *) ((const char *) command + command->cmdsize);
    }
    return result;
}

#endif
