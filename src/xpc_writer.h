/*
 * c11-ios — src/xpc_writer.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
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
#define XPC_FLAG_INIT_HANDSHAKE 0x00400000u

/* All encoders return the number of bytes written, or 0 when out is too small. */

/* Empty dictionary request sent on stream 1 before the headers. */
size_t xpc_encode_empty_request(uint8_t *out, size_t cap);

/* A wrapper with no payload (the init-handshake frames). */
size_t xpc_encode_empty_wrapper(uint8_t *out, size_t cap, uint32_t flags, uint64_t msg_id);

/* The client Handshake dictionary. version_flags is RemoteXPCVersionFlags. */
size_t xpc_encode_handshake(uint8_t *out, size_t cap, const uint8_t uuid[16],
                            uint64_t version_flags);

#endif /* C11_IOS_XPC_WRITER_H */
