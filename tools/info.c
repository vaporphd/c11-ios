/*
 * c11-ios — tools/info.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include <dispatch/dispatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "c11_ios.h"

static const char *wanted[] = {"DeviceName", "ProductType", "ProductVersion", "BuildVersion"};
static size_t at = 0;
static c11_ios *ios;
static char udid[128];

static void next_query(void);

static void on_value(void *ctx, int status, const char *value) {
    (void)ctx;
    if (status == C11_IOS_OK) {
        printf("%s=%s\n", wanted[at - 1], value);
    } else {
        fprintf(stderr, "%s: error %d (%s)\n", wanted[at - 1], status, c11_ios_last_error(ios));
    }
    next_query();
}

static void on_devices(void *ctx, int status, const c11_ios_device *devices, size_t count) {
    (void)ctx;
    if (status != C11_IOS_OK || count == 0) {
        fprintf(stderr, "no devices\n");
        at = sizeof(wanted) / sizeof(wanted[0]);
        return;
    }
    snprintf(udid, sizeof(udid), "%s", devices[0].udid);
    next_query();
}

static void next_query(void) {
    if (at >= sizeof(wanted) / sizeof(wanted[0])) {
        return;
    }
    const char *key = wanted[at++];
    if (c11_ios_query_device(ios, udid, key, on_value, NULL) != C11_IOS_OK) {
        fprintf(stderr, "cannot query %s\n", key);
    }
}

int main(void) {
    ios = c11_ios_create();
    if (ios == NULL) {
        return 1;
    }
    if (c11_ios_list_devices(ios, on_devices, NULL) != C11_IOS_OK) {
        return 1;
    }
    /* Wait for the final callback. */
    while (at < sizeof(wanted) / sizeof(wanted[0])) {
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 30 * 1000 * 1000));
        dispatch_release(sem);
    }
    /* Give the last callback a moment to print before teardown. */
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 200 * 1000 * 1000));
    dispatch_release(sem);
    c11_ios_destroy(ios);
    return 0;
}
