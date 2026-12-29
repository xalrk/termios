// Tests for app/BleQuestion.h. Run with tests/imports/run.sh.

#include <stdio.h>
#include <string.h>
#include "BleQuestion.h"

static int failures;

static void same(const char *what, const char *got, const char *want) {
    if (strcmp(got, want) != 0) {
        printf("FAIL %s: got \"%s\", want \"%s\"\n", what, got, want);
        failures++;
    }
}

static void name(const char *what, const char *input, const char *want) {
    char out[BLE_QUESTION_NAME_SIZE];
    bool left = ble_question_name(input, out);
    same(what, out, want);
    if (left != (want[0] != '\0')) {
        printf("FAIL %s: says %d\n", what, left);
        failures++;
    }
}

int main(void) {
    name("a plain name", "Polar H10", "Polar H10");
    name("letters of other scripts", "K\xc3\xbc" "che \xe7\x81\xaf", "K\xc3\xbc" "che \xe7\x81\xaf");
    name("control characters", "La\x1b[31mmp\x07", "La[31mmp");
    name("line breaks and rows", "Lamp\nAction: none\x1e" "Data: 00", "Lamp Action: noneData: 00");
    name("C1 controls", "a\xc2\x9b" "31mb", "a31mb");
    name("direction characters", "\xe2\x80\xae" "a\xe2\x80\x8f" "b\xe2\x81\xa6" "c\xd8\x9c" "d", "abcd");
    name("invisible characters", "a\xe2\x80\x8b" "b\xef\xbb\xbf" "c\xf3\xa0\x81\x81" "d", "abcd");
    name("spaces", "  a \xc2\xa0\xe3\x80\x80  b  ", "a b");
    name("nothing left", " \xe2\x80\xae\n", "");
    name("no name", NULL, "");
    name("invalid text", "a\xff\xc0\x80\xe2\x80", "a");
    name("40 characters", "aaaaaaaaaabbbbbbbbbbccccccccccdddddddddd", "aaaaaaaaaabbbbbbbbbbccccccccccdddddddddd");
    name("41 characters", "aaaaaaaaaabbbbbbbbbbccccccccccdddddddddde",
            "aaaaaaaaaabbbbbbbbbbccccccccccdddddddddd\xe2\x80\xa6");
    char wide[4 * 300 + 1] = "", want[BLE_QUESTION_NAME_SIZE] = "";
    for (int i = 0; i < 300; i++)
        strcat(wide, "\xf0\x9f\x92\xa1");
    for (int i = 0; i < BLE_QUESTION_NAME_CHARS; i++)
        strcat(want, "\xf0\x9f\x92\xa1");
    strcat(want, "\xe2\x80\xa6");
    name("the longest characters", wide, want);

    uint8_t data[512];
    for (int i = 0; i < 512; i++)
        data[i] = (uint8_t) (i + 0xf8);
    char bytes[BLE_QUESTION_DATA_SIZE];
    ble_question_data(data, 3, bytes);
    same("three bytes", bytes, "f8 f9 fa");
    ble_question_data(data, 16, bytes);
    same("16 bytes", bytes, "f8 f9 fa fb fc fd fe ff 00 01 02 03 04 05 06 07");
    ble_question_data(data, 512, bytes);
    same("512 bytes", bytes, "f8 f9 fa fb fc fd fe ff 00 01 02 03 04 05 06 07 and 496 more");

    char rows[BLE_QUESTION_SIZE];
    ble_question_rows(rows, "write 1 byte to characteristic 2A06", data, 1, "ID", "Lamp\x1e" "Data: 00");
    same("a write", rows, "Action: write 1 byte to characteristic 2A06\x1e" "Data: f8\x1e" "Device: ID\x1e"
            "Name the device gives itself: LampData: 00");
    ble_question_rows(rows, "read characteristic 2A19", NULL, 0, "ID", NULL);
    same("no name seen", rows, "Action: read characteristic 2A19\x1e" "Device: ID\x1e"
            "Name the device gives itself: not seen since Termios started");
    ble_question_rows(rows, "read characteristic 2A19", NULL, 0, NULL, "Lamp");
    same("by name", rows, "Action: read characteristic 2A19\x1e" "Device: the one nearby that uses this name\x1e"
            "Name the device gives itself: Lamp");
    printf("ble question: %s\n", failures ? "FAILED" : "ok");
    return failures != 0;
}
