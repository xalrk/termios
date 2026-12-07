// Tests for app/SigningExpiry.h: the expiry date of a provisioning profile.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "SigningExpiry.h"

static int failures;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
        failures++; \
    } \
} while (0)

// A profile as signing tools write it: binary CMS bytes (with a stray '<'
// and NUL), the property list, then more binary bytes.
static size_t profile(char *out, size_t size, const char *dict) {
    static const char head[] = "\x30\x80\x06\x09<\x00\x2a\x86\x48";
    static const char tail[] = "\x00\x00\xa0\x82<dict>";
    size_t length = 0;
    memcpy(out, head, sizeof(head) - 1);
    length += sizeof(head) - 1;
    int n = snprintf(out + length, size - length,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\">\n<dict>\n%s</dict>\n</plist>", dict);
    length += (size_t) n;
    memcpy(out + length, tail, sizeof(tail) - 1);
    return length + sizeof(tail) - 1;
}

static bool parse(const char *dict, int64_t *expiry) {
    static char buffer[65536];
    size_t length = profile(buffer, sizeof(buffer), dict);
    return signing_expiry_parse(buffer, length, expiry);
}

int main(void) {
    int64_t t = 0;

    // The epoch arithmetic.
    CHECK(signing_expiry_epoch(1970, 1, 1, 0, 0, 0) == 0);
    CHECK(signing_expiry_epoch(2000, 3, 1, 0, 0, 0) == 951868800);
    CHECK(signing_expiry_epoch(2026, 12, 14, 10, 30, 5) == 1797244205);
    CHECK(signing_expiry_epoch(2028, 2, 29, 23, 59, 59) == 1835481599);

    // An ordinary profile.
    CHECK(parse("\t<key>AppIDName</key>\n\t<string>Termios</string>\n"
                "\t<key>CreationDate</key>\n\t<date>2026-12-07T10:30:05Z</date>\n"
                "\t<key>Entitlements</key>\n\t<dict>\n\t\t<key>get-task-allow</key>\n\t\t<true/>\n\t</dict>\n"
                "\t<key>ExpirationDate</key>\n\t<date>2026-12-14T10:30:05Z</date>\n"
                "\t<key>TimeToLive</key>\n\t<integer>7</integer>\n", &t));
    CHECK(t == 1797244205);

    // No space between key and date.
    t = 0;
    CHECK(parse("<key>ExpirationDate</key><date>2027-01-01T00:00:00Z</date>", &t));
    CHECK(t == signing_expiry_epoch(2027, 1, 1, 0, 0, 0));

    // Only the outermost dictionary counts.
    t = 0;
    CHECK(parse("<key>Entitlements</key><dict><key>ExpirationDate</key><date>2030-01-01T00:00:00Z</date></dict>"
                "<key>ExpirationDate</key><date>2027-06-01T12:00:00Z</date>", &t));
    CHECK(t == signing_expiry_epoch(2027, 6, 1, 12, 0, 0));
    CHECK(!parse("<key>Entitlements</key><dict><key>ExpirationDate</key><date>2030-01-01T00:00:00Z</date></dict>", &t));
    CHECK(!parse("<key>List</key><array><dict><key>ExpirationDate</key><date>2030-01-01T00:00:00Z</date></dict></array>",
                 &t));
    // An empty dictionary element changes no depth.
    CHECK(parse("<key>Empty</key><dict/><key>ExpirationDate</key><date>2027-06-01T12:00:00Z</date>", &t));
    // The key as text inside a string is not the key.
    CHECK(!parse("<key>Note</key><string>&lt;key&gt;ExpirationDate&lt;/key&gt;</string>", &t));

    // Unexpected forms are "unknown".
    CHECK(!parse("", &t));
    CHECK(!parse("<key>ExpirationDate</key><string>2027-06-01T12:00:00Z</string>", &t));
    CHECK(!parse("<key>ExpirationDate</key><date>2027-06-01 12:00:00</date>", &t));
    CHECK(!parse("<key>ExpirationDate</key><date>2027-06-01T12:00:00+01:00</date>", &t));
    CHECK(!parse("<key>ExpirationDate</key><date>2027-13-01T12:00:00Z</date>", &t));
    CHECK(!parse("<key>ExpirationDate</key><date>2027-02-29T12:00:00Z</date>", &t));
    CHECK(parse("<key>ExpirationDate</key><date>2028-02-29T12:00:00Z</date>", &t));
    CHECK(!parse("<key>ExpirationDate</key><date>2027-04-31T12:00:00Z</date>", &t));
    CHECK(!parse("<key>ExpirationDate</key><date>2027-06-01T24:00:00Z</date>", &t));
    CHECK(!parse("<key>ExpirationDate</key><date>1999-06-01T12:00:00Z</date>", &t));
    CHECK(!parse("<key>ExpirationDate</key><date>2027-06-01T12:00:00Z", &t));
    CHECK(!parse("<key>ExpirationDate</key>", &t));
    // Two top-level dates: suspect.
    CHECK(!parse("<key>ExpirationDate</key><date>2027-06-01T12:00:00Z</date>"
                 "<key>ExpirationDate</key><date>2030-06-01T12:00:00Z</date>", &t));
    // Unbalanced dictionaries.
    CHECK(!parse("</dict></dict><key>ExpirationDate</key><date>2027-06-01T12:00:00Z</date>", &t));

    // No property list, or no end to it.
    static const char no_xml[] = "<plist><dict><key>ExpirationDate</key><date>2027-06-01T12:00:00Z</date></dict></plist>";
    CHECK(!signing_expiry_parse(no_xml, sizeof(no_xml) - 1, &t));
    static const char no_end[] = "<?xml version=\"1.0\"?><plist><dict><key>ExpirationDate</key>"
            "<date>2027-06-01T12:00:00Z</date></dict>";
    CHECK(!signing_expiry_parse(no_end, sizeof(no_end) - 1, &t));
    CHECK(!signing_expiry_parse(NULL, 10, &t));
    CHECK(!signing_expiry_parse(no_end, 0, &t));
    CHECK(!signing_expiry_parse(no_end, SIGNING_EXPIRY_MAX_PROFILE + 1, &t));

    // Reading a file: a profile, a missing file and one that is too large.
    char path[] = "/tmp/signing-expiry-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    if (fd >= 0) {
        static char buffer[65536];
        size_t length = profile(buffer, sizeof(buffer), "<key>ExpirationDate</key><date>2026-12-14T10:30:05Z</date>");
        CHECK(write(fd, buffer, length) == (ssize_t) length);
        t = 0;
        CHECK(signing_expiry_read(path, &t));
        CHECK(t == 1797244205);
        char *big = calloc(1, SIGNING_EXPIRY_MAX_PROFILE + 10);
        CHECK(big != NULL);
        if (big != NULL) {
            CHECK(write(fd, big, SIGNING_EXPIRY_MAX_PROFILE + 10) == SIGNING_EXPIRY_MAX_PROFILE + 10);
            free(big);
        }
        CHECK(!signing_expiry_read(path, &t));
        close(fd);
        unlink(path);
    }
    CHECK(!signing_expiry_read("/nonexistent/embedded.mobileprovision", &t));
    CHECK(!signing_expiry_read(NULL, &t));

    if (failures) {
        fprintf(stderr, "signing expiry: %d failures\n", failures);
        return 1;
    }
    printf("signing expiry: all checks passed\n");
    return 0;
}
