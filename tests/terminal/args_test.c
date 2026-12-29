// Tests for app/TerminalArgs.h: the boot and launch commands packed for
// do_execve. Build and run with tests/terminal/run.sh.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "TerminalArgs.h"

#define GUARD 64
#define FILL 0x5a

static int failures = 0;

// Packs args into a buffer of size bytes followed by GUARD guard bytes and
// checks the result: want is the packed form, or NULL when the command must
// be refused (0 returned, buffer and guard bytes untouched).
static void expect(const char *name, const char *const *args, size_t count, size_t size,
                   const char *want, size_t wantLength) {
    unsigned char *mem = malloc(size + GUARD);
    memset(mem, FILL, size + GUARD);
    size_t used = terminal_pack_args(args, count, (char *) mem, size);
    if (want == NULL) {
        if (used != 0) {
            printf("FAIL %s: packed %zu bytes into %zu, want a refusal\n", name, used, size);
            failures++;
        }
        for (size_t i = 0; i < size + GUARD; i++) {
            if (mem[i] != FILL) {
                printf("FAIL %s: refused, but byte %zu of %zu was written\n", name, i, size);
                failures++;
                break;
            }
        }
    } else {
        if (used != wantLength || memcmp(mem, want, wantLength) != 0) {
            printf("FAIL %s: got %zu bytes, want %zu\n", name, used, wantLength);
            failures++;
        }
        for (size_t i = size; i < size + GUARD; i++) {
            if (mem[i] != FILL) {
                printf("FAIL %s: byte %zu written past the %zu-byte buffer\n", name, i, size);
                failures++;
                break;
            }
        }
    }
    free(mem);
}

// A string of n bytes of c.
static char *repeat(char c, size_t n) {
    char *s = malloc(n + 1);
    memset(s, c, n);
    s[n] = '\0';
    return s;
}

int main(void) {
    const size_t size = 4096;

    {
        const char *args[] = {"/bin/login", "-f", "root"};
        expect("login", args, 3, size, "/bin/login\0-f\0root\0", 20);
    }
    {
        // Quotes, spaces, backslashes and $ are bytes like any other: the
        // shell that runs the command sees them unchanged.
        const char *args[] = {"/bin/sh", "-c", "echo \"a b\" 'c' \\$HOME; printf '%s\\n' \"$x\""};
        char want[256];
        size_t n = 0;
        for (int i = 0; i < 3; i++) {
            memcpy(want + n, args[i], strlen(args[i]) + 1);
            n += strlen(args[i]) + 1;
        }
        want[n++] = '\0';
        expect("quoting", args, 3, size, want, n);
    }
    {
        const char *args[] = {""};
        expect("one empty argument", args, 1, size, "\0", 2);
    }
    expect("no arguments", NULL, 0, size, "", 1);
    expect("no room at all", NULL, 0, 0, NULL, 0);

    // "/bin/sh", "-c" and a script: 8 + 3 bytes, the script and its NUL,
    // and the final empty string.
    for (int delta = -1; delta <= 1; delta++) {
        size_t scriptLength = size - 8 - 3 - 1 - 1 + delta;
        char *script = repeat('x', scriptLength);
        const char *args[] = {"/bin/sh", "-c", script};
        char name[64];
        snprintf(name, sizeof(name), "%s the limit", delta < 0 ? "one byte under" : delta == 0 ? "exactly" : "one byte over");
        if (delta <= 0) {
            char *want = malloc(size);
            size_t n = 0;
            for (int i = 0; i < 3; i++) {
                memcpy(want + n, args[i], strlen(args[i]) + 1);
                n += strlen(args[i]) + 1;
            }
            want[n++] = '\0';
            expect(name, args, 3, size, want, n);
            if (delta == 0 && n != size) {
                printf("FAIL exactly the limit: the case uses %zu bytes, not %zu\n", n, size);
                failures++;
            }
            free(want);
        } else {
            expect(name, args, 3, size, NULL, 0);
        }
        free(script);
    }
    {
        char *script = repeat('y', 20000);
        const char *args[] = {"/bin/sh", "-c", script};
        expect("far over the limit", args, 3, size, NULL, 0);
        free(script);
    }
    {
        // Many short arguments that together are over the limit.
        const char *args[2000];
        for (int i = 0; i < 2000; i++)
            args[i] = "ab";
        expect("many arguments over the limit", args, 2000, size, NULL, 0);
    }
    {
        // A two-byte character (U+00E9) whose second byte would be the first
        // one past the room: the command is refused, never cut inside it.
        size_t prefix = size - 8 - 3 - 1 - 1 - 1; // room for prefix plus one byte
        char *script = malloc(prefix + 3);
        memset(script, 'z', prefix);
        memcpy(script + prefix, "\xc3\xa9", 3);
        const char *args[] = {"/bin/sh", "-c", script};
        expect("two-byte character at the cut", args, 3, size, NULL, 0);
        // One byte shorter before it, the whole character fits.
        script[prefix - 1] = '\0';
        memmove(script + prefix - 1, "\xc3\xa9", 3);
        char *want = malloc(size);
        size_t n = 0;
        for (int i = 0; i < 3; i++) {
            memcpy(want + n, args[i], strlen(args[i]) + 1);
            n += strlen(args[i]) + 1;
        }
        want[n++] = '\0';
        expect("two-byte character at the end of the room", args, 3, size, want, n);
        free(want);
        free(script);
    }
    {
        // A four-byte character (U+1F600) across the cut.
        size_t prefix = size - 8 - 3 - 1 - 1 - 2;
        char *script = malloc(prefix + 5);
        memset(script, 'w', prefix);
        memcpy(script + prefix, "\xf0\x9f\x98\x80", 5);
        const char *args[] = {"/bin/sh", "-c", script};
        expect("four-byte character at the cut", args, 3, size, NULL, 0);
        free(script);
    }

    if (failures) {
        printf("%d failures\n", failures);
        return 1;
    }
    printf("args: all passed\n");
    return 0;
}
