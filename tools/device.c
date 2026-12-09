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
#include <time.h>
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
    pthread_mutex_t key_mu;
    pthread_mutex_t stats_mu;
    uint8_t *last_key;
    size_t last_key_len;
    int width;
    int height;
    uint64_t written;
    uint32_t last_rtp_ts;
    int have_rtp_ts;

    /* media watchdog */
    uint64_t last_aus;
    uint64_t last_encoded;
    int stalled_seconds;
    uint64_t media_restarts;
    int media_restarts_2min;
    time_t media_window_start;
    uint64_t last_written;
    uint64_t last_decoded;
    int decode_stall_seconds;
    int decode_slow_seconds;
    uint64_t key_requests;
    uint64_t decoder_resets;
    uint64_t capture_restarts;
    uint64_t screen_restarts;
    uint64_t screen_open_failures;
    char screen_error[192];
    uint64_t last_capture_aus;
    int capture_stall_seconds;
    time_t last_key_request;
    int key_requests_since_decode;

    /* Device-side half of the tap budget: tap request start -> first AU after
     * it reaches the publisher. The rest is decode/encode/pacer/jitter. */
    uint64_t last_tap_measured_ns;
    uint64_t tap_au_sum_us;
    uint64_t tap_au_count;
    uint64_t tap_au_max_us;
} device;

static uint64_t monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void on_keyframe_request(void *ctx) {
    device *d = ctx;
    /* No cached AU: replay the last decoded frame so the viewer sees the
     * static screen, then ask the device for a fresh IDR. */
    if (d->publisher != NULL) {
        c11_publisher_replay_last(d->publisher);
    }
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
    uint64_t tap = control_last_touch_ns();
    if (tap > 0 && tap != __atomic_load_n(&d->last_tap_measured_ns, __ATOMIC_RELAXED)) {
        uint64_t now = monotonic_ns();
        /* Only the first AU after the tap belongs to it; a later one is just
         * steady-state video. 500 ms covers a busy device without mixing taps. */
        if (now > tap && now - tap < 500ull * 1000000ull) {
            __atomic_store_n(&d->last_tap_measured_ns, tap, __ATOMIC_RELAXED);
            uint64_t us = (now - tap) / 1000ull;
            __atomic_add_fetch(&d->tap_au_sum_us, us, __ATOMIC_RELAXED);
            __atomic_add_fetch(&d->tap_au_count, 1, __ATOMIC_RELAXED);
            uint64_t prev = __atomic_load_n(&d->tap_au_max_us, __ATOMIC_RELAXED);
            while (us > prev &&
                   !__atomic_compare_exchange_n(&d->tap_au_max_us, &prev, us, 0,
                                                __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            }
        }
    }
    control_publish_au(d->control, au->data, au->len, au->keyframe);
    if (au->keyframe) {
        uint8_t *copy = malloc(au->len);
        if (copy != NULL) {
            memcpy(copy, au->data, au->len);
            pthread_mutex_lock(&d->key_mu);
            free(d->last_key);
            d->last_key = copy;
            d->last_key_len = au->len;
            pthread_mutex_unlock(&d->key_mu);
        }
    }
    if (d->publisher != NULL) {
        /* Feed the real RTP delta: the publisher used a fixed frame interval,
         * so bursty arrival drifted away from wall time and the encoder
         * released frames in two-second batches. */
        int duration_ms = 0;
        if (d->have_rtp_ts) {
            uint32_t delta = au->timestamp - d->last_rtp_ts;
            duration_ms = (int)((uint64_t)delta * 1000ull / 90000ull);
            if (duration_ms <= 0) {
                duration_ms = 1;
            }
        }
        d->last_rtp_ts = au->timestamp;
        d->have_rtp_ts = 1;
        if (c11_publisher_write(d->publisher, au->data, au->len, duration_ms) == 0) {
            d->written++;
        }
    }
}

/* on_viewer pushes the cached keyframe to a late viewer, or asks the device
 * for one when the stream has not produced a keyframe yet. */
static void on_viewer(void *ctx, const char *viewer) {
    (void)viewer;
    device *d = ctx;
    pthread_mutex_lock(&d->key_mu);
    uint8_t *copy = NULL;
    size_t len = d->last_key_len;
    if (d->last_key != NULL && len > 0) {
        copy = malloc(len);
        if (copy != NULL) {
            memcpy(copy, d->last_key, len);
        } else {
            len = 0;
        }
    }
    pthread_mutex_unlock(&d->key_mu);

    if (copy != NULL && len > 0) {
        if (d->publisher != NULL) {
            c11_publisher_write(d->publisher, copy, len, 0);
        }
        free(copy);
        return;
    }
    if (d->publisher != NULL) {
        c11_publisher_replay_last(d->publisher);
    }
    pthread_mutex_lock(&d->screen_mu);
    if (d->screen != NULL) {
        c11_ios_screen_request_keyframe(d->screen);
    }
    pthread_mutex_unlock(&d->screen_mu);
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
    jw_key(w, "media_drift_ms");
    jw_double(w, pub.media_drift_ms);
    jw_element(w);
    jw_key(w, "queue_ms");
    jw_double(w, pub.queue_ms);
    jw_element(w);
    jw_key(w, "queue_ms_max");
    jw_double(w, pub.queue_ms_max);
    jw_element(w);
    jw_key(w, "decode_ms");
    jw_double(w, pub.decode_ms);
    jw_element(w);
    jw_key(w, "decode_ms_max");
    jw_double(w, pub.decode_ms_max);
    jw_element(w);
    jw_key(w, "encode_ms");
    jw_double(w, pub.encode_ms);
    jw_element(w);
    jw_key(w, "encode_ms_max");
    jw_double(w, pub.encode_ms_max);
    jw_element(w);
    uint64_t tap_count = __atomic_load_n(&d->tap_au_count, __ATOMIC_RELAXED);
    uint64_t tap_sum = __atomic_load_n(&d->tap_au_sum_us, __ATOMIC_RELAXED);
    jw_key(w, "tap_to_au_ms");
    jw_double(w, tap_count ? (double)tap_sum / (double)tap_count / 1000.0 : 0.0);
    jw_element(w);
    jw_key(w, "tap_to_au_ms_max");
    jw_double(w, (double)__atomic_load_n(&d->tap_au_max_us, __ATOMIC_RELAXED) / 1000.0);
    jw_element(w);
    jw_key(w, "pacer_ms");
    jw_double(w, pub.pacer_ms);
    jw_element(w);
    jw_key(w, "nacks");
    jw_int(w, (long long)pub.nacks);
    jw_element(w);
    jw_key(w, "retransmitted");
    jw_int(w, (long long)pub.retransmitted);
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

    uint64_t media_restarts;
    int unhealthy, stalled;
    pthread_mutex_lock(&d->stats_mu);
    media_restarts = d->media_restarts;
    stalled = d->stalled_seconds;
    unhealthy = d->media_restarts_2min >= 3 &&
                (time(NULL) - d->media_window_start) <= 120;
    pthread_mutex_unlock(&d->stats_mu);
    jw_element(w);
    jw_key(w, "media_restarts");
    jw_int(w, (long long)media_restarts);
    jw_element(w);
    jw_key(w, "stalled_for_ms");
    jw_int(w, (long long)stalled * 1000);
    jw_element(w);
    jw_key(w, "unhealthy");
    jw_bool(w, unhealthy);
    pthread_mutex_lock(&d->stats_mu);
    uint64_t key_requests = d->key_requests;
    int decode_stall = d->decode_stall_seconds;
    pthread_mutex_unlock(&d->stats_mu);
    jw_element(w);
    jw_key(w, "key_requests");
    jw_int(w, (long long)key_requests);
    jw_element(w);
    jw_key(w, "decode_stall_s");
    jw_int(w, (long long)decode_stall);
    pthread_mutex_lock(&d->stats_mu);
    uint64_t decoder_resets = d->decoder_resets;
    pthread_mutex_unlock(&d->stats_mu);
    jw_element(w);
    jw_key(w, "decoder_resets");
    jw_int(w, (long long)decoder_resets);
    pthread_mutex_lock(&d->stats_mu);
    uint64_t capture_restarts = d->capture_restarts;
    uint64_t screen_restarts = d->screen_restarts;
    uint64_t screen_open_failures = d->screen_open_failures;
    char screen_error[sizeof(d->screen_error)];
    snprintf(screen_error, sizeof(screen_error), "%s", d->screen_error);
    pthread_mutex_unlock(&d->stats_mu);
    jw_element(w);
    jw_key(w, "capture_restarts");
    jw_int(w, (long long)capture_restarts);
    jw_element(w);
    jw_key(w, "screen_restarts");
    jw_int(w, (long long)screen_restarts);
    jw_element(w);
    jw_key(w, "screen_open_failures");
    jw_int(w, (long long)screen_open_failures);
    jw_element(w);
    jw_key(w, "screen_error");
    jw_string(w, screen_error);
}

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void record_screen_failure(device *d, const char *why) {
    pthread_mutex_lock(&d->stats_mu);
    d->screen_open_failures++;
    snprintf(d->screen_error, sizeof(d->screen_error), "%s", why != NULL ? why : "");
    pthread_mutex_unlock(&d->stats_mu);
}

static int reopen_screen(device *d, const char *udid) {
    int64_t started_ms = mono_ms();
    pthread_mutex_lock(&d->screen_mu);
    c11_ios_screen *old = d->screen;
    d->screen = NULL;
    pthread_mutex_unlock(&d->screen_mu);

    c11_ios_screen_close(old);

    c11_ios_screen *fresh = c11_ios_screen_open(d->ios, udid, d->width, d->height, on_au, d);
    if (fresh == NULL) {
        const char *why = c11_ios_last_error(d->ios);
        record_screen_failure(d, why);
        fprintf(stderr, "c11-ios-device: screen restart failed after %lld ms: %s\n",
                (long long)(mono_ms() - started_ms), why);
        fflush(stderr);
        return -1;
    }
    pthread_mutex_lock(&d->screen_mu);
    d->screen = fresh;
    pthread_mutex_unlock(&d->screen_mu);
    pthread_mutex_lock(&d->stats_mu);
    d->screen_restarts++;
    pthread_mutex_unlock(&d->stats_mu);

    c11_ios_screen_stats_t st;
    memset(&st, 0, sizeof(st));
    c11_ios_screen_stats(fresh, &st);
    fprintf(stderr, "c11-ios-device: screen restarted in %lld ms (payload=%d fps=%d)\n",
            (long long)(mono_ms() - started_ms), st.payload_type, st.framerate);
    fflush(stderr);
    return 0;
}

int main(int argc, char **argv) {
    /* The supervisor redirects stdout to a file. Without line buffering the
     * stats and failure lines sit in the buffer for minutes, so a post-mortem
     * of a stream death reads stale data. */
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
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
    pthread_mutex_init(&d.key_mu, NULL);
    pthread_mutex_init(&d.stats_mu, NULL);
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
        c11_publisher_set_viewer_callback(d.publisher, on_viewer, &d);
        printf("c11-ios-device: publishing to %s\n", signaling);
        fflush(stdout);
    }

    d.screen = NULL;
    /* A screen open can fail transiently right after a (re)start while the
     * device still tears down the previous lockdown sessions ("tls: raw
     * read"). Retry in place: the control API and the warmed HID session stay
     * alive instead of handing the whole process to the supervisor. */
    for (int attempt = 0; attempt < 20; attempt++) {
        d.screen = c11_ios_screen_open(ios, udid, width, height, on_au, &d);
        if (d.screen != NULL) {
            break;
        }
        const char *why = c11_ios_last_error(ios);
        record_screen_failure(&d, why);
        fprintf(stderr, "c11-ios-device: screen open failed: %s (attempt %d/20)\n", why,
                attempt + 1);
        fflush(stderr);
        int delay_ms = 500 << (attempt < 2 ? attempt : 2);
        if (delay_ms > 2000) {
            delay_ms = 2000;
        }
        usleep((useconds_t)delay_ms * 1000);
    }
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
        /* Half-second poll: a dead screen is noticed (and reopened) a second
         * sooner. Watchdog counters below count ticks, so their limits are in
         * half seconds. */
        usleep(500 * 1000);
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
            } else {
                /* Never give up: exiting hands the process to the supervisor,
                 * which adds a backoff and loses the warm HID session, turning
                 * a transient lockdown refusal into a five-second hole. Most
                 * failures clear within a retry or two. */
                restarts++;
                if (restarts == 1 || restarts % 10 == 0) {
                    fprintf(stderr, "c11-ios-device: screen restart failed %d times, retrying\n",
                            restarts);
                    fflush(stderr);
                }
                sleep(restarts < 5 ? 1 : 2);
            }
        }

        /* Media watchdog: capture keeps producing access units, but the
         * publisher stopped encoding frames for a connected viewer. */
        c11_publisher_stats pub;
        memset(&pub, 0, sizeof(pub));
        if (d.publisher != NULL) {
            c11_publisher_get_stats(d.publisher, &pub);
        }
        int active_viewers = 0;
        for (int i = 0; i < pub.viewer_count; i++) {
            if (pub.viewer[i].connected) {
                active_viewers++;
            }
        }

        /* The decoder stops producing frames when the reference chain breaks
         * and the device gives no periodic IDR. Ask for one before the stream
         * looks dead for the whole chunk. */
        int need_key = 0;
        int restart_decode = 0;
        time_t request_at = 0;
        pthread_mutex_lock(&d.stats_mu);
        /* A decoder can keep producing a trickle while dropping most of the
         * input: after a long viewer-churn run it fell to ~5 fps from 44 AUs/s
         * and only a process restart recovered it. Treat "many AUs in, almost
         * no frames out" as a stall and reset the decoder. */
        int aus_in = (int)(d.written - d.last_written);
        int frames_out = (int)(pub.decoded - d.last_decoded);
        if (pub.viewer_count > 0 && aus_in > 20 && frames_out < 5) {
            d.decode_slow_seconds++;
        } else {
            d.decode_slow_seconds = 0;
        }
        if (pub.viewer_count > 0 && d.written > d.last_written &&
            pub.decoded == d.last_decoded) {
            d.decode_stall_seconds++;
            if (d.decode_stall_seconds >= 2) {
                time_t now = time(NULL);
                /* One PLI per three seconds: an IDR storm is expensive and
                 * does not help if the reference chain is already broken.
                 * Three fruitless requests mean the media session is wedged. */
                if (d.last_key_request == 0 || now - d.last_key_request >= 3) {
                    d.last_key_request = now;
                    d.key_requests++;
                    d.key_requests_since_decode++;
                    if (d.key_requests_since_decode >= 3) {
                        d.key_requests_since_decode = 0;
                        restart_decode = 1;
                    } else {
                        need_key = 1;
                        request_at = now;
                    }
                }
            }
        } else {
            d.decode_stall_seconds = 0;
            d.key_requests_since_decode = 0;
        }
        d.last_written = d.written;
        d.last_decoded = pub.decoded;
        if (d.decode_slow_seconds >= 6) {
            d.decode_slow_seconds = 0;
            restart_decode = 1;
        }
        pthread_mutex_unlock(&d.stats_mu);
        (void)request_at;
        if (need_key) {
            pthread_mutex_lock(&d.screen_mu);
            if (d.screen != NULL) {
                c11_ios_screen_request_keyframe(d.screen);
            }
            pthread_mutex_unlock(&d.screen_mu);
        }
        /* Input is active but capture produced no new access units: the
         * display stream wedged while still reporting alive. */
        uint64_t hid_calls = 0;
        time_t hid_last = 0;
        control_hid_stats(d.control, &hid_calls, &hid_last);
        int input_active = hid_last != 0 && time(NULL) - hid_last <= 2;
        int restart_capture = 0;
        if (input_active && st.aus == d.last_capture_aus) {
            d.capture_stall_seconds++;
            /* Five seconds of active input without a single new access unit
             * is a frozen capture; eight made every such death a multi-second
             * gap in the soak. */
            if (d.capture_stall_seconds >= 10) {
                restart_capture = 1;
                d.capture_stall_seconds = 0;
            }
        } else {
            d.capture_stall_seconds = 0;
        }
        d.last_capture_aus = st.aus;
        if (restart_capture) {
            fprintf(stderr, "c11-ios-device: capture stalled with active input, restarting screen\n");
            fflush(stderr);
            pthread_mutex_lock(&d.stats_mu);
            d.capture_restarts++;
            pthread_mutex_unlock(&d.stats_mu);
            reopen_screen(&d, udid);
        }

        if (restart_decode) {
            fprintf(stderr, "c11-ios-device: decoder wedged, resetting decoder\n");
            fflush(stderr);
            pthread_mutex_lock(&d.stats_mu);
            d.decoder_resets++;
            pthread_mutex_unlock(&d.stats_mu);
            if (d.publisher != NULL) {
                c11_publisher_reset_decoder(d.publisher);
            }
            pthread_mutex_lock(&d.screen_mu);
            if (d.screen != NULL) {
                c11_ios_screen_request_keyframe(d.screen);
            }
            pthread_mutex_unlock(&d.screen_mu);
        }

        int restart_stalled = 0;
        pthread_mutex_lock(&d.stats_mu);
        /* Require a working baseline: a viewer that has not received a single
         * encoded frame is a first-frame problem, not a mid-stream stall. */
        if (have && active_viewers > 0 && pub.frames_encoded > 0 &&
            st.aus > d.last_aus && pub.frames_encoded == d.last_encoded) {
            d.stalled_seconds++;
            if (d.stalled_seconds >= 16) {
                restart_stalled = 1;
                d.media_restarts++;
                time_t now = time(NULL);
                if (d.media_window_start == 0 || now - d.media_window_start > 120) {
                    d.media_window_start = now;
                    d.media_restarts_2min = 1;
                } else {
                    d.media_restarts_2min++;
                }
                d.stalled_seconds = 0;
                d.last_aus = 0;
                d.last_encoded = 0;
            }
        } else {
            d.stalled_seconds = 0;
            d.last_aus = st.aus;
            d.last_encoded = pub.frames_encoded;
        }
        pthread_mutex_unlock(&d.stats_mu);
        if (restart_stalled) {
            fprintf(stderr,
                    "c11-ios-device: publisher stalled (%llu aus, %llu frames), restarting media\n",
                    (unsigned long long)st.aus, (unsigned long long)pub.frames_encoded);
            fflush(stderr);
            reopen_screen(&d, udid);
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
