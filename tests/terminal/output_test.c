// Tests for app/TerminalOutputBuffer.h, including a session whose page
// stalls while it is hidden. Build and run with tests/terminal/run.sh.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "TerminalOutputBuffer.h"
#include "TerminalPageRetry.h"

static int failures = 0;

#define CHECK(condition, ...) do { \
    if (!(condition)) { \
        printf("FAIL %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
        failures++; \
    } \
} while (0)

static size_t count_occurrences(const char *data, size_t length, const char *needle) {
    size_t found = 0, n = strlen(needle);
    for (size_t i = 0; i + n <= length; i++) {
        if (memcmp(data + i, needle, n) == 0)
            found++;
    }
    return found;
}

static void test_reset_memory(void) {
    TerminalOutputBuffer b;
    terminal_output_init(&b, 4 << 20, 1000);
    CHECK(terminal_output_append(&b, "small", 5, true), "append");
    size_t capacity = b.capacity;
    terminal_output_reset(&b);
    CHECK(b.capacity == capacity && b.length == 0, "a small buffer is kept");
    char block[4096];
    memset(block, 'x', sizeof(block));
    for (int i = 0; i < 300; i++)
        CHECK(terminal_output_append(&b, block, sizeof(block), true), "append");
    terminal_output_reset(&b);
    CHECK(b.capacity == 0 && b.data == NULL && b.length == 0, "a large one is freed");
    CHECK(terminal_output_append(&b, "again", 5, true) && b.length == 5, "and works again");
    terminal_output_free(&b);
}

static void test_page_retry(void) {
    static const double visible[] = {0, 1, 2, 4, 8, 16, 16}, hidden[] = {30, 60, 120, 240, 480, 600, 600};
    for (unsigned i = 0; i < 7; i++) {
        CHECK(terminal_page_retry_delay(i, true) == visible[i], "visible page, failure %u", i);
        CHECK(terminal_page_retry_delay(i, false) == hidden[i], "hidden page, failure %u", i);
    }
    CHECK(terminal_page_retry_delay(4000000000u, true) == 16, "many failures");
}

int main(void) {
    test_page_retry();
    test_reset_memory();
    // On screen: everything is kept and the writer waits above the threshold.
    TerminalOutputBuffer b;
    terminal_output_init(&b, 1000, 200);
    CHECK(terminal_output_append(&b, "hello\n", 6, false), "append");
    CHECK(b.length == 6 && memcmp(b.data, "hello\n", 6) == 0, "kept");
    CHECK(!terminal_output_writer_must_wait(&b, true, 6), "not above threshold");
    CHECK(terminal_output_append(&b, "x", 1, false), "append");
    CHECK(terminal_output_writer_must_wait(&b, true, 6), "above threshold on screen");
    CHECK(!terminal_output_writer_must_wait(&b, false, 6), "never waits while hidden");
    char big[5000];
    memset(big, 'y', sizeof(big));
    CHECK(terminal_output_append(&b, big, sizeof(big), false) && b.length == 5007, "no limit on screen");
    terminal_output_reset(&b);
    CHECK(b.length == 0 && b.dropped == 0 && b.markerLength == 0, "reset");
    terminal_output_free(&b);

    // Hidden with a stalled page: the program writes 50 MB of numbered lines
    // and is never told to wait; nobody takes output until it is shown.
    const size_t limit = 2 * 1024 * 1024, headKeep = 256 * 1024;
    terminal_output_init(&b, limit, headKeep);
    unsigned long long written = 0;
    unsigned line = 0;
    char text[64];
    while (written < 50ull * 1024 * 1024) {
        // Lines arrive in chunks that do not end at line boundaries.
        char chunk[4096 + 64];
        size_t used = 0;
        while (used < 4096) {
            int n = snprintf(text, sizeof(text), "line %08u of output\n", line++);
            memcpy(chunk + used, text, (size_t) n);
            used += (size_t) n;
        }
        size_t first = used / 3;
        CHECK(!terminal_output_writer_must_wait(&b, false, 65536), "hidden writer must not wait");
        CHECK(terminal_output_append(&b, chunk, first, true), "append");
        CHECK(terminal_output_append(&b, chunk + first, used - first, true), "append");
        written += used;
        CHECK(b.length <= limit + b.markerLength + 1, "bounded: %zu", b.length);
        if (failures > 5)
            return 1;
    }
    CHECK(b.markerLength > 0, "marker present");
    CHECK(count_occurrences(b.data, b.length, "were skipped while this session was hidden") == 1, "one marker");
    CHECK(written == b.dropped + (b.length - b.markerLength), "accounting: %llu written, %llu dropped, %zu kept",
          written, b.dropped, b.length - b.markerLength);
    // The beginning is intact and ends at a line end.
    CHECK(memcmp(b.data, "line 00000000 of output\n", 24) == 0, "first line kept");
    CHECK(b.markerStart <= headKeep && b.data[b.markerStart - 1] == '\n', "head ends at a line end");
    // The tail starts at a line start and ends with the last line written.
    const char *tail = b.data + b.markerStart + b.markerLength;
    CHECK(memcmp(tail, "line ", 5) == 0, "tail starts at a line: %.20s", tail);
    snprintf(text, sizeof(text), "line %08u of output\n", line - 1);
    CHECK(memcmp(b.data + b.length - strlen(text), text, strlen(text)) == 0, "last line kept");
    // Every kept line is whole.
    size_t lines = 0;
    for (const char *p = tail; p < b.data + b.length; ) {
        const char *end = memchr(p, '\n', (size_t) (b.data + b.length - p));
        CHECK(end != NULL && end - p == 23 && memcmp(p, "line ", 5) == 0, "whole line");
        if (end == NULL || failures > 5)
            break;
        p = end + 1;
        lines++;
    }
    CHECK(lines > 50000, "tail lines: %zu", lines);
    char expected[120];
    snprintf(expected, sizeof(expected), "[%llu bytes of output were skipped", b.dropped);
    CHECK(count_occurrences(b.data, b.length, expected) == 1, "marker counts the dropped bytes");

    // A mode change in the dropped part cannot be replayed; the marker says
    // how to recover.
    CHECK(count_occurrences(b.data, b.length, "run reset") == 1, "marker suggests reset");

    // Shown again: the screen takes everything, then on-screen rules apply.
    terminal_output_reset(&b);
    CHECK(terminal_output_append(&b, "live\n", 5, false) && b.length == 5, "live after reset");
    terminal_output_free(&b);

    // A chunk larger than the limit while hidden.
    terminal_output_init(&b, 100, 20);
    char huge[1000];
    for (size_t i = 0; i < sizeof(huge); i++)
        huge[i] = i % 10 == 9 ? '\n' : (char) ('a' + i % 10);
    CHECK(terminal_output_append(&b, huge, sizeof(huge), true), "append huge");
    CHECK(b.length - b.markerLength <= 100, "huge chunk bounded");
    CHECK(sizeof(huge) == b.dropped + (b.length - b.markerLength), "huge accounting");
    terminal_output_free(&b);

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("output_test: all passed\n");
    return 0;
}
