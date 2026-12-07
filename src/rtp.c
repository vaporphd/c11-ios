/*
 * c11-ios — src/rtp.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * H.264 RTP depacketizer. Apple's screencast sends single NAL units, STAP-A
 * aggregates and FU-A fragments, plus one avcC box with the parameter sets at
 * the start of the stream. The access unit ends at the RTP marker bit or when
 * the timestamp changes; a missing marker is common, so both paths matter.
 */

#include "c11_rtp.h"

#include <stdlib.h>
#include <string.h>

enum {
    RTP_HEADER_LEN = 12,
    NAL_STAP_A = 24,
    NAL_FU_A = 28,
    NAL_IDR = 5,
    NAL_SPS = 7,
    NAL_PPS = 8,
    /** Apple prefixes its avcC box with this marker instead of a NAL header. */
    AVC_BOX_MAGIC_LEN = 4,
};

static const uint8_t kAvcBoxMagic[AVC_BOX_MAGIC_LEN] = {0x92, 0xe6, 0xc0, 0xa3};

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} buffer;

/** Completed access units waiting for the caller; one push returns one. */
enum { AU_QUEUE = 3 };

typedef struct {
    buffer buf;
    c11_ios_rtp_au au;
} au_slot;

struct c11_ios_rtp {
    buffer work; /* access unit being built */
    au_slot queue[AU_QUEUE];
    int qhead;
    int qcount;
    int au_key;
    int au_has_nal;
    buffer fu; /* FU-A NAL under reassembly */
    buffer sps;
    buffer pps;
    uint32_t ts;
    int seen;
};

static int buf_reserve(buffer *b, size_t extra) {
    if (b->len + extra <= b->cap) {
        return 0;
    }
    size_t cap = b->cap == 0 ? 4096 : b->cap;
    while (cap < b->len + extra) {
        if (cap > (size_t)-1 / 2) {
            return -1;
        }
        cap *= 2;
    }
    uint8_t *data = realloc(b->data, cap);
    if (data == NULL) {
        return -1;
    }
    b->data = data;
    b->cap = cap;
    return 0;
}

static int buf_append(buffer *b, const void *data, size_t len) {
    if (len == 0) {
        return 0;
    }
    if (buf_reserve(b, len) != 0) {
        return -1;
    }
    memcpy(b->data + b->len, data, len);
    b->len += len;
    return 0;
}

static void buf_reset(buffer *b) { b->len = 0; }

static int buf_copy(buffer *b, const uint8_t *data, size_t len) {
    buf_reset(b);
    return buf_append(b, data, len);
}

static int append_annexb(buffer *b, const uint8_t *nal, size_t len) {
    static const uint8_t start_code[4] = {0x00, 0x00, 0x00, 0x01};
    if (len == 0) {
        return 0;
    }
    if (buf_append(b, start_code, sizeof(start_code)) != 0) {
        return -1;
    }
    return buf_append(b, nal, len);
}

/* parse_rtp strips the fixed header, CSRC list, extension and padding. */
static int parse_rtp(const uint8_t *packet, size_t len, const uint8_t **payload,
                     size_t *payload_len, int *marker, uint32_t *ts) {
    if (packet == NULL || len < RTP_HEADER_LEN) {
        return -1;
    }
    if ((packet[0] >> 6) != 2) {
        return -1;
    }
    int padding = (packet[0] & 0x20) != 0;
    int extension = (packet[0] & 0x10) != 0;
    size_t cc = (size_t)(packet[0] & 0x0f);
    *marker = (packet[1] & 0x80) != 0;
    *ts = ((uint32_t)packet[4] << 24) | ((uint32_t)packet[5] << 16) |
          ((uint32_t)packet[6] << 8) | (uint32_t)packet[7];

    size_t off = RTP_HEADER_LEN + cc * 4;
    if (off > len) {
        return -1;
    }
    if (extension) {
        if (off + 4 > len) {
            return -1;
        }
        size_t words = ((size_t)packet[off + 2] << 8) | (size_t)packet[off + 3];
        if (words > (len - off - 4) / 4) {
            return -1;
        }
        off += 4 + words * 4;
    }
    size_t end = len;
    if (padding) {
        if (off >= end) {
            return -1;
        }
        size_t pad = packet[len - 1];
        if (pad == 0 || pad > end - off) {
            return -1;
        }
        end -= pad;
    }
    *payload = packet + off;
    *payload_len = end - off;
    return 0;
}

static int is_config_payload(const uint8_t *payload, size_t len) {
    return len >= AVC_BOX_MAGIC_LEN &&
           memcmp(payload, kAvcBoxMagic, AVC_BOX_MAGIC_LEN) == 0;
}

int c11_ios_rtp_is_config(const uint8_t *packet, size_t len) {
    const uint8_t *payload = NULL;
    size_t payload_len = 0;
    int marker = 0;
    uint32_t ts = 0;
    if (parse_rtp(packet, len, &payload, &payload_len, &marker, &ts) != 0) {
        return 0;
    }
    return is_config_payload(payload, payload_len);
}

static c11_ios_rtp *rtp_alloc(void) {
    c11_ios_rtp *rtp = calloc(1, sizeof(*rtp));
    return rtp;
}

c11_ios_rtp *c11_ios_rtp_new(void) { return rtp_alloc(); }

void c11_ios_rtp_free(c11_ios_rtp *rtp) {
    if (rtp == NULL) {
        return;
    }
    free(rtp->work.data);
    for (int i = 0; i < AU_QUEUE; i++) {
        free(rtp->queue[i].buf.data);
    }
    free(rtp->fu.data);
    free(rtp->sps.data);
    free(rtp->pps.data);
    free(rtp);
}

const uint8_t *c11_ios_rtp_sps(const c11_ios_rtp *rtp, size_t *len) {
    if (rtp == NULL) {
        if (len != NULL) {
            *len = 0;
        }
        return NULL;
    }
    if (len != NULL) {
        *len = rtp->sps.len;
    }
    return rtp->sps.data;
}

const uint8_t *c11_ios_rtp_pps(const c11_ios_rtp *rtp, size_t *len) {
    if (rtp == NULL) {
        if (len != NULL) {
            *len = 0;
        }
        return NULL;
    }
    if (len != NULL) {
        *len = rtp->pps.len;
    }
    return rtp->pps.data;
}

/* add_nal files the NAL: parameter sets are cached (the device sends them
 * separately), everything else is appended to the access unit body. */
static int add_nal(c11_ios_rtp *rtp, const uint8_t *nal, size_t len) {
    if (nal == NULL || len == 0) {
        return 0;
    }
    buffer *body = &rtp->work;
    switch (nal[0] & 0x1f) {
        case NAL_SPS:
            return buf_copy(&rtp->sps, nal, len);
        case NAL_PPS:
            return buf_copy(&rtp->pps, nal, len);
        case NAL_IDR:
            rtp->au_key = 1;
            break;
        default:
            break;
    }
    if (append_annexb(body, nal, len) != 0) {
        return -1;
    }
    rtp->au_has_nal = 1;
    return 0;
}

static int add_payload(c11_ios_rtp *rtp, const uint8_t *payload, size_t len) {
    if (len == 0) {
        return 0;
    }
    switch (payload[0] & 0x1f) {
        case NAL_STAP_A: {
            size_t off = 1;
            while (off + 2 <= len) {
                size_t size = ((size_t)payload[off] << 8) | (size_t)payload[off + 1];
                off += 2;
                if (size == 0 || size > len - off) {
                    return -1;
                }
                if (add_nal(rtp, payload + off, size) != 0) {
                    return -1;
                }
                off += size;
            }
            return 0;
        }
        case NAL_FU_A: {
            if (len < 2) {
                return -1;
            }
            uint8_t header = payload[1];
            int start = (header & 0x80) != 0;
            int end = (header & 0x40) != 0;
            if (start) {
                uint8_t nal_header = (uint8_t)((payload[0] & 0xe0) | (header & 0x1f));
                buf_reset(&rtp->fu);
                if (buf_append(&rtp->fu, &nal_header, 1) != 0 ||
                    buf_append(&rtp->fu, payload + 2, len - 2) != 0) {
                    return -1;
                }
            } else if (rtp->fu.len > 0) {
                if (buf_append(&rtp->fu, payload + 2, len - 2) != 0) {
                    return -1;
                }
            }
            if (end && rtp->fu.len > 0) {
                int rc = add_nal(rtp, rtp->fu.data, rtp->fu.len);
                buf_reset(&rtp->fu);
                return rc;
            }
            return 0;
        }
        case 26: /* MTAP */
        case 27: /* FU-B, deprecated */
        case 29: /* FU-B */
            /* Apple does not use these; ignoring them keeps the AU clean. */
            return 0;
        default:
            /* 1..23: a complete NAL unit. */
            return add_nal(rtp, payload, len);
    }
}

/* finish closes the access unit under construction and queues it. A packet can
 * complete one unit and start another, so the caller gets them one per push
 * from the queue. */
static int finish(c11_ios_rtp *rtp, uint32_t ts) {
    buffer *body = &rtp->work;
    if (body->len == 0 || !rtp->au_has_nal) {
        buf_reset(body);
        rtp->au_key = 0;
        rtp->au_has_nal = 0;
        return 0;
    }
    if (rtp->au_key && rtp->sps.len > 0 && rtp->pps.len > 0) {
        /* Prepend the parameter sets: insert room at the front of the body. */
        size_t extra = 4 + rtp->sps.len + 4 + rtp->pps.len;
        if (buf_reserve(body, extra) != 0) {
            return -1;
        }
        memmove(body->data + extra, body->data, body->len);
        size_t off = 0;
        body->data[off++] = 0;
        body->data[off++] = 0;
        body->data[off++] = 0;
        body->data[off++] = 1;
        memcpy(body->data + off, rtp->sps.data, rtp->sps.len);
        off += rtp->sps.len;
        body->data[off++] = 0;
        body->data[off++] = 0;
        body->data[off++] = 0;
        body->data[off++] = 1;
        memcpy(body->data + off, rtp->pps.data, rtp->pps.len);
        body->len += extra;
    }
    int slot = (rtp->qhead + rtp->qcount) % AU_QUEUE;
    buffer *dst = &rtp->queue[slot].buf;
    if (buf_copy(dst, body->data, body->len) != 0) {
        return -1;
    }
    c11_ios_rtp_au *au = &rtp->queue[slot].au;
    au->data = dst->data;
    au->len = dst->len;
    au->timestamp = ts;
    au->keyframe = rtp->au_key;
    if (rtp->qcount == AU_QUEUE) {
        /* Full: drop the oldest instead of the newest frame. */
        rtp->qhead = (rtp->qhead + 1) % AU_QUEUE;
    } else {
        rtp->qcount++;
    }
    buf_reset(body);
    rtp->au_key = 0;
    rtp->au_has_nal = 0;
    return 1;
}

static int pop(c11_ios_rtp *rtp, c11_ios_rtp_au *out) {
    if (rtp->qcount == 0) {
        return 0;
    }
    *out = rtp->queue[rtp->qhead].au;
    rtp->qhead = (rtp->qhead + 1) % AU_QUEUE;
    rtp->qcount--;
    return 1;
}

static int parse_avcc_body(c11_ios_rtp *rtp, const uint8_t *b, size_t len);

/* parse_avcc extracts SPS/PPS from Apple's avcC box. The box is nested inside
 * avc1 after fixed fields, so the type is located first and the length read
 * from the four bytes before it. */
static int parse_avcc(c11_ios_rtp *rtp, const uint8_t *boxes, size_t len) {
    size_t idx = 0;
    for (size_t i = 0; i + 4 <= len; i++) {
        if (memcmp(boxes + i, "avcC", 4) == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 4) {
        return -1;
    }
    size_t start = idx - 4;
    size_t size = ((size_t)boxes[start] << 24) | ((size_t)boxes[start + 1] << 16) |
                  ((size_t)boxes[start + 2] << 8) | (size_t)boxes[start + 3];
    size_t end = len;
    if (size >= 8 && start + size <= len) {
        end = start + size;
    }
    return parse_avcc_body(rtp, boxes + idx + 4, end - idx - 4);
}

static int parse_avcc_body(c11_ios_rtp *rtp, const uint8_t *b, size_t len) {
    if (len < 7) {
        return -1;
    }
    size_t num_sps = (size_t)(b[5] & 0x1f);
    size_t off = 6;
    for (size_t i = 0; i < num_sps; i++) {
        if (off + 2 > len) {
            return -1;
        }
        size_t size = ((size_t)b[off] << 8) | (size_t)b[off + 1];
        off += 2;
        if (size == 0 || size > len - off) {
            return -1;
        }
        if (buf_copy(&rtp->sps, b + off, size) != 0) {
            return -1;
        }
        off += size;
    }
    if (off >= len) {
        return -1;
    }
    size_t num_pps = b[off];
    off++;
    for (size_t i = 0; i < num_pps; i++) {
        if (off + 2 > len) {
            return -1;
        }
        size_t size = ((size_t)b[off] << 8) | (size_t)b[off + 1];
        off += 2;
        if (size == 0 || size > len - off) {
            return -1;
        }
        if (buf_copy(&rtp->pps, b + off, size) != 0) {
            return -1;
        }
        off += size;
    }
    return 0;
}

int c11_ios_rtp_push(c11_ios_rtp *rtp, const uint8_t *packet, size_t len,
                     c11_ios_rtp_au *out) {
    if (rtp == NULL || out == NULL) {
        return -1;
    }
    const uint8_t *payload = NULL;
    size_t payload_len = 0;
    int marker = 0;
    uint32_t ts = 0;
    if (parse_rtp(packet, len, &payload, &payload_len, &marker, &ts) != 0) {
        return -1;
    }
    if (payload_len == 0) {
        return pop(rtp, out);
    }
    if (is_config_payload(payload, payload_len)) {
        /* Parameter sets only; a malformed box is not fatal for the stream. */
        (void)parse_avcc(rtp, payload + AVC_BOX_MAGIC_LEN, payload_len - AVC_BOX_MAGIC_LEN);
        return pop(rtp, out);
    }
    if (rtp->seen && ts != rtp->ts && rtp->au_has_nal) {
        /* A new timestamp closes the previous unit even without a marker. */
        if (finish(rtp, rtp->ts) < 0) {
            return -1;
        }
    }
    rtp->ts = ts;
    rtp->seen = 1;
    if (add_payload(rtp, payload, payload_len) != 0) {
        return -1;
    }
    if (marker && finish(rtp, ts) < 0) {
        return -1;
    }
    return pop(rtp, out);
}
