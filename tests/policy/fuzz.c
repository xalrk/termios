// Deterministic fuzz test for the parts of the permission core that read
// text a program controls: the URL parser and host canonicaliser, the display
// escaper and the list keys. Built with AddressSanitizer and
// UndefinedBehaviorSanitizer by run.sh, so any out-of-bounds access fails the
// run; the checks below cover the promises the broker relies on.
//
//   fuzz [ITERATIONS] [SEED]

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app/GuestPolicyCore.h"

static uint64_t state;
static unsigned failures;

#define CHECK(cond, input) do { \
    if (!(cond)) { \
        failures++; \
        if (failures <= 20) { \
            fprintf(stderr, "%s:%d: %s for input:", __FILE__, __LINE__, #cond); \
            for (const unsigned char *b = (const unsigned char *) (input); *b != '\0'; b++) \
                fprintf(stderr, " %02x", *b); \
            fprintf(stderr, "\n"); \
        } \
    } \
} while (0)

static uint64_t next(void) {
    // xorshift64*
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    return state * 0x2545F4914F6CDD1DULL;
}

static size_t below(size_t n) {
    return n == 0 ? 0 : (size_t) (next() % n);
}

static const char *const pieces[] = {
    "http://", "https://", "HTTP://", "hTtPs://", "mailto:", "tel:", "shortcuts://", "file:///", "javascript:",
    "data:", "termios:", "//", "/", "\\", "@", ":", "::", "[", "]", "[::1]", "[::ffff:127.0.0.1]", "?", "#",
    "%", "%2e", "%40", "%2F", "%00", "%zz", ".", "..", "-", "xn--", "xn--nxasmq6b", "localhost", "LOCALHOST",
    "127.0.0.1", "0x7f.1", "0177.0.0.1", "2130706433", "4294967296", "0.0.0.0", "10.0.0.1", "192.168.1.1",
    "example.com", "EXAMPLE.COM", "a.b.c.d.e", "user:pass@", ":80", ":443", ":65535", ":65536", ":-1", ":0",
    "\xc3\xa9", "\xce\xb1", "\xe2\x80\xae", "\xe2\x80\x8b", "\xef\xbb\xbf", "\xef\xb8\x8f", "\xcc\x81",
    "\xe2\x80\x8f", "\xe3\x80\x80", "\xc2\xa0", "\xe2\xa0\x80", "\xf0\x9f\x98\x80", "\xc4\xb0", "\xe1\xba\x9e",
    "\xef\xbc\x8e", "\xe3\x80\x82", "\xef\xbd\xa1", "\xff", "\xc0\xaf", "\xe0\x80\xaf", "\xed\xa0\x80",
    "\xf4\x90\x80\x80", "\xc3", "\xe2\x80", "\t", "\n", "\r", " ", "\x7f", "\x1b[31m", "\x1e",
};

// Builds a string of up to max - 1 bytes from pieces, random bytes and long
// runs (labels near 63 and 255 bytes, many dots).
static void make_input(char *out, size_t max) {
    size_t length = 0;
    size_t parts = 1 + below(24);
    for (size_t i = 0; i < parts && length + 1 < max; i++) {
        char piece[400];
        size_t n = 0;
        switch (below(8)) {
            case 0: case 1: case 2: case 3: {
                const char *p = pieces[below(sizeof(pieces) / sizeof(pieces[0]))];
                n = strlen(p);
                memcpy(piece, p, n);
                break;
            }
            case 4: // random bytes, never NUL
                n = 1 + below(12);
                for (size_t j = 0; j < n; j++)
                    piece[j] = (char) (1 + below(255));
                break;
            case 5: { // a long label of one character, ASCII or not
                size_t count = 55 + below(270);
                const char *unit = below(2) ? "a" : "\xc3\xa9";
                size_t unit_len = strlen(unit);
                while (n + unit_len < sizeof(piece) && count-- > 0) {
                    memcpy(piece + n, unit, unit_len);
                    n += unit_len;
                }
                break;
            }
            case 6: // many short labels
                for (size_t count = below(140); count > 0 && n + 2 < sizeof(piece); count--) {
                    piece[n++] = (char) ('a' + below(26));
                    piece[n++] = '.';
                }
                break;
            default: // printable ASCII
                n = 1 + below(16);
                for (size_t j = 0; j < n; j++)
                    piece[j] = (char) (0x20 + below(0x5f));
                break;
        }
        if (length + n >= max)
            n = max - 1 - length;
        memcpy(out + length, piece, n);
        length += n;
    }
    out[length] = '\0';
}

static bool valid_utf8(const unsigned char *s) {
    while (*s != '\0') {
        unsigned c = *s;
        size_t n = c < 0x80 ? 0 : (c & 0xe0) == 0xc0 ? 1 : (c & 0xf0) == 0xe0 ? 2 : (c & 0xf8) == 0xf0 ? 3 : 9;
        if (n == 9 || (n == 1 && c < 0xc2) || c > 0xf4)
            return false;
        for (size_t i = 1; i <= n; i++) {
            if ((s[i] & 0xc0) != 0x80)
                return false;
        }
        s += n + 1;
    }
    return true;
}

static bool printable_ascii_lower(const char *s) {
    for (; *s != '\0'; s++) {
        if (*s <= 0x20 || *s >= 0x7f || (*s >= 'A' && *s <= 'Z'))
            return false;
    }
    return true;
}

static bool printable_ascii(const char *s) {
    for (; *s != '\0'; s++) {
        if (*s <= 0x20 || *s >= 0x7f)
            return false;
    }
    return true;
}

static void fuzz_url(const char *input) {
    struct guest_url *url = malloc(sizeof(*url));
    const char *error = NULL;
    if (url == NULL)
        abort();
    if (guest_url_parse(input, url, &error)) {
        CHECK(printable_ascii_lower(url->scheme), input);
        // Hosts are canonical for web URLs; other schemes are keyed by scheme.
        if (guest_scheme_is_web(url->scheme))
            CHECK(url->host[0] != '\0' && printable_ascii_lower(url->host), input);
        else
            CHECK(printable_ascii(url->host) || url->host[0] == '\0', input);
        CHECK(strchr(url->host, '@') == NULL && strchr(url->host, '\\') == NULL, input);
        CHECK(printable_ascii(url->canonical), input);
        CHECK(url->port >= -1 && url->port <= 65535, input);
        CHECK(!guest_scheme_hard_denied(url->scheme) || !guest_scheme_is_web(url->scheme), input);
        // The canonical form parses to the same scheme, host and itself.
        struct guest_url *again = malloc(sizeof(*again));
        if (again == NULL)
            abort();
        const char *again_error = NULL;
        CHECK(guest_url_parse(url->canonical, again, &again_error), input);
        if (again_error == NULL) {
            CHECK(strcmp(again->scheme, url->scheme) == 0, input);
            CHECK(strcmp(again->host, url->host) == 0, input);
            CHECK(strcmp(again->canonical, url->canonical) == 0, input);
            CHECK(again->port == url->port, input);
            CHECK(again->host_class == url->host_class, input);
        }
        free(again);
    } else {
        CHECK(error != NULL && *error != '\0', input);
    }
    free(url);
}

static void fuzz_host(const char *input) {
    // Exact-size heap buffers, so an overflow by one byte is caught.
    static const size_t sizes[] = {1, 2, 8, 64, 65, 254, GUEST_HOST_MAX};
    size_t size = sizes[below(sizeof(sizes) / sizeof(sizes[0]))];
    char *out = malloc(size);
    bool idn = false;
    if (out == NULL)
        abort();
    if (guest_host_canonical(input, out, size, &idn)) {
        CHECK(strlen(out) < size, input);
        CHECK(printable_ascii_lower(out), input);
        char *again = malloc(GUEST_HOST_MAX);
        bool again_idn = false;
        if (again == NULL)
            abort();
        CHECK(guest_host_canonical(out, again, GUEST_HOST_MAX, &again_idn) && strcmp(again, out) == 0, input);
        free(again);
        (void) guest_host_classify(out);
    }
    free(out);
}

static size_t shown_chars(const char *s) {
    size_t count = 0;
    for (; *s != '\0'; s++)
        count += ((unsigned char) *s & 0xc0) != 0x80;
    return count;
}

static void fuzz_escape(const char *input) {
    size_t limit = below(4) == 0 ? (size_t) -1 : below(200);
    char *shown = guest_display_escape(input, limit);
    CHECK(shown != NULL, input);
    if (shown == NULL)
        return;
    CHECK(valid_utf8((const unsigned char *) shown), input);
    for (const unsigned char *c = (const unsigned char *) shown; *c != '\0'; c++) {
        CHECK(*c >= 0x20 && *c != 0x7f, input);
        // No bidirectional controls, zero-width characters or BOM survive.
        if (c[0] == 0xe2 && c[1] == 0x80)
            CHECK(!(c[2] >= 0x8b && c[2] <= 0x8f) && !(c[2] >= 0xaa && c[2] <= 0xae), input);
        if (c[0] == 0xe2 && c[1] == 0x81)
            CHECK(!(c[2] >= 0xa0 && c[2] <= 0xaf), input);
        if (c[0] == 0xef && c[1] == 0xbb)
            CHECK(c[2] != 0xbf, input);
    }
    // The cut keeps whole characters and escapes and fits the limit (a
    // limit under 3 means none).
    if (limit >= 3 && limit != (size_t) -1)
        CHECK(shown_chars(shown) <= limit, input);
    free(shown);
}

static void fuzz_keys(const char *input, struct guest_policy *policy) {
    static const enum guest_capability keyed[] = {
        GUEST_CAP_OPEN_WEB, GUEST_CAP_OPEN_SCHEME, GUEST_CAP_SHORTCUT, GUEST_CAP_PREVIEW_REMOTE,
        GUEST_CAP_WEB_REMOTE, GUEST_CAP_DOWNLOAD,
    };
    enum guest_capability capability = keyed[below(sizeof(keyed) / sizeof(keyed[0]))];
    size_t size = 1 + below(300);
    char *key = malloc(size);
    if (key == NULL)
        abort();
    if (guest_policy_canonical_key(capability, input, key, size))
        CHECK(strlen(key) < size && valid_utf8((const unsigned char *) key), input);
    char canonical[GUEST_POLICY_KEY_MAX];
    if (guest_policy_set_entry(policy, capability, input, GUEST_LEVEL_ALWAYS)) {
        CHECK(guest_policy_canonical_key(capability, input, canonical, sizeof(canonical)), input);
        CHECK(guest_policy_entry_level(policy, capability, canonical) == GUEST_LEVEL_ALWAYS, input);
        // The canonical key is its own canonical form.
        char again[GUEST_POLICY_KEY_MAX];
        CHECK(guest_policy_canonical_key(capability, canonical, again, sizeof(again)) &&
                strcmp(again, canonical) == 0, input);
    }
    if (below(16) == 0)
        guest_policy_defaults(policy);
    free(key);
}

int main(int argc, char **argv) {
    unsigned long iterations = argc > 1 ? strtoul(argv[1], NULL, 10) : 200000;
    state = argc > 2 ? strtoull(argv[2], NULL, 16) : 0x7e57ab1e5eedULL;
    if (state == 0)
        state = 1; // xorshift never leaves zero
    struct guest_policy *policy = malloc(sizeof(*policy));
    if (policy == NULL)
        abort();
    guest_policy_defaults(policy);
    // Inputs sit in exact-size heap copies so reads past the end are caught.
    static char buffer[GUEST_URL_MAX + 512];
    for (unsigned long i = 0; i < iterations; i++) {
        size_t max = below(8) == 0 ? sizeof(buffer) : 1 + below(600);
        make_input(buffer, max);
        if (below(3) == 0) {
            // Mostly well-formed URLs, so the parser gets past the scheme.
            char *with_scheme = malloc(strlen(buffer) + 16);
            if (with_scheme == NULL)
                abort();
            snprintf(with_scheme, strlen(buffer) + 16, "%s%s", below(2) ? "https://" : "http://", buffer);
            snprintf(buffer, sizeof(buffer), "%s", with_scheme);
            free(with_scheme);
        }
        char *input = strdup(buffer);
        if (input == NULL)
            abort();
        fuzz_url(input);
        fuzz_host(input);
        fuzz_escape(input);
        fuzz_keys(input, policy);
        free(input);
    }
    free(policy);
    if (failures != 0) {
        fprintf(stderr, "fuzz: %u failures\n", failures);
        return 1;
    }
    printf("policy-fuzz-ok %lu inputs\n", iterations);
    return 0;
}
