/*
 * c11-ios — src/process.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Process control through com.apple.coredevice.appservice: list processes,
 * launch an application and terminate one by bundle id. No instruments.
 */

#ifndef C11_IOS_PROCESS_H
#define C11_IOS_PROCESS_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int64_t pid;
    char *name;
    char *path;
} proc_entry;

typedef struct process_session process_session;

process_session *process_session_open(const char *udid, char *err, size_t errlen);
int process_session_list(process_session *session, proc_entry **out, size_t *count, char *err,
                         size_t errlen);
int process_session_launch(process_session *session, const char *bundle_id, int terminate_existing,
                           char *err, size_t errlen);
/* Returns 0 even when the app is not running. */
int process_session_terminate(process_session *session, const char *bundle_id, char *err,
                              size_t errlen);
void process_session_close(process_session *session);
void proc_entries_free(proc_entry *entries, size_t count);

#endif /* C11_IOS_PROCESS_H */
