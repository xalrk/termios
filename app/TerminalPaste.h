//
//  TerminalPaste.h
//
//  Text prepared as a terminal paste, matching preparePaste in
//  terminal/xterm-term-bridge.js: line breaks become CR, and in bracketed
//  paste mode the text is wrapped in paste markers with any markers inside
//  it removed. Plain C so it can be tested off device (tests/terminal).
//

#ifndef TERMINAL_PASTE_H
#define TERMINAL_PASTE_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#define TERMINAL_PASTE_START "\x1b[200~"
#define TERMINAL_PASTE_END "\x1b[201~"
#define TERMINAL_PASTE_MARKER_LENGTH 6

// out must hold length + 2 * TERMINAL_PASTE_MARKER_LENGTH bytes. Returns the
// number of bytes written.
static inline size_t terminal_prepare_paste(const char *text, size_t length, bool bracketed, char *out) {
    size_t n = 0;
    if (bracketed) {
        memcpy(out, TERMINAL_PASTE_START, TERMINAL_PASTE_MARKER_LENGTH);
        n = TERMINAL_PASTE_MARKER_LENGTH;
    }
    for (size_t i = 0; i < length;) {
        if (bracketed && length - i >= TERMINAL_PASTE_MARKER_LENGTH &&
            (memcmp(text + i, TERMINAL_PASTE_START, TERMINAL_PASTE_MARKER_LENGTH) == 0 ||
             memcmp(text + i, TERMINAL_PASTE_END, TERMINAL_PASTE_MARKER_LENGTH) == 0)) {
            i += TERMINAL_PASTE_MARKER_LENGTH;
            continue;
        }
        if (text[i] == '\r' && i + 1 < length && text[i + 1] == '\n') {
            out[n++] = '\r';
            i += 2;
            continue;
        }
        out[n++] = text[i] == '\n' ? '\r' : text[i];
        i++;
    }
    if (bracketed) {
        memcpy(out + n, TERMINAL_PASTE_END, TERMINAL_PASTE_MARKER_LENGTH);
        n += TERMINAL_PASTE_MARKER_LENGTH;
    }
    return n;
}

#endif
