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

/* api_set_error publishes a message through c11_ios_last_error. */
void api_set_error(c11_ios *ios, const char *msg);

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
    /* usbmuxd dispatches on the plist MessageType; the header request field is
     * 8 for every plist request (Connect and ReadPairRecord included). */
    USBMUXD_TYPE_REQUEST = 8,
    USBMUXD_TYPE_READ_BUID = 9,
};

typedef struct {
    char *udid;
    char *name;
    char *product_type;
    char *ios_version;
    int device_id;
} device_info;

/* usbmuxd client (src/usbmuxd.c). */
int usbmuxd_list_devices(device_info **out, size_t *count, char *err, size_t errlen);
void usbmuxd_free_devices(device_info *devices, size_t count);
/* usbmuxd_connect_service opens a TCP service on the device (lockdown 62078). */
int usbmuxd_connect_service(int device_id, uint16_t port, int *out_fd, char *err, size_t errlen);

typedef struct {
    char *host_id;
    char *system_buid;
    char *host_cert_pem;
    char *host_key_pem;
    char *root_cert_pem;
} pair_record;

/* usbmuxd_read_pair_record fetches the stored pairing record for a device. */
int usbmuxd_read_pair_record(const char *udid, pair_record *out, char *err, size_t errlen);
void pair_record_free(pair_record *pr);

/* lockdown client (src/lockdown.c): 4-byte big-endian length + plist. */
int lockdown_query(int fd, const char *key, char **out, char *err, size_t errlen);

/* TLS lockdown session over an already connected lockdown socket. */
int lockdown_tls_query(int fd, const pair_record *pr, const char *key, char **out,
                       char *err, size_t errlen);

/* Reusable TLS lockdown session (opaque SSLContextRef). */
int lockdown_tls_begin(int fd, const pair_record *pr, void **ctx, char *err, size_t errlen);
/* service_open connects lockdown, starts a service and returns its session. */
int service_open(const char *udid, const char *service_name, void **session, int *sockfd,
                 char *err, size_t errlen);

/* service_tls_begin runs TLS on a StartService socket (no StartSession). */
int service_tls_begin(int fd, const pair_record *pr, void **ctx, char *err, size_t errlen);
int lockdown_tls_roundtrip(void *ctx, const char *body, size_t body_len, char **out, char *err,
                           size_t errlen);
void lockdown_tls_end(void *ctx);
/* Stream-style access for services that send several replies per request. */
int lockdown_tls_send(void *ctx, const char *body, size_t body_len, char *err, size_t errlen);
/* Raw TLS stream access for protocols with their own framing (AFC). */
int tls_raw_write(void *ctx, const void *buf, size_t len, char *err, size_t errlen);
int tls_raw_read_exact(void *ctx, void *buf, size_t len, char *err, size_t errlen);
int lockdown_tls_recv(void *ctx, char **out, size_t *out_len, char *err, size_t errlen);


#endif /* C11_IOS_INTERNAL_H */
