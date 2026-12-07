/*
 * c11-ios — tests/hid_test.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>

#include "../src/hid.h"

static int failures;

#define CHECK(cond)                                                                \
    do {                                                                           \
        if (!(cond)) {                                                             \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                            \
        }                                                                          \
    } while (0)

static void test_touchscreen_contact(void) {
    uint8_t report[58];
    hid_touchscreen_report(report, 1, 0x1234, 0xABCD, 0x010203040506ull);
    CHECK(report[0] == 0x09);
    CHECK(report[1] == 1);
    CHECK(report[2] == 5);
    CHECK(report[3] == 0xC2);
    CHECK(report[4] == 0x34 && report[5] == 0x12);
    CHECK(report[6] == 0xCD && report[7] == 0xAB);
    CHECK(report[40] == 0x02);
    for (int i = 0; i < 6; i++) {
        CHECK(report[44 + i] == (uint8_t)(0x06 - i));
    }
}

static void test_touchscreen_release(void) {
    uint8_t report[58];
    hid_touchscreen_report(report, 0, 100, 200, 0);
    CHECK(report[3] == 0x02);
    CHECK(report[4] == 100 && report[5] == 0);
    CHECK(report[6] == 200 && report[7] == 0);
}

static void test_keyboard(void) {
    uint16_t usages[] = {4, 5};
    uint8_t report[39];
    hid_keyboard_report(report, usages, 2, 0x010203040506ull);
    CHECK(report[0] == 0x01);
    CHECK(report[1] == 0x30); /* usages 4 and 5 in the low byte */
    for (int i = 0; i < 6; i++) {
        CHECK(report[31 + i] == (uint8_t)(0x06 - i));
    }

    memset(report, 0xff, sizeof(report));
    hid_keyboard_report(report, NULL, 0, 0);
    for (int i = 1; i < 31; i++) {
        CHECK(report[i] == 0);
    }
}

static void test_keymap(void) {
    struct {
        char c;
        uint16_t usage;
        int shift;
    } cases[] = {
        {'a', 0x04, 0}, {'z', 0x1d, 0}, {'A', 0x04, 1}, {'0', 0x27, 0},
        {' ', 0x2c, 0}, {'!', 0x1e, 1}, {'?', 0x38, 1}, {'|', 0x31, 1},
        {':', 0x33, 1}, {'\n', 0x28, 0},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uint16_t usage = 0;
        int shift = 0;
        CHECK(hid_key_usage(cases[i].c, &usage, &shift));
        CHECK(usage == cases[i].usage);
        CHECK(shift == cases[i].shift);
    }
    uint16_t usage = 0;
    int shift = 0;
    CHECK(!hid_key_usage((char)0x80, &usage, &shift));
}

int main(void) {
    test_touchscreen_contact();
    test_touchscreen_release();
    test_keyboard();
    test_keymap();
    if (failures == 0) {
        printf("hid ok\n");
        return 0;
    }
    return 1;
}
