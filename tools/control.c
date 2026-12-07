/*
 * c11-ios — tools/control.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * c11-ios-control <udid> [host:port]
 */

#include <signal.h>
#include <stdio.h>
#include <unistd.h>

#include "c11_ios.h"

static volatile sig_atomic_t stop_requested;

static void on_signal(int sig) {
    (void)sig;
    stop_requested = 1;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: c11-ios-control <udid> [host:port]\n");
        return 2;
    }
    const char *addr = argc > 2 ? argv[2] : "127.0.0.1:7430";

    c11_ios *ios = c11_ios_create();
    if (ios == NULL) {
        fprintf(stderr, "cannot create the handle\n");
        return 1;
    }
    c11_ios_control *control = NULL;
    if (c11_ios_control_start(ios, argv[1], addr, &control) != C11_IOS_OK) {
        fprintf(stderr, "control: %s\n", c11_ios_last_error(ios));
        c11_ios_destroy(ios);
        return 1;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    printf("control listening on %s (port %d)\n", addr, c11_ios_control_port(control));
    fflush(stdout);
    while (!stop_requested) {
        sleep(1);
    }
    c11_ios_control_stop(control);
    c11_ios_destroy(ios);
    return 0;
}
