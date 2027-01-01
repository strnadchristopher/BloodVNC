// VideoToolbox hardware encode and decode, Annex B on the wire.
#import "bv_mac.h"
#import <VideoToolbox/VideoToolbox.h>
#include <os/lock.h>
#include <stdatomic.h>
#include "../common/av1_probe.h"
#include "../common/av1_size.h"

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

// The stream comes from another computer, so it doesn't get to choose how much memory a picture takes. Its header is
// read here because CoreMedia only reports the visible part, which can be a small corner of a huge picture.
typedef struct { const uint8_t *p; size_t n, at; bool bad; } bits;

static uint32_t take(bits *b, int n) {
    uint32_t v = 0;
    for (; n > 0; n--, b->at++) {
        if (b->at / 8 >= b->n) { b->bad = true; return 0; }
        v = v << 1 | (b->p[b->at / 8] >> (7 - b->at % 8) & 1);
    }
    return v;
}
static uint32_t take_ue(bits *b) {
    int z = 0;
    while (!b->bad && !take(b, 1)) if (++z > 31) b->bad = true;
    return b->bad ? 0 : (uint32_t)((1ull << z) - 1 + take(b, z));
}

// The size of the whole coded picture, or false if the header makes no sense.
static bool coded_size(const uint8_t *nal, size_t len, bool hevc, uint64_t *w, uint64_t *h) {
    uint8_t raw[1024];
    size_t n = 0;
    for (size_t i = 0; i < len && n < sizeof raw; i++)  // 00 00 03 stands for 00 00
        if (!(i >= 2 && nal[i] == 3 && !nal[i - 1] && !nal[i - 2])) raw[n++] = nal[i];
    bits b = {raw, n, hevc ? 16 : 8, false};
    if (hevc) {
        if (n < 2 || (raw[0] & 1) || raw[1] >> 3) return false;  // only the base layer
        take(&b, 4);
        uint32_t sub = take(&b, 3), has[8] = {0};
        b.at += 1 + 96;
        if (sub > 6) return false;
        if (sub) for (int i = 0; i < 8; i++) has[i] = take(&b, 2);
        for (uint32_t i = 0; i < sub; i++) b.at += (has[i] & 2 ? 88 : 0) + (has[i] & 1 ? 8 : 0);
        take_ue(&b);
        if (take_ue(&b) == 3) take(&b, 1);
        *w = take_ue(&b);
        *h = take_ue(&b);
        return !b.bad && *w && *h;
    }
    uint32_t profile = take(&b, 8);
    b.at += 16;
    take_ue(&b);
    static const uint8_t high[] = {100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135};
    if (memchr(high, (int)profile, sizeof high)) {
        uint32_t chroma = take_ue(&b);
        if (chroma == 3) take(&b, 1);
        take_ue(&b), take_ue(&b), take(&b, 1);
        if (take(&b, 1)) for (int i = 0; i < (chroma == 3 ? 12 : 8); i++) {
            if (!take(&b, 1)) continue;
            uint32_t last = 8, next = 8;
            for (int j = 0; j < (i < 6 ? 16 : 64) && next; j++) {
                uint32_t k = take_ue(&b);
                next = (last + (k & 1 ? k / 2 + 1 : -(k / 2))) & 255;
                if (next) last = next;
            }
        }
    }
    take_ue(&b);
    uint32_t order = take_ue(&b);
    if (order == 0) take_ue(&b);
    else if (order == 1) {
        take(&b, 1), take_ue(&b), take_ue(&b);
        uint32_t c = take_ue(&b);
        if (c > 255) return false;
        while (c--) take_ue(&b);
    }
    take_ue(&b), take(&b, 1);
    *w = (take_ue(&b) + 1ull) * 16;
    *h = (take_ue(&b) + 1ull) * 16;
    if (!take(&b, 1)) *h *= 2;
    return !b.bad;
}

// Encoders pad a picture to whole blocks of at most 64 pixels, and nothing more.
static bool fits(uint64_t real, uint32_t said) { return real >= said && real <= (((uint64_t)said + 63) & ~63ull); }

// One picture on its way through Apple's decoder. It outlives a decoder that never answers.
@interface BVShot : NSObject { @public CVPixelBufferRef got; OSStatus status; } @end
@implementation BVShot
- (void)dealloc { if (got) CVPixelBufferRelease(got); }
@end

// Damaged video can make Apple's software decoder wait for itself forever. Nothing can stop it then, so it is left
// behind. Each one costs a thread, so after a few the viewer takes no more video.
static const int64_t kStuckAfter = 3 * (int64_t)NSEC_PER_SEC;
static const int kMostStuck = 3;
static _Atomic int g_stuck;

@implementation BVDecoder {
    VTDecompressionSessionRef _s;
    CMVideoFormatDescriptionRef _fd;
    NSData *_sets[3];
    uint32_t _codec;
    uint64_t _codedW, _codedH;
    bv_av1 _av1;
    uint64_t _seen[64];  // ids decoded recently, so a missing reference is noticed at once
}

static void decoded(void *ctx, void *ref, OSStatus st, VTDecodeInfoFlags fl, CVImageBufferRef img, CMTime pts, CMTime dur) {
    BVShot *s = (__bridge BVShot *)ref;
    s->status = st ? st : (img ? noErr : kVTVideoDecoderMalfunctionErr);
    if (!st && img && !s->got) s->got = CVPixelBufferRetain(img);
}

// Nothing of a refused stream may be left for the next picture to use.
- (void)forget {
    _sets[0] = _sets[1] = _sets[2] = nil;
    memset(_seen, 0, sizeof _seen);
    memset(&_av1, 0, sizeof _av1);
    [self closeSession];
}

- (BOOL)size:(uint64_t)w by:(uint64_t)h fits:(const bv_frame *)info {
    if (fits(w, info->width) && fits(h, info->height) && w <= 65536 && h <= 65536 && w * h <= 7680 * 4352) return YES;
    [self forget];
    bvm_fail(BV_E_INVALID, @"the video is %llux%llu, but %ux%u was announced", w, h, info->width, info->height);
    return NO;
}

- (BOOL)configure:(uint32_t)codec {
    const uint8_t *p[3];
    size_t n[3], c = 0;
    for (int i = 0; i < 3; i++) if (_sets[i]) p[c] = _sets[i].bytes, n[c++] = _sets[i].length;
    CMVideoFormatDescriptionRef fd = NULL;
    OSStatus e;
    if (codec == BV_CODEC_AV1) {  // CoreMedia has no helper for this one: the "av1C" box, then the sequence header
        uint8_t head[4] = {0x81, _av1.level, (uint8_t)(_av1.tier << 7 | 0x0C | _av1.siting), 0};
        NSMutableData *box = [NSMutableData dataWithBytes:head length:4];
        [box appendData:_sets[0]];
        NSDictionary *ext = @{(id)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms: @{@"av1C": box}};
        e = CMVideoFormatDescriptionCreate(NULL, kCMVideoCodecType_AV1, (int32_t)_codedW, (int32_t)_codedH, (__bridge CFDictionaryRef)ext, &fd);
    } else e = codec == BV_CODEC_HEVC ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, c, p, n, 4, NULL, &fd)
                                        : CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, c, p, n, 4, &fd);
    if (e) { bvm_fail(BV_E_FAIL, @"bad video header (%d)", (int)e); return NO; }
    if (_fd) CFRelease(_fd);
    _fd = fd;
    if (_s && VTDecompressionSessionCanAcceptFormatDescription(_s, _fd)) return YES;
    [self closeSession];
    NSDictionary *spec = @{(id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @YES};
    NSDictionary *attrs = @{(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
                            (id)kCVPixelBufferMetalCompatibilityKey: @YES, (id)kCVPixelBufferIOSurfacePropertiesKey: @{}};
    VTDecompressionOutputCallbackRecord cb = {decoded, NULL};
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
    BOOL av1 = info->codec == BV_CODEC_AV1;
    if (info->codec != BV_CODEC_HEVC && info->codec != BV_CODEC_H264 && !av1) {
        *status = bvm_fail(BV_E_UNSUPPORTED, @"codec %u isn't supported here", info->codec);
        return NULL;
    }
    if (g_stuck >= kMostStuck) {
        *status = bvm_fail(BV_E_FAIL, @"the video decoder stopped answering; restart BloodVNC");
        return NULL;
    }
    if (changed) { _sets[0] = _sets[1] = _sets[2] = nil; _codec = info->codec; memset(&_av1, 0, sizeof _av1); }
    if (!key && info->ref_id_lo) {
        uint64_t s = _seen[info->ref_id_lo % 64];
        if ((uint32_t)s != info->ref_id_lo) { *status = bvm_fail(BV_E_AGAIN, @"missing an earlier frame"); return NULL; }
    }
    size_t count = 0, body = 0;
    if (av1) {
        int ok = bv_av1_check(&_av1, data, len, info->width, info->height);
        if (ok == BV_AV1_BAD) {
            [self forget];
            *status = bvm_fail(BV_E_INVALID, @"the video isn't the %ux%u that was announced", info->width, info->height);
            return NULL;
        }
        if (ok == BV_AV1_NEED_KEY) { *status = bvm_fail(BV_E_AGAIN, @"waiting for a key frame"); return NULL; }
        _codedW = _av1.w, _codedH = _av1.h;
        for (size_t at = 0; at < len;) {
            const uint8_t *q, *from = data + at;
            size_t n;
            int type = bv_av1_unit(data, len, &at, &q, &n);
            size_t whole = (size_t)(data + at - from);
            if (type == 1) {
                NSData *d = [NSData dataWithBytes:from length:whole];
                if (![d isEqualToData:_sets[0]]) { _sets[0] = d; changed = YES; }
            }
            if (type == 2 || type == 15) continue;  // delimiters and padding don't belong in a sample
            if (count == 512) { [self forget]; *status = bvm_fail(BV_E_INVALID, @"too many parts in one picture"); return NULL; }
            nals[count++] = (nal){from, whole};
            body += whole;
        }
    } else count = split(data, len, nals, 512);
    for (size_t i = 0; !av1 && i < count; i++) {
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
        BOOL ready = _sets[0] && (av1 || (_sets[1] && (!hevc || _sets[2])));
        if (!ready) { *status = bvm_fail(BV_E_AGAIN, @"waiting for a key frame"); return NULL; }
        if (!av1 && !coded_size(_sets[hevc].bytes, _sets[hevc].length, hevc, &_codedW, &_codedH)) {
            [self forget];
            *status = bvm_fail(BV_E_INVALID, @"bad video header");
            return NULL;
        }
        if (![self size:_codedW by:_codedH fits:info]) { *status = BV_E_INVALID; return NULL; }
        if (![self configure:info->codec]) { [self forget]; *status = BV_E_FAIL; return NULL; }
    } else if (![self size:_codedW by:_codedH fits:info]) { *status = BV_E_INVALID; return NULL; }
    if (!body) { *status = bvm_fail(BV_E_INVALID, @"empty frame"); return NULL; }

    CMBlockBufferRef bb = NULL;
    CMSampleBufferRef sb = NULL;
    OSStatus e = CMBlockBufferCreateWithMemoryBlock(NULL, NULL, body, NULL, NULL, 0, body, kCMBlockBufferAssureMemoryNowFlag, &bb);
    char *w = NULL;
    if (!e) e = CMBlockBufferGetDataPointer(bb, 0, NULL, NULL, &w);
    for (size_t i = 0; !e && i < count; i++) {
        if (!nals[i].n) continue;
        uint32_t be = CFSwapInt32HostToBig((uint32_t)nals[i].n);
        if (!av1) memcpy(w, &be, 4), w += 4;
        memcpy(w, nals[i].p, nals[i].n);
        w += nals[i].n;
    }
    if (!e) e = CMSampleBufferCreateReady(NULL, bb, _fd, 1, 0, NULL, 1, &body, &sb);
    BVShot *shot = [BVShot new];
    if (!e) {
        VTDecompressionSessionRef s = (VTDecompressionSessionRef)CFRetain(_s);
        CFRetain(sb);
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
            // No asynchronous flag: the callback has run by the time this returns.
            OSStatus r = VTDecompressionSessionDecodeFrame(s, sb, 0, (__bridge void *)shot, NULL);
            if (r) shot->status = r;
            CFRelease(sb);
            CFRelease(s);
            dispatch_semaphore_signal(done);
        });
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, kStuckAfter))) {
            g_stuck++;
            CFRelease(_s);  // not invalidated: that would wait for it too
            _s = NULL;
            CFRelease(sb);
            CFRelease(bb);
            [self forget];
            *status = bvm_fail(BV_E_AGAIN, @"the video decoder stopped answering");
            return NULL;
        }
        e = shot->status;
    }
    if (sb) CFRelease(sb);
    if (bb) CFRelease(bb);
    if (e || !shot->got) {
        memset(_seen, 0, sizeof _seen);
        [self closeSession];
        *status = bvm_fail(BV_E_AGAIN, @"decoder error %d", (int)e);
        return NULL;
    }
    CVPixelBufferRef r = shot->got;
    shot->got = NULL;
    if (![self size:CVPixelBufferGetWidth(r) by:CVPixelBufferGetHeight(r) fits:info]) {
        CVPixelBufferRelease(r);
        *status = BV_E_INVALID;
        return NULL;
    }
    _seen[info->id % 64] = info->id;
    *status = 0;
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

// AV1 is offered only where the hardware decoded a test picture, and no longer once it keeps failing on real ones.
static _Atomic int g_av1 = -1, g_av1_allowed;
void bv_view_allow_av1(int32_t on) { g_av1_allowed = on == 1; }
void bvm_av1_failed(void) { g_av1 = 0; }

static BOOL av1_works(void) {
    if (!VTIsHardwareDecodeSupported(kCMVideoCodecType_AV1)) return NO;
    BVDecoder *d = [BVDecoder new];
    bv_frame f = {.id = 1, .width = BV_AV1_PROBE_W, .height = BV_AV1_PROBE_H, .codec = BV_CODEC_AV1, .flags = BV_FRAME_KEY};
    int32_t st = 0;
    CVPixelBufferRef p = [d decode:bv_av1_probe length:sizeof bv_av1_probe info:&f status:&st];
    BOOL ok = p && d.hardware;
    if (p) CVPixelBufferRelease(p);
    [d invalidate];
    return ok;
}

// The viewer asks on every pass of its loop. Only AV1 may change while it runs.
int32_t bv_view_codecs(void) {
    static _Atomic int others = -1;
    if (others < 0) {
        int found = 0, unknown = -1;
        if (VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC)) found |= BV_CODEC_HEVC;
        if (VTIsHardwareDecodeSupported(kCMVideoCodecType_H264)) found |= BV_CODEC_H264;
        atomic_compare_exchange_strong(&others, &unknown, found ? found : BV_CODEC_H264);
    }
    int32_t m = others;
    if (!g_av1_allowed) return m;
    if (g_av1 < 0) { int ok = av1_works(), unknown = -1; atomic_compare_exchange_strong(&g_av1, &unknown, ok); }
    if (g_av1 > 0) m |= BV_CODEC_AV1;
    return m;
}
