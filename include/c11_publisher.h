/*
 * c11-ios — include/c11_publisher.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * WebRTC publisher on libwebrtc (Objective-C API). It answers viewer offers
 * over the daemon's screen-room WebSocket and publishes one H.264/VP8 video
 * track fed from decoded Annex-B access units.
 */

#ifndef C11_PUBLISHER_H
#define C11_PUBLISHER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct c11_publisher c11_publisher;

/* Called when a viewer asks for a keyframe (PLI/FIR). Optional. */
typedef void (*c11_publisher_keyframe_fn)(void *ctx);

/* Called once a viewer's offer was answered, so the caller can push a fresh
 * keyframe before the new peer waits for the next screen change. Optional. */
typedef void (*c11_publisher_viewer_fn)(void *ctx, const char *viewer);

/* signaling_url is ws://host/v1/devices/<udid>/screen?role=publisher. */
c11_publisher *c11_publisher_create(const char *signaling_url, int width, int height, int fps,
                                    c11_publisher_keyframe_fn on_keyframe, void *ctx,
                                    char *err, size_t errlen);

/* Feeds one Annex-B access unit (SPS/PPS included on keyframes). */
int c11_publisher_write(c11_publisher *publisher, const uint8_t *au, size_t len, int duration_ms);

/* Registers the viewer-connected callback. Safe to call once, before or after
 * the signaling socket connects. */
int c11_publisher_set_viewer_callback(c11_publisher *publisher,
                                      c11_publisher_viewer_fn on_viewer, void *ctx);

/* Re-pushes the last decoded frame so a new viewer gets a picture even when
 * the screen is static and the device has not produced a keyframe yet. */
int c11_publisher_replay_last(c11_publisher *publisher);

/* Recreates the H.264 decoder. VideoToolbox occasionally wedges after long
 * sessions; peers and the encoder keep working, only the decoder is reset. */
int c11_publisher_reset_decoder(c11_publisher *publisher);

/* Publishes a synthetic moving pattern instead of decoded frames (smoke test). */
int c11_publisher_test_pattern(c11_publisher *publisher, int enabled);

/* 1 once the publisher is connected to the signaling socket. */
int c11_publisher_connected(c11_publisher *publisher);

/* Per-viewer counters, refreshed from libwebrtc's outbound-rtp statistics. */
#define C11_PUBLISHER_MAX_VIEWERS 4
#define C11_PUBLISHER_ID_MAX 32
#define C11_PUBLISHER_LIMIT_MAX 24

typedef struct c11_publisher_viewer_stats {
    char id[C11_PUBLISHER_ID_MAX];
    int connected; /* the viewer's peer connection is connected */
    uint64_t bytes_sent;
    uint64_t packets_sent;
    uint64_t frames_encoded;
    uint64_t keyframes;
    double fps; /* framesPerSecond over the last second */
    int width;
    int height;
    /* qualityLimitationReason: "none", "bandwidth", "cpu" or "other". */
    char limitation[C11_PUBLISHER_LIMIT_MAX];
} c11_publisher_viewer_stats;

typedef struct c11_publisher_stats {
    int connected; /* signaling socket is up */
    int viewers;   /* peer connections known to the publisher */
    int viewer_count;
    uint64_t written;  /* access units accepted */
    uint64_t decoded;  /* frames produced by the decoder */
    uint64_t pushed;   /* frames handed to libwebrtc */
    uint64_t dropped;  /* access units dropped because the decoder fell behind */
    uint64_t keyframes;
    uint64_t bytes_sent;
    uint64_t packets_sent;
    uint64_t frames_encoded;
    double fps;
    /* Sender-side split of the tap-to-feedback budget (#427): average and
     * worst milliseconds for the decode and encode stages. */
    double media_drift_ms; /* media clock minus wall clock */
    double queue_ms; /* frame pushed to the source -> encoder called */
    double queue_ms_max;
    double decode_ms;
    double decode_ms_max;
    double encode_ms;
    double encode_ms_max;
    /* Worst pacer delay over viewers (totalPacketSendDelay / packetsSent) and
     * the retransmission counters, all lifetime. */
    double pacer_ms;
    uint64_t nacks;
    uint64_t retransmitted;
    c11_publisher_viewer_stats viewer[C11_PUBLISHER_MAX_VIEWERS];
} c11_publisher_stats;

/* Copies the latest stats snapshot. Safe from any thread; the snapshot is
 * refreshed every two seconds. Returns 0, or -1 when publisher or out is NULL. */
int c11_publisher_get_stats(c11_publisher *publisher, c11_publisher_stats *out);

void c11_publisher_destroy(c11_publisher *publisher);

#ifdef __cplusplus
}
#endif

#endif /* C11_PUBLISHER_H */
