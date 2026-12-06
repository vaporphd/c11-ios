/*
 * c11-ios — tools/list.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include <dispatch/dispatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "c11_ios.h"

static int json = 0;

static void print_json(const c11_ios_device *devices, size_t count) {
    printf("[");
    for (size_t i = 0; i < count; i++) {
        if (i) {
            printf(",");
        }
        printf("{\"udid\":\"%s\",\"device_id\":%d,\"name\":\"%s\"}",
               devices[i].udid ? devices[i].udid : "", devices[i].device_id,
               devices[i].name ? devices[i].name : "");
    }
    printf("]\n");
}

static void on_devices(void *ctx, int status, const c11_ios_device *devices, size_t count) {
    int *done = ctx;
    if (status != C11_IOS_OK) {
        fprintf(stderr, "list devices: error %d\n", status);
    } else if (json) {
        print_json(devices, count);
    } else if (count == 0) {
        printf("no devices\n");
    } else {
        for (size_t i = 0; i < count; i++) {
            printf("%s\t%d\t%s\t%s\t%s\n", devices[i].udid ? devices[i].udid : "?",
                   devices[i].device_id, devices[i].name ? devices[i].name : "?",
                   devices[i].product_type ? devices[i].product_type : "?",
                   devices[i].ios_version ? devices[i].ios_version : "?");
        }
    }
    *done = 1;
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            json = 1;
        }
    }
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
    while (!done) {
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 20 * 1000 * 1000));
        dispatch_release(sem);
    }
    c11_ios_destroy(ios);
    return 0;
}
