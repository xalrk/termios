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

static void report(const char *name, const char *got, size_t len, const char *want, size_t wantLen) {
    if (len != wantLen || memcmp(got, want, len) != 0) {
        char a[96], b[96];
        char g[40] = {0}, w[40] = {0};
        memcpy(g, got, len < 39 ? len : 39);
        memcpy(w, want, wantLen < 39 ? wantLen : 39);
        printable(g, a, sizeof(a));
        printable(w, b, sizeof(b));
        printf("FAIL %s: got \"%s\" (%zu) want \"%s\" (%zu)\n", name, a, len, b, wantLen);
        failures++;
    }
}

// want may contain NUL only as its whole content ("\x00"), checked by length.
#define expect_key(name, key, mods, mode, want) do { \
    char got_[TERMINAL_KEY_BUFFER]; \
    size_t len_ = terminal_encode_key(key, mods, mode, got_, sizeof(got_)); \
    report(name, got_, len_, want, sizeof(want) - 1); \
} while (0)

#define expect_text(name, base, shifted, mods, mode, want) do { \
    char got_[TERMINAL_KEY_BUFFER]; \
    size_t len_ = terminal_encode_text_key(base, shifted, mods, mode, got_, sizeof(got_)); \
    report(name, got_, len_, want, sizeof(want) - 1); \
} while (0)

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

    // ---- kitty keyboard protocol, disambiguate (flag 1) ----
    TerminalKeyMode k1 = {.kittyFlags = TerminalKittyDisambiguate};
    TerminalKeyMode k1app = {.kittyFlags = TerminalKittyDisambiguate, .applicationCursor = true};
    TerminalKeyMode k5 = {.kittyFlags = TerminalKittyDisambiguate | TerminalKittyAlternateKeys};
    expect_key("k esc", TerminalKeyEscape, 0, &k1, "\x1b[27u");
    expect_key("k shift esc", TerminalKeyEscape, S, &k1, "\x1b[27;2u");
    expect_key("k enter", TerminalKeyEnter, 0, &k1, "\r");
    expect_key("k shift enter", TerminalKeyEnter, S, &k1, "\x1b[13;2u");
    expect_key("k ctrl enter", TerminalKeyEnter, C, &k1, "\x1b[13;5u");
    expect_key("k alt enter", TerminalKeyEnter, A, &k1, "\x1b[13;3u");
    expect_key("k ctrl shift enter", TerminalKeyEnter, C | S, &k1, "\x1b[13;6u");
    expect_key("k tab", TerminalKeyTab, 0, &k1, "\t");
    expect_key("k shift tab", TerminalKeyTab, S, &k1, "\x1b[9;2u");
    expect_key("k ctrl tab", TerminalKeyTab, C, &k1, "\x1b[9;5u");
    expect_key("k backspace", TerminalKeyBackspace, 0, &k1, "\x7f");
    expect_key("k ctrl backspace", TerminalKeyBackspace, C, &k1, "\x1b[127;5u");
    expect_key("k alt backspace", TerminalKeyBackspace, A, &k1, "\x1b[127;3u");
    expect_key("k up", TerminalKeyUp, 0, &k1, "\x1b[A");
    expect_key("k up decckm", TerminalKeyUp, 0, &k1app, "\x1bOA");
    expect_key("k ctrl up", TerminalKeyUp, C, &k1, "\x1b[1;5A");
    expect_key("k home", TerminalKeyHome, 0, &k1, "\x1b[H");
    expect_key("k shift end", TerminalKeyEnd, S, &k1, "\x1b[1;2F");
    expect_key("k f1", TerminalKeyF1, 0, &k1, "\x1b[P");
    expect_key("k f2", TerminalKeyF2, 0, &k1, "\x1b[Q");
    expect_key("k f3", TerminalKeyF3, 0, &k1, "\x1b[13~");
    expect_key("k f4", TerminalKeyF4, 0, &k1, "\x1b[S");
    expect_key("k ctrl f1", TerminalKeyF1, C, &k1, "\x1b[1;5P");
    expect_key("k shift f3", TerminalKeyF3, S, &k1, "\x1b[13;2~");
    expect_key("k f5", TerminalKeyF5, 0, &k1, "\x1b[15~");
    expect_key("k alt f12", TerminalKeyF12, A, &k1, "\x1b[24;3~");
    expect_key("k insert", TerminalKeyInsert, 0, &k1, "\x1b[2~");
    expect_key("k delete", TerminalKeyDelete, 0, &k1, "\x1b[3~");
    expect_key("k ctrl delete", TerminalKeyDelete, C, &k1, "\x1b[3;5~");
    expect_key("k pgup", TerminalKeyPageUp, 0, &k1, "\x1b[5~");
    expect_key("k shift pgdn", TerminalKeyPageDown, S, &k1, "\x1b[6;2~");

    // Text keys under kitty.
    expect_text("k a", 'a', 'A', 0, &k1, "a");
    expect_text("k shift a", 'a', 'A', S, &k1, "A");
    expect_text("k ctrl a", 'a', 'A', C, &k1, "\x1b[97;5u");
    expect_text("k ctrl c", 'c', 'C', C, &k1, "\x1b[99;5u");
    expect_text("k alt a", 'a', 'A', A, &k1, "\x1b[97;3u");
    expect_text("k ctrl alt a", 'a', 'A', C | A, &k1, "\x1b[97;7u");
    expect_text("k ctrl shift a", 'a', 'A', C | S, &k1, "\x1b[97;6u");
    expect_text("k alt shift a", 'a', 'A', A | S, &k1, "\x1b[97;4u");
    expect_text("k ctrl space", ' ', 0, C, &k1, "\x1b[32;5u");
    expect_text("k ctrl 1", '1', '!', C, &k1, "\x1b[49;5u");
    expect_text("k ctrl shift a alternates", 'a', 'A', C | S, &k5, "\x1b[97:65;6u");
    expect_text("k ctrl a alternates", 'a', 'A', C, &k5, "\x1b[97;5u");
    expect_text("k ctrl shift 2 alternates", '2', '@', C | S, &k5, "\x1b[50:64;6u");
    expect_text("k shift a alternates", 'a', 'A', S, &k5, "A");
    expect_text("k ctrl cyrillic", 0x441, 0x421, C, &k1, "\x1b[1089;5u");
    expect_text("k e acute", 0xe9, 0xc9, 0, &k1, "\xc3\xa9");

    // ---- xterm modifyOtherKeys ----
    TerminalKeyMode m1 = {.modifyOtherKeys = 1};
    TerminalKeyMode m2 = {.modifyOtherKeys = 2};
    expect_key("m1 shift enter", TerminalKeyEnter, S, &m1, "\x1b[27;2;13~");
    expect_key("m1 ctrl enter", TerminalKeyEnter, C, &m1, "\x1b[27;5;13~");
    expect_key("m1 alt enter", TerminalKeyEnter, A, &m1, "\x1b\r");
    expect_key("m1 enter", TerminalKeyEnter, 0, &m1, "\r");
    expect_key("m1 ctrl tab", TerminalKeyTab, C, &m1, "\x1b[27;5;9~");
    expect_key("m1 shift tab", TerminalKeyTab, S, &m1, "\x1b[Z");
    expect_key("m1 esc", TerminalKeyEscape, 0, &m1, "\x1b");
    expect_key("m1 ctrl backspace", TerminalKeyBackspace, C, &m1, "\x08");
    expect_key("m1 ctrl up", TerminalKeyUp, C, &m1, "\x1b[1;5A");
    expect_key("m2 alt enter", TerminalKeyEnter, A, &m2, "\x1b[27;3;13~");
    expect_key("m2 shift tab", TerminalKeyTab, S, &m2, "\x1b[Z");
    expect_key("m2 alt tab", TerminalKeyTab, A, &m2, "\x1b[27;3;9~");
    expect_key("m2 ctrl backspace", TerminalKeyBackspace, C, &m2, "\x1b[27;5;127~");
    expect_key("m2 alt esc", TerminalKeyEscape, A, &m2, "\x1b[27;3;27~");
    expect_key("m2 f5", TerminalKeyF5, C, &m2, "\x1b[15;5~");
    expect_text("m1 ctrl a", 'a', 'A', C, &m1, "\x01");
    expect_text("m1 ctrl shift a", 'a', 'A', C | S, &m1, "\x01");
    expect_text("m1 alt a", 'a', 'A', A, &m1, "\x1b" "a");
    expect_text("m1 ctrl 1", '1', '!', C, &m1, "\x1b[27;5;49~");
    expect_text("m1 ctrl comma", ',', '<', C, &m1, "\x1b[27;5;44~");
    expect_text("m1 ctrl period", '.', '>', C, &m1, "\x1b[27;5;46~");
    expect_text("m1 ctrl slash", '/', '?', C, &m1, "\x1f");
    expect_text("m2 ctrl a", 'a', 'A', C, &m2, "\x1b[27;5;97~");
    expect_text("m2 ctrl shift a", 'a', 'A', C | S, &m2, "\x1b[27;6;65~");
    expect_text("m2 alt a", 'a', 'A', A, &m2, "\x1b[27;3;97~");
    expect_text("m2 shift a", 'a', 'A', S, &m2, "A");
    expect_text("m2 a", 'a', 'A', 0, &m2, "a");
    // kitty wins when both are on
    TerminalKeyMode both = {.kittyFlags = TerminalKittyDisambiguate, .modifyOtherKeys = 2};
    expect_text("both ctrl a", 'a', 'A', C, &both, "\x1b[97;5u");
    expect_key("both shift enter", TerminalKeyEnter, S, &both, "\x1b[13;2u");
    // flags the terminal does not implement change nothing on their own
    TerminalKeyMode k8 = {.kittyFlags = TerminalKittyAllKeysAsEscapes};
    expect_text("k8 only ctrl a", 'a', 'A', C, &k8, "\x01");

    // ---- legacy text keys ----
    expect_text("ctrl a", 'a', 'A', C, NULL, "\x01");
    expect_text("ctrl shift a", 'a', 'A', C | S, NULL, "\x01");
    expect_text("alt a", 'a', 'A', A, NULL, "\x1b" "a");
    expect_text("alt shift a", 'a', 'A', A | S, NULL, "\x1b" "A");
    expect_text("ctrl alt a", 'a', 'A', C | A, NULL, "\x1b\x01");
    expect_text("ctrl 1", '1', '!', C, NULL, "");
    expect_text("ctrl space", ' ', 0, C, NULL, "\x00");
    expect_text("alt euro", 0x20ac, 0, A, NULL, "\x1b\xe2\x82\xac");
    expect_text("emoji", 0x1f642, 0, 0, NULL, "\xf0\x9f\x99\x82");
    expect_text("surrogate", 0xd800, 0, 0, NULL, "");
    expect_key("legacy esc", TerminalKeyEscape, 0, NULL, "\x1b");
    expect_key("legacy alt esc", TerminalKeyEscape, A, NULL, "\x1b\x1b");
    expect_key("legacy backspace", TerminalKeyBackspace, 0, NULL, "\x7f");
    expect_key("legacy ctrl backspace", TerminalKeyBackspace, C, NULL, "\x08");
    expect_key("legacy alt backspace", TerminalKeyBackspace, A, NULL, "\x1b\x7f");
    expect_key("legacy f1 null mode", TerminalKeyF1, 0, NULL, "\x1bOP");

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("keys_test: all passed\n");
    return 0;
}
