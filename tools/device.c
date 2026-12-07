/*
 * c11-ios — tools/device.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * c11-ios-device -udid U -control host:port [-signaling ws://...] [-fps 60]
 *
 * The device process in C: Control API, screen stream over the packet tunnel,
 * and the libwebrtc publisher. This replaces the Go iosdrv-device for the
 * media path; the daemon keeps its own signaling room.
 */

#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "c11_ios.h"
#include "c11_publisher.h"
#include "control.h"
#include "json.h"

static volatile sig_atomic_t stop_requested;

static void on_signal(int sig) {
    (void)sig;
    stop_requested = 1;
}

typedef struct {
    c11_ios *ios;
    c11_ios_screen *screen;
    c11_publisher *publisher;
    control_server *control;
    pthread_mutex_t screen_mu;
    int width;
    int height;
    uint64_t written;
} device;

static void on_keyframe_request(void *ctx) {
    device *d = ctx;
    pthread_mutex_lock(&d->screen_mu);
    if (d->screen != NULL) {
        c11_ios_screen_request_keyframe(d->screen);
    }
    pthread_mutex_unlock(&d->screen_mu);
}

static void on_au(void *ctx, const c11_ios_rtp_au *au) {
    device *d = ctx;
    if (au == NULL || au->data == NULL || au->len == 0) {
        return;
    }
    control_publish_au(d->control, au->data, au->len, au->keyframe);
    if (d->publisher != NULL) {
        /* The publisher builds its own timeline; a duration of 0 asks it to
         * use one frame interval. */
        if (c11_publisher_write(d->publisher, au->data, au->len, 0) == 0) {
            d->written++;
        }
    }
}

static void metrics(json_writer *w, void *ctx) {
    device *d = ctx;
    c11_ios_screen_stats_t stream;
    memset(&stream, 0, sizeof(stream));
    pthread_mutex_lock(&d->screen_mu);
    if (d->screen != NULL) {
        c11_ios_screen_stats(d->screen, &stream);
    }
    pthread_mutex_unlock(&d->screen_mu);
    jw_element(w);
    jw_key(w, "stream");
    jw_object_open(w);
    jw_element(w);
    jw_key(w, "packets");
    jw_int(w, (long long)stream.packets);
    jw_element(w);
    jw_key(w, "aus");
    jw_int(w, (long long)stream.aus);
    jw_element(w);
    jw_key(w, "keyframes");
    jw_int(w, (long long)stream.keyframes);
    jw_element(w);
    jw_key(w, "drops");
    jw_int(w, (long long)stream.drops);
    jw_element(w);
    jw_key(w, "rtcp");
    jw_int(w, (long long)stream.rtcp_sent);
    jw_element(w);
    jw_key(w, "pli");
    jw_int(w, (long long)stream.pli_sent);
    jw_element(w);
    jw_key(w, "payload");
    jw_int(w, stream.payload_type);
    jw_element(w);
    jw_key(w, "framerate");
    jw_int(w, stream.framerate);
    jw_element(w);
    jw_key(w, "alive");
    jw_bool(w, stream.alive);
    jw_element(w);
    jw_key(w, "error");
    jw_string(w, stream.error);
    jw_object_close(w);

    c11_publisher_stats pub;
    memset(&pub, 0, sizeof(pub));
    if (d->publisher != NULL) {
        c11_publisher_get_stats(d->publisher, &pub);
    }
    jw_element(w);
    jw_key(w, "publisher");
    jw_object_open(w);
    jw_element(w);
    jw_key(w, "connected");
    jw_bool(w, pub.connected);
    jw_element(w);
    jw_key(w, "writes");
    jw_int(w, (long long)d->written);
    jw_element(w);
    jw_key(w, "decoded");
    jw_int(w, (long long)pub.decoded);
    jw_element(w);
    jw_key(w, "pushed");
    jw_int(w, (long long)pub.pushed);
    jw_element(w);
    jw_key(w, "dropped");
    jw_int(w, (long long)pub.dropped);
    jw_element(w);
    jw_key(w, "keyframes");
    jw_int(w, (long long)pub.keyframes);
    jw_element(w);
    jw_key(w, "frames_encoded");
    jw_int(w, (long long)pub.frames_encoded);
    jw_element(w);
    jw_key(w, "bytes_sent");
    jw_int(w, (long long)pub.bytes_sent);
    jw_element(w);
    jw_key(w, "packets_sent");
    jw_int(w, (long long)pub.packets_sent);
    jw_element(w);
    jw_key(w, "fps");
    jw_double(w, pub.fps);
    jw_object_close(w);

    jw_element(w);
    jw_key(w, "viewers");
    jw_array_open(w);
    for (int i = 0; i < pub.viewer_count; i++) {
        c11_publisher_viewer_stats *v = &pub.viewer[i];
        jw_element(w);
        jw_object_open(w);
        jw_element(w);
        jw_key(w, "id");
        jw_string(w, v->id);
        jw_element(w);
        jw_key(w, "connected");
        jw_bool(w, v->connected);
        jw_element(w);
        jw_key(w, "bytes_sent");
        jw_int(w, (long long)v->bytes_sent);
        jw_element(w);
        jw_key(w, "frames_encoded");
        jw_int(w, (long long)v->frames_encoded);
        jw_element(w);
        jw_key(w, "keyframes");
        jw_int(w, (long long)v->keyframes);
        jw_element(w);
        jw_key(w, "fps");
        jw_double(w, v->fps);
        jw_element(w);
        jw_key(w, "size");
        char size[32];
        snprintf(size, sizeof(size), "%dx%d", v->width, v->height);
        jw_string(w, size);
        jw_element(w);
        jw_key(w, "limit");
        jw_string(w, v->limitation);
        jw_object_close(w);
    }
    jw_array_close(w);
}

static int reopen_screen(device *d, const char *udid) {
    pthread_mutex_lock(&d->screen_mu);
    c11_ios_screen *old = d->screen;
    d->screen = NULL;
    pthread_mutex_unlock(&d->screen_mu);

    c11_ios_screen_close(old);

    c11_ios_screen *fresh = c11_ios_screen_open(d->ios, udid, d->width, d->height, on_au, d);
    if (fresh == NULL) {
        fprintf(stderr, "c11-ios-device: screen restart failed: %s\n", c11_ios_last_error(d->ios));
        fflush(stderr);
        return -1;
    }
    pthread_mutex_lock(&d->screen_mu);
    d->screen = fresh;
    pthread_mutex_unlock(&d->screen_mu);

    c11_ios_screen_stats_t st;
    memset(&st, 0, sizeof(st));
    c11_ios_screen_stats(fresh, &st);
    fprintf(stderr, "c11-ios-device: screen restarted (payload=%d fps=%d)\n", st.payload_type,
            st.framerate);
    fflush(stderr);
    return 0;
}

int main(int argc, char **argv) {
    const char *udid = NULL;
    const char *control_addr = "127.0.0.1:7430";
    const char *signaling = NULL;
    int fps = 60;
    int width = 1170;
    int height = 2532;
    for (int i = 1; i < argc; i++) {
        const char *next = i + 1 < argc ? argv[i + 1] : NULL;
        if (strcmp(argv[i], "-udid") == 0 && next != NULL) {
            udid = argv[++i];
        } else if (strcmp(argv[i], "-control") == 0 && next != NULL) {
            control_addr = argv[++i];
        } else if (strcmp(argv[i], "-signaling") == 0 && next != NULL) {
            signaling = argv[++i];
        } else if (strcmp(argv[i], "-fps") == 0 && next != NULL) {
            fps = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-width") == 0 && next != NULL) {
            width = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-height") == 0 && next != NULL) {
            height = atoi(argv[++i]);
        } else {
            fprintf(stderr, "c11-ios-device: unknown argument %s\n", argv[i]);
            return 2;
        }
    }
    if (udid == NULL) {
        fprintf(stderr,
                "usage: c11-ios-device -udid U [-control host:port] [-signaling ws://...] "
                "[-fps N] [-width W -height H]\n");
        return 2;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    c11_ios *ios = c11_ios_create();
    if (ios == NULL) {
        fprintf(stderr, "c11-ios-device: cannot create handle\n");
        return 1;
    }
    device d = {.ios = ios, .width = width, .height = height};
    pthread_mutex_init(&d.screen_mu, NULL);
    char err[512] = {0};

    d.control = control_start(udid, control_addr, err, sizeof(err));
    if (d.control == NULL) {
        fprintf(stderr, "c11-ios-device: control: %s\n", err);
        c11_ios_destroy(ios);
        return 1;
    }
    control_set_video(d.control, width, height);
    control_set_metrics(d.control, metrics, &d);
    printf("c11-ios-device: control http://%s\n", control_addr);
    fflush(stdout);

    if (signaling != NULL && signaling[0] != '\0') {
        d.publisher = c11_publisher_create(signaling, width, height, fps, on_keyframe_request, &d,
                                           err, sizeof(err));
        if (d.publisher == NULL) {
            fprintf(stderr, "c11-ios-device: publisher: %s\n", err);
            control_stop(d.control);
            c11_ios_destroy(ios);
            return 1;
        }
        printf("c11-ios-device: publishing to %s\n", signaling);
        fflush(stdout);
    }

    d.screen = c11_ios_screen_open(ios, udid, width, height, on_au, &d);
    if (d.screen == NULL) {
        fprintf(stderr, "c11-ios-device: screen: %s\n", c11_ios_last_error(ios));
        if (d.publisher != NULL) {
            c11_publisher_destroy(d.publisher);
        }
        control_stop(d.control);
        c11_ios_destroy(ios);
        return 1;
    }
    c11_ios_screen_stats_t stream;
    c11_ios_screen_stats(d.screen, &stream);
    printf("c11-ios-device: screen payload=%d fps=%d\n", stream.payload_type, stream.framerate);
    fflush(stdout);

    int restarts = 0;
    while (!stop_requested) {
        sleep(1);
        c11_ios_screen_stats_t st;
        memset(&st, 0, sizeof(st));
        pthread_mutex_lock(&d.screen_mu);
        int have = d.screen != NULL;
        if (have) {
            c11_ios_screen_stats(d.screen, &st);
        }
        pthread_mutex_unlock(&d.screen_mu);
        if (!have || !st.alive) {
            if (have) {
                fprintf(stderr, "c11-ios-device: screen stopped: %s\n", st.error);
                fflush(stderr);
            }
            if (reopen_screen(&d, udid) == 0) {
                restarts = 0;
            } else if (++restarts >= 5) {
                fprintf(stderr, "c11-ios-device: screen restart failed %d times, giving up\n",
                        restarts);
                break;
            } else {
                sleep(3);
            }
        }
    }
    printf("c11-ios-device: stopping\n");
    c11_ios_screen_close(d.screen);
    if (d.publisher != NULL) {
        c11_publisher_destroy(d.publisher);
    }
    control_stop(d.control);
    c11_ios_destroy(ios);
    return 0;
}
