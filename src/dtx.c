/*
 * c11-ios — src/dtx.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * A small DTX client. Wire format: a 32-byte fragment header, a 16-byte
 * payload header, then auxiliary arguments and the payload. Auxiliary
 * arguments are primitive values; DISPATCH payloads are NSKeyedArchiver
 * archives of the selector name.
 */

#include "dtx.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <CoreFoundation/CoreFoundation.h>

#define DTX_MAGIC 0x1f3d5b79u
#define DTX_FRAGMENT_HEADER 32
#define DTX_PAYLOAD_HEADER 16
#define DTX_MSG_OK 0
#define DTX_MSG_DATA 1
#define DTX_MSG_DISPATCH 2
#define DTX_MSG_OBJECT 3
#define DTX_MSG_ERROR 4
#define DTX_FLAG_EXPECTS_REPLY 1u
#define DTX_MAX_MESSAGE (16 * 1024 * 1024)

struct dtx_conn {
    int fd;
    uint32_t next_id;
};

typedef struct {
    uint32_t identifier;
    uint32_t conversation;
    int32_t channel;
    uint32_t transport_flags;
    uint8_t type;
    uint8_t *body;
    size_t body_len;
    size_t aux_size;
} dtx_message;

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void put_le64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

static uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int read_all(int fd, void *buf, size_t len) {
    uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* --------------------------------------------------------------- */
/* RSD check-in (the plist exchange lockdown-style services expect) */
/* --------------------------------------------------------------- */

static int read_plist_frame(int fd, CFPropertyListRef *out, char *err, size_t errlen) {
    uint8_t header[4];
    if (read_all(fd, header, sizeof(header)) != 0) {
        snprintf(err, errlen, "dtx: read plist length: %s", strerror(errno));
        return -1;
    }
    size_t len = ((size_t)header[0] << 24) | ((size_t)header[1] << 16) | ((size_t)header[2] << 8) |
                 header[3];
    if (len == 0 || len > 4 * 1024 * 1024) {
        snprintf(err, errlen, "dtx: bad plist length %zu", len);
        return -1;
    }
    uint8_t *payload = malloc(len);
    if (payload == NULL) {
        return -1;
    }
    if (read_all(fd, payload, len) != 0) {
        snprintf(err, errlen, "dtx: read plist payload");
        free(payload);
        return -1;
    }
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, payload, (CFIndex)len);
    free(payload);
    if (data == NULL) {
        return -1;
    }
    CFPropertyListRef plist = CFPropertyListCreateWithData(kCFAllocatorDefault, data, 0, NULL, NULL);
    CFRelease(data);
    if (plist == NULL) {
        snprintf(err, errlen, "dtx: reply is not a plist");
        return -1;
    }
    *out = plist;
    return 0;
}

static int plist_request_is(CFPropertyListRef plist, CFStringRef expected) {
    if (plist == NULL || CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        return 0;
    }
    CFStringRef got = CFDictionaryGetValue((CFDictionaryRef)plist, CFSTR("Request"));
    return got != NULL && CFGetTypeID(got) == CFStringGetTypeID() &&
           CFStringCompare(got, expected, 0) == kCFCompareEqualTo;
}

/* The shim services answer the check-in with two framed plists: RSDCheckin and
 * StartService. Both must be consumed before the DTX stream starts. */
int dtx_rsd_checkin(int fd, char *err, size_t errlen) {
    CFMutableDictionaryRef dict = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                                                           &kCFTypeDictionaryKeyCallBacks,
                                                           &kCFTypeDictionaryValueCallBacks);
    if (dict == NULL) {
        snprintf(err, errlen, "dtx: out of memory");
        return -1;
    }
    CFDictionarySetValue(dict, CFSTR("Label"), CFSTR("c11-ios"));
    CFDictionarySetValue(dict, CFSTR("ProtocolVersion"), CFSTR("2"));
    CFDictionarySetValue(dict, CFSTR("Request"), CFSTR("RSDCheckin"));

    CFDataRef xml = CFPropertyListCreateData(kCFAllocatorDefault, dict, kCFPropertyListXMLFormat_v1_0,
                                             0, NULL);
    CFRelease(dict);
    if (xml == NULL) {
        snprintf(err, errlen, "dtx: cannot build the check-in plist");
        return -1;
    }
    CFIndex len = CFDataGetLength(xml);
    uint8_t header[4] = {(uint8_t)(len >> 24), (uint8_t)(len >> 16), (uint8_t)(len >> 8), (uint8_t)len};
    int rc = -1;
    if (write_all(fd, header, sizeof(header)) != 0 ||
        write_all(fd, CFDataGetBytePtr(xml), (size_t)len) != 0) {
        snprintf(err, errlen, "dtx: write check-in: %s", strerror(errno));
        CFRelease(xml);
        return -1;
    }
    CFRelease(xml);

    CFPropertyListRef reply = NULL;
    if (read_plist_frame(fd, &reply, err, errlen) != 0) {
        return -1;
    }
    if (!plist_request_is(reply, CFSTR("RSDCheckin"))) {
        snprintf(err, errlen, "dtx: unexpected check-in reply");
        CFRelease(reply);
        return -1;
    }
    CFRelease(reply);

    reply = NULL;
    if (read_plist_frame(fd, &reply, err, errlen) != 0) {
        return -1;
    }
    if (!plist_request_is(reply, CFSTR("StartService"))) {
        snprintf(err, errlen, "dtx: unexpected StartService reply");
    } else {
        CFStringRef error = CFDictionaryGetValue((CFDictionaryRef)reply, CFSTR("Error"));
        if (error != NULL) {
            char text[256] = {0};
            if (CFGetTypeID(error) == CFStringGetTypeID()) {
                CFStringGetCString(error, text, sizeof(text), kCFStringEncodingUTF8);
            }
            snprintf(err, errlen, "dtx: StartService: %s", text[0] ? text : "failed");
        } else {
            rc = 0;
        }
    }
    CFRelease(reply);
    return rc;
}

/* --------------------------------------------------------------- */
/* Message IO                                                      */
/* --------------------------------------------------------------- */

static void message_free(dtx_message *m) {
    free(m->body);
    memset(m, 0, sizeof(*m));
}

static int read_fragment(dtx_conn *conn, dtx_message *m, char *err, size_t errlen) {
    uint8_t header[DTX_FRAGMENT_HEADER];
    if (read_all(conn->fd, header, sizeof(header)) != 0) {
        snprintf(err, errlen, "dtx: read fragment header: %s", strerror(errno));
        return -1;
    }
    if (get_le32(header) != DTX_MAGIC) {
        snprintf(err, errlen, "dtx: bad fragment magic");
        return -1;
    }
    uint32_t header_size = get_le32(header + 4);
    uint16_t index = (uint16_t)(header[8] | (header[9] << 8));
    uint16_t count = (uint16_t)(header[10] | (header[11] << 8));
    uint32_t data_size = get_le32(header + 12);
    uint32_t identifier = get_le32(header + 16);
    uint32_t conversation = get_le32(header + 20);
    int32_t channel = (int32_t)get_le32(header + 24);
    uint32_t flags = get_le32(header + 28);

    if (header_size > DTX_FRAGMENT_HEADER) {
        uint8_t skip[256];
        size_t left = header_size - DTX_FRAGMENT_HEADER;
        while (left > 0) {
            size_t chunk = left < sizeof(skip) ? left : sizeof(skip);
            if (read_all(conn->fd, skip, chunk) != 0) {
                snprintf(err, errlen, "dtx: read extended header");
                return -1;
            }
            left -= chunk;
        }
    }
    if (data_size > DTX_MAX_MESSAGE || count == 0 || index >= count) {
        snprintf(err, errlen, "dtx: bad fragment size");
        return -1;
    }
    uint8_t *body = NULL;
    size_t body_len = 0;
    if (index == 0 && count > 1) {
        /* The first fragment of a multi-fragment message declares the total
         * assembled size and carries no body bytes. */
        body = malloc(data_size ? data_size : 1);
        if (body == NULL) {
            return -1;
        }
        for (uint16_t next = 1; next < count; next++) {
            uint8_t fh[DTX_FRAGMENT_HEADER];
            if (read_all(conn->fd, fh, sizeof(fh)) != 0 || get_le32(fh) != DTX_MAGIC) {
                snprintf(err, errlen, "dtx: read continuation fragment");
                free(body);
                return -1;
            }
            uint32_t fh_size = get_le32(fh + 4);
            uint32_t fsize = get_le32(fh + 12);
            if (fh_size > DTX_FRAGMENT_HEADER) {
                uint8_t skip[256];
                size_t left = fh_size - DTX_FRAGMENT_HEADER;
                while (left > 0) {
                    size_t chunk = left < sizeof(skip) ? left : sizeof(skip);
                    if (read_all(conn->fd, skip, chunk) != 0) {
                        snprintf(err, errlen, "dtx: read extended header");
                        free(body);
                        return -1;
                    }
                    left -= chunk;
                }
            }
            if (body_len + fsize > data_size) {
                snprintf(err, errlen, "dtx: fragment exceeds the declared size");
                free(body);
                return -1;
            }
            if (read_all(conn->fd, body + body_len, fsize) != 0) {
                snprintf(err, errlen, "dtx: read continuation body");
                free(body);
                return -1;
            }
            body_len += fsize;
        }
        if (body_len != data_size) {
            snprintf(err, errlen, "dtx: incomplete multi-fragment message");
            free(body);
            return -1;
        }
    } else {
        body = malloc(data_size ? data_size : 1);
        if (body == NULL) {
            return -1;
        }
        if (read_all(conn->fd, body, data_size) != 0) {
            snprintf(err, errlen, "dtx: read fragment body");
            free(body);
            return -1;
        }
        body_len = data_size;
    }
    if (body_len < DTX_PAYLOAD_HEADER) {
        free(body);
        snprintf(err, errlen, "dtx: short payload");
        return -1;
    }
    uint32_t aux_size = get_le32(body + 4);
    uint32_t total_size = get_le32(body + 8);
    if (aux_size > total_size || (size_t)total_size > body_len - DTX_PAYLOAD_HEADER) {
        free(body);
        snprintf(err, errlen, "dtx: inconsistent payload sizes");
        return -1;
    }
    m->identifier = identifier;
    m->conversation = conversation;
    m->channel = channel;
    m->transport_flags = flags;
    m->type = body[0];
    m->body = body;
    m->body_len = body_len;
    m->aux_size = aux_size;
    return 0;
}

static int send_message(dtx_conn *conn, uint8_t type, int channel, uint32_t identifier,
                        uint32_t conversation, uint32_t transport_flags, const uint8_t *aux,
                        size_t aux_len, const uint8_t *payload, size_t payload_len) {
    uint8_t header[DTX_FRAGMENT_HEADER];
    memset(header, 0, sizeof(header));
    put_le32(header, DTX_MAGIC);
    put_le32(header + 4, DTX_FRAGMENT_HEADER);
    header[8] = 0; /* index */
    header[10] = 1; /* count */
    uint32_t data_size = (uint32_t)(DTX_PAYLOAD_HEADER + aux_len + payload_len);
    put_le32(header + 12, data_size);
    put_le32(header + 16, identifier);
    put_le32(header + 20, conversation);
    int32_t wire_channel = (conversation % 2 == 0) ? channel : -channel;
    put_le32(header + 24, (uint32_t)wire_channel);
    put_le32(header + 28, transport_flags);

    uint8_t payload_header[DTX_PAYLOAD_HEADER];
    memset(payload_header, 0, sizeof(payload_header));
    payload_header[0] = type;
    put_le32(payload_header + 4, (uint32_t)aux_len);
    put_le32(payload_header + 8, (uint32_t)(aux_len + payload_len));

    if (write_all(conn->fd, header, sizeof(header)) != 0 ||
        write_all(conn->fd, payload_header, sizeof(payload_header)) != 0 ||
        (aux_len > 0 && write_all(conn->fd, aux, aux_len) != 0) ||
        (payload_len > 0 && write_all(conn->fd, payload, payload_len) != 0)) {
        return -1;
    }
    return 0;
}

/* Primitive auxiliary arguments: a PrimitiveDictionary keyed by NULL. */
typedef struct {
    uint8_t *p;
    size_t len;
    size_t cap;
    int ok;
} aux_builder;

static void aux_bytes(aux_builder *b, const void *data, size_t n) {
    if (!b->ok || b->len + n > b->cap) {
        b->ok = 0;
        return;
    }
    memcpy(b->p + b->len, data, n);
    b->len += n;
}

static void aux_u32(aux_builder *b, uint32_t v) {
    uint8_t tmp[4];
    put_le32(tmp, v);
    aux_bytes(b, tmp, 4);
}

static void aux_u64(aux_builder *b, uint64_t v) {
    uint8_t tmp[8];
    put_le64(tmp, v);
    aux_bytes(b, tmp, 8);
}

static void aux_null_key(aux_builder *b) {
    aux_u32(b, 10); /* PrimitiveNull */
}

static void aux_arg(aux_builder *b, const dtx_arg *arg) {
    switch (arg->kind) {
    case DTX_ARG_INT32:
        aux_null_key(b);
        aux_u32(b, 3); /* PrimitiveInt32 */
        aux_u32(b, (uint32_t)arg->integer);
        break;
    case DTX_ARG_INT64:
        aux_null_key(b);
        aux_u32(b, 6); /* PrimitiveInt64 */
        aux_u64(b, (uint64_t)arg->integer);
        break;
    case DTX_ARG_BYTES:
        aux_null_key(b);
        aux_u32(b, 2); /* PrimitiveBuffer */
        aux_u32(b, (uint32_t)arg->bytes_len);
        aux_bytes(b, arg->bytes, arg->bytes_len);
        break;
    case DTX_ARG_STRING: {
        uint8_t archive[1024];
        size_t n = bpl_archive_string(arg->string, archive, sizeof(archive));
        if (n == 0) {
            b->ok = 0;
            return;
        }
        aux_null_key(b);
        aux_u32(b, 2); /* PrimitiveBuffer */
        aux_u32(b, (uint32_t)n);
        aux_bytes(b, archive, n);
        break;
    }
    }
}

static size_t build_aux(const dtx_arg *args, size_t count, uint8_t *out, size_t cap) {
    aux_builder b = {.p = out, .len = 16, .cap = cap, .ok = 1};
    if (b.len > b.cap) {
        return 0;
    }
    for (size_t i = 0; i < count; i++) {
        aux_arg(&b, &args[i]);
    }
    if (!b.ok) {
        return 0;
    }
    put_le32(out, 0x1f0); /* PrimitiveDictionary with default flags */
    put_le32(out + 4, 0);
    put_le64(out + 8, b.len - 16);
    return b.len;
}

static int send_dispatch(dtx_conn *conn, int channel, const char *selector, const dtx_arg *args,
                         size_t arg_count, int expects_reply, uint32_t *out_id) {
    uint8_t payload[1024];
    size_t payload_len = bpl_archive_string(selector, payload, sizeof(payload));
    uint8_t aux[8192];
    size_t aux_len = build_aux(args, arg_count, aux, sizeof(aux));
    if (payload_len == 0 || (arg_count > 0 && aux_len == 0)) {
        return -1;
    }
    uint32_t id = conn->next_id++;
    if (out_id != NULL) {
        *out_id = id;
    }
    return send_message(conn, DTX_MSG_DISPATCH, channel, id, 0,
                        expects_reply ? DTX_FLAG_EXPECTS_REPLY : 0, aux, aux_len, payload,
                        payload_len);
}

/* Replies to device-initiated requests keep the channel and bump the
 * conversation index. */
static int reply_ok(dtx_conn *conn, const dtx_message *request) {
    return send_message(conn, DTX_MSG_OK, request->channel, request->identifier,
                        request->conversation + 1, 0, NULL, 0, NULL, 0);
}

/* Reads messages until the reply to want_id arrives, answering device
 * notifications on the way. */
static int pump(dtx_conn *conn, uint32_t want_id, dtx_message *reply, char *err, size_t errlen) {
    for (;;) {
        dtx_message m = {0};
        if (read_fragment(conn, &m, err, errlen) != 0) {
            return -1;
        }
        if (m.conversation != 0 && m.identifier == want_id &&
            (m.type == DTX_MSG_OK || m.type == DTX_MSG_OBJECT || m.type == DTX_MSG_ERROR)) {
            *reply = m;
            return 0;
        }
        if (m.type == DTX_MSG_DISPATCH && m.conversation == 0) {
            (void)reply_ok(conn, &m);
        }
        message_free(&m);
    }
}

/* NSKeyedArchiver archive of the DTX capability dictionary. Built with
 * explicit references so the class metadata and UIDs are preserved. */
static size_t build_capabilities(uint8_t *out, size_t cap) {
    bpl_obj *null_obj = bpl_string("$null");
    bpl_obj *key_block = bpl_string("com.apple.private.DTXBlockCompression");
    bpl_obj *key_conn = bpl_string("com.apple.private.DTXConnection");
    bpl_obj *val_block = bpl_int(0);
    bpl_obj *val_conn = bpl_int(1);
    bpl_obj **classes = calloc(1, sizeof(bpl_obj *));
    if (classes == NULL) {
        return 0;
    }
    classes[0] = bpl_string("NSDictionary");
    bpl_obj *classes_array = bpl_array(classes, 1);
    char **meta_keys = calloc(2, sizeof(char *));
    bpl_obj **meta_vals = calloc(2, sizeof(bpl_obj *));
    meta_keys[0] = strdup("$classes");
    meta_vals[0] = classes_array;
    meta_keys[1] = strdup("$classname");
    meta_vals[1] = bpl_string("NSDictionary");
    bpl_obj *meta = bpl_dict(meta_keys, meta_vals, 2);

    bpl_obj **keys = calloc(2, sizeof(bpl_obj *));
    bpl_obj **values = calloc(2, sizeof(bpl_obj *));
    keys[0] = bpl_uid(3);
    keys[1] = bpl_uid(5);
    values[0] = bpl_uid(4);
    values[1] = bpl_uid(6);
    char **dict_keys = calloc(3, sizeof(char *));
    bpl_obj **dict_vals = calloc(3, sizeof(bpl_obj *));
    dict_keys[0] = strdup("$class");
    dict_vals[0] = bpl_uid(2);
    dict_keys[1] = strdup("NS.keys");
    dict_vals[1] = bpl_array(keys, 2);
    dict_keys[2] = strdup("NS.objects");
    dict_vals[2] = bpl_array(values, 2);
    bpl_obj *caps_dict = bpl_dict(dict_keys, dict_vals, 3);

    bpl_obj **objects = calloc(7, sizeof(bpl_obj *));
    objects[0] = null_obj;
    objects[1] = caps_dict;
    objects[2] = meta;
    objects[3] = key_block;
    objects[4] = val_block;
    objects[5] = key_conn;
    objects[6] = val_conn;
    bpl_obj *objects_array = bpl_array(objects, 7);

    char **top_keys = calloc(1, sizeof(char *));
    bpl_obj **top_vals = calloc(1, sizeof(bpl_obj *));
    top_keys[0] = strdup("root");
    top_vals[0] = bpl_uid(1);
    bpl_obj *top = bpl_dict(top_keys, top_vals, 1);

    char **root_keys = calloc(4, sizeof(char *));
    bpl_obj **root_vals = calloc(4, sizeof(bpl_obj *));
    root_keys[0] = strdup("$archiver");
    root_vals[0] = bpl_string("NSKeyedArchiver");
    root_keys[1] = strdup("$objects");
    root_vals[1] = objects_array;
    root_keys[2] = strdup("$top");
    root_vals[2] = top;
    root_keys[3] = strdup("$version");
    root_vals[3] = bpl_int(100000);
    bpl_obj *root = bpl_dict(root_keys, root_vals, 4);
    if (root == NULL) {
        return 0;
    }
    size_t n = bpl_encode(root, out, cap);
    bpl_free(root);
    return n;
}

/* Announce our DTX capabilities; the device answers with its own, which the
 * pump replies to. */
static int dtx_handshake(dtx_conn *conn, char *err, size_t errlen) {
    uint8_t archive[4096];
    size_t n = build_capabilities(archive, sizeof(archive));
    if (n == 0) {
        snprintf(err, errlen, "dtx: cannot build capabilities");
        return -1;
    }
    dtx_arg arg = {.kind = DTX_ARG_BYTES, .bytes = archive, .bytes_len = n};
    uint32_t id = 0;
    if (send_dispatch(conn, 0, "_notifyOfPublishedCapabilities:", &arg, 1, 1, &id) != 0) {
        snprintf(err, errlen, "dtx: send capabilities");
        return -1;
    }
    dtx_message reply = {0};
    if (pump(conn, id, &reply, err, errlen) != 0) {
        return -1;
    }
    int ok = reply.type == DTX_MSG_OK;
    if (!ok) {
        const char *detail = NULL;
        if (reply.type == DTX_MSG_ERROR || reply.type == DTX_MSG_OBJECT) {
            const uint8_t *payload = reply.body + DTX_PAYLOAD_HEADER + reply.aux_size;
            size_t total = (size_t)get_le32(reply.body + 8);
            size_t len = total >= reply.aux_size ? total - reply.aux_size : 0;
            bpl_value *archive_value = bpl_decode(payload, len);
            bpl_value *error = archive_value ? bpl_unarchive(archive_value) : NULL;
            const bpl_value *info = error ? bpl_dict_get(error, "NSUserInfo") : NULL;
            const bpl_value *msg = info ? bpl_dict_get(info, "NSLocalizedDescription") : NULL;
            if (msg != NULL && msg->kind == BPL_STRING) {
                detail = msg->string;
            }
            snprintf(err, errlen, "dtx: capability handshake failed (type %u, id %u)%s%s",
                     reply.type, reply.identifier, detail ? ": " : "",
                     detail ? detail : "");
            bpl_value_free(error);
            bpl_value_free(archive_value);
        } else {
            snprintf(err, errlen, "dtx: capability handshake failed (type %u, id %u)",
                     reply.type, reply.identifier);
        }
    }
    message_free(&reply);
    return ok ? 0 : -1;
}

/* --------------------------------------------------------------- */
/* Incoming messages                                               */
/* --------------------------------------------------------------- */

static bpl_value *primitive_value(const uint8_t **p, const uint8_t *end);

static bpl_value *string_value(const uint8_t *data, size_t len) {
    bpl_value *v = calloc(1, sizeof(*v));
    if (v == NULL) {
        return NULL;
    }
    v->kind = BPL_STRING;
    v->string = malloc(len + 1);
    if (v->string == NULL) {
        free(v);
        return NULL;
    }
    memcpy(v->string, data, len);
    v->string[len] = 0;
    return v;
}

static bpl_value *integer_value(int64_t value) {
    bpl_value *v = calloc(1, sizeof(*v));
    if (v != NULL) {
        v->kind = BPL_INT;
        v->integer = value;
    }
    return v;
}

static bpl_value *primitive_value(const uint8_t **p, const uint8_t *end) {
    if (*p + 4 > end) {
        return NULL;
    }
    uint32_t tag = get_le32(*p);
    *p += 4;
    switch (tag & 0xff) {
    case 10:
        return NULL; /* NULL: no value */
    case 1: {
        if (*p + 4 > end) {
            return NULL;
        }
        uint32_t n = get_le32(*p);
        *p += 4;
        if (*p + n > end) {
            return NULL;
        }
        bpl_value *v = string_value(*p, n);
        *p += n;
        return v;
    }
    case 2: {
        if (*p + 4 > end) {
            return NULL;
        }
        uint32_t n = get_le32(*p);
        *p += 4;
        if (*p + n > end) {
            return NULL;
        }
        bpl_value *v = NULL;
        if (n > 0) {
            bpl_value *archive = bpl_decode(*p, n);
            if (archive != NULL) {
                v = bpl_unarchive(archive);
                bpl_value_free(archive);
            }
        }
        *p += n;
        return v;
    }
    case 3: {
        if (*p + 4 > end) {
            return NULL;
        }
        int32_t n = (int32_t)get_le32(*p);
        *p += 4;
        return integer_value(n);
    }
    case 6: {
        if (*p + 8 > end) {
            return NULL;
        }
        uint64_t n = 0;
        for (int i = 7; i >= 0; i--) {
            n = (n << 8) | (*p)[i];
        }
        *p += 8;
        return integer_value((int64_t)n);
    }
    case 9: {
        if (*p + 8 > end) {
            return NULL;
        }
        *p += 8;
        return NULL;
    }
    case 0xf0: {
        /* Nested dictionary: skip its 8-byte length header and body. */
        if (*p + 12 > end) {
            return NULL;
        }
        uint64_t body = 0;
        for (int i = 7; i >= 0; i--) {
            body = (body << 8) | (*p)[4 + i];
        }
        *p += 12;
        if (*p + body > end) {
            return NULL;
        }
        *p += body;
        return NULL;
    }
    default:
        return NULL;
    }
}

static size_t parse_args(const uint8_t *aux, size_t len, bpl_value **out, size_t max) {
    if (len < 16) {
        return 0;
    }
    size_t count = 0;
    const uint8_t *p = aux + 16;
    const uint8_t *end = aux + len;
    while (p < end && count < max) {
        bpl_value *key = primitive_value(&p, end);
        bpl_value_free(key);
        if (p >= end) {
            break;
        }
        bpl_value *value = primitive_value(&p, end);
        if (value != NULL) {
            out[count++] = value;
        }
    }
    return count;
}

static bpl_value *message_selector(const dtx_message *m) {
    size_t total = (size_t)get_le32(m->body + 8);
    if (total < m->aux_size) {
        return NULL;
    }
    const uint8_t *payload = m->body + DTX_PAYLOAD_HEADER + m->aux_size;
    size_t payload_len = total - m->aux_size;
    bpl_value *archive = bpl_decode(payload, payload_len);
    bpl_value *root = archive ? bpl_archive_root(archive) : NULL;
    bpl_value *selector = NULL;
    if (root != NULL && root->kind == BPL_STRING) {
        selector = string_value((const uint8_t *)root->string, strlen(root->string));
    }
    bpl_value_free(archive);
    return selector;
}

int dtx_send(dtx_conn *conn, int channel, const char *selector, const dtx_arg *args,
             size_t arg_count, char *err, size_t errlen) {
    if (send_dispatch(conn, channel, selector, args, arg_count, 0, NULL) != 0) {
        snprintf(err, errlen, "dtx: send %s", selector);
        return -1;
    }
    return 0;
}

bpl_value *dtx_wait_event(dtx_conn *conn, const char *selector, char *err, size_t errlen) {
    for (;;) {
        dtx_message m = {0};
        if (read_fragment(conn, &m, err, errlen) != 0) {
            return NULL;
        }
        if (getenv("C11_DTX_DEBUG")) {
            fprintf(stderr, "dtx: incoming type=%u conv=%u id=%u ch=%d flags=0x%x\n", m.type,
                    m.conversation, m.identifier, m.channel, m.transport_flags);
            if (m.type == DTX_MSG_ERROR) {
                size_t total = (size_t)get_le32(m.body + 8);
                size_t len = total >= m.aux_size ? total - m.aux_size : 0;
                bpl_value *archive = bpl_decode(m.body + DTX_PAYLOAD_HEADER + m.aux_size, len);
                bpl_value *error = archive ? bpl_unarchive(archive) : NULL;
                const bpl_value *info = error ? bpl_dict_get(error, "NSUserInfo") : NULL;
                const bpl_value *msg = info ? bpl_dict_get(info, "NSLocalizedDescription") : NULL;
                fprintf(stderr, "dtx: error: %s\n",
                        msg && msg->kind == BPL_STRING ? msg->string : "(none)");
                bpl_value_free(error);
                bpl_value_free(archive);
            }
        }
        if (m.type == DTX_MSG_DISPATCH && m.conversation == 0) {
            bpl_value *name = message_selector(&m);
            if (getenv("C11_DTX_DEBUG")) {
                fprintf(stderr, "dtx: dispatch selector=%s\n",
                        name && name->kind == BPL_STRING ? name->string : "?");
            }
            int matches = name != NULL && name->kind == BPL_STRING &&
                          strcmp(name->string, selector) == 0;
            bpl_value_free(name);
            if (matches) {
                bpl_value *args[8] = {0};
                size_t count = parse_args(m.body + DTX_PAYLOAD_HEADER, m.aux_size, args, 8);
                bpl_value *first = count > 0 ? args[0] : NULL;
                for (size_t i = 1; i < count; i++) {
                    bpl_value_free(args[i]);
                }
                (void)reply_ok(conn, &m);
                message_free(&m);
                return first;
            }
            (void)reply_ok(conn, &m);
        }
        message_free(&m);
    }
}

int dtx_wait_event_raw(dtx_conn *conn, const char *selector, uint8_t **out, size_t *outlen,
                       char *err, size_t errlen) {
    *out = NULL;
    *outlen = 0;
    for (;;) {
        dtx_message m = {0};
        if (read_fragment(conn, &m, err, errlen) != 0) {
            return -1;
        }
        if (m.type == DTX_MSG_DISPATCH && m.conversation == 0) {
            bpl_value *name = message_selector(&m);
            int matches = name != NULL && name->kind == BPL_STRING &&
                          strcmp(name->string, selector) == 0;
            bpl_value_free(name);
            if (matches) {
                const uint8_t *p = m.body + DTX_PAYLOAD_HEADER + 16;
                const uint8_t *end = m.body + DTX_PAYLOAD_HEADER + m.aux_size;
                int ok = 0;
                if (p + 8 <= end) {
                    uint32_t key = get_le32(p);
                    p += 4;
                    if ((key & 0xff) == 10 && p + 4 <= end) {
                        uint32_t tag = get_le32(p);
                        p += 4;
                        if ((tag & 0xff) == 2 && p + 4 <= end) {
                            uint32_t n = get_le32(p);
                            p += 4;
                            if (p + n <= end) {
                                uint8_t *copy = malloc(n ? n : 1);
                                if (copy != NULL) {
                                    memcpy(copy, p, n);
                                    *out = copy;
                                    *outlen = n;
                                    ok = 1;
                                }
                            }
                        }
                    }
                }
                (void)reply_ok(conn, &m);
                message_free(&m);
                if (!ok) {
                    snprintf(err, errlen, "dtx: %s carried no buffer argument", selector);
                    return -1;
                }
                return 0;
            }
            (void)reply_ok(conn, &m);
        }
        message_free(&m);
    }
}

/* --------------------------------------------------------------- */
/* Public API                                                      */
/* --------------------------------------------------------------- */

dtx_conn *dtx_connect(const char *host, int port, int checkin, char *err, size_t errlen) {
    struct sockaddr_in6 sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin6_family = AF_INET6;
    sa.sin6_port = htons((uint16_t)port);
    if (inet_pton(AF_INET6, host, &sa.sin6_addr) != 1) {
        snprintf(err, errlen, "dtx: bad address %s", host);
        return NULL;
    }
    int fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd < 0) {
        snprintf(err, errlen, "dtx: socket: %s", strerror(errno));
        return NULL;
    }
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        snprintf(err, errlen, "dtx: connect %s:%d: %s", host, port, strerror(errno));
        close(fd);
        return NULL;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    /* A read that waits longer than this means the DTX session is dead; the
     * Go client resets the sessions on the resulting dtx error. */
    struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (checkin && dtx_rsd_checkin(fd, err, errlen) != 0) {
        close(fd);
        return NULL;
    }
    dtx_conn *conn = calloc(1, sizeof(*conn));
    if (conn == NULL) {
        close(fd);
        return NULL;
    }
    conn->fd = fd;
    conn->next_id = 1;
    if (dtx_handshake(conn, err, errlen) != 0) {
        dtx_close(conn);
        return NULL;
    }
    return conn;
}

void dtx_close(dtx_conn *conn) {
    if (conn != NULL) {
        close(conn->fd);
        free(conn);
    }
}

int dtx_open_channel(dtx_conn *conn, const char *identifier, char *err, size_t errlen) {
    static int next_code = 1;
    int code = next_code++;
    dtx_arg args[2];
    args[0].kind = DTX_ARG_INT32;
    args[0].integer = code;
    args[0].string = NULL;
    args[1].kind = DTX_ARG_STRING;
    args[1].integer = 0;
    args[1].string = identifier;

    uint32_t id = 0;
    if (send_dispatch(conn, 0, "_requestChannelWithCode:identifier:", args, 2, 1, &id) != 0) {
        snprintf(err, errlen, "dtx: send channel request");
        return -1;
    }
    dtx_message reply = {0};
    if (pump(conn, id, &reply, err, errlen) != 0) {
        return -1;
    }
    int ok = reply.type == DTX_MSG_OK;
    if (!ok) {
        snprintf(err, errlen, "dtx: channel request failed (type %u)", reply.type);
    }
    message_free(&reply);
    return ok ? code : -1;
}

bpl_value *dtx_invoke(dtx_conn *conn, int channel, const char *selector, const dtx_arg *args,
                      size_t arg_count, char *err, size_t errlen) {
    uint32_t id = 0;
    if (send_dispatch(conn, channel, selector, args, arg_count, 1, &id) != 0) {
        snprintf(err, errlen, "dtx: send %s", selector);
        return NULL;
    }
    dtx_message reply = {0};
    if (pump(conn, id, &reply, err, errlen) != 0) {
        return NULL;
    }
    if (reply.type == DTX_MSG_OK) {
        message_free(&reply);
        bpl_value *empty = calloc(1, sizeof(*empty));
        if (empty != NULL) {
            empty->kind = BPL_NULL;
        }
        return empty;
    }
    size_t aux_size = reply.aux_size;
    const uint8_t *payload = reply.body + DTX_PAYLOAD_HEADER + aux_size;
    size_t total = (size_t)get_le32(reply.body + 8);
    size_t payload_len = total >= aux_size ? total - aux_size : 0;
    if (reply.type == DTX_MSG_ERROR) {
        bpl_value *archive = bpl_decode(payload, payload_len);
        snprintf(err, errlen, "dtx: %s failed with a device error", selector);
        bpl_value_free(archive);
        message_free(&reply);
        return NULL;
    }
    if (reply.type != DTX_MSG_OBJECT) {
        snprintf(err, errlen, "dtx: unexpected reply type %u", reply.type);
        message_free(&reply);
        return NULL;
    }
    bpl_value *archive = bpl_decode(payload, payload_len);
    bpl_value *result = archive ? bpl_unarchive(archive) : NULL;
    bpl_value_free(archive);
    message_free(&reply);
    if (result == NULL) {
        snprintf(err, errlen, "dtx: cannot decode the reply");
    }
    return result;
}
