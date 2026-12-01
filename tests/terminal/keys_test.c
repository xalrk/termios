// Tests for app/TerminalKeys.h. Build and run with tests/terminal/run.sh.

#include <stdio.h>
#include <string.h>
#include "TerminalKeys.h"

static int failures = 0;

static void printable(const char *s, char *out, size_t size) {
    size_t n = 0;
    for (; *s && n + 5 < size; s++) {
        unsigned char c = (unsigned char) *s;
        if (c == 0x1b)
            n += snprintf(out + n, size - n, "\\e");
        else if (c < 0x20 || c == 0x7f)
            n += snprintf(out + n, size - n, "\\x%02x", c);
        else
            out[n++] = (char) c;
    }
    out[n] = '\0';
}

static void expect_seq(const char *name, TerminalKey key, unsigned mods, bool app, const char *want) {
    char got[32];
    size_t len = terminal_key_sequence(key, mods, app, got, sizeof(got));
    if (len != strlen(want) || strcmp(got, want) != 0) {
        char a[64], b[64];
        printable(got, a, sizeof(a));
        printable(want, b, sizeof(b));
        printf("FAIL %s: got \"%s\" want \"%s\"\n", name, a, b);
        failures++;
    }
}

static void expect_ctrl(int ch, int want) {
    int got = terminal_control_byte(ch);
    if (got != want) {
        printf("FAIL control '%c': got %d want %d\n", ch, got, want);
        failures++;
    }
}

int main(void) {
    const unsigned S = TerminalModShift, A = TerminalModAlt, C = TerminalModControl;

    // Cursor keys follow DECCKM when unmodified.
    expect_seq("up", TerminalKeyUp, 0, false, "\x1b[A");
    expect_seq("up app", TerminalKeyUp, 0, true, "\x1bOA");
    expect_seq("down", TerminalKeyDown, 0, false, "\x1b[B");
    expect_seq("right", TerminalKeyRight, 0, false, "\x1b[C");
    expect_seq("left app", TerminalKeyLeft, 0, true, "\x1bOD");
    expect_seq("home", TerminalKeyHome, 0, false, "\x1b[H");
    expect_seq("home app", TerminalKeyHome, 0, true, "\x1bOH");
    expect_seq("end", TerminalKeyEnd, 0, false, "\x1b[F");
    expect_seq("end app", TerminalKeyEnd, 0, true, "\x1bOF");

    // Modified cursor keys always use CSI 1;m, whatever DECCKM says.
    expect_seq("shift right", TerminalKeyRight, S, false, "\x1b[1;2C");
    expect_seq("alt right", TerminalKeyRight, A, true, "\x1b[1;3C");
    expect_seq("ctrl right", TerminalKeyRight, C, true, "\x1b[1;5C");
    expect_seq("ctrl shift left", TerminalKeyLeft, C | S, false, "\x1b[1;6D");
    expect_seq("ctrl alt shift up", TerminalKeyUp, C | A | S, false, "\x1b[1;8A");
    expect_seq("shift end", TerminalKeyEnd, S, false, "\x1b[1;2F");

    // Tilde keys.
    expect_seq("insert", TerminalKeyInsert, 0, false, "\x1b[2~");
    expect_seq("delete", TerminalKeyDelete, 0, false, "\x1b[3~");
    expect_seq("pgup", TerminalKeyPageUp, 0, true, "\x1b[5~");
    expect_seq("pgdn", TerminalKeyPageDown, 0, false, "\x1b[6~");
    expect_seq("shift pgup", TerminalKeyPageUp, S, false, "\x1b[5;2~");
    expect_seq("ctrl pgdn", TerminalKeyPageDown, C, false, "\x1b[6;5~");

    // Function keys.
    expect_seq("f1", TerminalKeyF1, 0, false, "\x1bOP");
    expect_seq("f4", TerminalKeyF4, 0, true, "\x1bOS");
    expect_seq("shift f1", TerminalKeyF1, S, false, "\x1b[1;2P");
    expect_seq("f5", TerminalKeyF5, 0, false, "\x1b[15~");
    expect_seq("f6", TerminalKeyF6, 0, false, "\x1b[17~");
    expect_seq("f10", TerminalKeyF10, 0, false, "\x1b[21~");
    expect_seq("f11", TerminalKeyF11, 0, false, "\x1b[23~");
    expect_seq("f12", TerminalKeyF12, 0, false, "\x1b[24~");
    expect_seq("ctrl f12", TerminalKeyF12, C, false, "\x1b[24;5~");

    // Tab and Enter.
    expect_seq("tab", TerminalKeyTab, 0, false, "\t");
    expect_seq("shift tab", TerminalKeyTab, S, false, "\x1b[Z");
    expect_seq("shift tab app", TerminalKeyTab, S, true, "\x1b[Z");
    expect_seq("alt tab", TerminalKeyTab, A, false, "\x1b\t");
    expect_seq("enter", TerminalKeyEnter, 0, false, "\r");
    expect_seq("shift enter", TerminalKeyEnter, S, false, "\n");
    expect_seq("alt enter", TerminalKeyEnter, A, false, "\x1b\r");
    expect_seq("ctrl enter", TerminalKeyEnter, C, false, "\r");

    // Unknown key, short buffer.
    expect_seq("none", TerminalKeyNone, 0, false, "");
    char tiny[4];
    if (terminal_key_sequence(TerminalKeyUp, 0, false, tiny, sizeof(tiny)) != 0) {
        printf("FAIL short buffer accepted\n");
        failures++;
    }

    // Control bytes.
    expect_ctrl('a', 0x01);
    expect_ctrl('C', 0x03);
    expect_ctrl('z', 0x1a);
    expect_ctrl(' ', 0x00);
    expect_ctrl('@', 0x00);
    expect_ctrl('2', 0x00);
    expect_ctrl('[', 0x1b);
    expect_ctrl('3', 0x1b);
    expect_ctrl('\\', 0x1c);
    expect_ctrl(']', 0x1d);
    expect_ctrl('^', 0x1e);
    expect_ctrl('6', 0x1e);
    expect_ctrl('_', 0x1f);
    expect_ctrl('-', 0x1f);
    expect_ctrl('/', 0x1f);
    expect_ctrl('?', 0x7f);
    expect_ctrl('=', -1);
    expect_ctrl('1', -1);
    expect_ctrl('.', -1);

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("keys_test: all passed\n");
    return 0;
}
