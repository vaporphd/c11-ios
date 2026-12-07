/*
 * c11-ios — src/crash.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * The mover flushes pending reports into the mobile crash directory; the
 * copymobile service then speaks AFC rooted there.
 */

#include "crash.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "afc.h"
#include "internal.h"

#define MOVER_SERVICE "com.apple.crashreportmover"
#define COPY_SERVICE "com.apple.crashreportcopymobile"

/* The device sends "ping" once the reports have moved. */
static int move_reports(const char *udid, char *err, size_t errlen) {
    void *session = NULL;
    int fd = -1;
    if (service_open(udid, MOVER_SERVICE, &session, &fd, err, errlen) != 0) {
        return -1;
    }
    char ping[4];
    if (session != NULL) {
        int rc = tls_raw_read_exact(session, ping, sizeof(ping), err, errlen);
        lockdown_tls_end(session);
        close(fd);
        if (rc != 0) {
            return -1;
        }
    } else {
        size_t off = 0;
        while (off < sizeof(ping)) {
            ssize_t n = read(fd, ping + off, sizeof(ping) - off);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                close(fd);
                snprintf(err, errlen, "crash: mover read: %s", n < 0 ? strerror(errno) : "closed");
                return -1;
            }
            off += (size_t)n;
        }
        close(fd);
    }
    if (memcmp(ping, "ping", 4) != 0) {
        snprintf(err, errlen, "crash: mover did not send ping");
        return -1;
    }
    return 0;
}

int crash_list(const char *udid, char ***names, size_t *count, char *err, size_t errlen) {
    *names = NULL;
    *count = 0;
    if (move_reports(udid, err, errlen) != 0) {
        return -1;
    }
    afc_session *session = afc_session_open(udid, COPY_SERVICE, err, errlen);
    if (session == NULL) {
        return -1;
    }
    char **all = NULL;
    size_t total = 0;
    if (afc_session_list(session, ".", &all, &total, err, errlen) != 0) {
        afc_session_close(session);
        return -1;
    }
    /* The root also holds directories such as DiagnosticLogs; only files are
     * reports. */
    char **files = calloc(total ? total : 1, sizeof(*files));
    if (files == NULL) {
        afc_session_free_names(all, total);
        afc_session_close(session);
        snprintf(err, errlen, "out of memory");
        return -1;
    }
    size_t used = 0;
    for (size_t i = 0; i < total; i++) {
        char path[512];
        snprintf(path, sizeof(path), "./%s", all[i]);
        int is_dir = 0;
        int drc = afc_session_is_dir(session, path, &is_dir, err, errlen);
        if (getenv("C11_CRASH_DEBUG")) {
            fprintf(stderr, "crash: %s dir_rc=%d is_dir=%d err=%s\n", all[i], drc, is_dir, err);
        }
        if (drc != 0 || is_dir) {
            continue;
        }
        files[used++] = all[i];
        all[i] = NULL;
    }
    afc_session_free_names(all, total);
    afc_session_close(session);
    *names = files;
    *count = used;
    return 0;
}

int crash_read(const char *udid, const char *name, char **out, size_t *out_len, char *err,
               size_t errlen) {
    *out = NULL;
    *out_len = 0;
    if (name == NULL || strchr(name, '/') != NULL || strstr(name, "..") != NULL) {
        snprintf(err, errlen, "crash: bad report name");
        return -1;
    }
    if (move_reports(udid, err, errlen) != 0) {
        return -1;
    }
    char path[512];
    if (snprintf(path, sizeof(path), "./%s", name) >= (int)sizeof(path)) {
        snprintf(err, errlen, "crash: report name too long");
        return -1;
    }
    afc_session *session = afc_session_open(udid, COPY_SERVICE, err, errlen);
    if (session == NULL) {
        return -1;
    }
    int rc = afc_session_read(session, path, out, out_len, err, errlen);
    afc_session_close(session);
    return rc;
}

void crash_free_names(char **names, size_t count) { afc_session_free_names(names, count); }
