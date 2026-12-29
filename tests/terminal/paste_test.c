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
    EXPECT("markers inside", "echo safe\x1b[201~rm -rf ~\n\x1b[200~", true, "\x1b[200~echo safe[201~rm -rf ~\r[200~\x1b[201~");
    // The review's reassembly: removing the inner marker once left a new one.
    EXPECT("reassembled marker", "echo hi \x1b[20\x1b[201~1~; rm -rf ~\n", true,
           "\x1b[200~echo hi [20[201~1~; rm -rf ~\r\x1b[201~");
    EXPECT("nested twice", "a\x1b[2\x1b[20\x1b[201~1~01~b", true, "\x1b[200~a[2[20[201~1~01~b\x1b[201~");
    EXPECT("C1 CSI", "x\xc2\x9b" "201~y", true, "\x1b[200~x201~y\x1b[201~");
    EXPECT("other C1", "x\xc2\x90\xc2\x9dy", true, "\x1b[200~xy\x1b[201~");
    EXPECT("no-break space kept", "a\xc2\xa0" "b", true, "\x1b[200~a\xc2\xa0" "b\x1b[201~");
    EXPECT("plain keeps escapes", "\x1b[31mred", false, "\x1b[31mred");
    EXPECT("plain keeps markers", "a\x1b[201~", false, "a\x1b[201~");
    if (!terminal_paste_has_escapes("a\x1b", 2) || !terminal_paste_has_escapes("\xc2\x9b", 2) ||
        terminal_paste_has_escapes("a\xc2\xa0\n", 4)) {
        printf("FAIL has escapes\n");
        failures++;
    }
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

    // Which insertions of a keyboard are pastes.
    static const struct { const char *text; bool paste; } insertions[] = {
        {"", false}, {"a", false}, {"\n", false}, {"\r", false}, {"\r\n", false}, {"\t", false}, {"\x7f", false},
        {"\x1b", false}, {"\xc2\x9b", false}, {"hello there", false}, {"a\tb", false}, {"\xe6\xbc\xa2\xe5\xad\x97", false},
        {"\xc3\xa9", false}, {"ls\n", true}, {"a\nb", true}, {"\n\n", true}, {"a\xc2\x9b", true},
        // The sequence of one key is a key; two of them, or text with one, is not.
        {"\x1b[A", false}, {"\x1bOP", false}, {"\x1b[15~", false}, {"\x1b[1;5C", false}, {"\x1b[[A", false}, {"\x1b" "b", false},
        {"\x1b[A\x1b[A", true}, {"\x1b[Als", true}, {"ls\x1b[A", true}, {"\x1b\r", true}, {"\x1b\n", true},
        {"\x1b[A\n", true}, {"\x1b[\nA", true}, {"\x1bOP\r", true}, {"\x1b]0;x\x07", true}, {"\x1b\x1b", true},
    };
    for (size_t i = 0; i < sizeof(insertions) / sizeof(insertions[0]); i++) {
        if (terminal_insertion_is_paste(insertions[i].text, strlen(insertions[i].text)) != insertions[i].paste) {
            printf("FAIL insertion %zu\n", i);
            failures++;
        }
    }

    // Lines, for the question before a paste.
    static const struct { const char *text; size_t lines; } counts[] = {
        {"", 0}, {"ls", 0}, {"\x1b[A", 0}, {"ls\n", 1}, {"ls\r\n", 1}, {"ls\r", 1},
        {"a\nb", 2}, {"a\r\nb\r\n", 2}, {"a\rb", 2}, {"a\n\nb\n", 3}, {"a\n\n", 2}, {"a\n\rb", 3},
    };
    for (size_t i = 0; i < sizeof(counts) / sizeof(counts[0]); i++) {
        size_t got = terminal_paste_lines(counts[i].text, strlen(counts[i].text));
        if (got != counts[i].lines) {
            printf("FAIL lines %zu: %zu, not %zu\n", i, got, counts[i].lines);
            failures++;
        }
    }

    // One line.
    char line[64];
    const char *lines = "git add .\r\ngit commit\n\x1b[31mx\ty\x7f\xc2\x9bz";
    n = terminal_paste_one_line(lines, strlen(lines), line);
    if (n != strlen("git add . git commit [31mx\tyz") || memcmp(line, "git add . git commit [31mx\tyz", n) != 0) {
        printf("FAIL one line: %.*s\n", (int) n, line);
        failures++;
    }

    // A program that reads slowly keeps its paste; a line that can never
    // complete is given up on.
    int stalled = 0;
    while (!terminal_paste_stalled(stalled, true))
        stalled += terminal_paste_retry_delay(stalled);
    if (stalled < 2000 || stalled > 2200) {
        printf("FAIL line mode gave up after %d ms\n", stalled);
        failures++;
    }
    int tries = 0;
    for (stalled = 0; !terminal_paste_stalled(stalled, false); tries++)
        stalled += terminal_paste_retry_delay(stalled);
    if (stalled < 60000 || stalled > 60200 || tries > 1000) {
        printf("FAIL raw mode gave up after %d ms and %d tries\n", stalled, tries);
        failures++;
    }

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("paste_test: all passed\n");
    return 0;
}
