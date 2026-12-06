/*
 * c11-ios — src/afc.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Minimal AFC client over lockdown StartService: open, write, read, close.
 */

#ifndef C11_IOS_AFC_H
#define C11_IOS_AFC_H

#include <stddef.h>

int afc_put(const char *udid, const char *remote_path, const void *data, size_t len, char *err,
            size_t errlen);
int afc_size(const char *udid, const char *remote_path, uint64_t *size, char *err, size_t errlen);
int afc_get(const char *udid, const char *remote_path, char **out, size_t *out_len, char *err,
            size_t errlen);

#endif /* C11_IOS_AFC_H */
