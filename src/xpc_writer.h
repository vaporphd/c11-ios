/*
 * c11-ios — src/xpc_writer.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * RemoteXPC encoder. The wire layout follows the observed device format; the
 * fixed encoders are byte-checked against captured reference frames.
 */

#ifndef C11_IOS_XPC_WRITER_H
#define C11_IOS_XPC_WRITER_H

#include <stddef.h>
#include <stdint.h>

#define XPC_WRITER_WRAPPER_MAGIC 0x29b00b92u
#define XPC_WRITER_BODY_MAGIC 0x42133742u
#define XPC_WRITER_BODY_VERSION 5u

#define XPC_FLAG_ALWAYS_SET 0x00000001u
#define XPC_FLAG_DATA_PRESENT 0x00000100u
#define XPC_FLAG_WANTING_REPLY 0x00010000u
#define XPC_FLAG_INIT_HANDSHAKE 0x00400000u

typedef struct {
    uint8_t *p;
    size_t len;
    size_t cap;
    int ok;
} xpc_writer;

typedef size_t xpc_dict_token;

void xpcw_init(xpc_writer *w, uint8_t *buf, size_t cap);
void xpcw_u32(xpc_writer *w, uint32_t v);
void xpcw_u64(xpc_writer *w, uint64_t v);
void xpcw_key(xpc_writer *w, const char *key);
void xpcw_string(xpc_writer *w, const char *s);
void xpcw_uint64(xpc_writer *w, uint64_t value);
void xpcw_double(xpc_writer *w, double value);
void xpcw_int64(xpc_writer *w, int64_t value);
void xpcw_bool(xpc_writer *w, int value);
void xpcw_empty_dict(xpc_writer *w);
void xpcw_null(xpc_writer *w);
void xpcw_data(xpc_writer *w, const void *data, size_t len);
void xpcw_uuid(xpc_writer *w, const uint8_t uuid[16]);

/* count is the number of elements that follow. */
void xpcw_array_open(xpc_writer *w, uint32_t count, xpc_dict_token *token);
void xpcw_array_close(xpc_writer *w, xpc_dict_token token);

/* count must be the number of pairs that follow. */
void xpcw_dict_open(xpc_writer *w, uint32_t count, xpc_dict_token *token);
void xpcw_dict_close(xpc_writer *w, xpc_dict_token token);

/* Writes the 8-byte payload header that precedes a top-level object. */
void xpcw_payload_header(xpc_writer *w);

/* Wraps an already built body (payload header + object) into a frame. */
size_t xpcw_wrap(uint8_t *out, size_t cap, uint32_t flags, uint64_t msg_id, const uint8_t *body,
                 size_t body_len);

/* Fixed encoders used by the RSD handshake. They return the frame size or 0. */
size_t xpc_encode_empty_request(uint8_t *out, size_t cap);
size_t xpc_encode_empty_wrapper(uint8_t *out, size_t cap, uint32_t flags, uint64_t msg_id);
size_t xpc_encode_handshake(uint8_t *out, size_t cap, const uint8_t uuid[16],
                            uint64_t version_flags);

#endif /* C11_IOS_XPC_WRITER_H */
