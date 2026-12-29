#ifndef NATIVE_REBIND_H
#define NATIVE_REBIND_H

#include <stddef.h>
#include <stdint.h>
#include <mach-o/loader.h>

// Rewrites imported symbol pointers inside a single loaded Mach-O image.
// Only the image's own non-lazy (__got) and lazy symbol pointer sections are
// changed; other images, including the app itself, keep their bindings.
struct native_rebinding {
    const char *name;    // C symbol name, without the leading underscore
    void *replacement;
    void **original;     // optional: receives the previous pointer of the first match
    unsigned matched;    // out: number of pointer slots rewritten
    unsigned imported;   // out: undefined external symbols of this name in the image
};

// Returns 0 on success, or -1 if the image has no usable symbol tables or a
// page cannot be made writable. Counts in matched are valid in both cases.
int native_rebind_image(const struct mach_header_64 *header, intptr_t slide,
        struct native_rebinding *rebindings, size_t count);

#endif
