//
//  TerminalKeys.h
//
//  Byte sequences for keys that have no single character of their own,
//  following xterm's defaults. Plain C so it can be tested off device
//  (tests/terminal).
//

#ifndef TERMINAL_KEYS_H
#define TERMINAL_KEYS_H

#include <stdbool.h>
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
} TerminalKey;

enum {
    TerminalModShift = 1 << 0,
    TerminalModAlt = 1 << 1,
    TerminalModControl = 1 << 2,
};

// Writes the sequence for key with the given TerminalMod* flags into out and
// returns its length, or 0 if the key has no sequence. Unmodified cursor keys
// honour application cursor mode (DECCKM). Modified keys carry xterm's
// modifier parameter: 1 + (Shift 1, Alt 2, Control 4).
static inline size_t terminal_key_sequence(TerminalKey key, unsigned mods, bool applicationCursor,
                                           char *out, size_t outSize) {
    if (out == NULL || outSize < 16)
        return 0;
    out[0] = '\0';
    mods &= TerminalModShift | TerminalModAlt | TerminalModControl;
    int param = 1 + (int) mods;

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
        case TerminalKeyF1: final = 'P'; ss3WhenPlain = true; break;
        case TerminalKeyF2: final = 'Q'; ss3WhenPlain = true; break;
        case TerminalKeyF3: final = 'R'; ss3WhenPlain = true; break;
        case TerminalKeyF4: final = 'S'; ss3WhenPlain = true; break;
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
        case TerminalKeyTab:
            // Shift+Tab is back-tab (CBT); other modifiers are not encoded.
            if (mods & TerminalModShift)
                return (size_t) snprintf(out, outSize, "\x1b[Z");
            if (mods & TerminalModAlt)
                return (size_t) snprintf(out, outSize, "\x1b\t");
            return (size_t) snprintf(out, outSize, "\t");
        case TerminalKeyEnter:
            // Shift+Enter sends a line feed (Ctrl+J). Shells and cooked mode
            // treat it like Enter; text UIs that know Ctrl+J insert a newline
            // instead of submitting. Alt+Enter is ESC CR, as in xterm.
            if (mods & TerminalModAlt)
                return (size_t) snprintf(out, outSize, "\x1b\r");
            if (mods & TerminalModShift)
                return (size_t) snprintf(out, outSize, "\n");
            return (size_t) snprintf(out, outSize, "\r");
        default:
            return 0;
    }

    if (tilde != 0) {
        if (param == 1)
            return (size_t) snprintf(out, outSize, "\x1b[%d~", tilde);
        return (size_t) snprintf(out, outSize, "\x1b[%d;%d~", tilde, param);
    }
    if (param == 1)
        return (size_t) snprintf(out, outSize, ss3WhenPlain ? "\x1bO%c" : "\x1b[%c", final);
    return (size_t) snprintf(out, outSize, "\x1b[1;%d%c", param, final);
}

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

#endif
