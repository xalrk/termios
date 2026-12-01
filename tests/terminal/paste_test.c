// Tests for app/TerminalPaste.h, with the same cases as preparePaste in
// tests/terminal/bridge.test.js. Build and run with tests/terminal/run.sh.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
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
    // Confirmation for programs without bracketed paste.
    const struct { const char *text; bool confirm; } cases[] = {
        {"ls -la", false},
        {"a\tb", false},
        {"caf\xc3\xa9 \xf0\x9f\x99\x82", false},
        {"rm -rf ~\n", true},
        {"a\rb", true},
        {"\x1b[31m", true},
        {"x\x7f", true},
        {"x\xc2\x9b", true},       // C1 CSI
        {"\xc2\xa0nbsp", false},   // U+00A0 is not a control
        {"\x03", true},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (terminal_paste_needs_confirmation(cases[i].text, strlen(cases[i].text)) != cases[i].confirm) {
            printf("FAIL confirmation for case %zu\n", i);
            failures++;
        }
    }

    // Previews show control characters and stop at whole characters.
    char preview[4 * 40 + 4];
    const char *risky = "echo hi\nrm -rf ~\x1b[A\x01";
    size_t n = terminal_paste_preview(risky, strlen(risky), 40, preview);
    if (n != strlen("echo hi\\nrm -rf ~\\e[A\\x01") || memcmp(preview, "echo hi\\nrm -rf ~\\e[A\\x01", n) != 0) {
        printf("FAIL preview: %.*s\n", (int) n, preview);
        failures++;
    }
    n = terminal_paste_preview("\xf0\x9f\x99\x82\xf0\x9f\x99\x82\xf0\x9f\x99\x82", 12, 2, preview);
    if (n != 11 || memcmp(preview, "\xf0\x9f\x99\x82\xf0\x9f\x99\x82...", 11) != 0) {
        printf("FAIL preview cut: %.*s\n", (int) n, preview);
        failures++;
    }

    // One line.
    char line[64];
    const char *lines = "git add .\r\ngit commit\n\x1b[31mx\ty\x7f\xc2\x9bz";
    n = terminal_paste_one_line(lines, strlen(lines), line);
    if (n != strlen("git add . git commit [31mx\tyz") || memcmp(line, "git add . git commit [31mx\tyz", n) != 0) {
        printf("FAIL one line: %.*s\n", (int) n, line);
        failures++;
    }

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("paste_test: all passed\n");
    return 0;
}
