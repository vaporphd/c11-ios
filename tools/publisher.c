/*
 * c11-ios — tools/publisher.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * c11-ios-publisher <signaling-url> [width height fps] [--pattern] [--aus file]
 */

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "c11_publisher.h"

static volatile sig_atomic_t stop_requested;

static void on_signal(int sig) {
    (void)sig;
    stop_requested = 1;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: c11-ios-publisher <signaling-url> [width height fps] [--pattern]\n");
        return 2;
    }
    const char *url = argv[1];
    int width = 1170, height = 2532, fps = 60;
    int pattern = 0;
    const char *aus_path = NULL;
    int loop = 0;
    if (argc >= 5) {
        width = atoi(argv[2]);
        height = atoi(argv[3]);
        fps = atoi(argv[4]);
    }
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--pattern") == 0) {
            pattern = 1;
        } else if (strcmp(argv[i], "--aus") == 0 && i + 1 < argc) {
            aus_path = argv[++i];
        } else if (strcmp(argv[i], "--loop") == 0) {
            loop = 1;
        }
    }

    char err[512] = {0};
    c11_publisher *publisher = c11_publisher_create(url, width, height, fps, NULL, NULL, err,
                                                    sizeof(err));
    if (publisher == NULL) {
        fprintf(stderr, "publisher: %s\n", err);
        return 1;
    }
    if (pattern) {
        c11_publisher_test_pattern(publisher, 1);
    }
    unsigned char *aus = NULL;
    size_t aus_len = 0;
    if (aus_path != NULL) {
        FILE *f = fopen(aus_path, "rb");
        if (f == NULL) {
            fprintf(stderr, "publisher: cannot open %s\n", aus_path);
            c11_publisher_destroy(publisher);
            return 1;
        }
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (size > 0) {
            aus = malloc((size_t)size);
            if (aus != NULL && fread(aus, 1, (size_t)size, f) == (size_t)size) {
                aus_len = (size_t)size;
            }
        }
        fclose(f);
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    printf("publisher: signaling %s (%dx%d@%d)\n", url, width, height, fps);
    fflush(stdout);
    if (aus != NULL && aus_len > 0) {
        int per_frame_ms = fps > 0 ? 1000 / fps : 16;
        do {
            size_t off = 0;
            while (!stop_requested && off + 4 <= aus_len) {
                uint32_t len = ((uint32_t)aus[off] << 24) | ((uint32_t)aus[off + 1] << 16) |
                               ((uint32_t)aus[off + 2] << 8) | aus[off + 3];
                off += 4;
                if (len == 0 || off + len > aus_len) {
                    break;
                }
                c11_publisher_write(publisher, aus + off, len, per_frame_ms);
                off += len;
                usleep((useconds_t)per_frame_ms * 1000);
            }
        } while (loop && !stop_requested);
    }
    while (!stop_requested) {
        sleep(1);
    }
    free(aus);
    c11_publisher_destroy(publisher);
    return 0;
}
