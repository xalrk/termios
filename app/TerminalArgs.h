//
//  TerminalArgs.h
//
//  The boot and launch commands packed into one buffer for do_execve: each
//  argument with its NUL, then an empty string. A command that does not fit
//  is refused whole, never cut short. Plain C so it can be tested off device
//  (tests/terminal/args_test.c).
//

#ifndef TERMINAL_ARGS_H
#define TERMINAL_ARGS_H

#include <stddef.h>
#include <string.h>

// Packs count strings into buf, which holds size bytes. Returns the number
// of bytes used, final empty string included, or 0 when they need more than
// size bytes; then buf is left as it was. Nothing is ever written at or past
// buf + size.
static inline size_t terminal_pack_args(const char *const *args, size_t count, char *buf, size_t size) {
    size_t need = 1; // the final empty string
    if (size < need)
        return 0;
    for (size_t i = 0; i < count; i++) {
        size_t length = strlen(args[i]);
        if (length >= size - need) // length + 1 > size - need, without overflow
            return 0;
        need += length + 1;
    }
    char *p = buf;
    for (size_t i = 0; i < count; i++) {
        size_t length = strlen(args[i]);
        memcpy(p, args[i], length + 1);
        p += length + 1;
    }
    *p = '\0';
    return need;
}

#endif
