// Tests for app/TerminalPaste.h, with the same cases as preparePaste in
// tests/terminal/bridge.test.js. Build and run with tests/terminal/run.sh.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "TerminalPaste.h"

static int failures = 0;

static void expect(const char *name, const char *text, size_t length, bool bracketed, const char *want, size_t wantLength) {
    char *out = malloc(length + 2 * TERMINAL_PASTE_MARKER_LENGTH + 1);
    size_t n = terminal_prepare_paste(text, length, bracketed, out);
    if (n != wantLength || memcmp(out, want, n) != 0) {
        printf("FAIL %s: got %zu bytes, want %zu\n", name, n, wantLength);
        failures++;
    }
    free(out);
}

#define EXPECT(name, text, bracketed, want) expect(name, text, sizeof(text) - 1, bracketed, want, sizeof(want) - 1)

int main(void) {
    EXPECT("line breaks", "a\nb\r\nc\rd", false, "a\rb\rc\rd");
    EXPECT("empty", "", false, "");
    EXPECT("bracketed", "ls\n", true, "\x1b[200~ls\r\x1b[201~");
    EXPECT("bracketed empty", "", true, "\x1b[200~\x1b[201~");
    EXPECT("markers inside", "echo safe\x1b[201~rm -rf ~\n\x1b[200~", true, "\x1b[200~echo saferm -rf ~\r\x1b[201~");
    EXPECT("plain keeps escapes", "\x1b[31mred", false, "\x1b[31mred");
    EXPECT("plain keeps markers", "a\x1b[201~", false, "a\x1b[201~");
    EXPECT("utf8", "caf\xc3\xa9\n", true, "\x1b[200~caf\xc3\xa9\r\x1b[201~");
    EXPECT("trailing cr", "a\r", false, "a\r");
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("paste_test: all passed\n");
    return 0;
}
