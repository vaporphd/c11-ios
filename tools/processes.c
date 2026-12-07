/*
 * c11-ios — tools/processes.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * List the device's processes through com.apple.coredevice.appservice.
 *
 *   c11-ios-processes <udid>
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>

#include "process.h"

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    if (argc < 2) {
        fprintf(stderr, "usage: %s <udid>\n", argv[0]);
        return 2;
    }
    char err[512] = {0};
    process_session *session = process_session_open(argv[1], err, sizeof(err));
    if (session == NULL) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    proc_entry *entries = NULL;
    size_t count = 0;
    if (process_session_list(session, &entries, &count, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        process_session_close(session);
        return 1;
    }
    printf("%zu processes\n", count);
    for (size_t i = 0; i < count; i++) {
        printf("%-8lld %s\n", (long long)entries[i].pid, entries[i].name ? entries[i].name : "?");
    }
    proc_entries_free(entries, count);
    process_session_close(session);
    return 0;
}
