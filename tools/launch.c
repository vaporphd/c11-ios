/*
 * c11-ios — tools/launch.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Launch or terminate an application through com.apple.coredevice.appservice.
 * No WDA involved.
 *
 *   c11-ios-launch <udid> <bundle-id>          # launch (replacing a running copy)
 *   c11-ios-launch --terminate <udid> <bundle-id>
 */

#include <signal.h>
#include <stdio.h>
#include <string.h>

#include "process.h"

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    int arg = 1;
    int terminate = 0;
    if (argc > 1 && strcmp(argv[1], "--terminate") == 0) {
        terminate = 1;
        arg = 2;
    }
    if (argc < arg + 2) {
        fprintf(stderr, "usage: %s [--terminate] <udid> <bundle-id>\n", argv[0]);
        return 2;
    }
    const char *udid = argv[arg];
    const char *bundle_id = argv[arg + 1];

    char err[512] = {0};
    process_session *session = process_session_open(udid, err, sizeof(err));
    if (session == NULL) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    int rc = 1;
    if (terminate) {
        if (process_session_terminate(session, bundle_id, err, sizeof(err)) != 0) {
            fprintf(stderr, "%s\n", err);
        } else {
            printf("terminated %s\n", bundle_id);
            rc = 0;
        }
    } else if (process_session_launch(session, bundle_id, 1, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
    } else {
        printf("launched %s\n", bundle_id);
        rc = 0;
    }
    process_session_close(session);
    return rc;
}
