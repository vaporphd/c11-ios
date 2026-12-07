/*
 * c11-ios — src/tls_lockdown.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Lockdown over TLS. The device requires a client certificate: the identity
 * comes from the pairing record (HostCertificate + HostPrivateKey, both PEM),
 * and the server certificate is accepted because the device is already paired.
 */

#include <Security/SecIdentity.h>
#include <Security/SecItem.h>
#include <Security/SecKey.h>
#include <Security/SecureTransport.h>
#include <CoreFoundation/CoreFoundation.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "internal.h"

typedef struct {
    int fd;
} io_ref;

/* SecureTransport is not thread-safe: a read and a write on the same context
 * from different goroutines corrupt it (observed as SIGTRAP inside SSLRead).
 * Every SSL call takes this lock, and the socket is non-blocking so a waiting
 * reader never holds the lock while the peer is quiet. */
typedef struct {
    SSLContextRef ssl;
    int fd;
    pthread_mutex_t lock;
} tls_ctx;

static int wait_fd(int fd, short events) {
    struct pollfd p = {.fd = fd, .events = events};
    for (;;) {
        int r = poll(&p, 1, -1);
        if (r < 0 && errno == EINTR) {
            continue;
        }
        return r;
    }
}

static OSStatus ssl_read(SSLConnectionRef conn, void *data, size_t *len) {
    io_ref *io = (io_ref *)conn;
    size_t requested = *len;
    ssize_t n = read(io->fd, data, requested);
    if (n < 0) {
        *len = 0;
        return errSSLWouldBlock;
    }
    if (n == 0) {
        *len = 0;
        return errSSLClosedGraceful;
    }
    *len = (size_t)n;
    /* A short read is not success: SecureTransport expects WouldBlock so it
     * can call us again for the rest of the record. */
    return (size_t)n < requested ? errSSLWouldBlock : noErr;
}

static OSStatus ssl_write(SSLConnectionRef conn, const void *data, size_t *len) {
    io_ref *io = (io_ref *)conn;
    size_t requested = *len;
    ssize_t n = write(io->fd, data, requested);
    if (n <= 0) {
        *len = 0;
        return errSSLWouldBlock;
    }
    *len = (size_t)n;
    return (size_t)n < requested ? errSSLWouldBlock : noErr;
}

static char *pem_to_der(const char *pem, size_t *out_len) {
    const char *begin = strstr(pem, "-----BEGIN");
    if (begin == NULL) {
        return NULL;
    }
    const char *body = strchr(begin, '\n');
    const char *end = strstr(pem, "-----END");
    if (body == NULL || end == NULL || end <= body) {
        return NULL;
    }
    body++;
    size_t cap = (size_t)(end - body);
    char *b64 = malloc(cap + 1);
    if (b64 == NULL) {
        return NULL;
    }
    size_t n = 0;
    for (const char *p = body; p < end; p++) {
        if (*p != '\n' && *p != '\r' && *p != ' ') {
            b64[n++] = *p;
        }
    }
    b64[n] = 0;

    /* Base64 decode. */
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint8_t *out = malloc(n * 3 / 4 + 4);
    if (out == NULL) {
        free(b64);
        return NULL;
    }
    size_t o = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < n; i++) {
        const char *pos = strchr(tbl, b64[i]);
        if (pos == NULL) {
            continue;
        }
        acc = (acc << 6) | (uint32_t)(pos - tbl);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[o++] = (uint8_t)(acc >> bits);
        }
    }
    free(b64);
    *out_len = o;
    return (char *)out;
}

/* DER helpers: read one TLV at *p, return value pointer and length. */
static int der_next(const uint8_t **p, const uint8_t *end, uint8_t *tag, const uint8_t **val,
                    size_t *len) {
    if (*p + 2 > end) {
        return -1;
    }
    *tag = **p;
    (*p)++;
    size_t l = **p;
    (*p)++;
    if (l & 0x80) {
        size_t n = l & 0x7f;
        if (n == 0 || n > 4 || *p + n > end) {
            return -1;
        }
        l = 0;
        for (size_t i = 0; i < n; i++) {
            l = (l << 8) | **p;
            (*p)++;
        }
    }
    if (*p + l > end) {
        return -1;
    }
    *val = *p;
    *len = l;
    *p += l;
    return 0;
}

/* pkcs8_to_pkcs1 extracts the private key OCTET STRING from a PKCS#8 key. */
static int pkcs8_to_pkcs1(const uint8_t **data, size_t *len, const uint8_t **out, size_t *out_len) {
    const uint8_t *p = *data, *end = *data + *len;
    uint8_t tag;
    const uint8_t *val;
    size_t l;
    if (der_next(&p, end, &tag, &val, &l) != 0 || tag != 0x30) {
        return -1;
    }
    const uint8_t *seq = val, *seq_end = val + l;
    if (der_next(&seq, seq_end, &tag, &val, &l) != 0) { /* version */
        return -1;
    }
    if (der_next(&seq, seq_end, &tag, &val, &l) != 0 || tag != 0x30) { /* algorithm */
        return -1;
    }
    if (der_next(&seq, seq_end, &tag, &val, &l) != 0 || tag != 0x04) { /* octet string */
        return -1;
    }
    *out = val;
    *out_len = l;
    return 0;
}

static SecIdentityRef identity_from_pair(const pair_record *pr) {
    if (pr->host_cert_pem == NULL || pr->host_key_pem == NULL) {
        return NULL;
    }
    size_t cert_len = 0, key_len = 0;
    char *cert_der = pem_to_der(pr->host_cert_pem, &cert_len);
    char *key_der = pem_to_der(pr->host_key_pem, &key_len);
    if (cert_der == NULL || key_der == NULL) {
        free(cert_der);
        free(key_der);
        return NULL;
    }

    /* The pair record stores a PKCS#8 key; Security wants PKCS#1. */
    const uint8_t *key_ptr = (const uint8_t *)key_der;
    size_t key_use = key_len;
    const uint8_t *pkcs1 = NULL;
    size_t pkcs1_len = 0;
    if (pkcs8_to_pkcs1(&key_ptr, &key_use, &pkcs1, &pkcs1_len) == 0) {
        key_ptr = pkcs1;
        key_use = pkcs1_len;
    }

    CFDataRef cert_data =
        CFDataCreate(kCFAllocatorDefault, (const UInt8 *)cert_der, (CFIndex)cert_len);
    CFDataRef key_data = CFDataCreate(kCFAllocatorDefault, (const UInt8 *)key_ptr, (CFIndex)key_use);
    free(cert_der);
    free(key_der);
    if (cert_data == NULL || key_data == NULL) {
        if (cert_data) {
            CFRelease(cert_data);
        }
        if (key_data) {
            CFRelease(key_data);
        }
        return NULL;
    }
    SecCertificateRef cert = SecCertificateCreateWithData(kCFAllocatorDefault, cert_data);
    CFRelease(cert_data);

    const void *keys[] = {kSecAttrKeyType, kSecAttrKeyClass};
    const void *values[] = {kSecAttrKeyTypeRSA, kSecAttrKeyClassPrivate};
    CFDictionaryRef attrs = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 2,
                                               &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    CFErrorRef kerr = NULL;
    SecKeyRef key = SecKeyCreateWithData(key_data, attrs, &kerr);
    if (key == NULL) {
        CFStringRef desc = kerr ? CFErrorCopyDescription(kerr) : NULL;
        char buf[256] = {0};
        if (desc) {
            CFStringGetCString(desc, buf, sizeof(buf), kCFStringEncodingUTF8);
            CFRelease(desc);
        }
        fprintf(stderr, "tls: key create failed: %s\n", buf);
        if (kerr) {
            CFRelease(kerr);
        }
    }
    CFRelease(key_data);
    CFRelease(attrs);

    SecIdentityRef identity = NULL;
    if (cert != NULL && key != NULL) {
        identity = SecIdentityCreate(kCFAllocatorDefault, cert, key);
        if (identity == NULL) {
            fprintf(stderr, "tls: SecIdentityCreate failed\n");
        }
    }
    if (cert) {
        CFRelease(cert);
    }
    if (key) {
        CFRelease(key);
    }
    return identity;
}

static int ssl_session(int fd, const pair_record *pr, tls_ctx **out, char *err, size_t errlen) {
    SecIdentityRef identity = identity_from_pair(pr);
    if (identity == NULL) {
        snprintf(err, errlen, "tls: cannot build identity from pair record");
        return -1;
    }
    SSLContextRef ctx = SSLCreateContext(kCFAllocatorDefault, kSSLClientSide, kSSLStreamType);
    if (ctx == NULL) {
        CFRelease(identity);
        snprintf(err, errlen, "tls: SSLCreateContext");
        return -1;
    }
    /* Every context needs its own io_ref: services run concurrently and a
     * shared static pointer would point at the wrong socket. */
    io_ref *io = calloc(1, sizeof(*io));
    if (io == NULL) {
        CFRelease(ctx);
        CFRelease(identity);
        snprintf(err, errlen, "tls: out of memory");
        return -1;
    }
    io->fd = fd;
    /* A blocking read inside SSLRead would hold the context lock and starve
     * the writer on the same tunnel. */
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    SSLSetIOFuncs(ctx, ssl_read, ssl_write);
    SSLSetConnection(ctx, (SSLConnectionRef)io);
    CFArrayRef certs = CFArrayCreate(kCFAllocatorDefault, (const void **)&identity, 1,
                                     &kCFTypeArrayCallBacks);
    SSLSetCertificate(ctx, certs);
    CFRelease(certs);
    CFRelease(identity);
    /* Trust the root from the pair record; the device certificate is signed by
     * it. BreakOnServerAuth stays as a fallback for roots we cannot parse. */
    if (pr->root_cert_pem != NULL) {
        size_t root_len = 0;
        char *root_der = pem_to_der(pr->root_cert_pem, &root_len);
        if (root_der != NULL) {
            CFDataRef rd = CFDataCreate(kCFAllocatorDefault, (const UInt8 *)root_der, (CFIndex)root_len);
            free(root_der);
            if (rd != NULL) {
                SecCertificateRef root = SecCertificateCreateWithData(kCFAllocatorDefault, rd);
                CFRelease(rd);
                if (root != NULL) {
                    CFArrayRef roots = CFArrayCreate(kCFAllocatorDefault, (const void **)&root, 1,
                                                     &kCFTypeArrayCallBacks);
                    OSStatus tr = SSLSetTrustedRoots(ctx, roots, true);
                    if (getenv("C11_TLS_DEBUG")) {
                        fprintf(stderr, "tls: trusted roots set status %d\n", (int)tr);
                    }
                    CFRelease(roots);
                    CFRelease(root);
                }
            }
        }
    }
    SSLSetAllowsAnyRoot(ctx, true);
    SSLSetAllowsExpiredCerts(ctx, true);
    SSLSetSessionOption(ctx, kSSLSessionOptionBreakOnServerAuth, true);

    for (;;) {
        OSStatus status = SSLHandshake(ctx);
        if (status == noErr) {
            break;
        }
        if (status == errSSLServerAuthCompleted) {
            continue;
        }
        if (status == errSSLWouldBlock) {
            wait_fd(fd, POLLIN);
            continue;
        }
        snprintf(err, errlen, "tls: handshake failed (%d)", (int)status);
        SSLClose(ctx);
        CFRelease(ctx);
        free(io);
        return -1;
    }
    tls_ctx *t = calloc(1, sizeof(*t));
    if (t == NULL) {
        SSLClose(ctx);
        CFRelease(ctx);
        free(io);
        snprintf(err, errlen, "tls: out of memory");
        return -1;
    }
    t->ssl = ctx;
    t->fd = fd;
    pthread_mutex_init(&t->lock, NULL);
    *out = t;
    return 0;
}

static int ssl_write_all(tls_ctx *t, const uint8_t *buf, size_t len) {
    while (len > 0) {
        size_t n = len;
        pthread_mutex_lock(&t->lock);
        OSStatus status = SSLWrite(t->ssl, buf, len, &n);
        pthread_mutex_unlock(&t->lock);
        if (n > 0) {
            buf += n;
            len -= n;
        }
        if (status == noErr) {
            continue;
        }
        if (status == errSSLWouldBlock) {
            wait_fd(t->fd, POLLOUT);
            continue;
        }
        return -1;
    }
    return 0;
}

static int ssl_read_all(tls_ctx *t, uint8_t *buf, size_t len) {
    while (len > 0) {
        size_t n = len;
        pthread_mutex_lock(&t->lock);
        OSStatus status = SSLRead(t->ssl, buf, len, &n);
        pthread_mutex_unlock(&t->lock);
        if (n > 0) {
            buf += n;
            len -= n;
        }
        if (status == noErr) {
            continue;
        }
        if (status == errSSLWouldBlock) {
            if (n == 0) {
                wait_fd(t->fd, POLLIN);
            }
            continue;
        }
        if (getenv("C11_TLS_DEBUG")) {
            fprintf(stderr, "tls: read failed status=%d n=%zu errno=%d\n", (int)status, n, errno);
        }
        return -1;
    }
    return 0;
}

static int tls_request(tls_ctx *ctx, const char *body, size_t body_len, char **out,
                       char *err, size_t errlen) {
    uint8_t header[4] = {
        (uint8_t)(body_len >> 24), (uint8_t)(body_len >> 16),
        (uint8_t)(body_len >> 8), (uint8_t)body_len,
    };
    if (ssl_write_all(ctx, header, sizeof(header)) != 0 ||
        ssl_write_all(ctx, (const uint8_t *)body, body_len) != 0) {
        snprintf(err, errlen, "tls: write request");
        return -1;
    }
    if (ssl_read_all(ctx, header, sizeof(header)) != 0) {
        snprintf(err, errlen, "tls: read length");
        return -1;
    }
    uint32_t len = ((uint32_t)header[0] << 24) | ((uint32_t)header[1] << 16) |
                   ((uint32_t)header[2] << 8) | header[3];
    if (len == 0 || len > 8 * 1024 * 1024) {
        snprintf(err, errlen, "tls: bad response length %u", len);
        return -1;
    }
    char *payload = malloc(len);
    if (payload == NULL) {
        snprintf(err, errlen, "tls: out of memory");
        return -1;
    }
    if (ssl_read_all(ctx, (uint8_t *)payload, len) != 0) {
        snprintf(err, errlen, "tls: read payload");
        free(payload);
        return -1;
    }
    *out = payload;
    return 0;
}

static char *plist_string(CFDictionaryRef d, const char *key) {
    CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
    if (k == NULL) {
        return NULL;
    }
    CFTypeRef v = CFDictionaryGetValue(d, k);
    CFRelease(k);
    if (v == NULL || CFGetTypeID(v) != CFStringGetTypeID()) {
        return NULL;
    }
    CFIndex len = CFStringGetMaximumSizeForEncoding(CFStringGetLength((CFStringRef)v),
                                                    kCFStringEncodingUTF8) + 1;
    char *buf = calloc(1, (size_t)len);
    if (buf == NULL) {
        return NULL;
    }
    if (!CFStringGetCString((CFStringRef)v, buf, len, kCFStringEncodingUTF8)) {
        free(buf);
        return NULL;
    }
    return buf;
}

static int fd_request(int fd, const char *body, size_t body_len, char **out, char *err,
                      size_t errlen) {
    uint8_t header[4] = {
        (uint8_t)(body_len >> 24), (uint8_t)(body_len >> 16),
        (uint8_t)(body_len >> 8), (uint8_t)body_len,
    };
    size_t off = 0;
    while (off < sizeof(header)) {
        ssize_t n = write(fd, header + off, sizeof(header) - off);
        if (n <= 0) {
            snprintf(err, errlen, "lockdown: write length");
            return -1;
        }
        off += (size_t)n;
    }
    off = 0;
    while (off < body_len) {
        ssize_t n = write(fd, body + off, body_len - off);
        if (n <= 0) {
            snprintf(err, errlen, "lockdown: write body");
            return -1;
        }
        off += (size_t)n;
    }
    off = 0;
    while (off < sizeof(header)) {
        ssize_t n = read(fd, header + off, sizeof(header) - off);
        if (n <= 0) {
            snprintf(err, errlen, "lockdown: read length");
            return -1;
        }
        off += (size_t)n;
    }
    uint32_t len = ((uint32_t)header[0] << 24) | ((uint32_t)header[1] << 16) |
                   ((uint32_t)header[2] << 8) | header[3];
    if (len == 0 || len > 8 * 1024 * 1024) {
        snprintf(err, errlen, "lockdown: bad response length %u", len);
        return -1;
    }
    char *payload = malloc(len);
    if (payload == NULL) {
        snprintf(err, errlen, "lockdown: out of memory");
        return -1;
    }
    off = 0;
    while (off < len) {
        ssize_t n = read(fd, payload + off, len - off);
        if (n <= 0) {
            snprintf(err, errlen, "lockdown: read payload");
            free(payload);
            return -1;
        }
        off += (size_t)n;
    }
    *out = payload;
    return 0;
}

/* plist_bool reads a boolean key from a plist payload. */
static bool plist_bool(const char *payload, const char *key) {
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, (const UInt8 *)payload,
                                  (CFIndex)strlen(payload));
    if (data == NULL) {
        return false;
    }
    CFPropertyListRef plist =
        CFPropertyListCreateWithData(kCFAllocatorDefault, data, 0, NULL, NULL);
    CFRelease(data);
    if (plist == NULL || CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        if (plist) {
            CFRelease(plist);
        }
        return false;
    }
    CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
    CFTypeRef v = k ? CFDictionaryGetValue((CFDictionaryRef)plist, k) : NULL;
    bool result = v != NULL && CFGetTypeID(v) == CFBooleanGetTypeID() &&
                  CFBooleanGetValue((CFBooleanRef)v);
    if (k) {
        CFRelease(k);
    }
    CFRelease(plist);
    return result;
}

int service_tls_begin(int fd, const pair_record *pr, void **ctx_out, char *err, size_t errlen) {
    *ctx_out = NULL;
    tls_ctx *ctx = NULL;
    if (ssl_session(fd, pr, &ctx, err, errlen) != 0) {
        return C11_IOS_ERR_IO;
    }
    *ctx_out = (void *)ctx;
    return C11_IOS_OK;
}

int lockdown_tls_begin(int fd, const pair_record *pr, void **ctx_out, char *err, size_t errlen) {
    *ctx_out = NULL;
    char body[1024];
    int n = snprintf(body, sizeof(body),
                     "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                     "<plist version=\"1.0\"><dict>"
                     "<key>Label</key><string>c11-ios</string>"
                     "<key>ProtocolVersion</key><string>2</string>"
                     "<key>Request</key><string>StartSession</string>"
                     "<key>HostID</key><string>%s</string>"
                     "<key>SystemBUID</key><string>%s</string>"
                     "</dict></plist>",
                     pr->host_id, pr->system_buid ? pr->system_buid : "");
    char *reply = NULL;
    if (fd_request(fd, body, (size_t)n, &reply, err, errlen) != 0) {
        return C11_IOS_ERR_PROTOCOL;
    }
    bool need_tls = plist_bool(reply, "EnableSessionSSL");
    free(reply);
    if (!need_tls) {
        snprintf(err, errlen, "lockdown: device did not enable TLS");
        return C11_IOS_ERR_PROTOCOL;
    }
    tls_ctx *ctx = NULL;
    if (ssl_session(fd, pr, &ctx, err, errlen) != 0) {
        return C11_IOS_ERR_IO;
    }
    *ctx_out = (void *)ctx;
    return C11_IOS_OK;
}

int lockdown_tls_roundtrip(void *vctx, const char *body, size_t body_len, char **out, char *err,
                           size_t errlen) {
    tls_ctx *ctx = (tls_ctx *)vctx;
    if (tls_request(ctx, body, body_len, out, err, errlen) != 0) {
        return C11_IOS_ERR_PROTOCOL;
    }
    return C11_IOS_OK;
}

int tls_raw_write(void *vctx, const void *buf, size_t len, char *err, size_t errlen) {
    if (ssl_write_all((tls_ctx *)vctx, (const uint8_t *)buf, len) != 0) {
        snprintf(err, errlen, "tls: raw write");
        return -1;
    }
    return 0;
}

int tls_raw_read_exact(void *vctx, void *buf, size_t len, char *err, size_t errlen) {
    if (ssl_read_all((tls_ctx *)vctx, (uint8_t *)buf, len) != 0) {
        snprintf(err, errlen, "tls: raw read");
        return -1;
    }
    return 0;
}

int lockdown_tls_send(void *vctx, const char *body, size_t body_len, char *err, size_t errlen) {
    tls_ctx *ctx = (tls_ctx *)vctx;
    uint8_t header[4] = {
        (uint8_t)(body_len >> 24), (uint8_t)(body_len >> 16),
        (uint8_t)(body_len >> 8), (uint8_t)body_len,
    };
    if (ssl_write_all(ctx, header, sizeof(header)) != 0 ||
        ssl_write_all(ctx, (const uint8_t *)body, body_len) != 0) {
        snprintf(err, errlen, "tls: write request");
        return -1;
    }
    return 0;
}

int lockdown_tls_recv(void *vctx, char **out, size_t *out_len, char *err, size_t errlen) {
    tls_ctx *ctx = (tls_ctx *)vctx;
    uint8_t header[4];
    if (ssl_read_all(ctx, header, sizeof(header)) != 0) {
        snprintf(err, errlen, "tls: read length");
        return -1;
    }
    uint32_t len = ((uint32_t)header[0] << 24) | ((uint32_t)header[1] << 16) |
                   ((uint32_t)header[2] << 8) | header[3];
    if (len == 0 || len > 8 * 1024 * 1024) {
        snprintf(err, errlen, "tls: bad response length %u", len);
        return -1;
    }
    char *payload = malloc(len + 1);
    if (payload == NULL) {
        snprintf(err, errlen, "tls: out of memory");
        return -1;
    }
    if (ssl_read_all(ctx, (uint8_t *)payload, len) != 0) {
        snprintf(err, errlen, "tls: read payload");
        free(payload);
        return -1;
    }
    payload[len] = 0;
    *out = payload;
    *out_len = len;
    return 0;
}

void lockdown_tls_end(void *vctx) {
    if (vctx == NULL) {
        return;
    }
    tls_ctx *ctx = (tls_ctx *)vctx;
    SSLConnectionRef conn = NULL;
    SSLGetConnection(ctx->ssl, &conn);
    pthread_mutex_lock(&ctx->lock);
    SSLClose(ctx->ssl);
    pthread_mutex_unlock(&ctx->lock);
    CFRelease(ctx->ssl);
    free((void *)conn);
    pthread_mutex_destroy(&ctx->lock);
    free(ctx);
}

int lockdown_tls_query(int fd, const pair_record *pr, const char *key, char **out, char *err,
                       size_t errlen) {
    *out = NULL;

    /* StartSession runs in plaintext; the device then asks to switch to TLS. */
    char body[1024];
    int n = snprintf(body, sizeof(body),
                     "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                     "<plist version=\"1.0\"><dict>"
                     "<key>Label</key><string>c11-ios</string>"
                     "<key>ProtocolVersion</key><string>2</string>"
                     "<key>Request</key><string>StartSession</string>"
                     "<key>HostID</key><string>%s</string>"
                     "<key>SystemBUID</key><string>%s</string>"
                     "</dict></plist>",
                     pr->host_id, pr->system_buid ? pr->system_buid : "");
    char *session_reply = NULL;
    if (fd_request(fd, body, (size_t)n, &session_reply, err, errlen) != 0) {
        return C11_IOS_ERR_PROTOCOL;
    }
    bool need_tls = plist_bool(session_reply, "EnableSessionSSL");
    free(session_reply);
    if (!need_tls) {
        snprintf(err, errlen, "lockdown: device did not enable TLS");
        return C11_IOS_ERR_PROTOCOL;
    }

    tls_ctx *ctx = NULL;
    if (ssl_session(fd, pr, &ctx, err, errlen) != 0) {
        return C11_IOS_ERR_IO;
    }

    n = snprintf(body, sizeof(body),
                 "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                 "<plist version=\"1.0\"><dict>"
                 "<key>Label</key><string>c11-ios</string>"
                 "<key>Request</key><string>GetValue</string>"
                 "<key>Key</key><string>%s</string>"
                 "</dict></plist>",
                 key);
    char *payload = NULL;
    if (tls_request(ctx, body, (size_t)n, &payload, err, errlen) != 0) {
        SSLClose(ctx->ssl);
        CFRelease(ctx->ssl);
        free(ctx);
        return C11_IOS_ERR_PROTOCOL;
    }
    SSLClose(ctx->ssl);
    CFRelease(ctx->ssl);
    free(ctx);

    /* Reuse the plist helpers on the reply. */
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, (const UInt8 *)payload, (CFIndex)strlen(payload));
    free(payload);
    CFPropertyListRef plist = data ? CFPropertyListCreateWithData(kCFAllocatorDefault, data, 0, NULL, NULL) : NULL;
    if (data) {
        CFRelease(data);
    }
    if (plist == NULL || CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        if (plist) {
            CFRelease(plist);
        }
        snprintf(err, errlen, "tls: response is not a plist");
        return C11_IOS_ERR_PROTOCOL;
    }
    char *errtxt = plist_string((CFDictionaryRef)plist, "Error");
    char *value = plist_string((CFDictionaryRef)plist, "Value");
    CFRelease(plist);
    if (errtxt != NULL) {
        snprintf(err, errlen, "lockdown: %s", errtxt);
        free(errtxt);
        free(value);
        return C11_IOS_ERR_PROTOCOL;
    }
    if (value == NULL) {
        snprintf(err, errlen, "lockdown: result has no string value");
        return C11_IOS_ERR_PROTOCOL;
    }
    *out = value;
    return C11_IOS_OK;
}
