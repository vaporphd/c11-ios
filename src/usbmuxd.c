/*
 * c11-ios — src/usbmuxd.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Minimal usbmuxd client: the daemon speaks 16-byte framed plists over a Unix
 * socket (or TCP 27015 on older hosts). Only ListDevices is implemented for
 * now; pairing/lockdown build on the same framing.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <CoreFoundation/CoreFoundation.h>

#include "internal.h"

#define USBMUXD_DEFAULT_SOCKET "/var/run/usbmuxd"
#define USBMUXD_TCP_PORT 27015

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return -1;
    }
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

/* connect_with_timeout avoids hanging on a stale daemon socket. */
static int connect_with_timeout(int fd, const struct sockaddr *addr, socklen_t len) {
    if (set_nonblock(fd) < 0) {
        return -1;
    }
    int rc = connect(fd, addr, len);
    if (rc < 0 && errno == EINPROGRESS) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv = {.tv_sec = 2, .tv_usec = 0};
        rc = select(fd + 1, NULL, &wfds, NULL, &tv);
        if (rc == 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        int err = 0;
        socklen_t elen = sizeof(err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) < 0 || err != 0) {
            errno = err ? err : errno;
            return -1;
        }
        rc = 0;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    }
    return rc;
}

static int dial_usbmuxd(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0) {
        struct sockaddr_un sa;
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        strncpy(sa.sun_path, USBMUXD_DEFAULT_SOCKET, sizeof(sa.sun_path) - 1);
        if (connect_with_timeout(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
            return fd;
        }
        close(fd);
    }

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(USBMUXD_TCP_PORT);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect_with_timeout(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int write_all(int fd, const void *buf, size_t len) {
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

static int read_all(int fd, void *buf, size_t len) {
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

static const char *LIST_DEVICES_REQUEST =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\"><dict>\n"
    "<key>MessageType</key><string>ListDevices</string>\n"
    "<key>ProgName</key><string>c11-ios</string>\n"
    "<key>ClientVersionString</key><string>c11-ios 0.1.0</string>\n"
    "</dict></plist>";

static char *copy_cfstring(CFStringRef s) {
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

static char *dict_string(CFDictionaryRef dict, const char *key) {
    CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
    if (k == NULL) {
        return NULL;
    }
    CFTypeRef v = CFDictionaryGetValue(dict, k);
    CFRelease(k);
    if (v == NULL || CFGetTypeID(v) != CFStringGetTypeID()) {
        return NULL;
    }
    return copy_cfstring((CFStringRef)v);
}

int usbmuxd_list_devices(device_info **out, size_t *count, char *err, size_t errlen) {
    *out = NULL;
    *count = 0;

    int fd = dial_usbmuxd();
    if (fd < 0) {
        snprintf(err, errlen, "usbmuxd: cannot connect: %s", strerror(errno));
        return C11_IOS_ERR_IO;
    }

    size_t body_len = strlen(LIST_DEVICES_REQUEST);
    uint8_t *frame = calloc(1, USBMUXD_HEADER_LEN + body_len);
    if (frame == NULL) {
        close(fd);
        snprintf(err, errlen, "usbmuxd: out of memory");
        return C11_IOS_ERR_IO;
    }
    put_le32(frame + 0, (uint32_t)(USBMUXD_HEADER_LEN + body_len));
    put_le32(frame + 4, USBMUXD_PROTOCOL_VERSION);
    put_le32(frame + 8, USBMUXD_TYPE_LIST_DEVICES);
    put_le32(frame + 12, 1);
    memcpy(frame + USBMUXD_HEADER_LEN, LIST_DEVICES_REQUEST, body_len);

    if (write_all(fd, frame, USBMUXD_HEADER_LEN + body_len) != 0) {
        snprintf(err, errlen, "usbmuxd: write: %s", strerror(errno));
        free(frame);
        close(fd);
        return C11_IOS_ERR_IO;
    }
    free(frame);

    uint8_t header[USBMUXD_HEADER_LEN];
    if (read_all(fd, header, sizeof(header)) != 0) {
        snprintf(err, errlen, "usbmuxd: read header: %s", strerror(errno));
        close(fd);
        return C11_IOS_ERR_IO;
    }
    uint32_t total = get_le32(header);
    if (total < USBMUXD_HEADER_LEN || total > 16 * 1024 * 1024) {
        snprintf(err, errlen, "usbmuxd: bad frame length %u", total);
        close(fd);
        return C11_IOS_ERR_PROTOCOL;
    }
    size_t payload_len = total - USBMUXD_HEADER_LEN;
    uint8_t *payload = malloc(payload_len);
    if (payload == NULL) {
        close(fd);
        snprintf(err, errlen, "usbmuxd: out of memory");
        return C11_IOS_ERR_IO;
    }
    if (read_all(fd, payload, payload_len) != 0) {
        snprintf(err, errlen, "usbmuxd: read payload: %s", strerror(errno));
        free(payload);
        close(fd);
        return C11_IOS_ERR_IO;
    }
    close(fd);

    CFDataRef data = CFDataCreate(kCFAllocatorDefault, payload, (CFIndex)payload_len);
    free(payload);
    if (data == NULL) {
        snprintf(err, errlen, "usbmuxd: CFData");
        return C11_IOS_ERR_IO;
    }
    CFPropertyListRef plist = CFPropertyListCreateWithData(kCFAllocatorDefault, data, 0, NULL, NULL);
    CFRelease(data);
    if (plist == NULL || CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        snprintf(err, errlen, "usbmuxd: response is not a plist dictionary");
        if (plist != NULL) {
            CFRelease(plist);
        }
        return C11_IOS_ERR_PROTOCOL;
    }

    CFStringRef list_key = CFStringCreateWithCString(kCFAllocatorDefault, "DeviceList", kCFStringEncodingUTF8);
    CFTypeRef list = list_key ? CFDictionaryGetValue((CFDictionaryRef)plist, list_key) : NULL;
    if (list_key) {
        CFRelease(list_key);
    }
    if (list == NULL || CFGetTypeID(list) != CFArrayGetTypeID()) {
        snprintf(err, errlen, "usbmuxd: response has no DeviceList");
        CFRelease(plist);
        return C11_IOS_ERR_PROTOCOL;
    }

    CFIndex n = CFArrayGetCount((CFArrayRef)list);
    device_info *devices = calloc((size_t)(n > 0 ? n : 1), sizeof(*devices));
    if (devices == NULL) {
        CFRelease(plist);
        snprintf(err, errlen, "usbmuxd: out of memory");
        return C11_IOS_ERR_IO;
    }

    size_t used = 0;
    for (CFIndex i = 0; i < n; i++) {
        CFTypeRef item = CFArrayGetValueAtIndex((CFArrayRef)list, i);
        if (item == NULL || CFGetTypeID(item) != CFDictionaryGetTypeID()) {
            continue;
        }
        CFStringRef props_key = CFStringCreateWithCString(kCFAllocatorDefault, "Properties", kCFStringEncodingUTF8);
        CFTypeRef props = props_key ? CFDictionaryGetValue((CFDictionaryRef)item, props_key) : NULL;
        if (props_key) {
            CFRelease(props_key);
        }
        if (props == NULL || CFGetTypeID(props) != CFDictionaryGetTypeID()) {
            continue;
        }
        CFDictionaryRef p = (CFDictionaryRef)props;
        device_info d = {
            .udid = dict_string(p, "SerialNumber"),
            .name = dict_string(p, "DeviceName"),
            .product_type = dict_string(p, "ProductType"),
            .ios_version = dict_string(p, "ProductVersion"),
        };
        CFStringRef id_key = CFStringCreateWithCString(kCFAllocatorDefault, "DeviceID", kCFStringEncodingUTF8);
        if (id_key) {
            CFTypeRef idv = CFDictionaryGetValue(p, id_key);
            CFRelease(id_key);
            if (idv && CFGetTypeID(idv) == CFNumberGetTypeID()) {
                int32_t v = 0;
                if (CFNumberGetValue((CFNumberRef)idv, kCFNumberSInt32Type, &v)) {
                    d.device_id = v;
                }
            }
        }
        if (d.udid == NULL) {
            free(d.name);
            free(d.product_type);
            free(d.ios_version);
            continue;
        }
        /* usbmuxd lists the same phone once per connection (USB and network);
         * the transport is not part of the identity we expose. */
        int duplicate = 0;
        for (size_t j = 0; j < used; j++) {
            if (strcmp(devices[j].udid, d.udid) == 0) {
                duplicate = 1;
                break;
            }
        }
        if (duplicate) {
            free(d.udid);
            free(d.name);
            free(d.product_type);
            free(d.ios_version);
            continue;
        }
        devices[used++] = d;
    }
    CFRelease(plist);

    *out = devices;
    *count = used;
    return C11_IOS_OK;
}

void usbmuxd_free_devices(device_info *devices, size_t count) {
    if (devices == NULL) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        free(devices[i].udid);
        free(devices[i].name);
        free(devices[i].product_type);
        free(devices[i].ios_version);
    }
    free(devices);
}

int usbmuxd_connect_service(int device_id, uint16_t port, int *out_fd, char *err, size_t errlen) {
    *out_fd = -1;
    int fd = dial_usbmuxd();
    if (fd < 0) {
        snprintf(err, errlen, "usbmuxd: cannot connect: %s", strerror(errno));
        return C11_IOS_ERR_IO;
    }

    char body[2048];
    int n = snprintf(body, sizeof(body),
                     "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                     "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                     "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                     "<plist version=\"1.0\"><dict>\n"
                     "<key>MessageType</key><string>Connect</string>\n"
                     "<key>DeviceID</key><integer>%d</integer>\n"
                     "<key>PortNumber</key><integer>%u</integer>\n"
                     "<key>BundleID</key><string>dev.c11ios</string>\n"
                     "<key>ProgName</key><string>c11-ios</string>\n"
                     "<key>ClientVersionString</key><string>c11-ios 0.1.0</string>\n"
                     "<key>kLibUSBMuxVersion</key><integer>3</integer>\n"
                     "</dict></plist>",
                     device_id,
                     /* usbmuxd reads PortNumber in network byte order. */
                     (unsigned)(((port & 0xffu) << 8) | (port >> 8)));
    if (n <= 0 || (size_t)n >= sizeof(body)) {
        close(fd);
        snprintf(err, errlen, "usbmuxd: connect request too long");
        return C11_IOS_ERR_IO;
    }

    uint8_t *frame = calloc(1, USBMUXD_HEADER_LEN + (size_t)n);
    if (frame == NULL) {
        close(fd);
        snprintf(err, errlen, "usbmuxd: out of memory");
        return C11_IOS_ERR_IO;
    }
    put_le32(frame + 0, (uint32_t)(USBMUXD_HEADER_LEN + (size_t)n));
    put_le32(frame + 4, USBMUXD_PROTOCOL_VERSION);
    put_le32(frame + 8, USBMUXD_TYPE_REQUEST);
    put_le32(frame + 12, 1);
    memcpy(frame + USBMUXD_HEADER_LEN, body, (size_t)n);

    int rc = C11_IOS_OK;
    if (write_all(fd, frame, USBMUXD_HEADER_LEN + (size_t)n) != 0) {
        snprintf(err, errlen, "usbmuxd: write connect: %s", strerror(errno));
        rc = C11_IOS_ERR_IO;
        goto done;
    }
    free(frame);
    frame = NULL;

    uint8_t header[USBMUXD_HEADER_LEN];
    if (read_all(fd, header, sizeof(header)) != 0) {
        snprintf(err, errlen, "usbmuxd: read connect reply: %s", strerror(errno));
        rc = C11_IOS_ERR_IO;
        goto done;
    }
    uint32_t total = get_le32(header);
    if (total < USBMUXD_HEADER_LEN || total > 1024 * 1024) {
        snprintf(err, errlen, "usbmuxd: bad connect reply length %u", total);
        rc = C11_IOS_ERR_PROTOCOL;
        goto done;
    }
    size_t payload_len = total - USBMUXD_HEADER_LEN;
    uint8_t *payload = malloc(payload_len ? payload_len : 1);
    if (payload == NULL) {
        snprintf(err, errlen, "usbmuxd: out of memory");
        rc = C11_IOS_ERR_IO;
        goto done;
    }
    if (read_all(fd, payload, payload_len) != 0) {
        snprintf(err, errlen, "usbmuxd: read connect payload: %s", strerror(errno));
        free(payload);
        rc = C11_IOS_ERR_IO;
        goto done;
    }
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, payload, (CFIndex)payload_len);
    free(payload);
    CFPropertyListRef plist = data ? CFPropertyListCreateWithData(kCFAllocatorDefault, data, 0, NULL, NULL) : NULL;
    if (data) {
        CFRelease(data);
    }
    int result = -1;
    if (plist && CFGetTypeID(plist) == CFDictionaryGetTypeID()) {
        CFStringRef key = CFStringCreateWithCString(kCFAllocatorDefault, "Number", kCFStringEncodingUTF8);
        if (key) {
            CFTypeRef v = CFDictionaryGetValue((CFDictionaryRef)plist, key);
            CFRelease(key);
            if (v && CFGetTypeID(v) == CFNumberGetTypeID()) {
                int32_t num = -1;
                if (CFNumberGetValue((CFNumberRef)v, kCFNumberSInt32Type, &num)) {
                    result = num;
                }
            }
        }
    }
    if (plist) {
        CFRelease(plist);
    }
    if (result != 0) {
        snprintf(err, errlen, "usbmuxd: connect refused (Number=%d)", result);
        rc = C11_IOS_ERR_IO;
        goto done;
    }
    *out_fd = fd;
    fd = -1;

done:
    free(frame);
    if (fd >= 0) {
        close(fd);
    }
    return rc;
}

static uint8_t *usbmuxd_request(const char *body, size_t body_len, size_t *out_len, char *err,
                                size_t errlen) {
    *out_len = 0;
    int fd = dial_usbmuxd();
    if (fd < 0) {
        snprintf(err, errlen, "usbmuxd: cannot connect: %s", strerror(errno));
        return NULL;
    }
    uint8_t *frame = calloc(1, USBMUXD_HEADER_LEN + body_len);
    if (frame == NULL) {
        close(fd);
        snprintf(err, errlen, "usbmuxd: out of memory");
        return NULL;
    }
    put_le32(frame + 0, (uint32_t)(USBMUXD_HEADER_LEN + body_len));
    put_le32(frame + 4, USBMUXD_PROTOCOL_VERSION);
    put_le32(frame + 8, USBMUXD_TYPE_REQUEST);
    put_le32(frame + 12, 1);
    memcpy(frame + USBMUXD_HEADER_LEN, body, body_len);
    if (write_all(fd, frame, USBMUXD_HEADER_LEN + body_len) != 0) {
        snprintf(err, errlen, "usbmuxd: write: %s", strerror(errno));
        free(frame);
        close(fd);
        return NULL;
    }
    free(frame);

    uint8_t header[USBMUXD_HEADER_LEN];
    if (read_all(fd, header, sizeof(header)) != 0) {
        snprintf(err, errlen, "usbmuxd: read header: %s", strerror(errno));
        close(fd);
        return NULL;
    }
    uint32_t total = get_le32(header);
    if (total < USBMUXD_HEADER_LEN || total > 16 * 1024 * 1024) {
        snprintf(err, errlen, "usbmuxd: bad frame length %u", total);
        close(fd);
        return NULL;
    }
    size_t payload_len = total - USBMUXD_HEADER_LEN;
    uint8_t *payload = malloc(payload_len ? payload_len : 1);
    if (payload == NULL) {
        close(fd);
        snprintf(err, errlen, "usbmuxd: out of memory");
        return NULL;
    }
    if (read_all(fd, payload, payload_len) != 0) {
        snprintf(err, errlen, "usbmuxd: read payload: %s", strerror(errno));
        free(payload);
        close(fd);
        return NULL;
    }
    close(fd);
    *out_len = payload_len;
    return payload;
}

static char *cf_data_to_string(CFTypeRef v) {
    if (v == NULL || CFGetTypeID(v) != CFDataGetTypeID()) {
        return NULL;
    }
    CFIndex n = CFDataGetLength((CFDataRef)v);
    char *s = malloc((size_t)n + 1);
    if (s == NULL) {
        return NULL;
    }
    memcpy(s, CFDataGetBytePtr((CFDataRef)v), (size_t)n);
    s[n] = 0;
    return s;
}

int usbmuxd_read_pair_record(const char *udid, pair_record *out, char *err, size_t errlen) {
    memset(out, 0, sizeof(*out));
    char body[512];
    int n = snprintf(body, sizeof(body),
                     "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                     "<plist version=\"1.0\"><dict>"
                     "<key>MessageType</key><string>ReadPairRecord</string>"
                     "<key>PairRecordID</key><string>%s</string>"
                     "</dict></plist>",
                     udid);
    size_t payload_len = 0;
    uint8_t *payload = usbmuxd_request(body, (size_t)n, &payload_len, err, errlen);
    if (payload == NULL) {
        return C11_IOS_ERR_IO;
    }
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, payload, (CFIndex)payload_len);
    free(payload);
    CFPropertyListRef plist = data ? CFPropertyListCreateWithData(kCFAllocatorDefault, data, 0, NULL, NULL) : NULL;
    if (data) {
        CFRelease(data);
    }
    if (plist == NULL || CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        snprintf(err, errlen, "pair: response is not a plist dictionary");
        if (plist) {
            CFRelease(plist);
        }
        return C11_IOS_ERR_PROTOCOL;
    }
    CFStringRef key = CFStringCreateWithCString(kCFAllocatorDefault, "PairRecordData", kCFStringEncodingUTF8);
    CFTypeRef raw = key ? CFDictionaryGetValue((CFDictionaryRef)plist, key) : NULL;
    if (key) {
        CFRelease(key);
    }
    if (raw == NULL || CFGetTypeID(raw) != CFDataGetTypeID()) {
        snprintf(err, errlen, "pair: no PairRecordData");
        CFRelease(plist);
        return C11_IOS_ERR_PROTOCOL;
    }
    CFDataRef inner = (CFDataRef)raw;
    CFPropertyListRef rec = CFPropertyListCreateWithData(kCFAllocatorDefault, inner, 0, NULL, NULL);
    CFRelease(plist);
    if (rec == NULL || CFGetTypeID(rec) != CFDictionaryGetTypeID()) {
        snprintf(err, errlen, "pair: PairRecordData is not a plist");
        if (rec) {
            CFRelease(rec);
        }
        return C11_IOS_ERR_PROTOCOL;
    }
    CFDictionaryRef d = (CFDictionaryRef)rec;
    out->host_id = dict_string(d, "HostID");
    out->system_buid = dict_string(d, "SystemBUID");
    CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, "HostCertificate", kCFStringEncodingUTF8);
    if (k) {
        out->host_cert_pem = cf_data_to_string(CFDictionaryGetValue(d, k));
        CFRelease(k);
    }
    k = CFStringCreateWithCString(kCFAllocatorDefault, "HostPrivateKey", kCFStringEncodingUTF8);
    if (k) {
        out->host_key_pem = cf_data_to_string(CFDictionaryGetValue(d, k));
        CFRelease(k);
    }
    k = CFStringCreateWithCString(kCFAllocatorDefault, "RootCertificate", kCFStringEncodingUTF8);
    if (k) {
        out->root_cert_pem = cf_data_to_string(CFDictionaryGetValue(d, k));
        CFRelease(k);
    }
    CFRelease(rec);
    if (out->host_id == NULL || out->host_cert_pem == NULL || out->host_key_pem == NULL) {
        snprintf(err, errlen, "pair: record is incomplete");
        pair_record_free(out);
        return C11_IOS_ERR_PROTOCOL;
    }
    return C11_IOS_OK;
}

void pair_record_free(pair_record *pr) {
    free(pr->host_id);
    free(pr->system_buid);
    free(pr->host_cert_pem);
    free(pr->host_key_pem);
    free(pr->root_cert_pem);
    memset(pr, 0, sizeof(*pr));
}
