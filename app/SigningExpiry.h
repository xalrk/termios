//
//  SigningExpiry.h
//
//  The expiry date of the app's provisioning profile (embedded.mobileprovision).
//  A sideloaded build stops opening when its profile expires, after 7 days on
//  a free account. The profile is a CMS envelope around an XML property list;
//  the list is taken from between "<?xml" and "</plist>", and the date from
//  the top-level ExpirationDate key. Anything unexpected gives "unknown".
//  Simulator and App Store builds have no profile: also "unknown".
//
//  Plain C, header only, so it can be tested off device (tests/background).
//

#ifndef SIGNING_EXPIRY_H
#define SIGNING_EXPIRY_H

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// A profile is a few kilobytes to a few dozen; anything larger is not read.
#define SIGNING_EXPIRY_MAX_PROFILE (256 * 1024)
// The identifier of the app's warning notification; termios notify leaves it
// alone.
#define SIGNING_EXPIRY_REQUEST "termios.signing-expiry"

static inline const char *signing_expiry_find(const char *start, const char *end, const char *needle) {
    size_t length = strlen(needle);
    if (length == 0 || start == NULL || end == NULL || end < start)
        return NULL;
    for (const char *p = start; (size_t) (end - p) >= length; p++) {
        if (*p == *needle && memcmp(p, needle, length) == 0)
            return p;
    }
    return NULL;
}

static inline bool signing_expiry_digits(const char *s, int count, int *value) {
    int result = 0;
    for (int i = 0; i < count; i++) {
        if (s[i] < '0' || s[i] > '9')
            return false;
        result = result * 10 + (s[i] - '0');
    }
    *value = result;
    return true;
}

// Seconds since 1970 of a UTC calendar date (proleptic Gregorian).
static inline int64_t signing_expiry_epoch(int year, int month, int day, int hour, int minute, int second) {
    int64_t y = year - (month <= 2);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + doe - 719468;
    return days * 86400 + hour * 3600 + minute * 60 + second;
}

// "YYYY-MM-DDTHH:MM:SSZ", the only form an XML property list writes.
static inline bool signing_expiry_parse_date(const char *s, size_t length, int64_t *out) {
    int year, month, day, hour, minute, second;
    if (length != 20 || s[4] != '-' || s[7] != '-' || s[10] != 'T' || s[13] != ':' || s[16] != ':' || s[19] != 'Z')
        return false;
    if (!signing_expiry_digits(s, 4, &year) || !signing_expiry_digits(s + 5, 2, &month) ||
            !signing_expiry_digits(s + 8, 2, &day) || !signing_expiry_digits(s + 11, 2, &hour) ||
            !signing_expiry_digits(s + 14, 2, &minute) || !signing_expiry_digits(s + 17, 2, &second))
        return false;
    static const int days_in_month[] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (year < 2000 || year > 9999 || month < 1 || month > 12 || day < 1 || day > days_in_month[month - 1] ||
            hour > 23 || minute > 59 || second > 60)
        return false;
    if (month == 2 && day == 29 && !(year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)))
        return false;
    *out = signing_expiry_epoch(year, month, day, hour, minute, second);
    return true;
}

// The expiry date in a profile's bytes, as seconds since 1970. Only the
// ExpirationDate key of the outermost dictionary counts: the depth of
// <dict> elements is followed, and XML text cannot hold a raw "<", so a
// string value cannot look like a tag.
static inline bool signing_expiry_parse(const void *bytes, size_t length, int64_t *expiry) {
    if (bytes == NULL || length == 0 || length > SIGNING_EXPIRY_MAX_PROFILE)
        return false;
    const char *data = bytes;
    const char *end = data + length;
    const char *start = signing_expiry_find(data, end, "<?xml");
    if (start == NULL)
        return false;
    const char *close = signing_expiry_find(start, end, "</plist>");
    if (close == NULL)
        return false;
    int depth = 0;
    bool found = false;
    int64_t value = 0;
    for (const char *p = start; p < close; p++) {
        if (*p != '<')
            continue;
        size_t left = (size_t) (close - p);
        if (left >= 6 && memcmp(p, "<dict>", 6) == 0) {
            depth++;
        } else if (left >= 7 && memcmp(p, "</dict>", 7) == 0) {
            depth--;
            if (depth < 0)
                return false;
        } else if (depth == 1 && left >= 25 && memcmp(p, "<key>ExpirationDate</key>", 25) == 0) {
            const char *q = p + 25;
            while (q < close && (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r'))
                q++;
            if ((size_t) (close - q) < 6 || memcmp(q, "<date>", 6) != 0)
                return false;
            q += 6;
            const char *date_end = signing_expiry_find(q, close, "</date>");
            // A second top-level ExpirationDate makes the profile suspect.
            if (date_end == NULL || found || !signing_expiry_parse_date(q, (size_t) (date_end - q), &value))
                return false;
            found = true;
            p = date_end;
        }
    }
    if (!found)
        return false;
    *expiry = value;
    return true;
}

// Reads at most SIGNING_EXPIRY_MAX_PROFILE bytes of the file at path.
static inline bool signing_expiry_read(const char *path, int64_t *expiry) {
    if (path == NULL)
        return false;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    size_t capacity = SIGNING_EXPIRY_MAX_PROFILE + 1;
    char *buffer = malloc(capacity);
    if (buffer == NULL) {
        close(fd);
        return false;
    }
    size_t total = 0;
    bool ok = true;
    while (total < capacity) {
        ssize_t n = read(fd, buffer + total, capacity - total);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            ok = false;
            break;
        }
        if (n == 0)
            break;
        total += (size_t) n;
    }
    close(fd);
    // A file that fills the buffer is larger than any profile.
    ok = ok && total <= SIGNING_EXPIRY_MAX_PROFILE && signing_expiry_parse(buffer, total, expiry);
    free(buffer);
    return ok;
}

#endif
