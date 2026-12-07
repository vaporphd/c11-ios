/*
 * c11-ios — src/syslog.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Device syslog over com.apple.syslog_relay. Lines are NUL-terminated and
 * BSD vis-encoded; syslog_next decodes them to UTF-8.
 */

#ifndef C11_IOS_SYSLOG_H
#define C11_IOS_SYSLOG_H

#include <stddef.h>

typedef struct syslog_session syslog_session;

syslog_session *syslog_open(const char *udid, char *err, size_t errlen);
/* Returns 1 with a line, 0 when no line arrived before the read timeout, and
 * -1 on error or a closed relay. The caller frees *line. */
int syslog_next(syslog_session *session, char **line, char *err, size_t errlen);
void syslog_close(syslog_session *session);

#endif /* C11_IOS_SYSLOG_H */
