/*
 * c11-ios — src/internal.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#ifndef C11_IOS_INTERNAL_H
#define C11_IOS_INTERNAL_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#include "c11_ios.h"

/* usbmuxd framing: 16-byte header + plist payload. */
enum {
    USBMUXD_PROTOCOL_VERSION = 1,
    USBMUXD_HEADER_LEN = 16,
    USBMUXD_TYPE_RESULT = 1,
    USBMUXD_TYPE_CONNECT = 2,
    USBMUXD_TYPE_LISTEN = 3,
    USBMUXD_TYPE_READ_PAIR_RECORD = 5,
    USBMUXD_TYPE_DEVICE_ATTACHED = 6,
    USBMUXD_TYPE_DEVICE_DETACHED = 7,
    USBMUXD_TYPE_LIST_DEVICES = 8,
    USBMUXD_TYPE_READ_BUID = 9,
};

typedef struct {
    char *udid;
    char *name;
    char *product_type;
    char *ios_version;
} device_info;

/* usbmuxd client (src/usbmuxd.c). */
int usbmuxd_list_devices(device_info **out, size_t *count, char *err, size_t errlen);
void usbmuxd_free_devices(device_info *devices, size_t count);


#endif /* C11_IOS_INTERNAL_H */
