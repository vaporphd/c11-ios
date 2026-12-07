/*
 * c11-ios — src/hid.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * HID over the RSD tunnel: dtuhidd's universal touchscreen/keyboard surfaces
 * and the Indigo button surface. Reports are fixed-layout byte strings carried
 * in RemoteXPC requests.
 */

#ifndef C11_IOS_HID_H
#define C11_IOS_HID_H

#include <stddef.h>
#include <stdint.h>

#include "tunnel.h"

typedef struct hid_session hid_session;

hid_session *hid_session_open(const char *udid, char *err, size_t errlen);

/* Opens the HID surfaces over a tunnel the caller owns. */
hid_session *hid_session_open_on_tunnel(tunnel_session *tunnel, char *err, size_t errlen);
void hid_session_close(hid_session *session);

/* type: 0 contact, 1 release, 2 tap. Coordinates are 0..65535. */
int hid_session_touch(hid_session *session, int type, uint16_t x, uint16_t y, char *err,
                      size_t errlen);

/* name: home, lock, volume-up, volume-down, mute, siri.
 * state: press, down, up, canceled. */
int hid_session_button(hid_session *session, const char *name, const char *state, char *err,
                       size_t errlen);

int hid_session_key(hid_session *session, const uint16_t *usages, size_t count, char *err,
                    size_t errlen);
int hid_session_text(hid_session *session, const char *text, char *err, size_t errlen);

/* Exposed for unit tests. */
int hid_touchscreen_report(uint8_t out[58], int down, uint16_t x, uint16_t y, uint64_t ts);
size_t hid_keyboard_report(uint8_t out[39], const uint16_t *usages, size_t count, uint64_t ts);
int hid_key_usage(char c, uint16_t *usage, int *shift);

#endif /* C11_IOS_HID_H */
