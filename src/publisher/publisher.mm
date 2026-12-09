/*
 * c11-ios — src/publisher/publisher.mm
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * libwebrtc publisher for the daemon's screen room. The device sends H.264
 * Annex-B; this file decodes it with VideoToolbox and feeds the raw frames to
 * libwebrtc, which re-encodes them for each viewer.
 */

#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#import <WebRTC/WebRTC.h>

#include <objc/runtime.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "c11_publisher.h"

static char kViewerKey;

/* Monotonic clock used to stamp replayed frames, so the media timeline tracks
 * wall time instead of a fixed frame interval. */
static int64_t c11_monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

@class C11PublisherImpl;

#pragma mark - H.264 decoder

/* Pipeline timing, shared by the decoder and the encoder wrapper. The tap to
 * feedback budget (#427) is spent across several stages; these counters split
 * the sender half into "device AU -> decoded frame" and "frame -> encoded AU"
 * so the rest (pacer, network, jitter buffer) can be attributed instead of
 * guessed. Lifetime averages; reset when the publisher is recreated. */
static uint64_t g_decode_us_sum;
static uint64_t g_decode_us_count;
static uint64_t g_decode_us_max;
static uint64_t g_queue_us_sum;
static uint64_t g_queue_us_count;
static uint64_t g_queue_us_max;
static uint64_t g_last_push_ns;
static uint64_t g_encode_us_sum;
static uint64_t g_encode_us_count;
static uint64_t g_encode_us_max;

static void timing_add(uint64_t *sum, uint64_t *count, uint64_t *max, uint64_t us) {
    __atomic_add_fetch(sum, us, __ATOMIC_RELAXED);
    __atomic_add_fetch(count, 1, __ATOMIC_RELAXED);
    uint64_t prev = __atomic_load_n(max, __ATOMIC_RELAXED);
    while (us > prev && !__atomic_compare_exchange_n(max, &prev, us, 0, __ATOMIC_RELAXED,
                                                     __ATOMIC_RELAXED)) {
    }
}

static double timing_avg_ms(uint64_t sum, uint64_t count) {
    return count == 0 ? 0.0 : (double)__atomic_load_n(&sum, __ATOMIC_RELAXED) / (double)count / 1000.0;
}

@interface C11Decoder : NSObject
@property(nonatomic, copy) void (^onFrame)(CVPixelBufferRef pixelBuffer, int64_t timestampNs);
- (void)decodeAnnexB:(const uint8_t *)data length:(size_t)len timestampNs:(int64_t)ts;
- (uint64_t)droppedFrames;
- (void)close;
@end

@interface C11Decoder ()
- (BOOL)rebuildFormat;
- (void)decodeUnit:(NSData *)copy timestampNs:(int64_t)ts arrivalNs:(int64_t)arrival;
@end

static void c11_decoder_output(void *decompressionOutputRefCon, void *sourceFrameRefCon,
                               OSStatus status, VTDecodeInfoFlags infoFlags,
                               CVImageBufferRef imageBuffer, CMTime presentationTimeStamp,
                               CMTime presentationDuration);

@implementation C11Decoder {
    dispatch_queue_t _queue;
    CMVideoFormatDescriptionRef _format;
    VTDecompressionSessionRef _session;
    uint8_t *_sps;
    size_t _spsLen;
    uint8_t *_pps;
    size_t _ppsLen;
    int _pending;
    uint64_t _dropped;
    /* Access units in flight, keyed by their media timestamp: the VT output
     * callback runs on VideoToolbox's own queue and needs the arrival time to
     * report the decode stage. */
    NSMutableDictionary<NSNumber *, NSNumber *> *_arrivals;
    pthread_mutex_t _arrivalMu;
}

- (instancetype)init {
    self = [super init];
    if (self) {
        _queue = dispatch_queue_create("c11.publisher.decoder", DISPATCH_QUEUE_SERIAL);
        _arrivals = [NSMutableDictionary dictionary];
        pthread_mutex_init(&_arrivalMu, NULL);
    }
    return self;
}

static int next_start_code(const uint8_t *data, size_t len, size_t from, size_t *start,
                           size_t *sc_len) {
    for (size_t i = from; i + 3 <= len; i++) {
        if (data[i] == 0 && data[i + 1] == 0) {
            if (data[i + 2] == 1) {
                *start = i;
                *sc_len = 3;
                return 1;
            }
            if (i + 3 < len && data[i + 2] == 0 && data[i + 3] == 1) {
                *start = i;
                *sc_len = 4;
                return 1;
            }
        }
    }
    return 0;
}

/* Maximum access units in flight to VideoToolbox. Above it the decoder is
 * behind the device, and queueing more only grows latency: P-frames are
 * dropped until the next IDR. */
#define C11_DECODER_MAX_PENDING 90

/* Reports whether the access unit carries an IDR slice. Keyframes are never
 * dropped: they are what lets the stream recover after a drop burst. */
static int annexb_has_idr(const uint8_t *data, size_t len) {
    for (size_t i = 0; i + 3 < len; i++) {
        if (data[i] != 0 || data[i + 1] != 0) {
            continue;
        }
        size_t header;
        if (data[i + 2] == 1) {
            header = i + 3;
        } else if (i + 4 <= len && data[i + 2] == 0 && data[i + 3] == 1) {
            header = i + 4;
        } else {
            continue;
        }
        if (header < len && (data[header] & 0x1f) == 5) {
            return 1;
        }
        i = header;
    }
    return 0;
}

- (BOOL)rebuildFormat {
    if (_sps == NULL || _pps == NULL || _spsLen == 0 || _ppsLen == 0) {
        return NO;
    }
    if (_session != NULL) {
        VTDecompressionSessionInvalidate(_session);
        CFRelease(_session);
        _session = NULL;
    }
    if (_format != NULL) {
        CFRelease(_format);
        _format = NULL;
    }
    const uint8_t *params[2] = {_sps, _pps};
    size_t sizes[2] = {_spsLen, _ppsLen};
    OSStatus status = CMVideoFormatDescriptionCreateFromH264ParameterSets(
        kCFAllocatorDefault, 2, params, sizes, 4, &_format);
    if (status != noErr) {
        return NO;
    }
    NSDictionary *attrs = @{
        (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
    };
    VTDecompressionOutputCallbackRecord record = {c11_decoder_output, (__bridge void *)self};
    status = VTDecompressionSessionCreate(kCFAllocatorDefault, _format, NULL,
                                          (__bridge CFDictionaryRef)attrs, &record, &_session);
    if (getenv("C11_PUBLISHER_DEBUG")) {
        fprintf(stderr, "decoder: session status=%d\n", (int)status);
    }
    return status == noErr;
}

static void c11_decoder_output(void *decompressionOutputRefCon, void *sourceFrameRefCon,
                               OSStatus status, VTDecodeInfoFlags infoFlags,
                               CVImageBufferRef imageBuffer, CMTime presentationTimeStamp,
                               CMTime presentationDuration) {
    (void)infoFlags;
    (void)presentationTimeStamp;
    (void)presentationDuration;
    C11Decoder *decoder = (__bridge C11Decoder *)decompressionOutputRefCon;
    if (getenv("C11_PUBLISHER_DEBUG")) {
        static uint64_t bad;
        if (status != noErr) {
            bad++;
            if ((bad % 30) == 1) {
                fprintf(stderr, "decoder: output errors=%llu status=%d\n",
                        (unsigned long long)bad, (int)status);
            }
        }
    }
    if (status != noErr || imageBuffer == NULL || decoder == nil) {
        return;
    }
    CVPixelBufferRef pixel = (CVPixelBufferRef)CFRetain(imageBuffer);
    int64_t ts = (int64_t)(uintptr_t)sourceFrameRefCon;
    int64_t arrival = 0;
    pthread_mutex_lock(&decoder->_arrivalMu);
    NSNumber *registered = decoder->_arrivals[@(ts)];
    if (registered != nil) {
        arrival = registered.longLongValue;
        [decoder->_arrivals removeObjectForKey:@(ts)];
    }
    pthread_mutex_unlock(&decoder->_arrivalMu);
    if (arrival > 0) {
        int64_t now = c11_monotonic_ns();
        if (now > arrival) {
            timing_add(&g_decode_us_sum, &g_decode_us_count, &g_decode_us_max,
                       (uint64_t)((now - arrival) / 1000));
        }
    }
    if (decoder.onFrame) {
        decoder.onFrame(pixel, ts);
    }
    CFRelease(pixel);
}

- (void)decodeAnnexB:(const uint8_t *)data length:(size_t)len timestampNs:(int64_t)ts {
    if (data == NULL || len < 5) {
        return;
    }
    /* Real time, not a file: when the decoder falls behind, skip P-frames so
     * the backlog cannot grow without bound. The next IDR resumes the stream;
     * that is also where PLI recovery lands. */
    int pending = __atomic_add_fetch(&_pending, 1, __ATOMIC_RELAXED);
    if (pending > C11_DECODER_MAX_PENDING && !annexb_has_idr(data, len)) {
        __atomic_sub_fetch(&_pending, 1, __ATOMIC_RELAXED);
        uint64_t dropped = __atomic_add_fetch(&_dropped, 1, __ATOMIC_RELAXED);
        if (getenv("C11_PUBLISHER_DEBUG") && (dropped % 60) == 1) {
            fprintf(stderr, "decoder: dropped=%llu pending=%d\n", (unsigned long long)dropped,
                    pending);
        }
        return;
    }
    NSData *copy = [NSData dataWithBytes:data length:len];
    int64_t arrival = c11_monotonic_ns();
    dispatch_async(_queue, ^{
        [self decodeUnit:copy timestampNs:ts arrivalNs:arrival];
        __atomic_sub_fetch(&self->_pending, 1, __ATOMIC_RELAXED);
    });
}

- (void)decodeUnit:(NSData *)copy timestampNs:(int64_t)ts arrivalNs:(int64_t)arrival {
    const uint8_t *bytes = (const uint8_t *)copy.bytes;
    size_t total = copy.length;

        /* Collect NAL units and pick up SPS/PPS. */
        size_t pos = 0, start = 0, sc = 0;
        int hasSPS = 0, hasPPS = 0, key = 0;
        NSMutableData *avcc = [NSMutableData dataWithCapacity:total];
        if (!next_start_code(bytes, total, 0, &start, &sc)) {
            return;
        }
        pos = start + sc;
        while (pos <= total) {
            size_t nextStart = total, nextSc = 0;
            if (!next_start_code(bytes, total, pos, &nextStart, &nextSc)) {
                nextStart = total;
            }
            size_t nalLen = nextStart - pos;
            if (nalLen >= 1) {
                int type = bytes[pos] & 0x1f;
                if (type == 7) {
                    free(self->_sps);
                    self->_sps = (uint8_t *)malloc(nalLen);
                    memcpy(self->_sps, bytes + pos, nalLen);
                    self->_spsLen = nalLen;
                    hasSPS = 1;
                } else if (type == 8) {
                    free(self->_pps);
                    self->_pps = (uint8_t *)malloc(nalLen);
                    memcpy(self->_pps, bytes + pos, nalLen);
                    self->_ppsLen = nalLen;
                    hasPPS = 1;
                } else if (type >= 1 && type <= 5) {
                    if (type == 5) {
                        key = 1;
                    }
                    uint32_t be = (uint32_t)nalLen;
                    uint8_t hdr[4] = {(uint8_t)(be >> 24), (uint8_t)(be >> 16),
                                      (uint8_t)(be >> 8), (uint8_t)be};
                    [avcc appendBytes:hdr length:4];
                    [avcc appendBytes:bytes + pos length:nalLen];
                }
            }
            if (nextStart >= total) {
                break;
            }
            pos = nextStart + nextSc;
        }
        (void)hasSPS;
        (void)hasPPS;
        if (getenv("C11_PUBLISHER_DEBUG")) {
            static uint64_t parsed;
            if (++parsed % 120 == 0) {
                fprintf(stderr, "decoder: au=%llu avcc=%zu key=%d sps=%zu pps=%zu\n",
                        (unsigned long long)parsed, (size_t)avcc.length, key, self->_spsLen,
                        self->_ppsLen);
            }
        }
        if (self->_format == NULL || self->_session == NULL) {
            if (![self rebuildFormat]) {
                if (getenv("C11_PUBLISHER_DEBUG")) {
                    fprintf(stderr, "decoder: format/session failed\n");
                }
                return;
            }
        }
        if (avcc.length == 0) {
            return;
        }

        CMBlockBufferRef block = NULL;
        OSStatus st = CMBlockBufferCreateWithMemoryBlock(
            kCFAllocatorDefault, NULL, avcc.length, kCFAllocatorDefault, NULL, 0, avcc.length,
            kCMBlockBufferAssureMemoryNowFlag, &block);
        if (st != noErr) {
            return;
        }
        st = CMBlockBufferReplaceDataBytes(avcc.bytes, block, 0, avcc.length);
        if (st != noErr) {
            if (getenv("C11_PUBLISHER_DEBUG")) {
                fprintf(stderr, "decoder: replace bytes status=%d\n", (int)st);
            }
            CFRelease(block);
            return;
        }
        CMSampleBufferRef sample = NULL;
        CMSampleTimingInfo timing = {
            .duration = CMTimeMake(1, 30),
            .presentationTimeStamp = CMTimeMake(ts + 1, 1000000000),
            .decodeTimeStamp = kCMTimeInvalid,
        };
        size_t sampleSize = avcc.length;
        st = CMSampleBufferCreateReady(kCFAllocatorDefault, block, self->_format, 1, 1, &timing, 1,
                                       &sampleSize, &sample);
        CFRelease(block);
        if (st != noErr) {
            if (getenv("C11_PUBLISHER_DEBUG")) {
                fprintf(stderr, "decoder: sample status=%d\n", (int)st);
            }
            return;
        }
        CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, true);
        if (attachments != NULL && CFArrayGetCount(attachments) > 0) {
            CFMutableDictionaryRef dict =
                (CFMutableDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
            CFDictionarySetValue(dict, kCMSampleAttachmentKey_NotSync,
                                 key ? kCFBooleanFalse : kCFBooleanTrue);
        }
        pthread_mutex_lock(&_arrivalMu);
        _arrivals[@(ts)] = @(arrival);
        pthread_mutex_unlock(&_arrivalMu);
        VTDecodeFrameFlags flags = 0;
        VTDecodeInfoFlags info = 0;
        OSStatus dec = VTDecompressionSessionDecodeFrame(self->_session, sample, flags,
                                                         (void *)(uintptr_t)ts, &info);
        if (dec != noErr) {
            pthread_mutex_lock(&_arrivalMu);
            [_arrivals removeObjectForKey:@(ts)];
            pthread_mutex_unlock(&_arrivalMu);
        }
        if (getenv("C11_PUBLISHER_DEBUG") && dec != noErr) {
            fprintf(stderr, "decoder: frame status=%d nals=%zu key=%d\n", (int)dec,
                    (size_t)avcc.length, key);
        }
        (void)info;
        CFRelease(sample);
}

- (uint64_t)droppedFrames {
    return __atomic_load_n(&_dropped, __ATOMIC_RELAXED);
}

- (void)close {
    if (_queue) {
        dispatch_sync(_queue, ^{
            if (self->_session != NULL) {
                VTDecompressionSessionInvalidate(self->_session);
                CFRelease(self->_session);
                self->_session = NULL;
            }
            if (self->_format != NULL) {
                CFRelease(self->_format);
                self->_format = NULL;
            }
        });
    }
    free(_sps);
    _sps = NULL;
    free(_pps);
    _pps = NULL;
}

- (void)dealloc {
    [self close];
}
@end

#pragma mark - Capturer

@interface C11Capturer : RTCVideoCapturer
- (void)pushFrame:(RTCVideoFrame *)frame;
@end

@implementation C11Capturer
- (void)pushFrame:(RTCVideoFrame *)frame {
    [self.delegate capturer:self didCaptureVideoFrame:frame];
}
@end

#pragma mark - Encoder timing

/* Forwards every call to the real encoder and records the wall time between
 * encode: and the callback, which is the encoder queue plus VideoToolbox. */
@interface C11TimingEncoder : NSObject <RTCVideoEncoder>
@property(nonatomic, strong) id<RTCVideoEncoder> inner;
@property(nonatomic, strong) RTCVideoEncoderCallback client;
- (instancetype)initWithInner:(id<RTCVideoEncoder>)inner;
@end

@implementation C11TimingEncoder {
    uint64_t _encodeStartNs;
}

- (instancetype)initWithInner:(id<RTCVideoEncoder>)inner {
    self = [super init];
    if (self) {
        _inner = inner;
    }
    return self;
}

- (void)setCallback:(RTCVideoEncoderCallback)callback {
    _client = callback;
    if (callback == nil) {
        [_inner setCallback:nil];
        return;
    }
    __weak typeof(self) weakSelf = self;
    [_inner setCallback:^BOOL(RTCEncodedImage *frame, id<RTCCodecSpecificInfo> info) {
      C11TimingEncoder *strong = weakSelf;
      if (strong != nil) {
          uint64_t start = __atomic_exchange_n(&strong->_encodeStartNs, 0, __ATOMIC_RELAXED);
          if (start != 0) {
              uint64_t now = (uint64_t)c11_monotonic_ns();
              if (now > start) {
                  timing_add(&g_encode_us_sum, &g_encode_us_count, &g_encode_us_max,
                             (now - start) / 1000);
              }
          }
      }
      return callback(frame, info);
    }];
}

- (NSInteger)startEncodeWithSettings:(RTCVideoEncoderSettings *)settings
                       numberOfCores:(int)numberOfCores {
    return [_inner startEncodeWithSettings:settings numberOfCores:numberOfCores];
}

- (NSInteger)releaseEncoder {
    return [_inner releaseEncoder];
}

- (NSInteger)encode:(RTCVideoFrame *)frame
    codecSpecificInfo:(id<RTCCodecSpecificInfo>)info
           frameTypes:(NSArray<NSNumber *> *)frameTypes {
    uint64_t now = (uint64_t)c11_monotonic_ns();
    __atomic_store_n(&_encodeStartNs, now, __ATOMIC_RELAXED);
    uint64_t pushed = __atomic_exchange_n(&g_last_push_ns, 0, __ATOMIC_RELAXED);
    if (pushed != 0 && now > pushed) {
        timing_add(&g_queue_us_sum, &g_queue_us_count, &g_queue_us_max, (now - pushed) / 1000);
    }
    return [_inner encode:frame codecSpecificInfo:info frameTypes:frameTypes];
}

- (int)setBitrate:(uint32_t)bitrateKbit framerate:(uint32_t)framerate {
    return [_inner setBitrate:bitrateKbit framerate:framerate];
}

- (NSString *)implementationName {
    return [_inner implementationName];
}

- (RTCVideoEncoderQpThresholds *)scalingSettings {
    return [_inner scalingSettings];
}

- (NSInteger)resolutionAlignment {
    return _inner.resolutionAlignment;
}

- (BOOL)applyAlignmentToAllSimulcastLayers {
    return _inner.applyAlignmentToAllSimulcastLayers;
}

- (BOOL)supportsNativeHandle {
    return _inner.supportsNativeHandle;
}

@end

#pragma mark - Encoder factory

/* The viewer offers H264 profile-level-id=640033 (packetization-mode=1), which
 * the default factory does not advertise. Present the same profile so the
 * answer keeps the video section. */
@interface C11EncoderFactory : NSObject <RTCVideoEncoderFactory>
@property(nonatomic, strong) RTCDefaultVideoEncoderFactory *inner;
@end

@implementation C11EncoderFactory

- (instancetype)init {
    self = [super init];
    if (self) {
        _inner = [[RTCDefaultVideoEncoderFactory alloc] init];
    }
    return self;
}

- (NSArray<RTCVideoCodecInfo *> *)supportedCodecs {
    NSMutableArray<RTCVideoCodecInfo *> *out = [NSMutableArray array];
    for (RTCVideoCodecInfo *info in [RTCDefaultVideoEncoderFactory supportedCodecs]) {
        [out addObject:info];
        if ([info.name isEqualToString:@"H264"]) {
            NSMutableDictionary *params = [info.parameters mutableCopy]
                                              ?: [NSMutableDictionary dictionary];
            params[@"profile-level-id"] = @"640033";
            params[@"packetization-mode"] = @"1";
            params[@"level-asymmetry-allowed"] = @"1";
            [out addObject:[[RTCVideoCodecInfo alloc] initWithName:@"H264" parameters:params]];
        }
    }
    return out;
}

- (id<RTCVideoEncoder>)createEncoder:(RTCVideoCodecInfo *)info {
    if ([info.name isEqualToString:@"H264"]) {
        /* The console offers level 3.1, but the screen needs 5.1. Always give
         * the encoder 640033; the answer still matches the offered payload. */
        NSMutableDictionary *params = [info.parameters mutableCopy]
                                          ?: [NSMutableDictionary dictionary];
        params[@"profile-level-id"] = @"640033";
        params[@"packetization-mode"] = @"1";
        params[@"level-asymmetry-allowed"] = @"1";
        RTCVideoCodecInfo *forced = [[RTCVideoCodecInfo alloc] initWithName:@"H264"
                                                                  parameters:params];
        id<RTCVideoEncoder> encoder = [self.inner createEncoder:forced];
        if (getenv("C11_PUBLISHER_DEBUG")) {
            fprintf(stderr, "publisher: createEncoder H264 -> %s\n", encoder == nil ? "nil" : "ok");
            fflush(stderr);
        }
        return encoder != nil ? [[C11TimingEncoder alloc] initWithInner:encoder] : nil;
    }
    id<RTCVideoEncoder> encoder = [self.inner createEncoder:info];
    if (getenv("C11_PUBLISHER_DEBUG")) {
        fprintf(stderr, "publisher: createEncoder %s -> %s\n", info.name.UTF8String,
                encoder == nil ? "nil" : "ok");
        fflush(stderr);
    }
    return encoder != nil ? [[C11TimingEncoder alloc] initWithInner:encoder] : nil;
}

@end

#pragma mark - Probe

/* Counts frames that survive the source/adapter stage, so a gap between
 * "pushed" and the encoder's framesEncoded can be attributed to either side. */
@interface C11Probe : NSObject <RTCVideoRenderer>
@property(nonatomic, assign) uint64_t frames;
@property(nonatomic, assign) int width;
@property(nonatomic, assign) int height;
@end

@implementation C11Probe
- (void)setSize:(CGSize)size {
    _width = (int)size.width;
    _height = (int)size.height;
}
- (void)renderFrame:(nullable RTCVideoFrame *)frame {
    if (frame != nil) {
        _frames++;
    }
}
@end

#pragma mark - Stats snapshot

/* One viewer's latest outbound-rtp counters. The publisher queue produces
 * these; c11_publisher_get_stats reads them under a mutex. */
@interface C11ViewerSnapshot : NSObject
@property(nonatomic, copy) NSString *viewer;
@property(nonatomic, assign) BOOL connected;
@property(nonatomic, assign) uint64_t bytesSent;
@property(nonatomic, assign) uint64_t packetsSent;
@property(nonatomic, assign) uint64_t framesEncoded;
@property(nonatomic, assign) uint64_t keyframes;
@property(nonatomic, assign) double fps;
@property(nonatomic, assign) int width;
@property(nonatomic, assign) int height;
@property(nonatomic, assign) double pacerMs;
@property(nonatomic, assign) uint64_t nacks;
@property(nonatomic, assign) uint64_t retransmitted;
@property(nonatomic, copy) NSString *limitation;
@end

@implementation C11ViewerSnapshot
@end

#pragma mark - Publisher

@interface C11PublisherImpl : NSObject <RTCPeerConnectionDelegate>
@property(nonatomic, assign) int width;
@property(nonatomic, assign) int height;
@property(nonatomic, assign) int fps;
@property(nonatomic, copy) NSString *url;
@property(nonatomic, strong) dispatch_queue_t queue;
@property(nonatomic, strong) NSURLSession *session;
@property(nonatomic, strong) NSURLSessionWebSocketTask *ws;
@property(nonatomic, strong) RTCPeerConnectionFactory *factory;
@property(nonatomic, strong) RTCVideoSource *source;
@property(nonatomic, strong) RTCVideoTrack *track;
@property(nonatomic, strong) C11Capturer *capturer;
@property(nonatomic, strong) C11Probe *probe;
@property(nonatomic, strong) C11Decoder *decoder;
@property(nonatomic, strong) NSMutableDictionary<NSString *, RTCPeerConnection *> *peers;
@property(nonatomic, strong) NSMutableDictionary<NSString *, NSMutableArray<RTCIceCandidate *> *>
    *pendingIce;
@property(nonatomic, strong) NSMutableDictionary<NSString *, NSMutableArray<NSDictionary *> *>
    *pendingLocal;
@property(nonatomic, strong) NSMutableSet<NSString *> *answered;
@property(nonatomic, assign) BOOL connected;
@property(nonatomic, assign) BOOL stopped;
@property(nonatomic, assign) BOOL pattern;
@property(nonatomic, assign) uint64_t frameCount;
@property(nonatomic, assign) int64_t auTimestampNs;
@property(nonatomic, assign) uint64_t decodedCount;
@property(nonatomic, assign) uint64_t pushedCount;
@property(nonatomic, assign) uint64_t writtenCount;
@property(nonatomic, strong) dispatch_source_t timer;
@property(nonatomic, strong) dispatch_source_t statsTimer;
@property(nonatomic, strong) NSMutableDictionary<NSString *, C11ViewerSnapshot *> *viewerStats;
@property(nonatomic, assign) c11_publisher_keyframe_fn onKeyframe;
@property(nonatomic, assign) void *keyframeCtx;
@property(nonatomic, assign) c11_publisher_viewer_fn onViewer;
@property(nonatomic, assign) void *viewerCtx;
@property(nonatomic, strong) RTCCallbackLogger *debugLogger;
@end

@interface C11PublisherImpl ()
- (void)connect;
- (void)scheduleReconnect;
- (void)receiveLoop;
- (void)handleMessage:(NSURLSessionWebSocketMessage *)message;
- (void)handleOffer:(NSString *)viewer sdp:(NSString *)sdp;
- (void)handleRemoteIce:(NSString *)viewer
              candidate:(NSString *)candidate
                 sdpMid:(NSString *)sdpMid
                  mline:(int)mline;
- (void)flushPendingIce:(NSString *)viewer pc:(RTCPeerConnection *)pc;
- (void)flushLocalIce:(NSString *)viewer;
- (void)markAnswered:(NSString *)viewer;
- (void)notifyViewer:(NSString *)viewer;
- (void)startViewerWarmup;
- (void)closePeer:(NSString *)viewer;
- (void)closeAllPeers;
- (void)sendJSON:(NSDictionary *)message;
- (void)pushPixelBuffer:(CVPixelBufferRef)pixelBuffer timestampNs:(int64_t)ts;
- (void)renderPattern;
- (void)startPattern;
- (void)startStats;
- (void)snapshotStats:(c11_publisher_stats *)out;
- (void)stopPattern;
- (void)writeAnnexB:(const uint8_t *)data length:(size_t)len durationMs:(int)duration;
- (void)stop;
@end

@implementation C11PublisherImpl {
    pthread_mutex_t _statsMu;
    pthread_mutex_t _pixelMu;
    CVPixelBufferRef _lastPixel;
    BOOL _reconnectScheduled;
    BOOL _sourceAdapted;
    int _generation;
    NSInteger _warmupGeneration;
    int64_t _lastFrameNs;
    int64_t _startWallNs;
    int64_t _startAuNs;
    int64_t _lastAuNs;
}

- (instancetype)initWithURL:(NSString *)url
                      width:(int)width
                     height:(int)height
                        fps:(int)fps
                 onKeyframe:(c11_publisher_keyframe_fn)onKeyframe
                        ctx:(void *)ctx {
    self = [super init];
    if (self) {
        _url = [url copy];
        _width = width;
        _height = height;
        _fps = fps;
        _queue = dispatch_queue_create("c11.publisher", DISPATCH_QUEUE_SERIAL);
        _lastFrameNs = 0;
        _startWallNs = c11_monotonic_ns();
        _startAuNs = 0;
        _peers = [NSMutableDictionary dictionary];
        _pendingIce = [NSMutableDictionary dictionary];
        _pendingLocal = [NSMutableDictionary dictionary];
        _answered = [NSMutableSet set];
        _viewerStats = [NSMutableDictionary dictionary];
        pthread_mutex_init(&_statsMu, NULL);
        pthread_mutex_init(&_pixelMu, NULL);
        _onKeyframe = onKeyframe;
        _keyframeCtx = ctx;
        C11EncoderFactory *encoders = [[C11EncoderFactory alloc] init];
        RTCDefaultVideoDecoderFactory *decoders = [[RTCDefaultVideoDecoderFactory alloc] init];
        _factory = [[RTCPeerConnectionFactory alloc] initWithEncoderFactory:encoders
                                                             decoderFactory:decoders];
        if (getenv("C11_PUBLISHER_DEBUG")) {
            RTCRtpCapabilities *caps =
                [_factory rtpSenderCapabilitiesForKind:kRTCMediaStreamTrackKindVideo];
            NSMutableString *names = [NSMutableString string];
            for (RTCRtpCodecCapability *codec in caps.codecs) {
                [names appendFormat:@" %@/%d", codec.name, codec.clockRate];
            }
            fprintf(stderr, "publisher: sender codecs:%s\n", names.UTF8String);
        }
        _source = [_factory videoSourceForScreenCast:YES];
        _capturer = [[C11Capturer alloc] init];
        _capturer.delegate = _source;
        _track = [_factory videoTrackWithSource:_source trackId:@"screen"];
        if (getenv("C11_PUBLISHER_DEBUG")) {
            _probe = [[C11Probe alloc] init];
            [_track addRenderer:_probe];
            _debugLogger = [[RTCCallbackLogger alloc] init];
            _debugLogger.severity = RTCLoggingSeverityWarning;
            [_debugLogger start:^(NSString *message) {
              fprintf(stderr, "webrtc: %s\n", message.UTF8String);
              fflush(stderr);
            }];
        }
        _decoder = [[C11Decoder alloc] init];
        [self wireDecoder];
        dispatch_async(_queue, ^{
          [self startStats];
          [self connect];
        });
    }
    return self;
}

- (void)pushPixelBuffer:(CVPixelBufferRef)pixelBuffer timestampNs:(int64_t)ts {
    if (!_sourceAdapted) {
        /* Adapt to the frame's own size: the CLI defaults (1170x2532) differ
         * from the actual stream (1184x2576), and rescaling made the picture
         * soft. Only the frame rate is capped; the decoder still sees every
         * access unit. */
        int frameWidth = (int)CVPixelBufferGetWidth(pixelBuffer);
        int frameHeight = (int)CVPixelBufferGetHeight(pixelBuffer);
        if (frameWidth > 0 && frameHeight > 0) {
            int cap = _fps > 0 && _fps < 40 ? _fps : 40;
            [_source adaptOutputFormatToWidth:frameWidth height:frameHeight fps:cap];
            _sourceAdapted = YES;
        }
    }
    __atomic_store_n(&g_last_push_ns, (uint64_t)c11_monotonic_ns(), __ATOMIC_RELAXED);
    static uint64_t pushed;
    pushed++;
    __atomic_add_fetch(&_pushedCount, 1, __ATOMIC_RELAXED);
    if (getenv("C11_PUBLISHER_DEBUG") && (pushed % 30) == 0) {
        fprintf(stderr, "publisher: pushed %llu frames\n", (unsigned long long)pushed);
    }
    RTCCVPixelBuffer *buffer = [[RTCCVPixelBuffer alloc] initWithPixelBuffer:pixelBuffer];
    RTCVideoFrame *frame = [[RTCVideoFrame alloc] initWithBuffer:buffer
                                                        rotation:RTCVideoRotation_0
                                                     timeStampNs:ts];
    [_capturer pushFrame:frame];
}

- (void)pushBGRA:(CVPixelBufferRef)pixelBuffer timestampNs:(int64_t)ts {
    [self pushPixelBuffer:pixelBuffer timestampNs:ts];
}

- (void)sendJSON:(NSDictionary *)message {
    if (_ws == nil) {
        return;
    }
    NSError *error = nil;
    NSData *data = [NSJSONSerialization dataWithJSONObject:message options:0 error:&error];
    if (data == nil) {
        return;
    }
    NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    NSURLSessionWebSocketMessage *msg =
        [[NSURLSessionWebSocketMessage alloc] initWithString:text];
    __weak typeof(self) weakSelf = self;
    [_ws sendMessage:msg
        completionHandler:^(NSError *sendError) {
          C11PublisherImpl *strong = weakSelf;
          if (strong == nil) {
              return;
          }
          if (sendError != nil) {
              dispatch_async(strong.queue, ^{
                [strong scheduleReconnect];
              });
          } else if ([message[@"type"] isEqualToString:@"hello"]) {
              strong.connected = YES;
          }
        }];
}

- (void)connect {
    if (_stopped) {
        return;
    }
    [self closeAllPeers];
    _connected = NO;
    NSURL *url = [NSURL URLWithString:_url];
    if (url == nil) {
        return;
    }
    NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration defaultSessionConfiguration];
    _session = [NSURLSession sessionWithConfiguration:cfg];
    _ws = [_session webSocketTaskWithURL:url];
    [_ws resume];
    [self sendJSON:@{@"type" : @"hello", @"role" : @"publisher", @"version" : @2}];
    [self sendJSON:@{
        @"type" : @"state",
        @"source" : @"c11",
        @"width" : @(_width),
        @"height" : @(_height),
        @"fps" : @(_fps),
    }];
    [self receiveLoop];
}

- (void)scheduleReconnect {
    if (_stopped) {
        return;
    }
    /* Every failed control message and every dead socket asks for a reconnect.
     * Without this guard each request schedules its own retry, and the retries
     * multiply: the stand once held 37k sockets and 5 GB of connection state. */
    if (_reconnectScheduled) {
        return;
    }
    _reconnectScheduled = YES;
    _connected = NO;
    [_ws cancel];
    _ws = nil;
    [_session invalidateAndCancel];
    _session = nil;
    [self closeAllPeers];
    int generation = ++_generation;
    __weak typeof(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1 * NSEC_PER_SEC)), _queue, ^{
      C11PublisherImpl *strong = weakSelf;
      if (strong == nil || strong->_stopped || strong->_generation != generation) {
          return;
      }
      strong->_reconnectScheduled = NO;
      [strong connect];
    });
}

- (void)receiveLoop {
    if (_stopped || _ws == nil) {
        return;
    }
    __weak typeof(self) weakSelf = self;
    [_ws receiveMessageWithCompletionHandler:^(NSURLSessionWebSocketMessage *message,
                                               NSError *error) {
      C11PublisherImpl *strong = weakSelf;
      if (strong == nil) {
          return;
      }
      dispatch_async(strong.queue, ^{
        if (error != nil || message == nil) {
            [strong scheduleReconnect];
            return;
        }
        [strong handleMessage:message];
        [strong receiveLoop];
      });
    }];
}

- (void)handleMessage:(NSURLSessionWebSocketMessage *)message {
    NSData *data = nil;
    if (message.type == NSURLSessionWebSocketMessageTypeData) {
        data = message.data;
    } else if (message.type == NSURLSessionWebSocketMessageTypeString) {
        data = [message.string dataUsingEncoding:NSUTF8StringEncoding];
    }
    if (data == nil) {
        return;
    }
    NSError *error = nil;
    NSDictionary *json = [NSJSONSerialization JSONObjectWithData:data options:0 error:&error];
    if (![json isKindOfClass:[NSDictionary class]]) {
        return;
    }
    NSString *type = json[@"type"];
    NSString *viewer = json[@"viewer"];
    if ([type isEqualToString:@"offer"]) {
        [self handleOffer:viewer sdp:json[@"sdp"]];
    } else if ([type isEqualToString:@"ice"]) {
        [self handleRemoteIce:viewer
                    candidate:json[@"candidate"]
                       sdpMid:json[@"sdpMid"]
                      mline:(int)[json[@"sdpMLineIndex"] intValue]];
    } else if ([type isEqualToString:@"viewer_left"]) {
        /* The daemon saw the viewer's socket close. Closing the peer here frees
         * its encoder immediately; waiting for ICE to fail takes tens of
         * seconds and leaks one encoder per viewer session in the meantime. */
        [self closePeer:viewer];
    }
}

- (void)handleOffer:(NSString *)viewer sdp:(NSString *)sdp {
    if (viewer == nil || sdp == nil) {
        return;
    }
    [self closePeer:viewer];
    RTCConfiguration *config = [[RTCConfiguration alloc] init];
    config.sdpSemantics = RTCSdpSemanticsUnifiedPlan;
    RTCMediaConstraints *constraints = [[RTCMediaConstraints alloc] initWithMandatoryConstraints:@{}
                                                                             optionalConstraints:@{}];
    RTCPeerConnection *pc = [_factory peerConnectionWithConfiguration:config
                                                           constraints:constraints
                                                              delegate:self];
    if (pc == nil) {
        return;
    }
    objc_setAssociatedObject(pc, &kViewerKey, viewer, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if (getenv("C11_PUBLISHER_DEBUG")) {
        fprintf(stderr, "publisher: offer viewer=%s len=%zu\n%s\n", viewer.UTF8String, sdp.length,
                sdp.UTF8String);
    }
    [pc addTrack:_track streamIds:@[ @"iosdrv-device" ]];
    /* The first keyframe a viewer receives is paced by the starting bandwidth
     * estimate, which begins low and ramps slowly: ~100 ms per frame on a
     * static screen. The stand is local and the estimate is not a real
     * constraint at join time, so start it high enough to burst the keyframe. */
    [pc setBweMinBitrateBps:@(300 * 1000)
          currentBitrateBps:@(8 * 1000 * 1000)
              maxBitrateBps:@(12 * 1000 * 1000)];
    /* libwebrtc caps the send stream at 30 fps unless the encoding says
     * otherwise, even when the source is a screencast. Ask for the rate the
     * device actually sends. */
    for (RTCRtpSender *sender in pc.senders) {
        RTCRtpParameters *params = sender.parameters;
        for (RTCRtpEncodingParameters *encoding in params.encodings) {
            encoding.maxFramerate = @(_fps > 0 ? _fps : 60);
        }
        sender.parameters = params;
    }
    _peers[viewer] = pc;

    __weak typeof(self) weakSelf = self;
    RTCSessionDescription *remote =
        [[RTCSessionDescription alloc] initWithType:RTCSdpTypeOffer sdp:sdp];
    [pc setRemoteDescription:remote
           completionHandler:^(NSError *error) {
             C11PublisherImpl *strong = weakSelf;
             if (strong == nil || error != nil) {
                 return;
             }
             [pc answerForConstraints:constraints
                    completionHandler:^(RTCSessionDescription *answer, NSError *answerError) {
                      C11PublisherImpl *inner = weakSelf;
                      if (inner == nil || answer == nil) {
                          return;
                      }
                      [pc setLocalDescription:answer
                            completionHandler:^(NSError *localError) {
                              C11PublisherImpl *last = weakSelf;
                              if (last == nil || localError != nil) {
                                  return;
                              }
                              if (getenv("C11_PUBLISHER_DEBUG")) {
                                  fprintf(stderr, "publisher: answer viewer=%s len=%zu\n%s\n",
                                          viewer.UTF8String, answer.sdp.length,
                                          answer.sdp.UTF8String);
                              }
                              [last sendJSON:@{
                                  @"type" : @"answer",
                                  @"viewer" : viewer,
                                  @"sdp" : answer.sdp,
                              }];
                              [last markAnswered:viewer];
                              [last flushPendingIce:viewer pc:pc];
                              [last flushLocalIce:viewer];
                              [last notifyViewer:viewer];
                            }];
                    }];
           }];
}

/* A new peer's encoder emits its first frame as a keyframe, but it only starts
 * once the transport is up. A replay pushed at answer time often lands before
 * that and is dropped; on a static screen no further access units follow, so
 * the viewer waits seconds for a picture (or never gets one). Push the cached
 * frame a few times right after the peer connects: an encoder that comes up
 * still has something to encode. */
- (void)startViewerWarmup {
    __weak typeof(self) weakSelf = self;
    dispatch_async(_queue, ^{
      C11PublisherImpl *strong = weakSelf;
      if (strong == nil) {
          return;
      }
      NSInteger generation = ++strong->_warmupGeneration;
      int frames = 8;
      const char *env = getenv("C11_WARMUP_FRAMES");
      if (env != NULL) {
          frames = atoi(env);
      }
      for (int i = 0; i < frames; i++) {
          dispatch_after(
              dispatch_time(DISPATCH_TIME_NOW, (int64_t)i * 40 * NSEC_PER_MSEC), strong.queue, ^{
                C11PublisherImpl *inner = weakSelf;
                if (inner == nil || inner->_stopped || inner->_warmupGeneration != generation) {
                    return;
                }
                [inner replayLastFrame];
              });
      }
    });
}

- (void)notifyViewer:(NSString *)viewer {
    c11_publisher_viewer_fn fn = _onViewer;
    void *ctx = _viewerCtx;
    if (fn == NULL) {
        return;
    }
    dispatch_async(_queue, ^{
      fn(ctx, viewer.UTF8String);
    });
}

- (void)handleRemoteIce:(NSString *)viewer
              candidate:(NSString *)candidate
                 sdpMid:(NSString *)sdpMid
                  mline:(int)mline {
    if (viewer == nil || candidate == nil) {
        return;
    }
    RTCIceCandidate *ice = [[RTCIceCandidate alloc] initWithSdp:candidate
                                                  sdpMLineIndex:mline
                                                         sdpMid:sdpMid ?: @"0"];
    RTCPeerConnection *pc = _peers[viewer];
    if (pc != nil) {
        [pc addIceCandidate:ice
            completionHandler:^(NSError *error) {
              (void)error;
            }];
        return;
    }
    NSMutableArray *pending = _pendingIce[viewer];
    if (pending == nil) {
        pending = [NSMutableArray array];
        _pendingIce[viewer] = pending;
    }
    [pending addObject:ice];
}

- (void)flushPendingIce:(NSString *)viewer pc:(RTCPeerConnection *)pc {
    NSMutableArray *pending = _pendingIce[viewer];
    if (pending == nil) {
        return;
    }
    for (RTCIceCandidate *ice in pending) {
        [pc addIceCandidate:ice
            completionHandler:^(NSError *error) {
              (void)error;
            }];
    }
    [pending removeAllObjects];
}

- (void)markAnswered:(NSString *)viewer {
    [_answered addObject:viewer];
}

- (void)flushLocalIce:(NSString *)viewer {
    NSMutableArray *pending = _pendingLocal[viewer];
    if (pending == nil) {
        return;
    }
    for (NSDictionary *json in pending) {
        [self sendJSON:json];
    }
    [pending removeAllObjects];
}

- (void)closePeer:(NSString *)viewer {
    RTCPeerConnection *pc = _peers[viewer];
    if (pc != nil) {
        /* Remove before closing: -close synchronously reports Closed to the
         * delegate, which must not find the peer again. */
        [_peers removeObjectForKey:viewer];
        [pc close];
    }
    [_pendingIce removeObjectForKey:viewer];
    pthread_mutex_lock(&_statsMu);
    [_viewerStats removeObjectForKey:viewer];
    pthread_mutex_unlock(&_statsMu);
    [_pendingLocal removeObjectForKey:viewer];
    [_answered removeObject:viewer];
}

- (void)closeAllPeers {
    for (RTCPeerConnection *pc in _peers.allValues) {
        [pc close];
    }
    [_peers removeAllObjects];
    [_pendingIce removeAllObjects];
    [_pendingLocal removeAllObjects];
    [_answered removeAllObjects];
}

#pragma mark RTCPeerConnectionDelegate

- (void)peerConnection:(RTCPeerConnection *)peerConnection
    didRemoveIceCandidates:(NSArray<RTCIceCandidate *> *)candidates {
    (void)peerConnection;
    (void)candidates;
}

- (void)peerConnection:(RTCPeerConnection *)peerConnection
    didGenerateIceCandidate:(RTCIceCandidate *)candidate {
    NSString *viewer = objc_getAssociatedObject(peerConnection, &kViewerKey);
    if (viewer == nil) {
        return;
    }
    NSDictionary *json = @{
        @"type" : @"ice",
        @"viewer" : viewer,
        @"candidate" : candidate.sdp ?: @"",
        @"sdpMid" : candidate.sdpMid ?: @"0",
        @"sdpMLineIndex" : @(candidate.sdpMLineIndex),
    };
    dispatch_async(_queue, ^{
      /* The console drops candidates that arrive before the answer; hold them
       * until the answer has been sent. */
      if (![self.answered containsObject:viewer]) {
          NSMutableArray *pending = self.pendingLocal[viewer];
          if (pending == nil) {
              pending = [NSMutableArray array];
              self.pendingLocal[viewer] = pending;
          }
          [pending addObject:json];
          return;
      }
      [self sendJSON:json];
    });
}

- (void)peerConnection:(RTCPeerConnection *)peerConnection
    didChangeConnectionState:(RTCPeerConnectionState)newState {
    NSString *viewer = objc_getAssociatedObject(peerConnection, &kViewerKey);
    if (viewer == nil) {
        return;
    }
    if (newState == RTCPeerConnectionStateConnected) {
        /* The encoder starts when the transport is up; feed it the cached
         * frame now, not at answer time when the replay would be dropped. */
        [self startViewerWarmup];
        return;
    }
    if (newState != RTCPeerConnectionStateFailed &&
        newState != RTCPeerConnectionStateClosed) {
        return;
    }
    __weak typeof(self) weakSelf = self;
    __weak RTCPeerConnection *weakPC = peerConnection;
    dispatch_async(_queue, ^{
      C11PublisherImpl *strong = weakSelf;
      RTCPeerConnection *pc = weakPC;
      if (strong == nil || pc == nil) {
          return;
      }
      /* A re-offer replaces the connection under the same viewer id; only the
       * peer the room still owns may be closed here. */
      if (strong.peers[viewer] != pc) {
          return;
      }
      [strong closePeer:viewer];
    });
}

- (void)peerConnection:(RTCPeerConnection *)peerConnection
    didChangeIceConnectionState:(RTCIceConnectionState)newState {
    (void)peerConnection;
    (void)newState;
}

- (void)peerConnection:(RTCPeerConnection *)peerConnection
    didChangeIceGatheringState:(RTCIceGatheringState)newState {
    (void)peerConnection;
    (void)newState;
}

- (void)peerConnection:(RTCPeerConnection *)peerConnection
    didChangeSignalingState:(RTCSignalingState)stateChanged {
    (void)peerConnection;
    (void)stateChanged;
}

- (void)peerConnection:(RTCPeerConnection *)peerConnection
    didChangeStandardizedIceConnectionState:(RTCIceConnectionState)newState {
    (void)peerConnection;
    (void)newState;
}

- (void)peerConnection:(RTCPeerConnection *)peerConnection
           didAddStream:(RTCMediaStream *)stream {
    (void)peerConnection;
    (void)stream;
}

- (void)peerConnection:(RTCPeerConnection *)peerConnection
        didRemoveStream:(RTCMediaStream *)stream {
    (void)peerConnection;
    (void)stream;
}

- (void)peerConnection:(RTCPeerConnection *)peerConnection
    didAddReceiver:(RTCRtpReceiver *)rtpReceiver
           streams:(NSArray<RTCMediaStream *> *)mediaStreams {
    (void)peerConnection;
    (void)rtpReceiver;
    (void)mediaStreams;
}

- (void)peerConnection:(RTCPeerConnection *)peerConnection
    didRemoveReceiver:(RTCRtpReceiver *)rtpReceiver {
    (void)peerConnection;
    (void)rtpReceiver;
}

- (void)peerConnection:(RTCPeerConnection *)peerConnection
    didOpenDataChannel:(RTCDataChannel *)dataChannel {
    (void)peerConnection;
    (void)dataChannel;
}

- (void)peerConnectionShouldNegotiate:(RTCPeerConnection *)peerConnection {
    (void)peerConnection;
}

- (void)peerConnection:(RTCPeerConnection *)peerConnection
    didChangeLocalCandidate:(RTCIceCandidate *)local
           remoteCandidate:(RTCIceCandidate *)remote
              lastReceivedMs:(int)lastDataReceivedMs
                 changeReason:(NSString *)reason {
    (void)peerConnection;
    (void)local;
    (void)remote;
    (void)lastDataReceivedMs;
    (void)reason;
}

#pragma mark Test pattern

/* Polls outbound-rtp every two seconds and keeps one snapshot per viewer.
 * /health reads the snapshots, so the poller runs whether or not debug logging
 * is on. */
- (void)startStats {
    if (_statsTimer != nil) {
        return;
    }
    _statsTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _queue);
    dispatch_source_set_timer(_statsTimer, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC),
                              2 * NSEC_PER_SEC, NSEC_PER_SEC);
    __weak typeof(self) weakSelf = self;
    dispatch_source_set_event_handler(_statsTimer, ^{
      C11PublisherImpl *strong = weakSelf;
      if (strong == nil) {
          return;
      }
      NSDictionary<NSString *, RTCPeerConnection *> *peers = [strong.peers copy];
      NSMutableSet<NSString *> *live = [NSMutableSet setWithArray:peers.allKeys];
      pthread_mutex_lock(&strong->_statsMu);
      for (NSString *gone in strong.viewerStats.allKeys) {
          if (![live containsObject:gone]) {
              [strong.viewerStats removeObjectForKey:gone];
          }
      }
      pthread_mutex_unlock(&strong->_statsMu);

      BOOL debug = getenv("C11_PUBLISHER_DEBUG") != NULL;
      for (NSString *viewer in peers) {
          RTCPeerConnection *pc = peers[viewer];
          [pc statisticsWithCompletionHandler:^(RTCStatisticsReport *report) {
            C11ViewerSnapshot *snap = [[C11ViewerSnapshot alloc] init];
            snap.viewer = viewer;
            snap.connected = pc.connectionState == RTCPeerConnectionStateConnected;
            snap.limitation = @"none";
            for (RTCStatistics *stat in report.statistics.allValues) {
                if (![stat.type isEqualToString:@"outbound-rtp"]) {
                    continue;
                }
                NSNumber *bytes = (NSNumber *)stat.values[@"bytesSent"];
                NSNumber *packets = (NSNumber *)stat.values[@"packetsSent"];
                NSNumber *frames = (NSNumber *)stat.values[@"framesEncoded"];
                NSNumber *keys = (NSNumber *)stat.values[@"keyFramesEncoded"];
                NSNumber *fps = (NSNumber *)stat.values[@"framesPerSecond"];
                NSNumber *w = (NSNumber *)stat.values[@"frameWidth"];
                NSNumber *h = (NSNumber *)stat.values[@"frameHeight"];
                /* Pacer delay is the sender queue between the encoder and the
                 * wire: totalPacketSendDelay / packetsSent. It is the stage
                 * between our encode timing and the receiver's jitter buffer. */
                NSNumber *sendDelay = (NSNumber *)stat.values[@"totalPacketSendDelay"];
                NSNumber *nacks = (NSNumber *)stat.values[@"nackCount"];
                NSNumber *retrans = (NSNumber *)stat.values[@"retransmittedPacketsSent"];
                if (sendDelay != nil && packets.doubleValue > 0) {
                    snap.pacerMs = sendDelay.doubleValue / packets.doubleValue * 1000.0;
                }
                snap.nacks = nacks.unsignedLongLongValue;
                snap.retransmitted = retrans.unsignedLongLongValue;
                NSString *reason = (NSString *)stat.values[@"qualityLimitationReason"];
                snap.bytesSent = bytes.unsignedLongLongValue;
                snap.packetsSent = packets.unsignedLongLongValue;
                snap.framesEncoded = frames.unsignedLongLongValue;
                snap.keyframes = keys.unsignedLongLongValue;
                snap.fps = fps.doubleValue;
                snap.width = w.intValue;
                snap.height = h.intValue;
                if (reason != nil) {
                    snap.limitation = reason;
                }
            }
            C11PublisherImpl *inner = weakSelf;
            if (inner == nil) {
                return;
            }
            dispatch_async(inner.queue, ^{
              /* The peer may have been replaced while the report was in
               * flight; drop a snapshot for a connection nobody owns. */
              if (inner.peers[viewer] != pc) {
                  return;
              }
              pthread_mutex_lock(&inner->_statsMu);
              inner.viewerStats[viewer] = snap;
              pthread_mutex_unlock(&inner->_statsMu);
              if (debug) {
                  fprintf(stderr,
                          "publisher: stats viewer=%s bytes=%llu packets=%llu "
                          "frames=%llu keys=%llu fps=%.1f size=%dx%d reason=%s "
                          "pacer=%.1fms nack=%llu retx=%llu "
                          "written=%llu decoded=%llu pushed=%llu source=%llu\n",
                          viewer.UTF8String, snap.bytesSent, snap.packetsSent,
                          snap.framesEncoded, snap.keyframes, snap.fps, snap.width,
                          snap.height, snap.limitation.UTF8String, snap.pacerMs,
                          (unsigned long long)snap.nacks,
                          (unsigned long long)snap.retransmitted,
                          (unsigned long long)__atomic_load_n(&inner->_writtenCount,
                                                             __ATOMIC_RELAXED),
                          (unsigned long long)__atomic_load_n(&inner->_decodedCount,
                                                             __ATOMIC_RELAXED),
                          (unsigned long long)__atomic_load_n(&inner->_pushedCount,
                                                             __ATOMIC_RELAXED),
                          (unsigned long long)inner.probe.frames);
              }
            });
          }];
      }
    });
    dispatch_resume(_statsTimer);
}


- (void)snapshotStats:(c11_publisher_stats *)out {
    memset(out, 0, sizeof(*out));
    out->connected = _connected ? 1 : 0;
    out->written = __atomic_load_n(&_writtenCount, __ATOMIC_RELAXED);
    out->decoded = __atomic_load_n(&_decodedCount, __ATOMIC_RELAXED);
    /* How far the media timeline has run ahead of wall time. A persistent
     * positive drift is frames stamped later than they are sent: the receiver
     * holds each one in its jitter buffer until its timestamp, so latency and
     * variance grow with the drift. */
    if (_startAuNs != 0) {
        int64_t wall = (c11_monotonic_ns() - _startWallNs) / 1000000;
        int64_t media = (_auTimestampNs - _startAuNs) / 1000000;
        out->media_drift_ms = (double)(media - wall);
    }
    out->pushed = __atomic_load_n(&_pushedCount, __ATOMIC_RELAXED);
    out->dropped = [_decoder droppedFrames];
    out->decode_ms = timing_avg_ms(g_decode_us_sum, g_decode_us_count);
    out->decode_ms_max = (double)__atomic_load_n(&g_decode_us_max, __ATOMIC_RELAXED) / 1000.0;
    out->queue_ms = timing_avg_ms(g_queue_us_sum, g_queue_us_count);
    out->queue_ms_max = (double)__atomic_load_n(&g_queue_us_max, __ATOMIC_RELAXED) / 1000.0;
    out->encode_ms = timing_avg_ms(g_encode_us_sum, g_encode_us_count);
    out->encode_ms_max = (double)__atomic_load_n(&g_encode_us_max, __ATOMIC_RELAXED) / 1000.0;

    pthread_mutex_lock(&_statsMu);
    NSArray<C11ViewerSnapshot *> *snaps =
        [_viewerStats.allValues sortedArrayUsingComparator:^NSComparisonResult(
                                      C11ViewerSnapshot *a, C11ViewerSnapshot *b) {
          return [a.viewer compare:b.viewer];
        }];
    out->viewers = (int)snaps.count;
    for (C11ViewerSnapshot *snap in snaps) {
        out->keyframes += snap.keyframes;
        out->bytes_sent += snap.bytesSent;
        out->packets_sent += snap.packetsSent;
        out->frames_encoded += snap.framesEncoded;
        out->fps += snap.fps;
        if (snap.pacerMs > out->pacer_ms) {
            out->pacer_ms = snap.pacerMs;
        }
        out->nacks += snap.nacks;
        out->retransmitted += snap.retransmitted;
        if (out->viewer_count >= C11_PUBLISHER_MAX_VIEWERS) {
            continue;
        }
        c11_publisher_viewer_stats *dst = &out->viewer[out->viewer_count++];
        snprintf(dst->id, sizeof(dst->id), "%s", snap.viewer.UTF8String ?: "");
        dst->connected = snap.connected ? 1 : 0;
        dst->bytes_sent = snap.bytesSent;
        dst->packets_sent = snap.packetsSent;
        dst->frames_encoded = snap.framesEncoded;
        dst->keyframes = snap.keyframes;
        dst->fps = snap.fps;
        dst->width = snap.width;
        dst->height = snap.height;
        snprintf(dst->limitation, sizeof(dst->limitation), "%s",
                 snap.limitation.UTF8String ?: "none");
    }
    pthread_mutex_unlock(&_statsMu);
}

- (void)startPattern {
    if (_timer != nil || _stopped) {
        return;
    }
    uint64_t interval = NSEC_PER_SEC / (uint64_t)(_fps > 0 ? _fps : 30);
    _timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _queue);
    dispatch_source_set_timer(_timer, dispatch_time(DISPATCH_TIME_NOW, 0), interval, interval / 4);
    __weak typeof(self) weakSelf = self;
    dispatch_source_set_event_handler(_timer, ^{
      [weakSelf renderPattern];
    });
    dispatch_resume(_timer);
}

- (void)stopPattern {
    if (_timer != nil) {
        dispatch_source_cancel(_timer);
        _timer = nil;
    }
}

- (void)renderPattern {
    if (_stopped) {
        return;
    }
    int w = 640, h = 360;
    NSDictionary *attrs = @{(id)kCVPixelBufferIOSurfacePropertiesKey : @{}};
    CVPixelBufferRef pixel = NULL;
    if (CVPixelBufferCreate(kCFAllocatorDefault, w, h, kCVPixelFormatType_32BGRA,
                            (__bridge CFDictionaryRef)attrs, &pixel) != kCVReturnSuccess) {
        return;
    }
    CVPixelBufferLockBaseAddress(pixel, 0);
    uint8_t *base = (uint8_t *)CVPixelBufferGetBaseAddress(pixel);
    size_t stride = CVPixelBufferGetBytesPerRow(pixel);
    uint32_t tick = (uint32_t)(_frameCount++ * 4 & 0xFF);
    for (int y = 0; y < h; y++) {
        uint8_t *row = base + (size_t)y * stride;
        for (int x = 0; x < w; x++) {
            uint8_t b = (uint8_t)((x + tick) & 0xFF);
            uint8_t g = (uint8_t)((y * 255 / h) & 0xFF);
            uint8_t r = (uint8_t)(tick);
            row[x * 4 + 0] = b;
            row[x * 4 + 1] = g;
            row[x * 4 + 2] = r;
            row[x * 4 + 3] = 255;
        }
    }
    CVPixelBufferUnlockBaseAddress(pixel, 0);
    if (getenv("C11_PUBLISHER_DEBUG") && _frameCount < 3) {
        fprintf(stderr, "publisher: pattern frame %llu\n", (unsigned long long)_frameCount);
    }
    [self pushPixelBuffer:pixel timestampNs:(int64_t)(_frameCount * 33 * NSEC_PER_MSEC)];
    CVPixelBufferRelease(pixel);
}

- (void)writeAnnexB:(const uint8_t *)data length:(size_t)len durationMs:(int)duration {
    if (data == NULL || len == 0) {
        return;
    }
    _frameCount++;
    __atomic_add_fetch(&_writtenCount, 1, __ATOMIC_RELAXED);
    if (getenv("C11_PUBLISHER_DEBUG") && (_frameCount % 30) == 0) {
        fprintf(stderr, "publisher: wrote %llu AUs (last %zu bytes)\n",
                (unsigned long long)_frameCount, len);
    }
    /* Advance the media clock by the arrival gap, but never by less than one
     * frame interval: a tunnel read delivers several AUs at once, and
     * near-zero gaps make the source estimate a runaway frame rate and drop
     * most of them. The 1/fps floor keeps bursts at the advertised rate and
     * still tracks wall time when the device slows down. */
    (void)duration;
    int floorMs = 1000 / (_fps > 0 ? _fps : 60);
    /* Stamp the frame with the wall clock, not with the device's RTP delta.
     * The device declares ~60 fps while the tunnel really delivers ~30, so the
     * accumulated timeline ran ~1.7x ahead of real time; the receiver then
     * held every frame in its jitter buffer until its "future" timestamp
     * (jb 50-60 ms, growing with uptime). Arrival time is the honest media
     * time. A burst delivered by one tunnel read still gets one frame interval
     * between timestamps: stamping it 1 ms apart reads as ~1000 fps to the
     * encoder's rate estimator, which then drops frames for a second or two. */
    int64_t now = c11_monotonic_ns();
    int64_t ts = now - _startWallNs;
    int64_t minNext = _lastAuNs + (int64_t)floorMs * NSEC_PER_MSEC;
    if (ts < minNext) {
        ts = minNext;
    }
    _lastAuNs = ts;
    _auTimestampNs = ts;
    _lastFrameNs = now;
    [_decoder decodeAnnexB:data length:len timestampNs:_auTimestampNs];
}

- (void)wireDecoder {
    __weak typeof(self) weakSelf = self;
    _decoder.onFrame = ^(CVPixelBufferRef pixelBuffer, int64_t timestampNs) {
      C11PublisherImpl *strong = weakSelf;
      if (strong == nil) {
          return;
      }
      __atomic_add_fetch(&strong->_decodedCount, 1, __ATOMIC_RELAXED);
      CVPixelBufferRef keep = CVPixelBufferRetain(pixelBuffer);
      pthread_mutex_lock(&strong->_pixelMu);
      CVPixelBufferRef old = strong->_lastPixel;
      strong->_lastPixel = keep;
      pthread_mutex_unlock(&strong->_pixelMu);
      if (old != NULL) {
          CVPixelBufferRelease(old);
      }
      [strong pushPixelBuffer:pixelBuffer timestampNs:timestampNs];
    };
}

- (void)resetDecoder {
    [_decoder close];
    _decoder = [[C11Decoder alloc] init];
    [self wireDecoder];
}

- (void)replayLastFrame {
    pthread_mutex_lock(&_pixelMu);
    CVPixelBufferRef pixel = _lastPixel != NULL ? CVPixelBufferRetain(_lastPixel) : NULL;
    pthread_mutex_unlock(&_pixelMu);
    if (pixel == NULL) {
        return;
    }
    /* The frame is re-sent on a timer; its media time is the wall clock, like
     * a fresh access unit. Keeping both paths on one timeline is what lets the
     * receiver's jitter buffer stay shallow. */
    int64_t now = c11_monotonic_ns();
    int64_t ts = now - _startWallNs;
    if (ts <= _lastAuNs) {
        ts = _lastAuNs + NSEC_PER_MSEC;
    }
    _lastAuNs = ts;
    _auTimestampNs = ts;
    _lastFrameNs = now;
    [self pushPixelBuffer:pixel timestampNs:ts];
    CVPixelBufferRelease(pixel);
}

- (void)stop {
    _stopped = YES;
    if (_statsTimer != nil) {
        dispatch_source_cancel(_statsTimer);
        _statsTimer = nil;
    }
    [self stopPattern];
    [self closeAllPeers];
    [_decoder close];
    pthread_mutex_lock(&_pixelMu);
    if (_lastPixel != NULL) {
        CVPixelBufferRelease(_lastPixel);
        _lastPixel = NULL;
    }
    pthread_mutex_unlock(&_pixelMu);
    [_ws cancel];
    _ws = nil;
    [_session invalidateAndCancel];
    _session = nil;
}

@end

#pragma mark - C ABI

struct c11_publisher {
    void *impl;
};

c11_publisher *c11_publisher_create(const char *signaling_url, int width, int height, int fps,
                                    c11_publisher_keyframe_fn on_keyframe, void *ctx, char *err,
                                    size_t errlen) {
    if (signaling_url == NULL) {
        snprintf(err, errlen, "publisher: no signaling URL");
        return NULL;
    }
    NSString *url = [NSString stringWithUTF8String:signaling_url];
    C11PublisherImpl *impl = [[C11PublisherImpl alloc] initWithURL:url
                                                             width:width
                                                            height:height
                                                               fps:fps
                                                        onKeyframe:on_keyframe
                                                               ctx:ctx];
    c11_publisher *publisher = (c11_publisher *)calloc(1, sizeof(*publisher));
    if (publisher == NULL) {
        return NULL;
    }
    publisher->impl = (void *)CFBridgingRetain(impl);
    return publisher;
}

int c11_publisher_write(c11_publisher *publisher, const uint8_t *au, size_t len, int duration_ms) {
    if (publisher == NULL || au == NULL || len == 0) {
        return -1;
    }
    C11PublisherImpl *impl = (__bridge C11PublisherImpl *)publisher->impl;
    NSData *copy = [NSData dataWithBytes:au length:len];
    dispatch_async(impl.queue, ^{
      [impl writeAnnexB:(const uint8_t *)copy.bytes length:copy.length durationMs:duration_ms];
    });
    return 0;
}

int c11_publisher_set_viewer_callback(c11_publisher *publisher,
                                      c11_publisher_viewer_fn on_viewer, void *ctx) {
    if (publisher == NULL) {
        return -1;
    }
    C11PublisherImpl *impl = (__bridge C11PublisherImpl *)publisher->impl;
    dispatch_async(impl.queue, ^{
      impl.onViewer = on_viewer;
      impl.viewerCtx = ctx;
    });
    return 0;
}

int c11_publisher_reset_decoder(c11_publisher *publisher) {
    if (publisher == NULL) {
        return -1;
    }
    C11PublisherImpl *impl = (__bridge C11PublisherImpl *)publisher->impl;
    dispatch_async(impl.queue, ^{
      [impl resetDecoder];
    });
    return 0;
}

int c11_publisher_replay_last(c11_publisher *publisher) {
    if (publisher == NULL) {
        return -1;
    }
    C11PublisherImpl *impl = (__bridge C11PublisherImpl *)publisher->impl;
    dispatch_async(impl.queue, ^{
      [impl replayLastFrame];
    });
    return 0;
}

int c11_publisher_get_stats(c11_publisher *publisher, c11_publisher_stats *out) {
    if (publisher == NULL || out == NULL) {
        return -1;
    }
    C11PublisherImpl *impl = (__bridge C11PublisherImpl *)publisher->impl;
    [impl snapshotStats:out];
    return 0;
}

int c11_publisher_test_pattern(c11_publisher *publisher, int enabled) {
    if (publisher == NULL) {
        return -1;
    }
    C11PublisherImpl *impl = (__bridge C11PublisherImpl *)publisher->impl;
    dispatch_async(impl.queue, ^{
      impl.pattern = enabled != 0;
      if (enabled) {
          [impl startPattern];
      } else {
          [impl stopPattern];
      }
    });
    return 0;
}

int c11_publisher_connected(c11_publisher *publisher) {
    if (publisher == NULL) {
        return 0;
    }
    C11PublisherImpl *impl = (__bridge C11PublisherImpl *)publisher->impl;
    return impl.connected ? 1 : 0;
}

void c11_publisher_destroy(c11_publisher *publisher) {
    if (publisher == NULL) {
        return;
    }
    C11PublisherImpl *impl = (__bridge_transfer C11PublisherImpl *)publisher->impl;
    dispatch_sync(impl.queue, ^{
      [impl stop];
    });
    publisher->impl = NULL;
    free(publisher);
}
