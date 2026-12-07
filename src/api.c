/*
 * c11-ios — src/api.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include <dispatch/dispatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ax.h"
#include "axp.h"
#include "process.h"
#include "apps.h"
#include "crash.h"
#include "hid.h"
#include "service.h"
#include "screenshot.h"
#include "service_stream.h"
#include "syslog.h"
#include "tunnel.h"
#include "internal.h"

struct c11_ios {
    dispatch_queue_t queue;
    pthread_mutex_t mu;
    char error[512];
};

struct c11_ios_tunnel {
    tunnel_session tunnel;
};

typedef struct {
    c11_ios *ios;
    c11_ios_devices_cb cb;
    void *ctx;
} list_op;

static void set_error(c11_ios *ios, const char *msg) {
    pthread_mutex_lock(&ios->mu);
    snprintf(ios->error, sizeof(ios->error), "%s", msg ? msg : "");
    pthread_mutex_unlock(&ios->mu);
}

static void run_list(void *arg) {
    list_op *op = arg;
    c11_ios *ios = op->ios;
    char err[512] = {0};
    device_info *devices = NULL;
    size_t count = 0;

    int rc = usbmuxd_list_devices(&devices, &count, err, sizeof(err));
    if (rc != C11_IOS_OK) {
        set_error(ios, err);
        op->cb(op->ctx, rc, NULL, 0);
        free(op);
        return;
    }

    c11_ios_device *view = calloc(count ? count : 1, sizeof(*view));
    if (view == NULL) {
        usbmuxd_free_devices(devices, count);
        set_error(ios, "out of memory");
        op->cb(op->ctx, C11_IOS_ERR_IO, NULL, 0);
        free(op);
        return;
    }
    for (size_t i = 0; i < count; i++) {
        view[i].udid = devices[i].udid;
        view[i].name = devices[i].name;
        view[i].product_type = devices[i].product_type;
        view[i].ios_version = devices[i].ios_version;
        view[i].device_id = devices[i].device_id;
    }

    op->cb(op->ctx, C11_IOS_OK, view, count);

    free(view);
    usbmuxd_free_devices(devices, count);
    free(op);
}

c11_ios *c11_ios_create(void) {
    c11_ios *ios = calloc(1, sizeof(*ios));
    if (ios == NULL) {
        return NULL;
    }
    ios->queue = dispatch_queue_create("c11-ios.loop", DISPATCH_QUEUE_SERIAL);
    if (ios->queue == NULL) {
        free(ios);
        return NULL;
    }
    pthread_mutex_init(&ios->mu, NULL);
    return ios;
}

static void drain_noop(void *unused) { (void)unused; }

void c11_ios_destroy(c11_ios *ios) {
    if (ios == NULL) {
        return;
    }
    /* Drain the serialized loop so no callback runs after destroy. */
    dispatch_sync_f(ios->queue, NULL, drain_noop);
    dispatch_release(ios->queue);
    pthread_mutex_destroy(&ios->mu);
    free(ios);
}

const char *c11_ios_last_error(c11_ios *ios) {
    if (ios == NULL) {
        return "invalid handle";
    }
    return ios->error;
}

int c11_ios_list_devices(c11_ios *ios, c11_ios_devices_cb cb, void *ctx) {
    if (ios == NULL || cb == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    list_op *op = calloc(1, sizeof(*op));
    if (op == NULL) {
        return C11_IOS_ERR_IO;
    }
    op->ios = ios;
    op->cb = cb;
    op->ctx = ctx;
    dispatch_async_f(ios->queue, op, run_list);
    return C11_IOS_OK;
}

typedef struct {
    c11_ios *ios;
    char *udid;
    char *key;
    c11_ios_value_cb cb;
    void *ctx;
} query_op;

static void run_query(void *arg) {
    query_op *op = arg;
    char err[512] = {0};
    device_info *devices = NULL;
    size_t count = 0;
    int rc = usbmuxd_list_devices(&devices, &count, err, sizeof(err));
    if (rc != C11_IOS_OK) {
        set_error(op->ios, err);
        op->cb(op->ctx, rc, NULL);
        goto done;
    }
    int device_id = -1;
    for (size_t i = 0; i < count; i++) {
        if (strcmp(devices[i].udid, op->udid) == 0) {
            device_id = devices[i].device_id;
            break;
        }
    }
    if (device_id < 0) {
        set_error(op->ios, "device not found");
        op->cb(op->ctx, C11_IOS_ERR_NOT_FOUND, NULL);
        goto done;
    }
    int fd = -1;
    rc = usbmuxd_connect_service(device_id, 62078, &fd, err, sizeof(err));
    if (rc != C11_IOS_OK) {
        set_error(op->ios, err);
        op->cb(op->ctx, rc, NULL);
        goto done;
    }
    pair_record pr;
    char *value = NULL;
    rc = usbmuxd_read_pair_record(op->udid, &pr, err, sizeof(err));
    if (rc != C11_IOS_OK) {
        close(fd);
        set_error(op->ios, err);
        op->cb(op->ctx, rc, NULL);
        goto done;
    }
    rc = lockdown_tls_query(fd, &pr, op->key, &value, err, sizeof(err));
    pair_record_free(&pr);
    close(fd);
    if (rc != C11_IOS_OK) {
        set_error(op->ios, err);
        op->cb(op->ctx, rc, NULL);
        goto done;
    }
    op->cb(op->ctx, C11_IOS_OK, value);
    free(value);

done:
    usbmuxd_free_devices(devices, count);
    free(op->udid);
    free(op->key);
    free(op);
}

typedef struct {
    c11_ios *ios;
    char *udid;
    size_t max_elements;
    c11_ios_ax_cb cb;
    void *ctx;
} ax_op;

static void run_ax(void *arg) {
    ax_op *op = arg;
    char err[512] = {0};
    ax_tree tree;
    int rc = ax_walk(op->udid, op->max_elements, &tree, err, sizeof(err));
    if (rc != 0) {
        set_error(op->ios, err);
        op->cb(op->ctx, C11_IOS_ERR_IO, NULL, 0);
        free(op->udid);
        free(op);
        return;
    }
    c11_ios_ax_element *view = calloc(tree.count ? tree.count : 1, sizeof(*view));
    if (view == NULL) {
        ax_tree_free(&tree);
        set_error(op->ios, "out of memory");
        op->cb(op->ctx, C11_IOS_ERR_IO, NULL, 0);
        free(op->udid);
        free(op);
        return;
    }
    for (size_t i = 0; i < tree.count; i++) {
        view[i].caption = tree.items[i].caption;
        view[i].label = tree.items[i].label;
        view[i].value = tree.items[i].value;
        view[i].identifier = tree.items[i].identifier;
        view[i].platform_id = tree.items[i].platform_id;
        view[i].platform_id_len = tree.items[i].platform_id_len;
    }
    op->cb(op->ctx, C11_IOS_OK, view, tree.count);
    free(view);
    ax_tree_free(&tree);
    free(op->udid);
    free(op);
}

int c11_ios_ax_tree(c11_ios *ios, const char *udid, size_t max_elements, c11_ios_ax_cb cb,
                    void *ctx) {
    if (ios == NULL || udid == NULL || cb == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    ax_op *op = calloc(1, sizeof(*op));
    if (op == NULL) {
        return C11_IOS_ERR_IO;
    }
    op->udid = strdup(udid);
    if (op->udid == NULL) {
        free(op);
        return C11_IOS_ERR_IO;
    }
    op->ios = ios;
    op->max_elements = max_elements ? max_elements : 100;
    op->cb = cb;
    op->ctx = ctx;
    dispatch_async_f(ios->queue, op, run_ax);
    return C11_IOS_OK;
}

typedef struct {
    c11_ios *ios;
    char *udid;
    size_t max_elements;
    c11_ios_axp_cb cb;
    void *ctx;
} axp_op;

static void run_axp(void *arg) {
    axp_op *op = arg;
    char err[512] = {0};
    axp_tree tree;
    int rc = axp_walk(op->udid, op->max_elements, &tree, err, sizeof(err));
    if (rc != 0) {
        set_error(op->ios, err);
        op->cb(op->ctx, C11_IOS_ERR_IO, NULL, 0);
        free(op->udid);
        free(op);
        return;
    }
    c11_ios_axp_element *view = calloc(tree.count ? tree.count : 1, sizeof(*view));
    if (view == NULL) {
        axp_tree_free(&tree);
        set_error(op->ios, "out of memory");
        op->cb(op->ctx, C11_IOS_ERR_IO, NULL, 0);
        free(op->udid);
        free(op);
        return;
    }
    for (size_t i = 0; i < tree.count; i++) {
        const axp_element *e = &tree.items[i];
        view[i].role = e->role;
        view[i].label = e->label;
        view[i].value = e->value;
        view[i].identifier = e->identifier;
        view[i].parent = e->parent;
        view[i].depth = e->depth;
        view[i].enabled = e->enabled;
        view[i].has_frame = e->has_frame;
        view[i].x = e->x;
        view[i].y = e->y;
        view[i].width = e->w;
        view[i].height = e->h;
    }
    op->cb(op->ctx, C11_IOS_OK, view, tree.count);
    free(view);
    axp_tree_free(&tree);
    free(op->udid);
    free(op);
}

int c11_ios_axp_tree(c11_ios *ios, const char *udid, size_t max_elements, c11_ios_axp_cb cb,
                     void *ctx) {
    if (ios == NULL || udid == NULL || cb == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    axp_op *op = calloc(1, sizeof(*op));
    if (op == NULL) {
        return C11_IOS_ERR_IO;
    }
    op->udid = strdup(udid);
    if (op->udid == NULL) {
        free(op);
        return C11_IOS_ERR_IO;
    }
    op->ios = ios;
    op->max_elements = max_elements ? max_elements : 100;
    op->cb = cb;
    op->ctx = ctx;
    dispatch_async_f(ios->queue, op, run_axp);
    return C11_IOS_OK;
}

typedef struct {
    c11_ios *ios;
    axp_session *session;
    size_t max_elements;
    c11_ios_axp_cb cb;
    void *ctx;
} axp_session_op;

static void run_axp_session(void *arg) {
    axp_session_op *op = arg;
    char err[512] = {0};
    axp_tree tree;
    int rc = axp_session_walk(op->session, op->max_elements, &tree, err, sizeof(err));
    if (rc != 0) {
        set_error(op->ios, err);
        op->cb(op->ctx, C11_IOS_ERR_IO, NULL, 0);
        free(op);
        return;
    }
    c11_ios_axp_element *view = calloc(tree.count ? tree.count : 1, sizeof(*view));
    if (view == NULL) {
        axp_tree_free(&tree);
        set_error(op->ios, "out of memory");
        op->cb(op->ctx, C11_IOS_ERR_IO, NULL, 0);
        free(op);
        return;
    }
    for (size_t i = 0; i < tree.count; i++) {
        const axp_element *e = &tree.items[i];
        view[i].role = e->role;
        view[i].label = e->label;
        view[i].value = e->value;
        view[i].identifier = e->identifier;
        view[i].parent = e->parent;
        view[i].depth = e->depth;
        view[i].enabled = e->enabled;
        view[i].has_frame = e->has_frame;
        view[i].x = e->x;
        view[i].y = e->y;
        view[i].width = e->w;
        view[i].height = e->h;
    }
    op->cb(op->ctx, C11_IOS_OK, view, tree.count);
    free(view);
    axp_tree_free(&tree);
    free(op);
}

int c11_ios_axp_session_open(c11_ios *ios, const char *udid, c11_ios_axp_session **session) {
    if (ios == NULL || udid == NULL || session == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    *session = NULL;
    char err[512] = {0};
    axp_session *opened = axp_session_open(udid, err, sizeof(err));
    if (opened == NULL) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    *session = (c11_ios_axp_session *)opened;
    return C11_IOS_OK;
}

int c11_ios_axp_session_tree(c11_ios *ios, c11_ios_axp_session *session, size_t max_elements,
                             c11_ios_axp_cb cb, void *ctx) {
    if (ios == NULL || session == NULL || cb == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    axp_session_op *op = calloc(1, sizeof(*op));
    if (op == NULL) {
        return C11_IOS_ERR_IO;
    }
    op->ios = ios;
    op->session = (axp_session *)session;
    op->max_elements = max_elements ? max_elements : 100;
    op->cb = cb;
    op->ctx = ctx;
    dispatch_async_f(ios->queue, op, run_axp_session);
    return C11_IOS_OK;
}

void c11_ios_axp_session_close(c11_ios_axp_session *session) {
    axp_session_close((axp_session *)session);
}

int c11_ios_process_session_open(c11_ios *ios, const char *udid,
                                 c11_ios_process_session **session) {
    if (ios == NULL || udid == NULL || session == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    *session = NULL;
    char err[512] = {0};
    process_session *opened = process_session_open(udid, err, sizeof(err));
    if (opened == NULL) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    *session = (c11_ios_process_session *)opened;
    return C11_IOS_OK;
}

int c11_ios_process_list(c11_ios *ios, c11_ios_process_session *session,
                         c11_ios_process **out, size_t *count) {
    if (ios == NULL || session == NULL || out == NULL || count == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    *out = NULL;
    *count = 0;
    proc_entry *entries = NULL;
    size_t used = 0;
    char err[512] = {0};
    if (process_session_list((process_session *)session, &entries, &used, err, sizeof(err)) != 0) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    c11_ios_process *view = calloc(used ? used : 1, sizeof(*view));
    if (view == NULL) {
        proc_entries_free(entries, used);
        set_error(ios, "out of memory");
        return C11_IOS_ERR_IO;
    }
    for (size_t i = 0; i < used; i++) {
        view[i].pid = entries[i].pid;
        view[i].name = entries[i].name;
        view[i].path = entries[i].path;
    }
    /* The strings now belong to the view; release only the array. */
    free(entries);
    *out = view;
    *count = used;
    return C11_IOS_OK;
}

int c11_ios_process_launch(c11_ios *ios, c11_ios_process_session *session,
                           const char *bundle_id, int terminate_existing) {
    if (ios == NULL || session == NULL || bundle_id == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    char err[512] = {0};
    if (process_session_launch((process_session *)session, bundle_id, terminate_existing, err,
                               sizeof(err)) != 0) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    return C11_IOS_OK;
}

int c11_ios_process_terminate(c11_ios *ios, c11_ios_process_session *session,
                              const char *bundle_id) {
    if (ios == NULL || session == NULL || bundle_id == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    char err[512] = {0};
    if (process_session_terminate((process_session *)session, bundle_id, err, sizeof(err)) != 0) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    return C11_IOS_OK;
}

void c11_ios_process_session_close(c11_ios_process_session *session) {
    process_session_close((process_session *)session);
}

void c11_ios_processes_free(c11_ios_process *processes, size_t count) {
    if (processes == NULL) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        free((char *)processes[i].name);
        free((char *)processes[i].path);
    }
    free(processes);
}

int c11_ios_syslog_open(c11_ios *ios, const char *udid, c11_ios_syslog_session **session) {
    if (ios == NULL || udid == NULL || session == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    *session = NULL;
    char err[512] = {0};
    syslog_session *opened = syslog_open(udid, err, sizeof(err));
    if (opened == NULL) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    *session = (c11_ios_syslog_session *)opened;
    return C11_IOS_OK;
}

int c11_ios_syslog_next(c11_ios *ios, c11_ios_syslog_session *session, char **line) {
    if (ios == NULL || session == NULL || line == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    char err[512] = {0};
    int rc = syslog_next((syslog_session *)session, line, err, sizeof(err));
    if (rc < 0) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    return rc;
}

void c11_ios_syslog_free(char *line) { free(line); }

void c11_ios_syslog_close(c11_ios_syslog_session *session) {
    syslog_close((syslog_session *)session);
}

int c11_ios_crash_list(c11_ios *ios, const char *udid, char ***names, size_t *count) {
    if (ios == NULL || udid == NULL || names == NULL || count == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    char err[512] = {0};
    if (crash_list(udid, names, count, err, sizeof(err)) != 0) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    return C11_IOS_OK;
}

int c11_ios_crash_read(c11_ios *ios, const char *udid, const char *name, char **data,
                       size_t *len) {
    if (ios == NULL || udid == NULL || name == NULL || data == NULL || len == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    char err[512] = {0};
    if (crash_read(udid, name, data, len, err, sizeof(err)) != 0) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    return C11_IOS_OK;
}

void c11_ios_crash_free_names(char **names, size_t count) { crash_free_names(names, count); }

void c11_ios_crash_free_data(char *data) { free(data); }

int c11_ios_rsd_open(c11_ios *ios, const char *udid, const char *service,
                     c11_ios_rsd_conn **conn) {
    if (ios == NULL || udid == NULL || service == NULL || conn == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    *conn = NULL;
    char err[512] = {0};
    rsd_service_conn *opened = rsd_service_open(udid, service, err, sizeof(err));
    if (opened == NULL) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    *conn = (c11_ios_rsd_conn *)opened;
    return C11_IOS_OK;
}

int c11_ios_rsd_open_on_tunnel(c11_ios *ios, c11_ios_tunnel *tunnel, const char *service,
                               c11_ios_rsd_conn **conn) {
    if (ios == NULL || tunnel == NULL || service == NULL || conn == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    *conn = NULL;
    char err[512] = {0};
    rsd_service_conn *opened = rsd_service_open_on_tunnel(&tunnel->tunnel, service, err,
                                                          sizeof(err));
    if (opened == NULL) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    *conn = (c11_ios_rsd_conn *)opened;
    return C11_IOS_OK;
}

int c11_ios_rsd_fd(c11_ios *ios, c11_ios_rsd_conn *conn) {
    (void)ios;
    return rsd_service_fd((rsd_service_conn *)conn);
}

void c11_ios_rsd_close(c11_ios_rsd_conn *conn) { rsd_service_close((rsd_service_conn *)conn); }

int c11_ios_service_stream_open(c11_ios *ios, const char *udid, const char *service,
                                c11_ios_service_stream **stream) {
    if (ios == NULL || udid == NULL || service == NULL || stream == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    *stream = NULL;
    char err[512] = {0};
    service_stream *opened = service_stream_open(udid, service, err, sizeof(err));
    if (opened == NULL) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    *stream = (c11_ios_service_stream *)opened;
    return C11_IOS_OK;
}

int c11_ios_service_stream_read(c11_ios *ios, c11_ios_service_stream *stream, void *buf,
                                size_t len) {
    if (ios == NULL || stream == NULL || buf == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    char err[512] = {0};
    if (service_stream_read((service_stream *)stream, buf, len, err, sizeof(err)) != 0) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    return C11_IOS_OK;
}

int c11_ios_service_stream_write(c11_ios *ios, c11_ios_service_stream *stream, const void *buf,
                                 size_t len) {
    if (ios == NULL || stream == NULL || (buf == NULL && len > 0)) {
        return C11_IOS_ERR_INVALID;
    }
    char err[512] = {0};
    if (service_stream_write((service_stream *)stream, buf, len, err, sizeof(err)) != 0) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    return C11_IOS_OK;
}

int c11_ios_service_stream_shutdown(c11_ios *ios, c11_ios_service_stream *stream) {
    if (ios == NULL || stream == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    char err[512] = {0};
    if (service_stream_shutdown((service_stream *)stream, err, sizeof(err)) != 0) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    return C11_IOS_OK;
}

void c11_ios_service_stream_close(c11_ios_service_stream *stream) {
    service_stream_close((service_stream *)stream);
}

int c11_ios_screenshot_session_open(c11_ios *ios, const char *udid,
                                    c11_ios_screenshot_session **session) {
    if (ios == NULL || udid == NULL || session == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    *session = NULL;
    char err[512] = {0};
    screenshot_session *opened = screenshot_session_open(udid, err, sizeof(err));
    if (opened == NULL) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    *session = (c11_ios_screenshot_session *)opened;
    return C11_IOS_OK;
}

int c11_ios_screenshot(c11_ios *ios, c11_ios_screenshot_session *session, char **png,
                       size_t *len) {
    if (ios == NULL || session == NULL || png == NULL || len == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    char err[512] = {0};
    if (screenshot_session_capture((screenshot_session *)session, png, len, err, sizeof(err)) !=
        0) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    return C11_IOS_OK;
}

void c11_ios_screenshot_free(char *png) { free(png); }

void c11_ios_screenshot_session_close(c11_ios_screenshot_session *session) {
    screenshot_session_close((screenshot_session *)session);
}

int c11_ios_tunnel_open(c11_ios *ios, const char *udid, c11_ios_tunnel **tunnel) {
    if (ios == NULL || udid == NULL || tunnel == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    *tunnel = NULL;
    c11_ios_tunnel *t = calloc(1, sizeof(*t));
    if (t == NULL) {
        set_error(ios, "out of memory");
        return C11_IOS_ERR_IO;
    }
    char err[512] = {0};
    if (tunnel_open(udid, &t->tunnel, err, sizeof(err)) != 0) {
        set_error(ios, err);
        free(t);
        return C11_IOS_ERR_IO;
    }
    *tunnel = t;
    return C11_IOS_OK;
}

int c11_ios_tunnel_service(c11_ios *ios, c11_ios_tunnel *tunnel, const char *service, int *fd) {
    if (ios == NULL || tunnel == NULL || service == NULL || fd == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    char err[512] = {0};
    if (tunnel_service_connect_raw(&tunnel->tunnel, service, fd, err, sizeof(err)) != 0) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    return C11_IOS_OK;
}

void c11_ios_tunnel_close(c11_ios_tunnel *tunnel) {
    if (tunnel == NULL) {
        return;
    }
    tunnel_close(&tunnel->tunnel);
    free(tunnel);
}

int c11_ios_hid_session_open_on_tunnel(c11_ios *ios, c11_ios_tunnel *tunnel,
                                       c11_ios_hid_session **session) {
    if (ios == NULL || tunnel == NULL || session == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    *session = NULL;
    char err[512] = {0};
    hid_session *opened = hid_session_open_on_tunnel(&tunnel->tunnel, err, sizeof(err));
    if (opened == NULL) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    *session = (c11_ios_hid_session *)opened;
    return C11_IOS_OK;
}

int c11_ios_hid_session_open(c11_ios *ios, const char *udid, c11_ios_hid_session **session) {
    if (ios == NULL || udid == NULL || session == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    *session = NULL;
    char err[512] = {0};
    hid_session *opened = hid_session_open(udid, err, sizeof(err));
    if (opened == NULL) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    *session = (c11_ios_hid_session *)opened;
    return C11_IOS_OK;
}

void c11_ios_hid_session_close(c11_ios_hid_session *session) {
    hid_session_close((hid_session *)session);
}

int c11_ios_hid_touch(c11_ios *ios, c11_ios_hid_session *session, int type, uint16_t x,
                      uint16_t y) {
    if (ios == NULL || session == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    char err[512] = {0};
    if (hid_session_touch((hid_session *)session, type, x, y, err, sizeof(err)) != 0) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    return C11_IOS_OK;
}

int c11_ios_hid_button(c11_ios *ios, c11_ios_hid_session *session, const char *name,
                       const char *state) {
    if (ios == NULL || session == NULL || name == NULL || state == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    char err[512] = {0};
    if (hid_session_button((hid_session *)session, name, state, err, sizeof(err)) != 0) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    return C11_IOS_OK;
}

int c11_ios_hid_key(c11_ios *ios, c11_ios_hid_session *session, const uint16_t *usages,
                    size_t count) {
    if (ios == NULL || session == NULL || (usages == NULL && count > 0)) {
        return C11_IOS_ERR_INVALID;
    }
    char err[512] = {0};
    if (hid_session_key((hid_session *)session, usages, count, err, sizeof(err)) != 0) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    return C11_IOS_OK;
}

int c11_ios_hid_text(c11_ios *ios, c11_ios_hid_session *session, const char *text) {
    if (ios == NULL || session == NULL || text == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    char err[512] = {0};
    if (hid_session_text((hid_session *)session, text, err, sizeof(err)) != 0) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    return C11_IOS_OK;
}

int c11_ios_apps_list(c11_ios *ios, const char *udid, c11_ios_app **out, size_t *count) {
    if (ios == NULL || udid == NULL || out == NULL || count == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    *out = NULL;
    *count = 0;
    char err[512] = {0};
    app_entry *entries = NULL;
    size_t used = 0;
    if (apps_list(udid, &entries, &used, err, sizeof(err)) != 0) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    c11_ios_app *view = calloc(used ? used : 1, sizeof(*view));
    if (view == NULL) {
        apps_free(entries, used);
        set_error(ios, "out of memory");
        return C11_IOS_ERR_IO;
    }
    for (size_t i = 0; i < used; i++) {
        view[i].bundle_id = entries[i].bundle_id;
        view[i].name = entries[i].name;
        view[i].version = entries[i].version;
    }
    free(entries);
    *out = view;
    *count = used;
    return C11_IOS_OK;
}

int c11_ios_apps_uninstall(c11_ios *ios, const char *udid, const char *bundle_id) {
    if (ios == NULL || udid == NULL || bundle_id == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    char err[512] = {0};
    if (apps_uninstall(udid, bundle_id, err, sizeof(err)) != 0) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    return C11_IOS_OK;
}

int c11_ios_apps_install(c11_ios *ios, const char *udid, const char *remote_path) {
    if (ios == NULL || udid == NULL || remote_path == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    char err[512] = {0};
    if (apps_install(udid, remote_path, err, sizeof(err)) != 0) {
        set_error(ios, err);
        return C11_IOS_ERR_IO;
    }
    return C11_IOS_OK;
}

void c11_ios_apps_free(c11_ios_app *apps, size_t count) {
    if (apps == NULL) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        free((char *)apps[i].bundle_id);
        free((char *)apps[i].name);
        free((char *)apps[i].version);
    }
    free(apps);
}

int c11_ios_query_device(c11_ios *ios, const char *udid, const char *key,
                         c11_ios_value_cb cb, void *ctx) {
    if (ios == NULL || udid == NULL || key == NULL || cb == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    query_op *op = calloc(1, sizeof(*op));
    if (op == NULL) {
        return C11_IOS_ERR_IO;
    }
    op->ios = ios;
    op->udid = strdup(udid);
    op->key = strdup(key);
    op->cb = cb;
    op->ctx = ctx;
    if (op->udid == NULL || op->key == NULL) {
        free(op->udid);
        free(op->key);
        free(op);
        return C11_IOS_ERR_IO;
    }
    dispatch_async_f(ios->queue, op, run_query);
    return C11_IOS_OK;
}

const char *c11_ios_version(void) { return "0.1.0"; }
