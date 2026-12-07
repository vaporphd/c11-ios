/*
 * c11-ios — include/c11_ios.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * C11 client for iOS device services: usbmuxd/lockdown transport, DTX, and the
 * instruments/installation services built on it.
 *
 * Concurrency contract: every callback runs on the library's single serialized
 * loop thread. Never block inside a callback and never call c11_ios_destroy
 * from one; hand work to your own queue instead.
 */

#ifndef C11_IOS_H
#define C11_IOS_H

#include <stddef.h>
#include <stdint.h>

#include "c11_rtp.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct c11_ios c11_ios;

/* Error codes. Negative values are failures. */
enum {
    C11_IOS_OK = 0,
    C11_IOS_ERR_INVALID = -1,
    C11_IOS_ERR_IO = -2,
    C11_IOS_ERR_PROTOCOL = -3,
    C11_IOS_ERR_NOT_FOUND = -4,
    C11_IOS_ERR_TIMEOUT = -5,
    C11_IOS_ERR_CLOSED = -6,
};

/* One attached device, as usbmuxd reports it. Strings are borrowed and stay
 * valid only for the duration of the callback. */
typedef struct {
    const char *udid;
    const char *name;
    const char *product_type;
    const char *ios_version;
    int device_id;
} c11_ios_device;

typedef void (*c11_ios_devices_cb)(void *ctx, int status,
                                   const c11_ios_device *devices, size_t count);

/* Lifecycle. */
c11_ios *c11_ios_create(void);
void c11_ios_destroy(c11_ios *ios);

/* Last error message on the calling thread's handle. */
const char *c11_ios_last_error(c11_ios *ios);

/* List devices attached to usbmuxd. The callback runs on the loop thread. */
int c11_ios_list_devices(c11_ios *ios, c11_ios_devices_cb cb, void *ctx);

/* A lockdown QueryType result. value is borrowed for the call. */
typedef void (*c11_ios_value_cb)(void *ctx, int status, const char *value);

/* Query a lockdown key (e.g. "ProductVersion") on one device. */
int c11_ios_query_device(c11_ios *ios, const char *udid, const char *key,
                         c11_ios_value_cb cb, void *ctx);

/* One accessibility element. Strings and platform_id are borrowed for the
 * duration of the callback. */
typedef struct {
    const char *caption;
    const char *label;
    const char *value;
    const char *identifier;
    const uint8_t *platform_id;
    size_t platform_id_len;
} c11_ios_ax_element;

typedef void (*c11_ios_ax_cb)(void *ctx, int status, const c11_ios_ax_element *elements,
                              size_t count);

/* Walk the device's accessibility tree through the DTX core, without WDA.
 * max_elements bounds the walk (0 means the default). The callback runs on the
 * loop thread. */
int c11_ios_ax_tree(c11_ios *ios, const char *udid, size_t max_elements, c11_ios_ax_cb cb,
                    void *ctx);

/* One AXP element: the same tree with element frames. Strings are borrowed
 * for the duration of the callback. */
typedef struct {
    const char *role;
    const char *label;
    const char *value;
    const char *identifier;
    int parent;
    int depth;
    int enabled;
    int has_frame;
    double x;
    double y;
    double width;
    double height;
} c11_ios_axp_element;

typedef void (*c11_ios_axp_cb)(void *ctx, int status, const c11_ios_axp_element *elements,
                               size_t count);

/* Walk the frontmost app through AccessibilityPlatformTranslation. Unlike
 * c11_ios_ax_tree, every element carries a frame in device points.
 * max_elements bounds the walk (0 means the default). */
int c11_ios_axp_tree(c11_ios *ios, const char *udid, size_t max_elements, c11_ios_axp_cb cb,
                     void *ctx);

/* A persistent AXP connection. Open it once and walk repeatedly; opening
 * pays the tunnel, DTX and subscription cost. Not safe for concurrent walks. */
typedef struct c11_ios_axp_session c11_ios_axp_session;

/* Opens the session synchronously. */
int c11_ios_axp_session_open(c11_ios *ios, const char *udid, c11_ios_axp_session **session);
/* Walks the frontmost app through an open session. The callback runs on the
 * loop thread and receives borrowed strings. */
int c11_ios_axp_session_tree(c11_ios *ios, c11_ios_axp_session *session, size_t max_elements,
                             c11_ios_axp_cb cb, void *ctx);
void c11_ios_axp_session_close(c11_ios_axp_session *session);

/* One running process, as CoreDevice's appservice reports it. Strings are
 * owned by the returned array; free with c11_ios_processes_free. */
typedef struct {
    int64_t pid;
    const char *name;
    const char *path;
} c11_ios_process;

/* A persistent appservice connection for process control. Calls are
 * synchronous and not safe for concurrent use. */
typedef struct c11_ios_process_session c11_ios_process_session;

int c11_ios_process_session_open(c11_ios *ios, const char *udid,
                                 c11_ios_process_session **session);
int c11_ios_process_list(c11_ios *ios, c11_ios_process_session *session,
                         c11_ios_process **out, size_t *count);
int c11_ios_process_launch(c11_ios *ios, c11_ios_process_session *session,
                           const char *bundle_id, int terminate_existing);
int c11_ios_process_terminate(c11_ios *ios, c11_ios_process_session *session,
                              const char *bundle_id);
void c11_ios_process_session_close(c11_ios_process_session *session);
void c11_ios_processes_free(c11_ios_process *processes, size_t count);

/* A device syslog stream. Lines are UTF-8 and do not include the newline. */
typedef struct c11_ios_syslog_session c11_ios_syslog_session;

int c11_ios_syslog_open(c11_ios *ios, const char *udid, c11_ios_syslog_session **session);
/* Returns 1 with a line, 0 when none arrived within a second, or a negative
 * error code. Free the line with c11_ios_syslog_free. */
int c11_ios_syslog_next(c11_ios *ios, c11_ios_syslog_session *session, char **line);
void c11_ios_syslog_free(char *line);
void c11_ios_syslog_close(c11_ios_syslog_session *session);

/* Crash reports. List names, then read one by name. */
int c11_ios_crash_list(c11_ios *ios, const char *udid, char ***names, size_t *count);
int c11_ios_crash_read(c11_ios *ios, const char *udid, const char *name, char **data, size_t *len);
void c11_ios_crash_free_names(char **names, size_t count);
void c11_ios_crash_free_data(char *data);

/* A raw RSD service connection over the native tunnel. The caller owns the
 * protocol. */
typedef struct c11_ios_rsd_conn c11_ios_rsd_conn;

int c11_ios_rsd_open(c11_ios *ios, const char *udid, const char *service,
                     c11_ios_rsd_conn **conn);
/* The socket descriptor; owned by the connection, valid until close. */
int c11_ios_rsd_fd(c11_ios *ios, c11_ios_rsd_conn *conn);
void c11_ios_rsd_close(c11_ios_rsd_conn *conn);

/* A byte stream to a lockdown StartService, with TLS handled internally.
 * Used for protocols such as CoreDeviceProxy's packet tunnel. */
typedef struct c11_ios_service_stream c11_ios_service_stream;

int c11_ios_service_stream_open(c11_ios *ios, const char *udid, const char *service,
                                c11_ios_service_stream **stream);
/* Reads exactly len bytes; returns C11_IOS_OK or an error code. */
int c11_ios_service_stream_read(c11_ios *ios, c11_ios_service_stream *stream, void *buf,
                                size_t len);
int c11_ios_service_stream_write(c11_ios *ios, c11_ios_service_stream *stream, const void *buf,
                                 size_t len);
/* Stops a blocked read without destroying the stream. */
int c11_ios_service_stream_shutdown(c11_ios *ios, c11_ios_service_stream *stream);
void c11_ios_service_stream_close(c11_ios_service_stream *stream);

/* CoreDeviceProxy packet tunnel. It carries bare IPv6 packets between the
 * host and the device; only UDP is implemented, because every other service
 * goes over RSD. This is the media path: the screen stream arrives on a UDP
 * port the device is told in the start request. */
typedef struct c11_ios_ustun c11_ios_ustun;
typedef struct c11_ios_udp c11_ios_udp;

int c11_ios_ustun_open(c11_ios *ios, const char *udid, c11_ios_ustun **tun);
/* Addresses as the device reports them (usable in the display start request). */
const char *c11_ios_ustun_client_addr(c11_ios_ustun *tun);
const char *c11_ios_ustun_server_addr(c11_ios_ustun *tun);
void c11_ios_ustun_close(c11_ios_ustun *tun);

/* Binds a local UDP port on the tunnel; 0 picks a free one. */
int c11_ios_ustun_udp_open(c11_ios_ustun *tun, uint16_t port, c11_ios_udp **sock);
uint16_t c11_ios_ustun_udp_port(c11_ios_udp *sock);
/* Returns 0 with one datagram, 1 on timeout, -1 when the tunnel is closed. */
int c11_ios_ustun_udp_recv(c11_ios_udp *sock, void *buf, size_t cap, size_t *got,
                           int timeout_ms);
int c11_ios_ustun_udp_send(c11_ios_udp *sock, const void *buf, size_t len, const char *dst,
                           uint16_t dst_port);
uint64_t c11_ios_ustun_udp_drops(c11_ios_udp *sock);
void c11_ios_ustun_udp_close(c11_ios_udp *sock);
/* 1 once the tunnel reader stopped (the reason lands in err); 0 while alive. */
int c11_ios_ustun_failed(c11_ios_ustun *tun, char *err, size_t errlen);

/* The device screen stream: RTP over the packet tunnel, depacketized into
 * Annex-B access units. Each complete unit is handed to the callback from the
 * reader thread; the bytes are valid for the duration of the call. */
typedef struct c11_ios_screen c11_ios_screen;
typedef void (*c11_ios_screen_au_fn)(void *ctx, const c11_ios_rtp_au *au);

typedef struct {
    uint64_t packets;
    uint64_t aus;
    uint64_t keyframes;
    uint64_t rtcp_sent;
    uint64_t pli_sent;
    uint64_t drops;
    int width;
    int height;
    int framerate;
    int payload_type;
    /* 0 once the reader stopped: the tunnel failed or the UDP queue closed.
     * error carries the reason; the stream never resumes by itself. */
    int alive;
    char error[160];
} c11_ios_screen_stats_t;

c11_ios_screen *c11_ios_screen_open(c11_ios *ios, const char *udid, int64_t width,
                                    int64_t height, c11_ios_screen_au_fn on_au, void *ctx);
/* Asks the device for a keyframe (RTCP PLI). */
int c11_ios_screen_request_keyframe(c11_ios_screen *screen);
void c11_ios_screen_stats(c11_ios_screen *screen, c11_ios_screen_stats_t *out);
/* Where the device sends RTP from; the same UDP port carries our RTCP back. */
int c11_ios_screen_config(c11_ios_screen *screen, char *source_ip, size_t source_ip_len,
                          uint16_t *source_port);
void c11_ios_screen_close(c11_ios_screen *screen);

/* A PNG capture session through screenservice. */
typedef struct c11_ios_screenshot_session c11_ios_screenshot_session;

int c11_ios_screenshot_session_open(c11_ios *ios, const char *udid,
                                    c11_ios_screenshot_session **session);
int c11_ios_screenshot(c11_ios *ios, c11_ios_screenshot_session *session, char **png,
                       size_t *len);
void c11_ios_screenshot_free(char *png);
void c11_ios_screenshot_session_close(c11_ios_screenshot_session *session);

/* Installed applications (installation_proxy). Strings are owned by the
 * array; free with c11_ios_apps_free. */
typedef struct {
    const char *bundle_id;
    const char *name;
    const char *version;
} c11_ios_app;

int c11_ios_apps_list(c11_ios *ios, const char *udid, c11_ios_app **out, size_t *count);
int c11_ios_apps_uninstall(c11_ios *ios, const char *udid, const char *bundle_id);
/* Installs an IPA already uploaded to the device (see AFC). */
int c11_ios_apps_install(c11_ios *ios, const char *udid, const char *remote_path);
void c11_ios_apps_free(c11_ios_app *apps, size_t count);

/* HID over the RSD tunnel: dtuhidd universal touchscreen/keyboard and Indigo
 * buttons. The touchscreen surface authenticates only while a CoreDevice media
 * stream is running. Coordinates are 0..65535 across the panel. */
typedef struct c11_ios_hid_session c11_ios_hid_session;

enum {
    C11_IOS_TOUCH_CONTACT = 0,
    C11_IOS_TOUCH_RELEASE = 1,
    C11_IOS_TOUCH_TAP = 2,
};

int c11_ios_hid_session_open(c11_ios *ios, const char *udid, c11_ios_hid_session **session);
void c11_ios_hid_session_close(c11_ios_hid_session *session);
int c11_ios_hid_touch(c11_ios *ios, c11_ios_hid_session *session, int type, uint16_t x,
                      uint16_t y);
/* name: home, lock, volume-up, volume-down, mute, siri.
 * state: press, down, up, canceled. */
int c11_ios_hid_button(c11_ios *ios, c11_ios_hid_session *session, const char *name,
                      const char *state);
/* Full set of pressed HID usages; an empty set releases every key. */
int c11_ios_hid_key(c11_ios *ios, c11_ios_hid_session *session, const uint16_t *usages,
                    size_t count);
/* Types ASCII text using the US layout. */
int c11_ios_hid_text(c11_ios *ios, c11_ios_hid_session *session, const char *text);

/* Loopback HTTP Control API: HID, screenshots and the app catalog. The
 * server runs on its own threads; device calls are serialized. addr is
 * "host:port", port 0 picks a free one. */
typedef struct c11_ios_control c11_ios_control;

int c11_ios_control_start(c11_ios *ios, const char *udid, const char *addr,
                          c11_ios_control **control);
int c11_ios_control_port(c11_ios_control *control);
void c11_ios_control_stop(c11_ios_control *control);

/* Library version, e.g. "0.1.0". */

const char *c11_ios_version(void);

#ifdef __cplusplus
}
#endif

#endif /* C11_IOS_H */
