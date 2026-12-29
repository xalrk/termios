//
//  TerminalOutputBuffer.h
//
//  Output from the guest waiting to be shown. While the session is on
//  screen the buffer is small and the program waits for the terminal to
//  catch up. While it is hidden, the web view may be throttled or frozen by
//  the system, so the program must not wait for it: the buffer grows up to a
//  limit and then drops output from the middle, keeping the beginning and
//  the most recent part with a marker line between them. Plain C so it can
//  be tested off device (tests/terminal).
//

#ifndef TERMINAL_OUTPUT_BUFFER_H
#define TERMINAL_OUTPUT_BUFFER_H

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
    size_t limit;           // most bytes kept while output cannot be shown
    size_t headKeep;        // bytes kept from the start once dropping begins
    size_t markerStart;     // where the marker line is in data
    size_t markerLength;    // 0 while nothing has been dropped
    unsigned long long dropped;
} TerminalOutputBuffer;

#define TERMINAL_OUTPUT_REALIGN_WINDOW 4096

static inline void terminal_output_init(TerminalOutputBuffer *b, size_t limit, size_t headKeep) {
    memset(b, 0, sizeof(*b));
    b->limit = limit;
    b->headKeep = headKeep < limit / 2 ? headKeep : limit / 2;
}

static inline void terminal_output_free(TerminalOutputBuffer *b) {
    free(b->data);
    b->data = NULL;
    b->length = b->capacity = 0;
}

// Memory an empty buffer keeps for the next output.
#define TERMINAL_OUTPUT_KEPT_CAPACITY (256 * 1024)

// Empties the buffer after its contents were taken, and gives back the memory
// of a flood while hidden.
static inline void terminal_output_reset(TerminalOutputBuffer *b) {
    if (b->capacity > TERMINAL_OUTPUT_KEPT_CAPACITY)
        terminal_output_free(b);
    b->length = 0;
    b->markerStart = b->markerLength = 0;
    b->dropped = 0;
}

static inline bool terminal_output_reserve(TerminalOutputBuffer *b, size_t needed) {
    if (needed <= b->capacity)
        return true;
    size_t capacity = b->capacity ? b->capacity : 4096;
    while (capacity < needed)
        capacity *= 2;
    char *data = realloc(b->data, capacity);
    if (data == NULL)
        return false;
    b->data = data;
    b->capacity = capacity;
    return true;
}

// Whether a writer should wait for the screen to take output: only while
// the session is on screen and more than `threshold` bytes are waiting.
static inline bool terminal_output_writer_must_wait(const TerminalOutputBuffer *b, bool onScreen, size_t threshold) {
    return onScreen && b->length > threshold;
}

static inline bool terminal_output_write_marker(TerminalOutputBuffer *b) {
    // Mode changes in the skipped part are lost too, hence the hint.
    char marker[200];
    int length = snprintf(marker, sizeof(marker),
                          "\r\n\x1b[0m\x1b[7m[%llu bytes of output were skipped while this session was hidden;"
                          " if keys or the screen act strangely, run reset]\x1b[0m\r\n",
                          b->dropped);
    if (length <= 0)
        return false;
    size_t newLength = (size_t) length;
    size_t tail = b->length - b->markerStart - b->markerLength;
    if (!terminal_output_reserve(b, b->length - b->markerLength + newLength))
        return false;
    memmove(b->data + b->markerStart + newLength, b->data + b->markerStart + b->markerLength, tail);
    memcpy(b->data + b->markerStart, marker, newLength);
    b->length = b->length - b->markerLength + newLength;
    b->markerLength = newLength;
    return true;
}

// Appends output. With dropWhenFull, output beyond the limit is dropped
// from the middle (oldest after the kept beginning first), cut at line
// starts where possible, and counted in the marker. Returns false only if
// memory runs out.
static inline bool terminal_output_append(TerminalOutputBuffer *b, const char *bytes, size_t count, bool dropWhenFull) {
    if (!dropWhenFull || b->length + count <= b->limit) {
        if (!terminal_output_reserve(b, b->length + count))
            return false;
        memcpy(b->data + b->length, bytes, count);
        b->length += count;
        return true;
    }

    if (b->markerLength == 0) {
        // The kept beginning ends after its last full line.
        size_t head = b->length < b->headKeep ? b->length : b->headKeep;
        for (size_t i = head; i > 0; i--) {
            if (b->data[i - 1] == '\n') {
                head = i;
                break;
            }
        }
        b->markerStart = head;
    }

    size_t tailStart = b->markerStart + b->markerLength;
    size_t tailLength = b->length - tailStart;
    size_t excess = b->length + count - b->limit;
    // Drop at least an eighth of the limit at a time, so a steady stream
    // moves the buffer only every so often instead of on every write.
    size_t wanted = excess > b->limit / 8 ? excess : b->limit / 8;
    size_t fromTail = wanted < tailLength ? wanted : tailLength;
    memmove(b->data + tailStart, b->data + tailStart + fromTail, tailLength - fromTail);
    b->length -= fromTail;
    tailLength -= fromTail;
    b->dropped += fromTail;
    excess = excess > fromTail ? excess - fromTail : 0;
    size_t fromNew = 0;
    if (excess > 0) {
        fromNew = excess < count ? excess : count;
        bytes += fromNew;
        count -= fromNew;
        b->dropped += fromNew;
    }

    // Resume at the start of a line rather than inside a character or an
    // escape sequence, if one starts soon.
    if (fromTail > 0 && tailLength > 0) {
        size_t window = tailLength < TERMINAL_OUTPUT_REALIGN_WINDOW ? tailLength : TERMINAL_OUTPUT_REALIGN_WINDOW;
        char *newline = memchr(b->data + tailStart, '\n', window);
        if (newline != NULL) {
            size_t skip = (size_t) (newline - (b->data + tailStart)) + 1;
            memmove(b->data + tailStart, b->data + tailStart + skip, tailLength - skip);
            b->length -= skip;
            b->dropped += skip;
        }
    } else if (fromNew > 0 && count > 0) {
        size_t window = count < TERMINAL_OUTPUT_REALIGN_WINDOW ? count : TERMINAL_OUTPUT_REALIGN_WINDOW;
        const char *newline = memchr(bytes, '\n', window);
        if (newline != NULL) {
            size_t skip = (size_t) (newline - bytes) + 1;
            bytes += skip;
            count -= skip;
            b->dropped += skip;
        }
    }

    if (!terminal_output_write_marker(b))
        return false;
    if (!terminal_output_reserve(b, b->length + count))
        return false;
    memcpy(b->data + b->length, bytes, count);
    b->length += count;
    return true;
}

#endif
