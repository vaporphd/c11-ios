/*
 * c11-ios — tools/syslog.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Stream the device's syslog to stdout.
 *
 *   c11-ios-syslog <udid> [lines]
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "syslog.h"

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    if (argc < 2) {
        fprintf(stderr, "usage: %s <udid> [lines]\n", argv[0]);
        return 2;
    }
    long want = 0;
    if (argc > 2) {
        want = strtol(argv[2], NULL, 10);
    }
    char err[512] = {0};
    syslog_session *session = syslog_open(argv[1], err, sizeof(err));
    if (session == NULL) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    long got = 0;
    for (;;) {
        char *line = NULL;
        int rc = syslog_next(session, &line, err, sizeof(err));
        if (rc < 0) {
            fprintf(stderr, "%s\n", err);
            break;
        }
        if (rc == 0) {
            continue;
        }
        fputs(line, stdout);
        putchar('\n');
        free(line);
        got++;
        if (want > 0 && got >= want) {
            break;
        }
    }
    syslog_close(session);
    return got > 0 ? 0 : 1;
}
