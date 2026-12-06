/*
 * c11-ios — src/apps.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include <CoreFoundation/CoreFoundation.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "apps.h"
#include "internal.h"

#define LOCKDOWN_PORT 62078
#define INSTALLATION_PROXY "com.apple.mobile.installation_proxy"

static char *cfstr(CFTypeRef v) {
    if (v == NULL || CFGetTypeID(v) != CFStringGetTypeID()) {
        return NULL;
    }
    CFStringRef s = (CFStringRef)v;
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

static bool dict_bool(CFDictionaryRef d, const char *key) {
    CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
    CFTypeRef v = k ? CFDictionaryGetValue(d, k) : NULL;
    bool r = v != NULL && CFGetTypeID(v) == CFBooleanGetTypeID() &&
             CFBooleanGetValue((CFBooleanRef)v);
    if (k) {
        CFRelease(k);
    }
    return r;
}

static char *dict_str(CFDictionaryRef d, const char *key) {
    CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
    CFTypeRef v = k ? CFDictionaryGetValue(d, k) : NULL;
    char *r = cfstr(v);
    if (k) {
        CFRelease(k);
    }
    return r;
}

static uint32_t dict_uint(CFDictionaryRef d, const char *key) {
    CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
    CFTypeRef v = k ? CFDictionaryGetValue(d, k) : NULL;
    uint32_t r = 0;
    if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
        int64_t n = 0;
        if (CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &n)) {
            r = (uint32_t)n;
        }
    }
    if (k) {
        CFRelease(k);
    }
    return r;
}

/* Plaintext (no TLS) service framing: 4-byte big-endian length + plist. */
static int fd_send(int fd, const char *body, size_t len, char *err, size_t errlen) {
    uint8_t header[4] = {
        (uint8_t)(len >> 24), (uint8_t)(len >> 16), (uint8_t)(len >> 8), (uint8_t)len,
    };
    if (write(fd, header, 4) != 4 || write(fd, body, len) != (ssize_t)len) {
        snprintf(err, errlen, "apps: write request");
        return -1;
    }
    return 0;
}

static char *fd_recv(int fd, size_t *out_len, char *err, size_t errlen) {
    uint8_t header[4];
    size_t off = 0;
    while (off < 4) {
        ssize_t n = read(fd, header + off, 4 - off);
        if (n <= 0) {
            snprintf(err, errlen, "apps: read length");
            return NULL;
        }
        off += (size_t)n;
    }
    uint32_t len = ((uint32_t)header[0] << 24) | ((uint32_t)header[1] << 16) |
                   ((uint32_t)header[2] << 8) | header[3];
    if (len == 0 || len > 8 * 1024 * 1024) {
        snprintf(err, errlen, "apps: bad reply length %u", len);
        return NULL;
    }
    char *payload = malloc(len + 1);
    if (payload == NULL) {
        return NULL;
    }
    off = 0;
    while (off < len) {
        ssize_t n = read(fd, payload + off, len - off);
        if (n <= 0) {
            free(payload);
            snprintf(err, errlen, "apps: read payload");
            return NULL;
        }
        off += (size_t)n;
    }
    payload[len] = 0;
    *out_len = len;
    return payload;
}

/* open_proxy connects lockdown, starts installation_proxy and returns its
 * session (TLS or raw) plus the pair record is released by the caller path. */
int service_open(const char *udid, const char *service_name, void **session, int *sockfd, char *err, size_t errlen) {
    *session = NULL;
    *sockfd = -1;
    device_info *devices = NULL;
    size_t device_count = 0;
    if (usbmuxd_list_devices(&devices, &device_count, err, errlen) != C11_IOS_OK) {
        return -1;
    }
    int device_id = -1;
    for (size_t i = 0; i < device_count; i++) {
        if (strcmp(devices[i].udid, udid) == 0) {
            device_id = devices[i].device_id;
            break;
        }
    }
    usbmuxd_free_devices(devices, device_count);
    if (device_id < 0) {
        snprintf(err, errlen, "apps: device not found");
        return -1;
    }
    pair_record pr;
    if (usbmuxd_read_pair_record(udid, &pr, err, errlen) != C11_IOS_OK) {
        return -1;
    }
    int fd = -1;
    if (usbmuxd_connect_service(device_id, LOCKDOWN_PORT, &fd, err, errlen) != C11_IOS_OK) {
        pair_record_free(&pr);
        return -1;
    }
    void *lockdown = NULL;
    if (lockdown_tls_begin(fd, &pr, &lockdown, err, errlen) != C11_IOS_OK) {
        close(fd);
        pair_record_free(&pr);
        return -1;
    }
    char body[512];
    int n = snprintf(body, sizeof(body),
                     "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                     "<plist version=\"1.0\"><dict>"
                     "<key>Label</key><string>c11-ios</string>"
                     "<key>Request</key><string>StartService</string>"
                     "<key>Service</key><string>%s</string>"
                     "</dict></plist>",
                     service_name);
    char *reply = NULL;
    if (lockdown_tls_roundtrip(lockdown, body, (size_t)n, &reply, err, errlen) != C11_IOS_OK) {
        lockdown_tls_end(lockdown);
        close(fd);
        pair_record_free(&pr);
        return -1;
    }
    CFDataRef rdata = CFDataCreate(kCFAllocatorDefault, (const UInt8 *)reply, (CFIndex)strlen(reply));
    free(reply);
    CFPropertyListRef rplist = rdata ? CFPropertyListCreateWithData(kCFAllocatorDefault, rdata, 0, NULL, NULL) : NULL;
    if (rdata) {
        CFRelease(rdata);
    }
    if (rplist == NULL || CFGetTypeID(rplist) != CFDictionaryGetTypeID()) {
        snprintf(err, errlen, "apps: StartService reply is not a plist");
        if (rplist) {
            CFRelease(rplist);
        }
        lockdown_tls_end(lockdown);
        close(fd);
        pair_record_free(&pr);
        return -1;
    }
    uint32_t service_port = dict_uint((CFDictionaryRef)rplist, "Port");
    bool service_ssl = dict_bool((CFDictionaryRef)rplist, "EnableServiceSSL");
    char *service_error = dict_str((CFDictionaryRef)rplist, "Error");
    CFRelease(rplist);
    /* Keep the lockdown session open for the lifetime of the service socket:
     * the device drops services started on a closed session. */
    if (service_error != NULL) {
        snprintf(err, errlen, "apps: StartService: %s", service_error);
        free(service_error);
        pair_record_free(&pr);
        return -1;
    }
    if (service_port == 0) {
        snprintf(err, errlen, "apps: StartService returned no port");
        pair_record_free(&pr);
        return -1;
    }
    if (getenv("C11_AFC_DEBUG")) {
        fprintf(stderr, "service %s port=%u ssl=%d\n", service_name, service_port, service_ssl);
    }
    if (getenv("C11_AFC_DEBUG")) {
        fprintf(stderr, "service %s port=%u ssl=%d\n", service_name, service_port,
                service_ssl ? 1 : 0);
    }
    int sfd = -1;
    if (usbmuxd_connect_service(device_id, (uint16_t)service_port, &sfd, err, errlen) != C11_IOS_OK) {
        pair_record_free(&pr);
        return -1;
    }
    struct timeval tv = {.tv_sec = 60, .tv_usec = 0};
    setsockopt(sfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (service_ssl) {
        if (service_tls_begin(sfd, &pr, session, err, errlen) != C11_IOS_OK) {
            close(sfd);
            pair_record_free(&pr);
            return -1;
        }
    }
    pair_record_free(&pr);
    *sockfd = sfd;
    return 0;
}

static int proxy_send(void *session, int fd, const char *body, size_t len, char *err, size_t errlen) {
    if (session != NULL) {
        return lockdown_tls_send(session, body, len, err, errlen);
    }
    return fd_send(fd, body, len, err, errlen);
}

static char *proxy_recv(void *session, int fd, size_t *len, char *err, size_t errlen) {
    if (session != NULL) {
        char *p = NULL;
        if (lockdown_tls_recv(session, &p, len, err, errlen) != 0) {
            return NULL;
        }
        return p;
    }
    return fd_recv(fd, len, err, errlen);
}

int apps_uninstall(const char *udid, const char *bundle_id, char *err, size_t errlen) {
    void *session = NULL;
    int fd = -1;
    if (service_open(udid, INSTALLATION_PROXY, &session, &fd, err, errlen) != 0) {
        return -1;
    }
    char body[512];
    int n = snprintf(body, sizeof(body),
                     "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                     "<plist version=\"1.0\"><dict>"
                     "<key>Command</key><string>Uninstall</string>"
                     "<key>ApplicationIdentifier</key><string>%s</string>"
                     "<key>ClientOptions</key><dict/>"
                     "</dict></plist>",
                     bundle_id);
    if (proxy_send(session, fd, body, (size_t)n, err, errlen) != 0) {
        goto fail;
    }
    for (;;) {
        size_t len = 0;
        char *reply = proxy_recv(session, fd, &len, err, errlen);
        if (reply == NULL) {
            goto fail;
        }
        CFDataRef d = CFDataCreate(kCFAllocatorDefault, (const UInt8 *)reply, (CFIndex)len);
        free(reply);
        CFPropertyListRef p = d ? CFPropertyListCreateWithData(kCFAllocatorDefault, d, 0, NULL, NULL) : NULL;
        if (d) {
            CFRelease(d);
        }
        if (p == NULL || CFGetTypeID(p) != CFDictionaryGetTypeID()) {
            if (p) {
                CFRelease(p);
            }
            snprintf(err, errlen, "apps: Uninstall reply is not a plist");
            goto fail;
        }
        CFDictionaryRef rep = (CFDictionaryRef)p;
        char *status = dict_str(rep, "Status");
        char *error = dict_str(rep, "Error");
        bool complete = status != NULL && strcmp(status, "Complete") == 0;
        free(status);
        if (error != NULL) {
            snprintf(err, errlen, "apps: Uninstall: %s", error);
            free(error);
            CFRelease(p);
            goto fail;
        }
        CFRelease(p);
        if (complete) {
            break;
        }
    }
    if (session != NULL) {
        lockdown_tls_end(session);
    }
    close(fd);
    return 0;
fail:
    if (session != NULL) {
        lockdown_tls_end(session);
    }
    close(fd);
    return -1;
}

int apps_install(const char *udid, const char *remote_path, char *err, size_t errlen) {
    void *session = NULL;
    int fd = -1;
    if (service_open(udid, INSTALLATION_PROXY, &session, &fd, err, errlen) != 0) {
        return -1;
    }
    char body[1024];
    int n = snprintf(body, sizeof(body),
                     "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                     "<plist version=\"1.0\"><dict>"
                     "<key>Command</key><string>Install</string>"
                     "<key>ClientOptions</key><dict>"
                     "<key>PackagePath</key><string>%s</string>"
                     "</dict>"
                     "<key>PackagePath</key><string>%s</string>"
                     "</dict></plist>",
                     remote_path, remote_path);
    int rc = -1;
    if (proxy_send(session, fd, body, (size_t)n, err, errlen) != 0) {
        goto done;
    }
    for (;;) {
        size_t len = 0;
        char *reply = proxy_recv(session, fd, &len, err, errlen);
        if (reply == NULL) {
            goto done;
        }
        CFDataRef d = CFDataCreate(kCFAllocatorDefault, (const UInt8 *)reply, (CFIndex)len);
        free(reply);
        CFPropertyListRef p = d ? CFPropertyListCreateWithData(kCFAllocatorDefault, d, 0, NULL, NULL) : NULL;
        if (d) {
            CFRelease(d);
        }
        if (p == NULL || CFGetTypeID(p) != CFDictionaryGetTypeID()) {
            if (p) {
                CFRelease(p);
            }
            snprintf(err, errlen, "apps: Install reply is not a plist");
            goto done;
        }
        CFDictionaryRef rep = (CFDictionaryRef)p;
        char *status = dict_str(rep, "Status");
        char *error = dict_str(rep, "Error");
        bool complete = status != NULL && strcmp(status, "Complete") == 0;
        free(status);
        if (error != NULL) {
            snprintf(err, errlen, "apps: Install: %s", error);
            free(error);
            CFRelease(p);
            goto done;
        }
        CFRelease(p);
        if (complete) {
            rc = 0;
            break;
        }
    }
done:
    if (session != NULL) {
        lockdown_tls_end(session);
    }
    close(fd);
    return rc;
}

int apps_list(const char *udid, app_entry **out, size_t *count, char *err, size_t errlen) {
    *out = NULL;
    *count = 0;

    device_info *devices = NULL;
    size_t device_count = 0;
    if (usbmuxd_list_devices(&devices, &device_count, err, errlen) != C11_IOS_OK) {
        return -1;
    }
    int device_id = -1;
    for (size_t i = 0; i < device_count; i++) {
        if (strcmp(devices[i].udid, udid) == 0) {
            device_id = devices[i].device_id;
            break;
        }
    }
    usbmuxd_free_devices(devices, device_count);
    if (device_id < 0) {
        snprintf(err, errlen, "apps: device not found");
        return -1;
    }

    pair_record pr;
    if (usbmuxd_read_pair_record(udid, &pr, err, errlen) != C11_IOS_OK) {
        return -1;
    }

    int fd = -1;
    if (usbmuxd_connect_service(device_id, LOCKDOWN_PORT, &fd, err, errlen) != C11_IOS_OK) {
        pair_record_free(&pr);
        return -1;
    }
    void *lockdown = NULL;
    if (lockdown_tls_begin(fd, &pr, &lockdown, err, errlen) != C11_IOS_OK) {
        close(fd);
        pair_record_free(&pr);
        return -1;
    }

    char body[512];
    int n = snprintf(body, sizeof(body),
                     "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                     "<plist version=\"1.0\"><dict>"
                     "<key>Label</key><string>c11-ios</string>"
                     "<key>Request</key><string>StartService</string>"
                     "<key>Service</key><string>" INSTALLATION_PROXY "</string>"
                     "</dict></plist>");
    char *reply = NULL;
    if (lockdown_tls_roundtrip(lockdown, body, (size_t)n, &reply, err, errlen) != C11_IOS_OK) {
        lockdown_tls_end(lockdown);
        close(fd);
        pair_record_free(&pr);
        return -1;
    }
    CFDataRef rdata = CFDataCreate(kCFAllocatorDefault, (const UInt8 *)reply, (CFIndex)strlen(reply));
    free(reply);
    CFPropertyListRef rplist = rdata ? CFPropertyListCreateWithData(kCFAllocatorDefault, rdata, 0, NULL, NULL) : NULL;
    if (rdata) {
        CFRelease(rdata);
    }
    if (rplist == NULL || CFGetTypeID(rplist) != CFDictionaryGetTypeID()) {
        snprintf(err, errlen, "apps: StartService reply is not a plist");
        if (rplist) {
            CFRelease(rplist);
        }
        lockdown_tls_end(lockdown);
        close(fd);
        pair_record_free(&pr);
        return -1;
    }
    uint32_t service_port = dict_uint((CFDictionaryRef)rplist, "Port");
    bool service_ssl = dict_bool((CFDictionaryRef)rplist, "EnableServiceSSL");
    char *service_error = dict_str((CFDictionaryRef)rplist, "Error");
    CFRelease(rplist);
    /* Keep the lockdown session open for the lifetime of the service socket:
     * the device drops services started on a closed session. */
    if (service_error != NULL) {
        snprintf(err, errlen, "apps: StartService: %s", service_error);
        free(service_error);
        pair_record_free(&pr);
        return -1;
    }
    if (service_port == 0) {
        snprintf(err, errlen, "apps: StartService returned no port");
        pair_record_free(&pr);
        return -1;
    }

    int sfd = -1;
    if (usbmuxd_connect_service(device_id, (uint16_t)service_port, &sfd, err, errlen) != C11_IOS_OK) {
        pair_record_free(&pr);
        return -1;
    }
    void *service = NULL;
    if (service_ssl) {
        if (service_tls_begin(sfd, &pr, &service, err, errlen) != C11_IOS_OK) {
            close(sfd);
            pair_record_free(&pr);
            return -1;
        }
    }
    pair_record_free(&pr);

    /* Browse returns progress replies; the last one is Status=Complete with the
     * full CurrentList. */
    app_entry *apps = NULL;
    size_t app_count = 0;
    int result = -1;
    n = snprintf(body, sizeof(body),
                 "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                 "<plist version=\"1.0\"><dict>"
                 "<key>Command</key><string>Browse</string>"
                 "<key>ClientOptions</key><dict>"
                 "<key>ApplicationType</key><string>User</string>"
                 "<key>ShowLaunchProhibitedApps</key><true/>"
                 "</dict>"
                 "</dict></plist>");
    int sent = service != NULL ? lockdown_tls_send(service, body, (size_t)n, err, errlen)
                               : fd_send(sfd, body, (size_t)n, err, errlen);
    if (sent != 0) {
        apps_free(apps, app_count);
        if (service != NULL) {
            lockdown_tls_end(service);
        }
        close(sfd);
        return -1;
    }

    for (;;) {
        size_t reply_len = 0;
        if (service != NULL) {
            if (lockdown_tls_recv(service, &reply, &reply_len, err, errlen) != 0) {
                break;
            }
        } else {
            reply = fd_recv(sfd, &reply_len, err, errlen);
            if (reply == NULL) {
                break;
            }
        }
        CFDataRef d = CFDataCreate(kCFAllocatorDefault, (const UInt8 *)reply, (CFIndex)reply_len);
        free(reply);
        CFPropertyListRef p = d ? CFPropertyListCreateWithData(kCFAllocatorDefault, d, 0, NULL, NULL) : NULL;
        if (d) {
            CFRelease(d);
        }
        if (p == NULL || CFGetTypeID(p) != CFDictionaryGetTypeID()) {
            if (p) {
                CFRelease(p);
            }
            snprintf(err, errlen, "apps: Browse reply is not a plist");
            break;
        }
        CFDictionaryRef rep = (CFDictionaryRef)p;
        char *status = dict_str(rep, "Status");
        char *error = dict_str(rep, "Error");
        CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, "CurrentList", kCFStringEncodingUTF8);
        CFTypeRef list = k ? CFDictionaryGetValue(rep, k) : NULL;
        if (k) {
            CFRelease(k);
        }
        bool complete = status != NULL && strcmp(status, "Complete") == 0;
        /* Browse streams the list in batches; append what is new. */
        if (list != NULL && CFGetTypeID(list) == CFArrayGetTypeID()) {
            CFIndex cnt = CFArrayGetCount((CFArrayRef)list);
            for (CFIndex i = 0; i < cnt; i++) {
                CFTypeRef item = CFArrayGetValueAtIndex((CFArrayRef)list, i);
                if (item == NULL || CFGetTypeID(item) != CFDictionaryGetTypeID()) {
                    continue;
                }
                app_entry e = {
                    .bundle_id = dict_str((CFDictionaryRef)item, "CFBundleIdentifier"),
                    .name = dict_str((CFDictionaryRef)item, "CFBundleName"),
                    .version = dict_str((CFDictionaryRef)item, "CFBundleShortVersionString"),
                };
                if (e.bundle_id == NULL) {
                    continue;
                }
                bool seen = false;
                for (size_t j = 0; j < app_count; j++) {
                    if (strcmp(apps[j].bundle_id, e.bundle_id) == 0) {
                        seen = true;
                        break;
                    }
                }
                if (seen) {
                    free(e.bundle_id);
                    free(e.name);
                    free(e.version);
                    continue;
                }
                app_entry *grown = realloc(apps, (app_count + 1) * sizeof(*apps));
                if (grown == NULL) {
                    free(e.bundle_id);
                    free(e.name);
                    free(e.version);
                    continue;
                }
                apps = grown;
                apps[app_count++] = e;
                result = 0;
            }
        }
        free(status);
        if (error != NULL) {
            snprintf(err, errlen, "apps: Browse: %s", error);
            free(error);
            CFRelease(p);
            break;
        }
        CFRelease(p);
        if (complete) {
            break;
        }
    }

    if (service != NULL) {
        lockdown_tls_end(service);
    }
    close(sfd);

    if (result != 0) {
        apps_free(apps, app_count);
        return -1;
    }
    *out = apps;
    *count = app_count;
    return 0;
}

void apps_free(app_entry *apps, size_t count) {
    if (apps == NULL) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        free(apps[i].bundle_id);
        free(apps[i].name);
        free(apps[i].version);
    }
    free(apps);
}
