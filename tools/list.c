/*
 * c11-ios — tools/list.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include <dispatch/dispatch.h>
#include <stdio.h>
#include <stdlib.h>

#include "c11_ios.h"

static void on_devices(void *ctx, int status, const c11_ios_device *devices, size_t count) {
    int *done = ctx;
    if (status != C11_IOS_OK) {
        fprintf(stderr, "list devices: error %d\n", status);
    } else if (count == 0) {
        printf("no devices\n");
    } else {
        for (size_t i = 0; i < count; i++) {
            printf("%s\t%s\t%s\t%s\n", devices[i].udid ? devices[i].udid : "?",
                   devices[i].name ? devices[i].name : "?",
                   devices[i].product_type ? devices[i].product_type : "?",
                   devices[i].ios_version ? devices[i].ios_version : "?");
        }
    }
    *done = 1;
}

int main(void) {
    c11_ios *ios = c11_ios_create();
    if (ios == NULL) {
        fprintf(stderr, "cannot create handle\n");
        return 1;
    }
    __block int done = 0;
    if (c11_ios_list_devices(ios, on_devices, &done) != C11_IOS_OK) {
        fprintf(stderr, "cannot list devices\n");
        c11_ios_destroy(ios);
        return 1;
    }
    /* The M1 tool blocks on the main queue until the loop delivers. */
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    while (!done) {
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 20 * 1000 * 1000));
    }
    c11_ios_destroy(ios);
    return 0;
}
