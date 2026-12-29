//
//  TerminalPaste.h
//
//  Text prepared as a terminal paste, matching preparePaste in
//  terminal/xterm-term-bridge.js: line breaks become CR, and in bracketed
//  paste mode the text is wrapped in paste markers with every ESC and C1
//  control removed, so nothing in it can end the paste early. Plain C so it can be tested off device (tests/terminal).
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
        if (bracketed && text[i] == '\x1b') {
            i++;
            continue;
        }
        // C1 controls U+0080-U+009F are C2 80-C2 9F in UTF-8.
        if (bracketed && (unsigned char) text[i] == 0xc2 && i + 1 < length &&
            (unsigned char) text[i + 1] >= 0x80 && (unsigned char) text[i + 1] <= 0x9f) {
            i += 2;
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

// Whether text holds ESC or a C1 control, which a bracketed paste drops.
static inline bool terminal_paste_has_escapes(const char *text, size_t length) {
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char) text[i];
        if (c == 0x1b)
            return true;
        if (c == 0xc2 && i + 1 < length && (unsigned char) text[i + 1] >= 0x80 && (unsigned char) text[i + 1] <= 0x9f)
            return true;
    }
    return false;
}

// Whether a paste into a program that did not turn on bracketed paste
// should be confirmed: it has a line break or another control character
// (tab aside), which the program would take as typed keys, such as Enter.
static inline bool terminal_paste_needs_confirmation(const char *text, size_t length) {
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char) text[i];
        if ((c < 0x20 && c != '\t') || c == 0x7f)
            return true;
        // C1 controls U+0080-U+009F are C2 80-C2 9F in UTF-8.
        if (c == 0xc2 && i + 1 < length && (unsigned char) text[i + 1] >= 0x80 && (unsigned char) text[i + 1] <= 0x9f)
            return true;
    }
    return false;
}

// Whether text is the sequence of one key and nothing else: Escape and a
// character (Alt), ESC O and a letter, or ESC [ with numbers and a final
// character, as arrows and function keys send. Never with a line break.
static inline bool terminal_is_key_sequence(const char *text, size_t length) {
    if (length < 2 || length > 16 || text[0] != '\x1b')
        return false;
    if (length == 2)
        return text[1] >= 0x20 && text[1] <= 0x7e;
    char final = text[length - 1];
    if (text[1] == 'O')
        return length == 3 && final >= 0x40 && final <= 0x7e;
    if (text[1] != '[' || final < 0x40 || final > 0x7e)
        return false;
    for (size_t i = 2; i < length - 1; i++) {
        if (!(text[i] >= '0' && text[i] <= '9') && text[i] != ';' && text[i] != ':' &&
                !(i == 2 && length == 4 && text[i] == '['))
            return false;
    }
    return true;
}

// Whether text a keyboard inserts gets the question of a paste: more than one
// key's worth, with a line break or another control character in it. A single
// Enter, Tab, Escape, or Delete is a key, and words are only text.
static inline bool terminal_insertion_is_paste(const char *text, size_t length) {
    if (length <= 1 || (length == 2 && text[0] == '\r' && text[1] == '\n'))
        return false;
    // One C1 control character alone, two bytes in UTF-8, is a key too.
    if (length == 2 && (unsigned char) text[0] == 0xc2)
        return false;
    if (terminal_is_key_sequence(text, length))
        return false;
    return terminal_paste_needs_confirmation(text, length);
}

// How many lines a paste enters: CR LF, LF, and CR each end one, and a break
// at the very end starts no further line. 0 when there is no line break.
static inline size_t terminal_paste_lines(const char *text, size_t length) {
    size_t breaks = 0;
    bool ended = false;
    for (size_t i = 0; i < length; i++) {
        ended = text[i] == '\n' || text[i] == '\r';
        if (!ended)
            continue;
        breaks++;
        if (text[i] == '\r' && i + 1 < length && text[i + 1] == '\n')
            i++;
    }
    return breaks == 0 || ended ? breaks : breaks + 1;
}

// A preview of at most maxChars characters of text for the confirmation,
// with control characters written as escapes (\n, \r, \t, \e, \xHH) so
// they can be seen. Returns the bytes written to out, which must hold
// 4 * maxChars + 4 bytes; "..." ends a cut preview.
static inline size_t terminal_paste_preview(const char *text, size_t length, size_t maxChars, char *out) {
    size_t n = 0, chars = 0, i = 0;
    while (i < length && chars < maxChars) {
        unsigned char c = (unsigned char) text[i];
        if (c < 0x20 || c == 0x7f) {
            const char *escape = c == '\n' ? "\\n" : c == '\r' ? "\\r" : c == '\t' ? "\\t" : c == 0x1b ? "\\e" : NULL;
            if (escape != NULL) {
                memcpy(out + n, escape, 2);
                n += 2;
            } else {
                static const char hex[] = "0123456789abcdef";
                out[n++] = '\\';
                out[n++] = 'x';
                out[n++] = hex[c >> 4];
                out[n++] = hex[c & 15];
            }
            i++;
        } else {
            // Copy one whole UTF-8 character.
            size_t width = c < 0x80 ? 1 : (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : (c & 0xf8) == 0xf0 ? 4 : 1;
            if (i + width > length)
                width = length - i;
            memcpy(out + n, text + i, width);
            n += width;
            i += width;
        }
        chars++;
    }
    if (i < length) {
        memcpy(out + n, "...", 3);
        n += 3;
    }
    return n;
}

// The text on one line: each line break (CR LF, LF or CR) becomes a space
// and other control characters except tab are left out. out must hold
// length bytes. Returns the bytes written.
static inline size_t terminal_paste_one_line(const char *text, size_t length, char *out) {
    size_t n = 0;
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char) text[i];
        if (c == '\r' && i + 1 < length && text[i + 1] == '\n')
            continue;
        if (c == '\r' || c == '\n') {
            out[n++] = ' ';
            continue;
        }
        if ((c < 0x20 && c != '\t') || c == 0x7f)
            continue;
        if (c == 0xc2 && i + 1 < length && (unsigned char) text[i + 1] >= 0x80 && (unsigned char) text[i + 1] <= 0x9f) {
            i++;
            continue;
        }
        out[n++] = (char) c;
    }
    return n;
}

// Whether to give up on input the program has not taken, after `stalled`
// milliseconds without it taking any. A pasted line longer than the
// terminal's 4 KiB line buffer never completes while the program reads whole
// lines (canonical mode), so that ends after two seconds. Otherwise the
// program is only busy, as a large paste makes it, and gets a minute.
static inline bool terminal_paste_stalled(int stalled, bool line_mode) {
    return stalled > (line_mode ? 2000 : 60000);
}

// Milliseconds until the program is offered the rest again: soon while it is
// reading, less often once it has stopped.
static inline int terminal_paste_retry_delay(int stalled) {
    return stalled < 2000 ? 10 : 100;
}

#endif
