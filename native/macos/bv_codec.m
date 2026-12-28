// VideoToolbox hardware encode and decode, Annex B on the wire.
#import "bv_mac.h"
#import <VideoToolbox/VideoToolbox.h>
#include <os/lock.h>

static const uint8_t kStart[4] = {0, 0, 0, 1};
enum { LTR_RING = 64 };

@implementation BVEncoder {
    VTCompressionSessionRef _s;
    uint32_t _w, _h, _codec;
    os_unfair_lock _mu;  // guards the four below, which other threads set
    BOOL _wantKey, _wantRecover;
    uint64_t _lastGood, _lastAsked;
    uint32_t _kbps, _fps;
    BOOL _tuned;
    uint64_t _prevId;
    // Long-term reference tokens the encoder handed out, by frame id.
    uint64_t _ltrId[LTR_RING];
    CFTypeRef _ltrTok[LTR_RING];
    uint32_t _ltrNext;
    BOOL _ltr;
    // Filled by the encoder callback, which finishes before encode: returns.
    NSMutableData *_out;
    OSStatus _status;
    BOOL _key;
    CFTypeRef _token;
}

static void encoded(void *ctx, void *ref, OSStatus st, VTEncodeInfoFlags fl, CMSampleBufferRef sb) {
    [(__bridge BVEncoder *)ctx take:sb status:st dropped:(fl & kVTEncodeInfo_FrameDropped) != 0];
}

- (uint32_t)ownKbps { return (uint32_t)MIN(80000.0, MAX(4000.0, (double)_w * _h * _fps * 0.12 / 1000)); }

- (instancetype)initWithWidth:(uint32_t)w height:(uint32_t)h codec:(uint32_t)codec fps:(uint32_t)fps kbps:(uint32_t)kbps {
    if (!(self = [super init])) return nil;
    _w = w, _h = h, _codec = codec, _nextId = 1, _wantKey = YES, _mu = OS_UNFAIR_LOCK_INIT;
    _fps = fps ?: 60;
    _kbps = kbps ?: [self ownKbps];
    NSDictionary *spec = @{(id)kVTVideoEncoderSpecification_EnableLowLatencyRateControl: @YES,
                           (id)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES};
    OSStatus e = VTCompressionSessionCreate(NULL, (int32_t)w, (int32_t)h, codec == BV_CODEC_HEVC ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264,
                                            (__bridge CFDictionaryRef)spec, NULL, NULL, encoded, (__bridge void *)self, &_s);
    if (e) { bvm_fail(BV_E_UNSUPPORTED, @"no hardware encoder for %ux%u (%d)", w, h, (int)e); return nil; }
    [self set:kVTCompressionPropertyKey_RealTime to:@YES];
    [self set:kVTCompressionPropertyKey_AllowFrameReordering to:@NO];
    [self set:kVTCompressionPropertyKey_MaxKeyFrameInterval to:@(INT32_MAX)];
    [self set:kVTCompressionPropertyKey_ProfileLevel
           to:(__bridge id)(codec == BV_CODEC_HEVC ? kVTProfileLevel_HEVC_Main_AutoLevel : kVTProfileLevel_H264_High_AutoLevel)];
    [self set:kVTCompressionPropertyKey_ColorPrimaries to:(__bridge id)kCMFormatDescriptionColorPrimaries_ITU_R_709_2];
    [self set:kVTCompressionPropertyKey_TransferFunction to:(__bridge id)kCMFormatDescriptionTransferFunction_ITU_R_709_2];
    [self set:kVTCompressionPropertyKey_YCbCrMatrix to:(__bridge id)kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2];
    _ltr = [self set:kVTCompressionPropertyKey_EnableLTR to:@YES];
    _tuned = YES;
    [self applyTune];
    VTCompressionSessionPrepareToEncodeFrames(_s);
    return self;
}

- (BOOL)set:(CFStringRef)key to:(id)value { return VTSessionSetProperty(_s, key, (__bridge CFTypeRef)value) == noErr; }

- (void)applyTune {
    os_unfair_lock_lock(&_mu);
    BOOL t = _tuned;
    _tuned = NO;
    uint32_t kbps = _kbps, fps = _fps;
    os_unfair_lock_unlock(&_mu);
    if (!t) return;
    [self set:kVTCompressionPropertyKey_AverageBitRate to:@((int64_t)kbps * 1000)];
    [self set:kVTCompressionPropertyKey_ExpectedFrameRate to:@(fps)];
}

- (void)tuneKbps:(uint32_t)kbps fps:(uint32_t)fps {
    os_unfair_lock_lock(&_mu);
    if (kbps) _kbps = kbps == UINT32_MAX ? [self ownKbps] : kbps;
    if (fps) _fps = fps;
    _tuned = YES;
    os_unfair_lock_unlock(&_mu);
}

- (void)recoverFrom:(uint64_t)lastGood {
    os_unfair_lock_lock(&_mu);
    // Asked twice from the same place: the reference didn't help, so start afresh.
    if (lastGood && lastGood != _lastAsked) _wantRecover = YES, _lastGood = _lastAsked = lastGood;
    else _wantKey = YES;
    os_unfair_lock_unlock(&_mu);
}

- (void)take:(CMSampleBufferRef)sb status:(OSStatus)st dropped:(BOOL)dropped {
    _status = st ? st : (!sb || dropped) ? kVTVideoEncoderMalfunctionErr : noErr;
    if (_status) return;
    CFArrayRef arr = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    CFDictionaryRef a = arr && CFArrayGetCount(arr) ? CFArrayGetValueAtIndex(arr, 0) : NULL;
    _key = !a || CFDictionaryGetValue(a, kCMSampleAttachmentKey_NotSync) != kCFBooleanTrue;
    CFTypeRef tok = a ? CFDictionaryGetValue(a, kVTSampleAttachmentKey_RequireLTRAcknowledgementToken) : NULL;
    _token = tok ? CFRetain(tok) : NULL;

    CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sb);
    int lenBytes = 4;
    size_t sets = 0;
    BOOL hevc = _codec == BV_CODEC_HEVC;
    OSStatus (*get)(CMFormatDescriptionRef, size_t, const uint8_t **, size_t *, size_t *, int *) =
        hevc ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex : CMVideoFormatDescriptionGetH264ParameterSetAtIndex;
    get(fd, 0, NULL, NULL, &sets, &lenBytes);
    if (_key) {
        for (size_t i = 0; i < sets; i++) {
            const uint8_t *p;
            size_t n;
            if (get(fd, i, &p, &n, NULL, NULL)) continue;
            [_out appendBytes:kStart length:4];
            [_out appendBytes:p length:n];
        }
    }
    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb), flat = NULL;
    char *p;
    size_t total;
    if (CMBlockBufferCreateContiguous(NULL, bb, NULL, NULL, 0, 0, 0, &flat) || CMBlockBufferGetDataPointer(flat, 0, NULL, &total, &p)) {
        _status = kVTVideoEncoderMalfunctionErr;
        if (flat) CFRelease(flat);
        return;
    }
    for (size_t at = 0; at + (size_t)lenBytes <= total;) {
        size_t n = 0;
        for (int i = 0; i < lenBytes; i++) n = n << 8 | (uint8_t)p[at + i];
        at += lenBytes;
        if (n > total - at) break;
        [_out appendBytes:kStart length:4];
        [_out appendBytes:p + at length:n];
        at += n;
    }
    CFRelease(flat);
}

- (NSData *)encode:(CVPixelBufferRef)pixels info:(bv_frame *)info {
    [self applyTune];
    os_unfair_lock_lock(&_mu);
    BOOL key = _wantKey, recover = _wantRecover;
    uint64_t good = _lastGood;
    _wantKey = _wantRecover = NO;
    os_unfair_lock_unlock(&_mu);

    NSMutableDictionary *opt = [NSMutableDictionary new];
    uint64_t ref = _prevId, frameId = _nextId;
    if (recover && !key) {
        // The newest long-term reference the client certainly has.
        int best = -1;
        for (int i = 0; i < LTR_RING; i++) {
            if (_ltrTok[i] && _ltrId[i] > good) {  // the client never decoded these; never refer to them again
                CFRelease(_ltrTok[i]);
                _ltrTok[i] = NULL;
            }
            // The decoder remembers its last 64 frames.
            if (_ltrTok[i] && frameId - _ltrId[i] < 60 && (best < 0 || _ltrId[i] > _ltrId[best])) best = i;
        }
        if (_ltr && best >= 0) {
            opt[(id)kVTEncodeFrameOptionKey_AcknowledgedLTRTokens] = @[(__bridge id)_ltrTok[best]];
            opt[(id)kVTEncodeFrameOptionKey_ForceLTRRefresh] = @YES;
            ref = _ltrId[best];
        } else {
            key = YES;
        }
    }
    if (key) opt[(id)kVTEncodeFrameOptionKey_ForceKeyFrame] = @YES;

    _out = [NSMutableData dataWithCapacity:256 * 1024];
    _status = kVTVideoEncoderMalfunctionErr;
    CMTime pts = CMTimeMake((int64_t)(bvm_now_ns() / 1000), 1000000);
    OSStatus e = VTCompressionSessionEncodeFrame(_s, pixels, pts, kCMTimeInvalid, (__bridge CFDictionaryRef)opt, NULL, NULL);
    if (!e) e = VTCompressionSessionCompleteFrames(_s, pts);
    NSData *out = _out;
    _out = nil;
    if (e || _status) {
        [self recoverFrom:0];
        bvm_fail(BV_E_FAIL, @"encoder error %d", (int)(e ?: _status));
        return nil;
    }
    if (_key) {  // the decoder forgets everything before a key frame
        for (int i = 0; i < LTR_RING; i++) if (_ltrTok[i]) CFRelease(_ltrTok[i]), _ltrTok[i] = NULL;
    }
    if (_token) {
        if (_ltrTok[_ltrNext]) CFRelease(_ltrTok[_ltrNext]);
        _ltrId[_ltrNext] = frameId;
        _ltrTok[_ltrNext] = _token;
        _ltrNext = (_ltrNext + 1) % LTR_RING;
        _token = NULL;
    }
    info->id = frameId;
    info->width = _w;
    info->height = _h;
    info->codec = _codec;
    info->flags = _key ? BV_FRAME_KEY : 0;
    info->ref_id_lo = _key ? 0 : (uint32_t)ref;
    info->reserved = 0;
    _prevId = frameId;
    _nextId++;
    return out;
}

- (void)invalidate {
    if (_s) {
        VTCompressionSessionInvalidate(_s);
        CFRelease(_s);
        _s = NULL;
    }
}

- (void)dealloc {
    [self invalidate];
    for (int i = 0; i < LTR_RING; i++) if (_ltrTok[i]) CFRelease(_ltrTok[i]);
    if (_token) CFRelease(_token);
}
@end

typedef struct { const uint8_t *p; size_t n; } nal;

// Splits Annex B into NAL units. Returns how many were found, at most max.
static size_t split(const uint8_t *d, size_t len, nal *out, size_t max) {
    size_t count = 0, i = 0;
    const uint8_t *cur = NULL;
    while (i + 3 <= len) {
        const uint8_t *hit = memchr(d + i + 2, 1, len - i - 2);
        if (!hit) break;
        size_t at = (size_t)(hit - d);
        if (d[at - 1] || d[at - 2]) { i = at - 1; continue; }
        if (cur) {
            size_t end = at - 2;
            while (end > (size_t)(cur - d) && !d[end - 1]) end--;
            if (count < max) out[count++] = (nal){cur, (size_t)(d + end - cur)};
        }
        cur = d + at + 1;
        i = at + 1;
    }
    if (cur && cur < d + len && count < max) out[count++] = (nal){cur, (size_t)(d + len - cur)};
    return count;
}

@implementation BVDecoder {
    VTDecompressionSessionRef _s;
    CMVideoFormatDescriptionRef _fd;
    NSData *_sets[3];
    uint32_t _codec;
    uint64_t _seen[64];  // ids decoded recently, so a missing reference is noticed at once
    CVPixelBufferRef _got;
    OSStatus _status;
}

static void decoded(void *ctx, void *ref, OSStatus st, VTDecodeInfoFlags fl, CVImageBufferRef img, CMTime pts, CMTime dur) {
    BVDecoder *d = (__bridge BVDecoder *)ctx;
    d->_status = st ? st : (img ? noErr : kVTVideoDecoderMalfunctionErr);
    if (!st && img) d->_got = CVPixelBufferRetain(img);
}

- (BOOL)configure:(uint32_t)codec {
    const uint8_t *p[3];
    size_t n[3], c = 0;
    for (int i = 0; i < 3; i++) if (_sets[i]) p[c] = _sets[i].bytes, n[c++] = _sets[i].length;
    CMVideoFormatDescriptionRef fd = NULL;
    OSStatus e = codec == BV_CODEC_HEVC ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, c, p, n, 4, NULL, &fd)
                                        : CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, c, p, n, 4, &fd);
    if (e) { bvm_fail(BV_E_FAIL, @"bad video header (%d)", (int)e); return NO; }
    if (_fd) CFRelease(_fd);
    _fd = fd;
    if (_s && VTDecompressionSessionCanAcceptFormatDescription(_s, _fd)) return YES;
    [self closeSession];
    NSDictionary *spec = @{(id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @YES};
    NSDictionary *attrs = @{(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
                            (id)kCVPixelBufferMetalCompatibilityKey: @YES, (id)kCVPixelBufferIOSurfacePropertiesKey: @{}};
    VTDecompressionOutputCallbackRecord cb = {decoded, (__bridge void *)self};
    e = VTDecompressionSessionCreate(NULL, _fd, (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)attrs, &cb, &_s);
    if (e) { bvm_fail(BV_E_FAIL, @"can't start the video decoder (%d)", (int)e); return NO; }
    VTSessionSetProperty(_s, kVTDecompressionPropertyKey_RealTime, kCFBooleanTrue);
    CFBooleanRef hw = NULL;
    VTSessionCopyProperty(_s, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &hw);
    _hardware = hw == kCFBooleanTrue;
    if (hw) CFRelease(hw);
    return YES;
}

- (CVPixelBufferRef)decode:(const uint8_t *)data length:(size_t)len info:(const bv_frame *)info status:(int32_t *)status {
    nal nals[512];
    BOOL hevc = info->codec == BV_CODEC_HEVC, key = (info->flags & BV_FRAME_KEY) != 0, changed = info->codec != _codec;
    if (info->codec != BV_CODEC_HEVC && info->codec != BV_CODEC_H264) {
        *status = bvm_fail(BV_E_UNSUPPORTED, @"codec %u isn't supported here", info->codec);
        return NULL;
    }
    if (changed) { _sets[0] = _sets[1] = _sets[2] = nil; _codec = info->codec; }
    if (!key && info->ref_id_lo) {
        uint64_t s = _seen[info->ref_id_lo % 64];
        if ((uint32_t)s != info->ref_id_lo) { *status = bvm_fail(BV_E_AGAIN, @"missing an earlier frame"); return NULL; }
    }
    size_t count = split(data, len, nals, 512), body = 0;
    for (size_t i = 0; i < count; i++) {
        if (!nals[i].n) continue;
        int type = hevc ? (nals[i].p[0] >> 1) & 63 : nals[i].p[0] & 31;
        int set = hevc ? (type >= 32 && type <= 34 ? type - 32 : -1) : type == 7 ? 0 : type == 8 ? 1 : -1;
        BOOL drop = set >= 0 || (hevc ? type == 35 : type == 9);  // access unit delimiters add nothing
        if (set >= 0) {
            NSData *d = [NSData dataWithBytes:nals[i].p length:nals[i].n];
            if (![d isEqualToData:_sets[set]]) { _sets[set] = d; changed = YES; }
        }
        if (drop) nals[i].n = 0;
        else body += nals[i].n + 4;
    }
    if (changed || !_s) {
        BOOL ready = _sets[0] && _sets[1] && (!hevc || _sets[2]);
        if (!ready) { *status = bvm_fail(BV_E_AGAIN, @"waiting for a key frame"); return NULL; }
        if (![self configure:info->codec]) { *status = BV_E_FAIL; return NULL; }
    }
    if (!body) { *status = bvm_fail(BV_E_INVALID, @"empty frame"); return NULL; }

    CMBlockBufferRef bb = NULL;
    CMSampleBufferRef sb = NULL;
    OSStatus e = CMBlockBufferCreateWithMemoryBlock(NULL, NULL, body, NULL, NULL, 0, body, kCMBlockBufferAssureMemoryNowFlag, &bb);
    char *w = NULL;
    if (!e) e = CMBlockBufferGetDataPointer(bb, 0, NULL, NULL, &w);
    for (size_t i = 0; !e && i < count; i++) {
        if (!nals[i].n) continue;
        uint32_t be = CFSwapInt32HostToBig((uint32_t)nals[i].n);
        memcpy(w, &be, 4);
        memcpy(w + 4, nals[i].p, nals[i].n);
        w += 4 + nals[i].n;
    }
    if (!e) e = CMSampleBufferCreateReady(NULL, bb, _fd, 1, 0, NULL, 1, &body, &sb);
    _got = NULL;
    _status = noErr;
    // No asynchronous flag: the callback has run by the time this returns.
    if (!e) e = VTDecompressionSessionDecodeFrame(_s, sb, 0, NULL, NULL);
    if (!e) e = _status;
    if (sb) CFRelease(sb);
    if (bb) CFRelease(bb);
    if (e || !_got) {
        if (_got) CVPixelBufferRelease(_got);
        _got = NULL;
        memset(_seen, 0, sizeof _seen);
        [self closeSession];
        *status = bvm_fail(BV_E_AGAIN, @"decoder error %d", (int)e);
        return NULL;
    }
    _seen[info->id % 64] = info->id;
    *status = 0;
    CVPixelBufferRef r = _got;
    _got = NULL;
    return r;
}

- (void)closeSession {
    if (!_s) return;
    VTDecompressionSessionInvalidate(_s);
    CFRelease(_s);
    _s = NULL;
}
- (void)invalidate { [self closeSession]; }
- (void)dealloc {
    [self closeSession];
    if (_fd) CFRelease(_fd);
}
@end

int32_t bv_view_codecs(void) {
    int32_t m = 0;
    if (VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC)) m |= BV_CODEC_HEVC;
    if (VTIsHardwareDecodeSupported(kCMVideoCodecType_H264)) m |= BV_CODEC_H264;
    return m ?: BV_CODEC_H264;
}
