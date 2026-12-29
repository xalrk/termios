//
//  TerminalKeySpec.h
//
//  What a key on the configurable key bar sends, written as a short string:
//
//    text:<characters>     typed text; \e \n \r \t \\ \xHH and \uHHHH escapes
//    [mods+]<key name>     a special key, e.g. shift+tab, ctrl+up, f5, esc
//    [mods+]<character>    a character with modifiers, e.g. ctrl+c, alt+b
//    <character>           a single character, sent as text
//    modifier:ctrl|alt     a sticky modifier for the next key
//    paste, compose        the paste button, the compose box
//    sessions              the list of sessions
//    prompt-prev, prompt-next  the previous or next shell prompt (OSC 133)
//    find                  the find bar
//
//  mods are shift, alt (or option, meta) and ctrl (or control), joined by +.
//  Plain C so it can be tested off device (tests/terminal).
//

#ifndef TERMINAL_KEY_SPEC_H
#define TERMINAL_KEY_SPEC_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "TerminalKeys.h"

#define TERMINAL_KEY_SPEC_MAX_TEXT 256

typedef enum {
    TerminalKeySpecInvalid = 0,
    TerminalKeySpecText,       // text, textLength
    TerminalKeySpecKey,        // key, modifiers
    TerminalKeySpecCharacter,  // character, modifiers
    TerminalKeySpecModifier,   // modifiers (one sticky modifier)
    TerminalKeySpecPaste,
    TerminalKeySpecCompose,
    TerminalKeySpecSessions,
    TerminalKeySpecPreviousPrompt,
    TerminalKeySpecNextPrompt,
    TerminalKeySpecFind,
} TerminalKeySpecKind;

typedef struct {
    TerminalKeySpecKind kind;
    TerminalKey key;
    uint32_t character;
    unsigned modifiers;
    char text[TERMINAL_KEY_SPEC_MAX_TEXT + 1];
    size_t textLength;
} TerminalKeySpec;

static inline bool terminal_key_spec_equal(const char *a, size_t length, const char *b) {
    if (strlen(b) != length)
        return false;
    for (size_t i = 0; i < length; i++) {
        char c = a[i];
        if (c >= 'A' && c <= 'Z')
            c = (char) (c - 'A' + 'a');
        if (c != b[i])
            return false;
    }
    return true;
}

// Decodes one UTF-8 character; returns its length or 0 if malformed.
static inline size_t terminal_key_spec_utf8(const char *s, size_t length, uint32_t *out) {
    const unsigned char *u = (const unsigned char *) s;
    if (length == 0)
        return 0;
    if (u[0] < 0x80) {
        *out = u[0];
        return 1;
    }
    size_t need;
    uint32_t c;
    if ((u[0] & 0xe0) == 0xc0) {
        need = 2;
        c = u[0] & 0x1f;
    } else if ((u[0] & 0xf0) == 0xe0) {
        need = 3;
        c = u[0] & 0x0f;
    } else if ((u[0] & 0xf8) == 0xf0) {
        need = 4;
        c = u[0] & 0x07;
    } else {
        return 0;
    }
    if (length < need)
        return 0;
    for (size_t i = 1; i < need; i++) {
        if ((u[i] & 0xc0) != 0x80)
            return 0;
        c = (c << 6) | (u[i] & 0x3f);
    }
    static const uint32_t minimum[] = {0, 0, 0x80, 0x800, 0x10000};
    if (c < minimum[need] || c > 0x10ffff || (c >= 0xd800 && c < 0xe000))
        return 0;
    *out = c;
    return need;
}

static inline int terminal_key_spec_hex(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static inline bool terminal_key_spec_text(const char *s, size_t length, TerminalKeySpec *spec) {
    size_t out = 0;
    for (size_t i = 0; i < length;) {
        char buffer[4];
        size_t produced;
        if (s[i] == '\\') {
            if (i + 1 >= length)
                return false;
            char e = s[i + 1];
            uint32_t value;
            i += 2;
            if (e == 'e') {
                value = 0x1b;
            } else if (e == 'n') {
                value = '\n';
            } else if (e == 'r') {
                value = '\r';
            } else if (e == 't') {
                value = '\t';
            } else if (e == '\\') {
                value = '\\';
            } else if (e == 'x' || e == 'u') {
                size_t digits = e == 'x' ? 2 : 4;
                if (i + digits > length)
                    return false;
                value = 0;
                for (size_t d = 0; d < digits; d++) {
                    int h = terminal_key_spec_hex(s[i + d]);
                    if (h < 0)
                        return false;
                    value = value * 16 + (uint32_t) h;
                }
                i += digits;
            } else {
                return false;
            }
            produced = terminal_utf8(value, buffer);
            if (produced == 0)
                return false;
        } else {
            uint32_t c;
            produced = terminal_key_spec_utf8(s + i, length - i, &c);
            if (produced == 0)
                return false;
            memcpy(buffer, s + i, produced);
            i += produced;
        }
        if (out + produced > TERMINAL_KEY_SPEC_MAX_TEXT)
            return false;
        memcpy(spec->text + out, buffer, produced);
        out += produced;
    }
    if (out == 0)
        return false;
    spec->text[out] = '\0';
    spec->textLength = out;
    spec->kind = TerminalKeySpecText;
    return true;
}

static inline TerminalKey terminal_key_spec_key_name(const char *s, size_t length) {
    static const struct {
        const char *name;
        TerminalKey key;
    } names[] = {
        {"up", TerminalKeyUp}, {"down", TerminalKeyDown}, {"left", TerminalKeyLeft}, {"right", TerminalKeyRight},
        {"home", TerminalKeyHome}, {"end", TerminalKeyEnd}, {"pgup", TerminalKeyPageUp}, {"pageup", TerminalKeyPageUp},
        {"pgdn", TerminalKeyPageDown}, {"pagedown", TerminalKeyPageDown}, {"insert", TerminalKeyInsert},
        {"delete", TerminalKeyDelete}, {"del", TerminalKeyDelete}, {"tab", TerminalKeyTab}, {"enter", TerminalKeyEnter},
        {"return", TerminalKeyEnter}, {"esc", TerminalKeyEscape}, {"escape", TerminalKeyEscape},
        {"backspace", TerminalKeyBackspace}, {"f1", TerminalKeyF1}, {"f2", TerminalKeyF2}, {"f3", TerminalKeyF3},
        {"f4", TerminalKeyF4}, {"f5", TerminalKeyF5}, {"f6", TerminalKeyF6}, {"f7", TerminalKeyF7},
        {"f8", TerminalKeyF8}, {"f9", TerminalKeyF9}, {"f10", TerminalKeyF10}, {"f11", TerminalKeyF11},
        {"f12", TerminalKeyF12},
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (terminal_key_spec_equal(s, length, names[i].name))
            return names[i].key;
    }
    return TerminalKeyNone;
}

static inline unsigned terminal_key_spec_modifier_name(const char *s, size_t length) {
    if (terminal_key_spec_equal(s, length, "shift"))
        return TerminalModShift;
    if (terminal_key_spec_equal(s, length, "alt") || terminal_key_spec_equal(s, length, "option") ||
        terminal_key_spec_equal(s, length, "meta"))
        return TerminalModAlt;
    if (terminal_key_spec_equal(s, length, "ctrl") || terminal_key_spec_equal(s, length, "control"))
        return TerminalModControl;
    return 0;
}

// Parses a key spec. Returns false (and kind Invalid) if it is not valid.
static inline bool terminal_key_spec_parse(const char *s, TerminalKeySpec *spec) {
    memset(spec, 0, sizeof(*spec));
    if (s == NULL)
        return false;
    size_t length = strlen(s);
    if (length == 0 || length > 4 * TERMINAL_KEY_SPEC_MAX_TEXT)
        return false;

    if (length >= 5 && terminal_key_spec_equal(s, 5, "text:")) {
        if (!terminal_key_spec_text(s + 5, length - 5, spec)) {
            memset(spec, 0, sizeof(*spec));
            return false;
        }
        return true;
    }
    if (length > 9 && terminal_key_spec_equal(s, 9, "modifier:")) {
        unsigned modifier = terminal_key_spec_modifier_name(s + 9, length - 9);
        if (modifier != TerminalModControl && modifier != TerminalModAlt)
            return false;
        spec->kind = TerminalKeySpecModifier;
        spec->modifiers = modifier;
        return true;
    }
    if (terminal_key_spec_equal(s, length, "paste")) {
        spec->kind = TerminalKeySpecPaste;
        return true;
    }
    if (terminal_key_spec_equal(s, length, "compose")) {
        spec->kind = TerminalKeySpecCompose;
        return true;
    }
    if (terminal_key_spec_equal(s, length, "sessions")) {
        spec->kind = TerminalKeySpecSessions;
        return true;
    }
    if (terminal_key_spec_equal(s, length, "prompt-prev")) {
        spec->kind = TerminalKeySpecPreviousPrompt;
        return true;
    }
    if (terminal_key_spec_equal(s, length, "prompt-next")) {
        spec->kind = TerminalKeySpecNextPrompt;
        return true;
    }
    if (terminal_key_spec_equal(s, length, "find")) {
        spec->kind = TerminalKeySpecFind;
        return true;
    }

    // [mods+]name or [mods+]character. A '+' as the last character is the
    // character itself (ctrl++ is Control and plus).
    unsigned modifiers = 0;
    size_t start = 0;
    for (;;) {
        const char *plus = memchr(s + start, '+', length - start);
        if (plus == NULL || (size_t) (plus - s) == length - 1 || plus == s + start)
            break;
        unsigned modifier = terminal_key_spec_modifier_name(s + start, (size_t) (plus - s) - start);
        if (modifier == 0)
            break;
        modifiers |= modifier;
        start = (size_t) (plus - s) + 1;
    }
    const char *name = s + start;
    size_t nameLength = length - start;
    TerminalKey key = terminal_key_spec_key_name(name, nameLength);
    if (key != TerminalKeyNone) {
        spec->kind = TerminalKeySpecKey;
        spec->key = key;
        spec->modifiers = modifiers;
        return true;
    }
    uint32_t character;
    if (terminal_key_spec_utf8(name, nameLength, &character) != nameLength || character < 0x20 || character == 0x7f)
        return false;
    if (modifiers == 0 || modifiers == TerminalModShift) {
        // Plain characters are typed text.
        if (modifiers == TerminalModShift && character >= 'a' && character <= 'z')
            character = character - 'a' + 'A';
        size_t produced = terminal_utf8(character, spec->text);
        spec->text[produced] = '\0';
        spec->textLength = produced;
        spec->kind = TerminalKeySpecText;
        return true;
    }
    // Letters are named by their key: ctrl+A is ctrl+shift+a.
    if (character >= 'A' && character <= 'Z') {
        character = character - 'A' + 'a';
        modifiers |= TerminalModShift;
    }
    spec->kind = TerminalKeySpecCharacter;
    spec->character = character;
    spec->modifiers = modifiers;
    return true;
}

#endif
