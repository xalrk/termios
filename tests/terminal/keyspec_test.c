// Tests for app/TerminalKeySpec.h. Build and run with tests/terminal/run.sh.

#include <stdio.h>
#include <string.h>
#include "TerminalKeySpec.h"

static int failures = 0;

static void fail(const char *spec, const char *why) {
    printf("FAIL \"%s\": %s\n", spec, why);
    failures++;
}

static void expect_text(const char *s, const char *want, size_t wantLength) {
    TerminalKeySpec spec;
    if (!terminal_key_spec_parse(s, &spec) || spec.kind != TerminalKeySpecText)
        return fail(s, "not text");
    if (spec.textLength != wantLength || memcmp(spec.text, want, wantLength) != 0)
        fail(s, "wrong text");
}

static void expect_key(const char *s, TerminalKey key, unsigned mods) {
    TerminalKeySpec spec;
    if (!terminal_key_spec_parse(s, &spec) || spec.kind != TerminalKeySpecKey)
        return fail(s, "not a key");
    if (spec.key != key || spec.modifiers != mods)
        fail(s, "wrong key or modifiers");
}

static void expect_character(const char *s, uint32_t c, unsigned mods) {
    TerminalKeySpec spec;
    if (!terminal_key_spec_parse(s, &spec) || spec.kind != TerminalKeySpecCharacter)
        return fail(s, "not a character");
    if (spec.character != c || spec.modifiers != mods)
        fail(s, "wrong character or modifiers");
}

static void expect_kind(const char *s, TerminalKeySpecKind kind, unsigned mods) {
    TerminalKeySpec spec;
    bool ok = terminal_key_spec_parse(s, &spec);
    if (spec.kind != kind || (kind != TerminalKeySpecInvalid && (!ok || spec.modifiers != mods)) ||
        (kind == TerminalKeySpecInvalid && ok))
        fail(s, "wrong kind");
}

int main(void) {
    const unsigned S = TerminalModShift, A = TerminalModAlt, C = TerminalModControl;

    expect_text("text:ls -la\\n", "ls -la\n", 7);
    expect_text("text:\\e[A", "\x1b[A", 3);
    expect_text("TEXT:\\x03", "\x03", 1);
    expect_text("text:\\u00e9\\\\\\t\\r", "\xc3\xa9\\\t\r", 5);
    expect_text("text:\xe2\x9c\x93 ok", "\xe2\x9c\x93 ok", 6);
    expect_text("~", "~", 1);
    expect_text("|", "|", 1);
    expect_text("\xc3\xa9", "\xc3\xa9", 2);
    expect_text("shift+a", "A", 1);
    expect_text("+", "+", 1);

    expect_key("tab", TerminalKeyTab, 0);
    expect_key("shift+tab", TerminalKeyTab, S);
    expect_key("Shift+Enter", TerminalKeyEnter, S);
    expect_key("alt+return", TerminalKeyEnter, A);
    expect_key("ctrl+alt+shift+up", TerminalKeyUp, C | A | S);
    expect_key("control+left", TerminalKeyLeft, C);
    expect_key("option+right", TerminalKeyRight, A);
    expect_key("meta+backspace", TerminalKeyBackspace, A);
    expect_key("esc", TerminalKeyEscape, 0);
    expect_key("escape", TerminalKeyEscape, 0);
    expect_key("pgup", TerminalKeyPageUp, 0);
    expect_key("PageDown", TerminalKeyPageDown, 0);
    expect_key("home", TerminalKeyHome, 0);
    expect_key("end", TerminalKeyEnd, 0);
    expect_key("del", TerminalKeyDelete, 0);
    expect_key("insert", TerminalKeyInsert, 0);
    expect_key("f1", TerminalKeyF1, 0);
    expect_key("ctrl+f12", TerminalKeyF12, C);

    expect_character("ctrl+c", 'c', C);
    expect_character("ctrl+C", 'c', C | S);
    expect_character("alt+b", 'b', A);
    expect_character("ctrl+shift+a", 'a', C | S);
    expect_character("ctrl+/", '/', C);
    expect_character("ctrl++", '+', C);
    expect_character("alt+\xc3\xa9", 0xe9, A);

    expect_kind("modifier:ctrl", TerminalKeySpecModifier, C);
    expect_kind("modifier:Alt", TerminalKeySpecModifier, A);
    expect_kind("paste", TerminalKeySpecPaste, 0);
    expect_kind("Compose", TerminalKeySpecCompose, 0);
    expect_kind("sessions", TerminalKeySpecSessions, 0);
    expect_kind("prompt-prev", TerminalKeySpecPreviousPrompt, 0);
    expect_kind("Prompt-Next", TerminalKeySpecNextPrompt, 0);
    expect_kind("find", TerminalKeySpecFind, 0);
    expect_kind("prompt", TerminalKeySpecInvalid, 0);

    const char *invalid[] = {
        "", "text:", "text:\\q", "text:\\x4", "text:\\xZZ", "text:\\", "text:\\ud800",
        "modifier:shift", "modifier:", "modifier:hyper", "ctrl+", "hyper+a", "ctrl+nope",
        "ab", "\x80", "\xc3", "\xed\xa0\x80", "\x01", "ctrl+\x7f", NULL,
    };
    for (size_t i = 0; invalid[i] != NULL; i++)
        expect_kind(invalid[i], TerminalKeySpecInvalid, 0);
    TerminalKeySpec spec;
    if (terminal_key_spec_parse(NULL, &spec))
        fail("(null)", "accepted");
    char tooLong[600];
    strcpy(tooLong, "text:");
    memset(tooLong + 5, 'x', 300);
    tooLong[305] = '\0';
    expect_kind(tooLong, TerminalKeySpecInvalid, 0);
    tooLong[5 + 256] = '\0';
    expect_text(tooLong, tooLong + 5, 256);

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("keyspec_test: all passed\n");
    return 0;
}
