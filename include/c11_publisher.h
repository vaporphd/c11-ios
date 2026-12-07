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

/* signaling_url is ws://host/v1/devices/<udid>/screen?role=publisher. */
c11_publisher *c11_publisher_create(const char *signaling_url, int width, int height, int fps,
                                    c11_publisher_keyframe_fn on_keyframe, void *ctx,
                                    char *err, size_t errlen);

/* Feeds one Annex-B access unit (SPS/PPS included on keyframes). */
int c11_publisher_write(c11_publisher *publisher, const uint8_t *au, size_t len, int duration_ms);

/* Publishes a synthetic moving pattern instead of decoded frames (smoke test). */
int c11_publisher_test_pattern(c11_publisher *publisher, int enabled);

/* 1 once the publisher is connected to the signaling socket. */
int c11_publisher_connected(c11_publisher *publisher);

void c11_publisher_destroy(c11_publisher *publisher);

#ifdef __cplusplus
}
#endif

#endif /* C11_PUBLISHER_H */
