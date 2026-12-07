/*
 * c11-ios — src/screenshot.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * PNG screen capture through com.apple.coredevice.screencaptureservice.
 */

#ifndef C11_IOS_SCREENSHOT_H
#define C11_IOS_SCREENSHOT_H

#include <stddef.h>

typedef struct screenshot_session screenshot_session;

screenshot_session *screenshot_session_open(const char *udid, char *err, size_t errlen);
int screenshot_session_capture(screenshot_session *session, char **png, size_t *len, char *err,
                               size_t errlen);
void screenshot_session_close(screenshot_session *session);

#endif /* C11_IOS_SCREENSHOT_H */
