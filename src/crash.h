/*
 * c11-ios — src/crash.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Crash reports: ping the mover, then list and read the crash directory over
 * the crashreportcopymobile AFC service.
 */

#ifndef C11_IOS_CRASH_H
#define C11_IOS_CRASH_H

#include <stddef.h>

int crash_list(const char *udid, char ***names, size_t *count, char *err, size_t errlen);
int crash_read(const char *udid, const char *name, char **out, size_t *out_len, char *err,
               size_t errlen);
void crash_free_names(char **names, size_t count);

#endif /* C11_IOS_CRASH_H */
