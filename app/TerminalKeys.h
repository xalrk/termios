//
//  TerminalKeys.h
//
//  Byte sequences for keys, following xterm's defaults, xterm's
//  modifyOtherKeys and the kitty keyboard protocol when a program asks for
//  them. Plain C so it can be tested off device (tests/terminal).
//

#ifndef TERMINAL_KEYS_H
#define TERMINAL_KEYS_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef enum {
    TerminalKeyNone = 0,
    TerminalKeyUp,
    TerminalKeyDown,
    TerminalKeyRight,
    TerminalKeyLeft,
    TerminalKeyHome,
    TerminalKeyEnd,
    TerminalKeyPageUp,
    TerminalKeyPageDown,
    TerminalKeyInsert,
    TerminalKeyDelete,
    TerminalKeyF1, TerminalKeyF2, TerminalKeyF3, TerminalKeyF4,
    TerminalKeyF5, TerminalKeyF6, TerminalKeyF7, TerminalKeyF8,
    TerminalKeyF9, TerminalKeyF10, TerminalKeyF11, TerminalKeyF12,
    TerminalKeyTab,
    TerminalKeyEnter,
    TerminalKeyEscape,
    TerminalKeyBackspace,
} TerminalKey;

enum {
    TerminalModShift = 1 << 0,
    TerminalModAlt = 1 << 1,
    TerminalModControl = 1 << 2,
};

// Kitty keyboard protocol progressive enhancement flags.
enum {
    TerminalKittyDisambiguate = 1 << 0,
    TerminalKittyEventTypes = 1 << 1,
    TerminalKittyAlternateKeys = 1 << 2,
    TerminalKittyAllKeysAsEscapes = 1 << 3,
    TerminalKittyAssociatedText = 1 << 4,
};
// The flags this terminal implements; others are not reported as set.
#define TERMINAL_KITTY_SUPPORTED (TerminalKittyDisambiguate | TerminalKittyAlternateKeys)

// What the program asked for. Zero-initialised means legacy xterm keys.
typedef struct {
    bool applicationCursor;  // DECCKM
    unsigned kittyFlags;     // active kitty keyboard flags
    int modifyOtherKeys;     // xterm modifyOtherKeys level 0, 1 or 2
} TerminalKeyMode;

#define TERMINAL_KEY_BUFFER 32

// The byte Control plus ch produces, as xterm and the Linux console send it,
// or -1 if Control has no effect on ch.
static inline int terminal_control_byte(int ch) {
    if (ch >= 'a' && ch <= 'z')
        return ch - 'a' + 1;
    if (ch >= 'A' && ch <= 'Z')
        return ch - 'A' + 1;
    switch (ch) {
        case ' ': case '@': case '2': return 0x00;
        case '[': case '3': return 0x1b;
        case '\\': case '4': return 0x1c;
        case ']': case '5': return 0x1d;
        case '^': case '~': case '6': return 0x1e;
        case '_': case '-': case '/': case '7': return 0x1f;
        case '?': case '8': return 0x7f;
        default: return -1;
    }
}

static inline size_t terminal_utf8(uint32_t c, char *out) {
    if (c < 0x80) {
        out[0] = (char) c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (char) (0xc0 | (c >> 6));
        out[1] = (char) (0x80 | (c & 0x3f));
        return 2;
    }
    if (c < 0x10000) {
        if (c >= 0xd800 && c < 0xe000)
            return 0;
        out[0] = (char) (0xe0 | (c >> 12));
        out[1] = (char) (0x80 | ((c >> 6) & 0x3f));
        out[2] = (char) (0x80 | (c & 0x3f));
        return 3;
    }
    if (c < 0x110000) {
        out[0] = (char) (0xf0 | (c >> 18));
        out[1] = (char) (0x80 | ((c >> 12) & 0x3f));
        out[2] = (char) (0x80 | ((c >> 6) & 0x3f));
        out[3] = (char) (0x80 | (c & 0x3f));
        return 4;
    }
    return 0;
}

#define TERMINAL_KEY_PRINT(...) ((size_t) snprintf(out, outSize, __VA_ARGS__))

// Writes the sequence for a key that is not plain text with the given
// TerminalMod* flags into out (at least TERMINAL_KEY_BUFFER bytes) and returns
// its length, or 0 if the key has no sequence.
//
// Legacy (xterm defaults): unmodified cursor keys honour DECCKM; modified keys
// carry xterm's modifier parameter 1 + (Shift 1, Alt 2, Control 4).
// Shift+Enter sends a line feed (Ctrl+J), which shells treat like Enter and
// text UIs that know Ctrl+J use as newline. Alt+Enter is ESC CR.
//
// Kitty disambiguate flag: Escape becomes CSI 27 u; Enter, Tab and Backspace
// keep their legacy bytes unmodified and become CSI code;mods u with
// modifiers; F1, F2, F4 lose SS3 and F3 becomes CSI 13 ~.
//
// modifyOtherKeys: Enter, Tab, Backspace and Escape with modifiers that have
// no legacy encoding become CSI 27;mods;code ~ (level 1: Shift or Control on
// Enter, Control on Tab; level 2: any modifier). Shift+Tab stays CSI Z.
static inline size_t terminal_encode_key(TerminalKey key, unsigned mods, const TerminalKeyMode *mode,
                                         char *out, size_t outSize) {
    if (out == NULL || outSize < TERMINAL_KEY_BUFFER)
        return 0;
    out[0] = '\0';
    mods &= TerminalModShift | TerminalModAlt | TerminalModControl;
    int param = 1 + (int) mods;
    bool applicationCursor = mode != NULL && mode->applicationCursor;
    bool kitty = mode != NULL && (mode->kittyFlags & TerminalKittyDisambiguate);
    int otherKeys = kitty || mode == NULL ? 0 : mode->modifyOtherKeys;

    char final = 0;     // CSI 1;m X  (SS3 X / CSI X unmodified)
    int tilde = 0;      // CSI n;m ~
    bool ss3WhenPlain = false;
    switch (key) {
        case TerminalKeyUp: final = 'A'; ss3WhenPlain = applicationCursor; break;
        case TerminalKeyDown: final = 'B'; ss3WhenPlain = applicationCursor; break;
        case TerminalKeyRight: final = 'C'; ss3WhenPlain = applicationCursor; break;
        case TerminalKeyLeft: final = 'D'; ss3WhenPlain = applicationCursor; break;
        case TerminalKeyHome: final = 'H'; ss3WhenPlain = applicationCursor; break;
        case TerminalKeyEnd: final = 'F'; ss3WhenPlain = applicationCursor; break;
        case TerminalKeyF1: final = 'P'; ss3WhenPlain = !kitty; break;
        case TerminalKeyF2: final = 'Q'; ss3WhenPlain = !kitty; break;
        case TerminalKeyF3:
            if (kitty) {
                tilde = 13;
            } else {
                final = 'R';
                ss3WhenPlain = true;
            }
            break;
        case TerminalKeyF4: final = 'S'; ss3WhenPlain = !kitty; break;
        case TerminalKeyInsert: tilde = 2; break;
        case TerminalKeyDelete: tilde = 3; break;
        case TerminalKeyPageUp: tilde = 5; break;
        case TerminalKeyPageDown: tilde = 6; break;
        case TerminalKeyF5: tilde = 15; break;
        case TerminalKeyF6: tilde = 17; break;
        case TerminalKeyF7: tilde = 18; break;
        case TerminalKeyF8: tilde = 19; break;
        case TerminalKeyF9: tilde = 20; break;
        case TerminalKeyF10: tilde = 21; break;
        case TerminalKeyF11: tilde = 23; break;
        case TerminalKeyF12: tilde = 24; break;

        case TerminalKeyEscape:
            if (kitty)
                return mods ? TERMINAL_KEY_PRINT("\x1b[27;%du", param) : TERMINAL_KEY_PRINT("\x1b[27u");
            if (mods && otherKeys >= 2)
                return TERMINAL_KEY_PRINT("\x1b[27;%d;27~", param);
            return TERMINAL_KEY_PRINT((mods & TerminalModAlt) ? "\x1b\x1b" : "\x1b");

        case TerminalKeyEnter:
            if (kitty)
                return mods ? TERMINAL_KEY_PRINT("\x1b[13;%du", param) : TERMINAL_KEY_PRINT("\r");
            if (mods && (otherKeys >= 2 || (otherKeys == 1 && (mods & (TerminalModShift | TerminalModControl)))))
                return TERMINAL_KEY_PRINT("\x1b[27;%d;13~", param);
            if (mods & TerminalModAlt)
                return TERMINAL_KEY_PRINT("\x1b\r");
            if (mods & TerminalModShift)
                return TERMINAL_KEY_PRINT("\n");
            return TERMINAL_KEY_PRINT("\r");

        case TerminalKeyTab:
            if (kitty)
                return mods ? TERMINAL_KEY_PRINT("\x1b[9;%du", param) : TERMINAL_KEY_PRINT("\t");
            if (mods == TerminalModShift)
                return TERMINAL_KEY_PRINT("\x1b[Z");
            if (mods && (otherKeys >= 2 || (otherKeys == 1 && (mods & TerminalModControl))))
                return TERMINAL_KEY_PRINT("\x1b[27;%d;9~", param);
            if (mods & TerminalModShift)
                return TERMINAL_KEY_PRINT("\x1b[Z");
            if (mods & TerminalModAlt)
                return TERMINAL_KEY_PRINT("\x1b\t");
            return TERMINAL_KEY_PRINT("\t");

        case TerminalKeyBackspace:
            if (kitty)
                return mods ? TERMINAL_KEY_PRINT("\x1b[127;%du", param) : TERMINAL_KEY_PRINT("\x7f");
            if (mods && otherKeys >= 2)
                return TERMINAL_KEY_PRINT("\x1b[27;%d;127~", param);
            if (mods & TerminalModControl)
                return TERMINAL_KEY_PRINT((mods & TerminalModAlt) ? "\x1b\x08" : "\x08");
            return TERMINAL_KEY_PRINT((mods & TerminalModAlt) ? "\x1b\x7f" : "\x7f");

        default:
            return 0;
    }

    if (tilde != 0) {
        if (param == 1)
            return TERMINAL_KEY_PRINT("\x1b[%d~", tilde);
        return TERMINAL_KEY_PRINT("\x1b[%d;%d~", tilde, param);
    }
    if (param == 1)
        return TERMINAL_KEY_PRINT(ss3WhenPlain ? "\x1bO%c" : "\x1b[%c", final);
    return TERMINAL_KEY_PRINT("\x1b[1;%d%c", param, final);
}

// Legacy encoding of a key, as before any program negotiated a protocol.
static inline size_t terminal_key_sequence(TerminalKey key, unsigned mods, bool applicationCursor,
                                           char *out, size_t outSize) {
    TerminalKeyMode mode = {.applicationCursor = applicationCursor};
    return terminal_encode_key(key, mods, &mode, out, outSize);
}

// Writes the bytes for a text key with modifiers. base is the character the
// key types without Shift (lowercase for letters), shifted the character it
// types with Shift, or 0 if unknown. Returns 0 if the combination sends
// nothing (Control with a character that has no control code, legacy mode).
//
// Without Control or Alt the key sends its text. With them:
// - kitty disambiguate: CSI base ; mods u, and with the alternate keys flag
//   and Shift held CSI base:shifted ; mods u.
// - modifyOtherKeys level 2, or level 1 when Control has no legacy code for
//   the character: CSI 27 ; mods ; character ~.
// - legacy: the control byte, prefixed with ESC for Alt.
static inline size_t terminal_encode_text_key(uint32_t base, uint32_t shifted, unsigned mods,
                                              const TerminalKeyMode *mode, char *out, size_t outSize) {
    if (out == NULL || outSize < TERMINAL_KEY_BUFFER || base == 0 || base >= 0x110000)
        return 0;
    out[0] = '\0';
    mods &= TerminalModShift | TerminalModAlt | TerminalModControl;
    int param = 1 + (int) mods;
    uint32_t text = (mods & TerminalModShift) && shifted != 0 ? shifted : base;
    bool kitty = mode != NULL && (mode->kittyFlags & TerminalKittyDisambiguate);
    int otherKeys = kitty || mode == NULL ? 0 : mode->modifyOtherKeys;

    if (!(mods & (TerminalModControl | TerminalModAlt))) {
        size_t length = terminal_utf8(text, out);
        out[length] = '\0';
        return length;
    }
    if (kitty) {
        if ((mode->kittyFlags & TerminalKittyAlternateKeys) && (mods & TerminalModShift) &&
            shifted != 0 && shifted != base)
            return TERMINAL_KEY_PRINT("\x1b[%u:%u;%du", (unsigned) base, (unsigned) shifted, param);
        return TERMINAL_KEY_PRINT("\x1b[%u;%du", (unsigned) base, param);
    }
    int control = (mods & TerminalModControl) ? terminal_control_byte((int) text) : -1;
    if (otherKeys >= 2 || (otherKeys == 1 && (mods & TerminalModControl) && control < 0))
        return TERMINAL_KEY_PRINT("\x1b[27;%d;%u~", param, (unsigned) text);
    size_t length = 0;
    if (mods & TerminalModAlt)
        out[length++] = '\x1b';
    if (mods & TerminalModControl) {
        if (control < 0)
            return 0;
        out[length++] = (char) control;
    } else {
        size_t encoded = terminal_utf8(text, out + length);
        if (encoded == 0)
            return 0;
        length += encoded;
    }
    out[length] = '\0';
    return length;
}

#undef TERMINAL_KEY_PRINT

#endif
