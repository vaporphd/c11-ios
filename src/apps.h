/*
 * c11-ios — src/apps.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Application management over lockdown StartService (installation_proxy).
 * Works without the RSD tunnel.
 */

#ifndef C11_IOS_APPS_H
#define C11_IOS_APPS_H

#include <stddef.h>

typedef struct {
    char *bundle_id;
    char *name;
    char *version;
} app_entry;

int apps_list(const char *udid, app_entry **out, size_t *count, char *err, size_t errlen);
int apps_uninstall(const char *udid, const char *bundle_id, char *err, size_t errlen);
int apps_install(const char *udid, const char *remote_path, char *err, size_t errlen);
void apps_free(app_entry *apps, size_t count);

#endif /* C11_IOS_APPS_H */
