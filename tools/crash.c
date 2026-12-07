/*
 * c11-ios — tools/crash.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * List or read crash reports.
 *
 *   c11-ios-crash <udid>              # list names
 *   c11-ios-crash <udid> --get NAME   # print one report
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "crash.h"

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    if (argc < 2) {
        fprintf(stderr, "usage: %s <udid> [--get NAME]\n", argv[0]);
        return 2;
    }
    char err[512] = {0};
    if (argc > 2 && strcmp(argv[2], "--get") == 0) {
        if (argc < 4) {
            fprintf(stderr, "usage: %s <udid> --get NAME\n", argv[0]);
            return 2;
        }
        char *data = NULL;
        size_t len = 0;
        if (crash_read(argv[1], argv[3], &data, &len, err, sizeof(err)) != 0) {
            fprintf(stderr, "%s\n", err);
            return 1;
        }
        fwrite(data, 1, len, stdout);
        free(data);
        return 0;
    }
    char **names = NULL;
    size_t count = 0;
    if (crash_list(argv[1], &names, &count, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    printf("%zu reports\n", count);
    for (size_t i = 0; i < count; i++) {
        printf("%s\n", names[i]);
    }
    crash_free_names(names, count);
    return 0;
}
