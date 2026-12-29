//
//  BleQuestion.h
//
//  What the permission question says about a termios ble command: rows of
//  "Name: value" with what the program wants to do, the bytes it would send,
//  and the device, with the name that device gave itself when it was last
//  seen. The device chooses that name, so it is cleaned and cut here and the
//  row says whose claim it is. Plain C, so it can be tested without a device
//  (tests/imports/ble_question_test.c).
//

#ifndef BLE_QUESTION_H
#define BLE_QUESTION_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define BLE_QUESTION_NAME_CHARS 40
#define BLE_QUESTION_NAME_SIZE (4 * BLE_QUESTION_NAME_CHARS + 4) // UTF-8, an ellipsis and the end
#define BLE_QUESTION_BYTES 16
#define BLE_QUESTION_DATA_SIZE (3 * BLE_QUESTION_BYTES + 32)
#define BLE_QUESTION_SIZE 1024
// The separator of rows, GUEST_POLICY_ROW (GuestPolicy.h).
#define BLE_QUESTION_ROW "\x1e"

// Characters with no width or that change how the text around them is read:
// controls, direction marks and overrides, joiners and other invisible ones.
static inline bool ble_question_hidden(uint32_t c) {
    return c < 0x20 || (c >= 0x7f && c <= 0x9f) || c == 0xad || c == 0x34f || c == 0x61c || c == 0x115f ||
            c == 0x1160 || c == 0x17b4 || c == 0x17b5 || (c >= 0x180b && c <= 0x180f) || (c >= 0x200b && c <= 0x200f) ||
            (c >= 0x2028 && c <= 0x202e) || (c >= 0x2060 && c <= 0x206f) || c == 0x3164 ||
            (c >= 0xfe00 && c <= 0xfe0f) || c == 0xfeff || c == 0xffa0 || (c >= 0xfff0 && c <= 0xfffb) ||
            (c >= 0xe0000 && c <= 0xe0fff);
}

static inline bool ble_question_space(uint32_t c) {
    return c == ' ' || (c >= 0x09 && c <= 0x0d) || c == 0x85 || c == 0xa0 || c == 0x1680 ||
            (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x2800 ||
            c == 0x3000;
}

// The length of the UTF-8 character at s, or 0 when it is not valid.
static inline size_t ble_question_decode(const unsigned char *s, uint32_t *c) {
    static const uint32_t least[] = {0, 0, 0x80, 0x800, 0x10000};
    size_t length = s[0] < 0x80 ? 1 : (s[0] & 0xe0) == 0xc0 ? 2 : (s[0] & 0xf0) == 0xe0 ? 3 : (s[0] & 0xf8) == 0xf0 ? 4 : 0;
    if (length == 0)
        return 0;
    *c = length == 1 ? s[0] : s[0] & (0x7f >> length);
    for (size_t i = 1; i < length; i++) {
        if ((s[i] & 0xc0) != 0x80) // also the end of the text
            return 0;
        *c = *c << 6 | (s[i] & 0x3f);
    }
    return *c < least[length] || *c > 0x10ffff || (*c >= 0xd800 && *c <= 0xdfff) ? 0 : length;
}

// name on one line, without hidden characters and with single spaces, cut to
// BLE_QUESTION_NAME_CHARS characters. False when nothing is left of it.
static inline bool ble_question_name(const char *name, char out[BLE_QUESTION_NAME_SIZE]) {
    const unsigned char *s = (const unsigned char *) (name != NULL ? name : "");
    size_t used = 0, count = 0;
    bool space = false;
    while (*s != '\0') {
        uint32_t c = 0;
        size_t length = ble_question_decode(s, &c);
        if (length == 0) {
            s++;
            continue;
        }
        if (ble_question_space(c)) {
            space = used > 0;
        } else if (!ble_question_hidden(c)) {
            if (count + space >= BLE_QUESTION_NAME_CHARS) {
                memcpy(out + used, "\xe2\x80\xa6", 3);
                used += 3;
                break;
            }
            if (space) {
                out[used++] = ' ';
                count++;
                space = false;
            }
            memcpy(out + used, s, length);
            used += length;
            count++;
        }
        s += length;
    }
    out[used] = '\0';
    return used > 0;
}

// The first BLE_QUESTION_BYTES of data in hexadecimal, and how many follow.
static inline void ble_question_data(const uint8_t *data, size_t length, char out[BLE_QUESTION_DATA_SIZE]) {
    size_t used = 0;
    out[0] = '\0';
    for (size_t i = 0; i < length && i < BLE_QUESTION_BYTES; i++)
        used += (size_t) snprintf(out + used, BLE_QUESTION_DATA_SIZE - used, "%s%02x", i > 0 ? " " : "", data[i]);
    if (length > BLE_QUESTION_BYTES)
        snprintf(out + used, BLE_QUESTION_DATA_SIZE - used, " and %zu more", length - BLE_QUESTION_BYTES);
}

// The rows. action: what the program wants to do. data: what a write sends,
// or NULL. identifier: the device, or NULL when it is looked for by name;
// name: the name looked for, or the one last seen for the identifier (NULL:
// none was).
static inline void ble_question_rows(char out[BLE_QUESTION_SIZE], const char *action, const uint8_t *data, size_t length,
        const char *identifier, const char *name) {
    char clean[BLE_QUESTION_NAME_SIZE], bytes[BLE_QUESTION_DATA_SIZE] = "";
    if (data != NULL)
        ble_question_data(data, length, bytes);
    bool named = ble_question_name(name, clean);
    snprintf(out, BLE_QUESTION_SIZE, "Action: %.400s%s%s" BLE_QUESTION_ROW "Device: %.80s" BLE_QUESTION_ROW
            "Name the device gives itself: %s", action, bytes[0] != '\0' ? BLE_QUESTION_ROW "Data: " : "", bytes,
            identifier != NULL ? identifier : "the one nearby that uses this name", named ? clean :
            identifier != NULL ? "not seen since Termios started" : "(only hidden characters)");
}

#endif
