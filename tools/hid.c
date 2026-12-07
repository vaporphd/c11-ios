/*
 * c11-ios — tools/hid.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Live HID probe:
 *   c11-ios-hid <udid> touch <contact|release|tap> <x> <y>
 *   c11-ios-hid <udid> button <name> [state]
 *   c11-ios-hid <udid> key <usage>[,<usage>...]
 *   c11-ios-hid <udid> text <ascii>
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "c11_ios.h"

static int usage(void) {
    fprintf(stderr,
            "usage: c11-ios-hid <udid> touch <contact|release|tap> <x> <y>\n"
            "       c11-ios-hid <udid> button <name> [press|down|up|canceled]\n"
            "       c11-ios-hid <udid> key <usage>[,<usage>...]\n"
            "       c11-ios-hid <udid> text <ascii>\n");
    return 2;
}

int main(int argc, char **argv) {
    if (argc < 4) {
        return usage();
    }
    const char *udid = argv[1];
    const char *cmd = argv[2];

    c11_ios *ios = c11_ios_create();
    if (ios == NULL) {
        fprintf(stderr, "cannot create the handle\n");
        return 1;
    }
    c11_ios_hid_session *session = NULL;
    if (c11_ios_hid_session_open(ios, udid, &session) != C11_IOS_OK) {
        fprintf(stderr, "hid session: %s\n", c11_ios_last_error(ios));
        c11_ios_destroy(ios);
        return 1;
    }

    if (getenv("C11_HID_DEBUG")) {
        fprintf(stderr, "session=%p ios=%p\n", (void *)session, (void *)ios);
    }
    int rc = C11_IOS_ERR_INVALID;
    if (strcmp(cmd, "touch") == 0 && argc == 6) {
        int type = C11_IOS_TOUCH_TAP;
        if (strcmp(argv[3], "contact") == 0) {
            type = C11_IOS_TOUCH_CONTACT;
        } else if (strcmp(argv[3], "release") == 0) {
            type = C11_IOS_TOUCH_RELEASE;
        } else if (strcmp(argv[3], "tap") != 0) {
            return usage();
        }
        int repeat = getenv("C11_HID_REPEAT") ? atoi(getenv("C11_HID_REPEAT")) : 1;
        for (int i = 0; i < repeat; i++) {
            rc = c11_ios_hid_touch(ios, session, type, (uint16_t)atoi(argv[4]),
                                   (uint16_t)atoi(argv[5]));
            if (rc != C11_IOS_OK) {
                break;
            }
            if (repeat > 1) {
                usleep(300 * 1000);
            }
        }
    } else if (strcmp(cmd, "button") == 0 && (argc == 4 || argc == 5)) {
        const char *state = argc == 5 ? argv[4] : "press";
        rc = c11_ios_hid_button(ios, session, argv[3], state);
    } else if (strcmp(cmd, "key") == 0 && argc == 4) {
        uint16_t usages[32];
        size_t count = 0;
        char *copy = strdup(argv[3]);
        for (char *tok = strtok(copy, ","); tok != NULL && count < 32; tok = strtok(NULL, ",")) {
            usages[count++] = (uint16_t)strtoul(tok, NULL, 0);
        }
        free(copy);
        rc = c11_ios_hid_key(ios, session, usages, count);
    } else if (strcmp(cmd, "text") == 0 && argc == 4) {
        rc = c11_ios_hid_text(ios, session, argv[3]);
    } else {
        c11_ios_hid_session_close(session);
        c11_ios_destroy(ios);
        return usage();
    }

    if (rc != C11_IOS_OK) {
        fprintf(stderr, "%s: rc=%d %s\n", cmd, (int)rc, c11_ios_last_error(ios));
    } else {
        printf("%s ok\n", cmd);
    }
    c11_ios_hid_session_close(session);
    c11_ios_destroy(ios);
    return rc == C11_IOS_OK ? 0 : 1;
}
