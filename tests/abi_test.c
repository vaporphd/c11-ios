/*
 * c11-ios — tests/abi_test.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include <assert.h>
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <string.h>

#include "c11_ios.h"

static void noop_devices(void *ctx, int status, const c11_ios_device *devices, size_t count) {
    (void)ctx;
    (void)status;
    (void)devices;
    (void)count;
}

static void noop_ax(void *ctx, int status, const c11_ios_ax_element *elements, size_t count) {
    (void)ctx;
    (void)status;
    (void)elements;
    (void)count;
}

static void on_missing(void *ctx, int status, const char *value) {
    int *seen = ctx;
    *seen = status;
    (void)value;
}

int main(void) {
    c11_ios *ios = c11_ios_create();
    assert(ios != NULL);
    assert(strcmp(c11_ios_version(), "0.1.0") == 0);
    assert(c11_ios_last_error(ios) != NULL);

    /* Invalid arguments are rejected synchronously. */
    assert(c11_ios_list_devices(ios, NULL, NULL) == C11_IOS_ERR_INVALID);
    assert(c11_ios_query_device(ios, NULL, "ProductVersion", on_missing, NULL) == C11_IOS_ERR_INVALID);
    assert(c11_ios_ax_tree(ios, NULL, 10, noop_ax, NULL) == C11_IOS_ERR_INVALID);
    assert(c11_ios_ax_tree(ios, "no-such-device", 10, NULL, NULL) == C11_IOS_ERR_INVALID);

    /* An unknown device reports through the callback on the loop thread. */
    int seen = 12345;
    assert(c11_ios_query_device(ios, "no-such-device", "ProductVersion", on_missing, &seen) == C11_IOS_OK);
    for (int i = 0; i < 200 && seen == 12345; i++) {
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 10 * 1000 * 1000));
        dispatch_release(sem);
    }
    assert(seen == C11_IOS_ERR_NOT_FOUND);

    /* Destroy drains the loop: this must not crash even with a list in flight. */
    assert(c11_ios_list_devices(ios, noop_devices, NULL) == C11_IOS_OK);
    c11_ios_destroy(ios);
    puts("abi ok");
    return 0;
}
