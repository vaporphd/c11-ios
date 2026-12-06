/*
 * c11-ios — tools/afc.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "afc.h"

int main(int argc, char **argv) {
    if (argc >= 4 && strcmp(argv[1], "info") == 0) {
        char ierr[512] = {0};
        uint64_t size = 0;
        if (afc_size(argv[2], argv[3], &size, ierr, sizeof(ierr)) != 0) {
            fprintf(stderr, "info: %s\n", ierr);
            return 1;
        }
        printf("%s size=%llu\n", argv[3], (unsigned long long)size);
        return 0;
    }
    if (argc < 5) {
        fprintf(stderr, "usage: %s put <udid> <local> <remote>\n       %s get <udid> <remote> <local>\n       %s info <udid> <remote>\n",
                argv[0], argv[0], argv[0]);
        return 2;
    }
    char err[512] = {0};
    if (strcmp(argv[1], "put") == 0) {
        FILE *f = fopen(argv[3], "rb");
        if (f == NULL) {
            perror(argv[3]);
            return 1;
        }
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, 0, SEEK_SET);
        char *buf = malloc((size_t)size);
        if (buf == NULL || fread(buf, 1, (size_t)size, f) != (size_t)size) {
            fprintf(stderr, "read %s failed\n", argv[3]);
            return 1;
        }
        fclose(f);
        if (afc_put(argv[2], argv[4], buf, (size_t)size, err, sizeof(err)) != 0) {
            fprintf(stderr, "put: %s\n", err);
            return 1;
        }
        printf("put %ld bytes to %s\n", size, argv[4]);
        free(buf);
        return 0;
    }
    if (strcmp(argv[1], "get") == 0) {
        char *data = NULL;
        size_t len = 0;
        if (afc_get(argv[2], argv[3], &data, &len, err, sizeof(err)) != 0) {
            fprintf(stderr, "get: %s\n", err);
            return 1;
        }
        FILE *f = fopen(argv[4], "wb");
        if (f == NULL) {
            perror(argv[4]);
            return 1;
        }
        fwrite(data, 1, len, f);
        fclose(f);
        printf("got %zu bytes from %s\n", len, argv[3]);
        free(data);
        return 0;
    }
    fprintf(stderr, "unknown command %s\n", argv[1]);
    return 2;
}
