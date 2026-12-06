/*
 * c11-ios — src/lockdown.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Lockdown framing: big-endian 32-bit length followed by an XML plist. This
 * file currently speaks the plaintext framing; pairing/TLS is the next step.
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <CoreFoundation/CoreFoundation.h>

#include "internal.h"

static int write_all_fd(int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int read_all_fd(int fd, void *buf, size_t len) {
    uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static char *cfstring_copy(CFStringRef s) {
    if (s == NULL) {
        return NULL;
    }
    CFIndex len = CFStringGetMaximumSizeForEncoding(CFStringGetLength(s), kCFStringEncodingUTF8) + 1;
    char *buf = calloc(1, (size_t)len);
    if (buf == NULL) {
        return NULL;
    }
    if (!CFStringGetCString(s, buf, len, kCFStringEncodingUTF8)) {
        free(buf);
        return NULL;
    }
    return buf;
}

/* plist_value_to_string flattens the common result types. */
static char *plist_value_to_string(CFTypeRef v) {
    if (v == NULL) {
        return NULL;
    }
    CFTypeID t = CFGetTypeID(v);
    if (t == CFStringGetTypeID()) {
        return cfstring_copy((CFStringRef)v);
    }
    if (t == CFNumberGetTypeID()) {
        int64_t n = 0;
        if (!CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &n)) {
            return NULL;
        }
        char buf[32];
        snprintf(buf, sizeof(buf), "%lld", (long long)n);
        return strdup(buf);
    }
    if (t == CFBooleanGetTypeID()) {
        return strdup(CFBooleanGetValue((CFBooleanRef)v) ? "true" : "false");
    }
    if (t == CFDataGetTypeID()) {
        CFIndex len = CFDataGetLength((CFDataRef)v);
        char *buf = calloc(1, (size_t)len * 2 + 1);
        if (buf == NULL) {
            return NULL;
        }
        const uint8_t *bytes = CFDataGetBytePtr((CFDataRef)v);
        for (CFIndex i = 0; i < len; i++) {
            snprintf(buf + i * 2, 3, "%02x", bytes[i]);
        }
        return buf;
    }
    return NULL;
}

int lockdown_query(int fd, const char *key, char **out, char *err, size_t errlen) {
    *out = NULL;
    char body[1024];
    int n = snprintf(body, sizeof(body),
                     "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                     "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                     "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                     "<plist version=\"1.0\"><dict>\n"
                     "<key>Label</key><string>c11-ios</string>\n"
                     "<key>Request</key><string>QueryType</string>\n"
                     "<key>Key</key><string>%s</string>\n"
                     "</dict></plist>",
                     key);
    if (n <= 0 || (size_t)n >= sizeof(body)) {
        snprintf(err, errlen, "lockdown: request too long");
        return C11_IOS_ERR_INVALID;
    }

    uint8_t header[4] = {
        (uint8_t)((unsigned)n >> 24), (uint8_t)((unsigned)n >> 16),
        (uint8_t)((unsigned)n >> 8), (uint8_t)(unsigned)n,
    };
    if (write_all_fd(fd, header, sizeof(header)) != 0 || write_all_fd(fd, body, (size_t)n) != 0) {
        snprintf(err, errlen, "lockdown: write: %s", strerror(errno));
        return C11_IOS_ERR_IO;
    }

    if (read_all_fd(fd, header, sizeof(header)) != 0) {
        snprintf(err, errlen, "lockdown: read length: %s", strerror(errno));
        return C11_IOS_ERR_IO;
    }
    uint32_t len = ((uint32_t)header[0] << 24) | ((uint32_t)header[1] << 16) |
                   ((uint32_t)header[2] << 8) | (uint32_t)header[3];
    if (len == 0 || len > 8 * 1024 * 1024) {
        snprintf(err, errlen, "lockdown: bad payload length %u", len);
        return C11_IOS_ERR_PROTOCOL;
    }
    uint8_t *payload = malloc(len);
    if (payload == NULL) {
        snprintf(err, errlen, "lockdown: out of memory");
        return C11_IOS_ERR_IO;
    }
    if (read_all_fd(fd, payload, len) != 0) {
        snprintf(err, errlen, "lockdown: read payload: %s", strerror(errno));
        free(payload);
        return C11_IOS_ERR_IO;
    }

    CFDataRef data = CFDataCreate(kCFAllocatorDefault, payload, (CFIndex)len);
    free(payload);
    CFPropertyListRef plist = data ? CFPropertyListCreateWithData(kCFAllocatorDefault, data, 0, NULL, NULL) : NULL;
    if (data) {
        CFRelease(data);
    }
    if (plist == NULL || CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        if (plist) {
            CFRelease(plist);
        }
        snprintf(err, errlen, "lockdown: response is not a plist dictionary");
        return C11_IOS_ERR_PROTOCOL;
    }

    CFDictionaryRef dict = (CFDictionaryRef)plist;
    CFStringRef type_key = CFStringCreateWithCString(kCFAllocatorDefault, "Type", kCFStringEncodingUTF8);
    char *type = NULL;
    if (type_key) {
        CFTypeRef tv = CFDictionaryGetValue(dict, type_key);
        if (tv && CFGetTypeID(tv) == CFStringGetTypeID()) {
            type = cfstring_copy((CFStringRef)tv);
        }
        CFRelease(type_key);
    }
    if (type == NULL || strcmp(type, "Result") != 0) {
        free(type);
        snprintf(err, errlen, "lockdown: not a result (TLS or pairing required?)");
        CFRelease(plist);
        return C11_IOS_ERR_PROTOCOL;
    }
    free(type);

    CFStringRef value_key = CFStringCreateWithCString(kCFAllocatorDefault, "Value", kCFStringEncodingUTF8);
    CFTypeRef value = value_key ? CFDictionaryGetValue(dict, value_key) : NULL;
    char *str = plist_value_to_string(value);
    if (value_key) {
        CFRelease(value_key);
    }
    CFRelease(plist);
    if (str == NULL) {
        snprintf(err, errlen, "lockdown: unsupported value type");
        return C11_IOS_ERR_PROTOCOL;
    }
    *out = str;
    return C11_IOS_OK;
}
