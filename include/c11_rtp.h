/*
 * c11-ios — include/c11_rtp.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * RTP depacketizer for the device's H.264 screencast. It turns RFC 6184
 * payloads into Annex-B access units and caches the parameter sets that Apple
 * sends out of band in a single avcC packet, prepending them to every
 * keyframe because the device does not repeat them with each IDR.
 */

#ifndef C11_RTP_H
#define C11_RTP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct c11_ios_rtp c11_ios_rtp;

/* One complete access unit. data is owned by the depacketizer and stays valid
 * until the next call to c11_ios_rtp_push(). */
typedef struct c11_ios_rtp_au {
    const uint8_t *data; /* Annex-B, parameter sets prepended on keyframes */
    size_t len;
    uint32_t timestamp; /* RTP timestamp, 90 kHz */
    int keyframe;
} c11_ios_rtp_au;

c11_ios_rtp *c11_ios_rtp_new(void);
void c11_ios_rtp_free(c11_ios_rtp *rtp);

/* c11_ios_rtp_push consumes one RTP packet. Returns 1 and fills *out when the
 * packet completed an access unit, 0 when more packets are needed (also for
 * Apple's parameter-set packet), and -1 when the packet is malformed. */
int c11_ios_rtp_push(c11_ios_rtp *rtp, const uint8_t *packet, size_t len,
                     c11_ios_rtp_au *out);

/* Cached parameter sets; NULL/0 until the device has sent them. */
const uint8_t *c11_ios_rtp_sps(const c11_ios_rtp *rtp, size_t *len);
const uint8_t *c11_ios_rtp_pps(const c11_ios_rtp *rtp, size_t *len);

/* c11_ios_rtp_is_config reports Apple's avcC packet: it carries SPS/PPS, not
 * video, so it is neither counted as a frame nor published as-is. */
int c11_ios_rtp_is_config(const uint8_t *packet, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* C11_RTP_H */
