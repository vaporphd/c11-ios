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

/* A reusable AFC connection to any service that speaks AFC (com.apple.afc,
 * com.apple.crashreportcopymobile). */
typedef struct afc_session afc_session;

afc_session *afc_session_open(const char *udid, const char *service, char *err, size_t errlen);
int afc_session_list(afc_session *session, const char *path, char ***names, size_t *count,
                     char *err, size_t errlen);
int afc_session_read(afc_session *session, const char *path, char **out, size_t *out_len,
                     char *err, size_t errlen);
/* Reports st_mode & S_IFMT == S_IFDIR. */
int afc_session_is_dir(afc_session *session, const char *path, int *is_dir, char *err,
                       size_t errlen);
void afc_session_free_names(char **names, size_t count);
void afc_session_close(afc_session *session);

int afc_put(const char *udid, const char *remote_path, const void *data, size_t len, char *err,
            size_t errlen);
int afc_size(const char *udid, const char *remote_path, uint64_t *size, char *err, size_t errlen);
int afc_get(const char *udid, const char *remote_path, char **out, size_t *out_len, char *err,
            size_t errlen);

#endif /* C11_IOS_AFC_H */
