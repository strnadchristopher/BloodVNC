// What this Mac can show, and streams of it: ScreenCaptureKit in, encoded frames out.
#import "bv_mac.h"
#include <stdatomic.h>
#import <AppKit/AppKit.h>
#import <IOKit/hidsystem/IOHIDLib.h>
#import <IOKit/hidsystem/IOHIDParameter.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#import <Metal/Metal.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <pthread.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"  // CGCursorIsVisible has no replacement

static uint64_t mach_to_ns(uint64_t t) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return t * tb.numer / tb.denom;
}

// ---- Session list ----

static NSString *session_state(void) {
    NSDictionary *s = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    NSString *user = s[(id)kCGSessionUserNameKey];
    if (!s || !user.length || [user isEqualToString:@"loginwindow"] || ![s[(id)kCGSessionLoginDoneKey] boolValue]) return @"login";
    if ([s[@"CGSSessionScreenIsLocked"] boolValue]) return @"locked";
    return CGDisplayIsAsleep(CGMainDisplayID()) ? @"asleep" : @"ready";
}

static double display_scale(CGDirectDisplayID d) {
    CGDisplayModeRef m = CGDisplayCopyDisplayMode(d);
    double s = m && CGDisplayModeGetWidth(m) ? (double)CGDisplayModeGetPixelWidth(m) / CGDisplayModeGetWidth(m) : 1;
    if (m) CGDisplayModeRelease(m);
    return s;
}

static double display_hz(CGDirectDisplayID d) {
    CGDisplayModeRef m = CGDisplayCopyDisplayMode(d);
    double hz = m ? CGDisplayModeGetRefreshRate(m) : 0;
    if (m) CGDisplayModeRelease(m);
    return hz > 1 ? hz : 60;
}

static NSString *sessions_json(void) {
    CGDirectDisplayID ids[32];
    uint32_t n = 0;
    CGGetActiveDisplayList(32, ids, &n);
    NSMutableDictionary *names = [NSMutableDictionary new];
    for (NSScreen *s in NSScreen.screens) names[s.deviceDescription[@"NSScreenNumber"]] = s.localizedName;
    NSMutableArray *mons = [NSMutableArray new];
    for (uint32_t i = 0; i < n; i++) {
        if (CGDisplayMirrorsDisplay(ids[i]) != kCGNullDirectDisplay) continue;
        CGRect b = CGDisplayBounds(ids[i]);  // points, already rotated
        double s = display_scale(ids[i]);
        [mons addObject:@{@"id": @(ids[i]), @"name": names[@(ids[i])] ?: [NSString stringWithFormat:@"Display %u", i + 1],
                          @"x": @((int)b.origin.x), @"y": @((int)b.origin.y),
                          @"width": @((int)lround(b.size.width * s)), @"height": @((int)lround(b.size.height * s)), @"scale": @(s),
                          @"transform": @(((int)CGDisplayRotation(ids[i]) / 90) & 3), @"refresh": @((int)lround(display_hz(ids[i]))),
                          @"primary": @((BOOL)CGDisplayIsMain(ids[i]))}];
    }
    // macOS has no public way to list or show another Space, so workspaces stays empty.
    NSDictionary *root = @{@"backend": @"macos", @"state": session_state(), @"monitors": mons, @"workspaces": @[]};
    NSData *d = [NSJSONSerialization dataWithJSONObject:root options:NSJSONWritingSortedKeys error:nil];
    return [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding];
}

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static BOOL g_open, g_nudge;
static NSString *g_seen;

static void wait_ms(pthread_cond_t *c, pthread_mutex_t *m, uint64_t ms) {
    struct timespec t = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000};
    pthread_cond_timedwait_relative_np(c, m, &t);
}

static void display_changed(CGDirectDisplayID d, CGDisplayChangeSummaryFlags f, void *ctx) {
    pthread_mutex_lock(&g_mu);
    g_nudge = YES;
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_mu);
}

int32_t bv_host_open(void) {
    @autoreleasepool {
        CGMainDisplayID();  // connects this process to the window server
        CGDirectDisplayID d;
        uint32_t n = 0;
        if (CGGetActiveDisplayList(1, &d, &n) || !n) return bvm_fail(BV_E_UNSUPPORTED, @"no display, or this process has no desktop session");
        if (!g_open) CGDisplayRegisterReconfigurationCallback(display_changed, NULL);
        g_open = YES;
        return 0;
    }
}
void bv_host_close(void) {
    if (g_open) CGDisplayRemoveReconfigurationCallback(display_changed, NULL);
    g_open = NO;
}

int32_t bv_host_sessions(uint8_t *buf, size_t cap) {
    @autoreleasepool { return bvm_put(sessions_json(), buf, cap); }
}

int32_t bv_host_sessions_wait(uint32_t timeout_ms) {
    // Display changes arrive as callbacks. Lock and login state have none that reach every
    // process, so look at them every two seconds while someone waits.
    uint64_t end = bvm_now_ns() + (uint64_t)timeout_ms * 1000000;
    for (;;) {
        @autoreleasepool {
            NSString *now = sessions_json();
            pthread_mutex_lock(&g_mu);
            BOOL changed = g_seen && ![g_seen isEqualToString:now];
            g_seen = now;
            g_nudge = NO;
            uint64_t t = bvm_now_ns();
            if (!changed && t < end) {
                uint64_t left = (end - t) / 1000000 + 1;
                if (!g_nudge) wait_ms(&g_cond, &g_mu, MIN(left, 2000));
            }
            pthread_mutex_unlock(&g_mu);
            if (changed) return 1;
            if (t >= end) return 0;
        }
    }
}

// ---- Streams ----

// One display's capture. Keeps only the newest complete frame.
@interface BVSource : NSObject <SCStreamOutput, SCStreamDelegate>
@end
@implementation BVSource {
@public
    CGDirectDisplayID display;
    CGRect bounds;  // points
    CGPoint origin; // in the output picture, pixels
    SCStream *stream;
    SCStreamConfiguration *config;
    CVPixelBufferRef newest;
    uint64_t at;
    BOOL fresh, stopped;
    pthread_mutex_t *mu;
    pthread_cond_t *cond;
}
- (void)stream:(SCStream *)s didOutputSampleBuffer:(CMSampleBufferRef)sb ofType:(SCStreamOutputType)type {
    if (type != SCStreamOutputTypeScreen) return;
    CFArrayRef arr = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    NSDictionary *a = arr && CFArrayGetCount(arr) ? (__bridge NSDictionary *)CFArrayGetValueAtIndex(arr, 0) : nil;
    if ([a[SCStreamFrameInfoStatus] integerValue] != SCFrameStatusComplete) return;  // idle: nothing changed
    CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sb);
    if (!pb) return;
    uint64_t t = [a[SCStreamFrameInfoDisplayTime] unsignedLongLongValue];
    pthread_mutex_lock(mu);
    if (newest) CVPixelBufferRelease(newest);
    newest = CVPixelBufferRetain(pb);
    at = t ? mach_to_ns(t) : bvm_now_ns();
    fresh = YES;
    pthread_cond_broadcast(cond);
    pthread_mutex_unlock(mu);
}
- (void)stream:(SCStream *)s didStopWithError:(NSError *)e {
    pthread_mutex_lock(mu);
    stopped = YES;
    pthread_cond_broadcast(cond);
    pthread_mutex_unlock(mu);
}
- (void)dealloc { if (newest) CVPixelBufferRelease(newest); }
@end

@interface BVStream : NSObject
@end
@implementation BVStream {
@public
    bv_stream_config _cfg;
    pthread_mutex_t _mu;
    pthread_cond_t _cond;
    NSArray<BVSource *> *_sources;
    CGRect _region;       // the target in points
    uint32_t _w, _h;
    BVEncoder *_enc;
    NSData *_pending;     // encoded but the caller's buffer was too small
    bv_frame _pendingInfo;
    BOOL _force, _closed, _resized;
    uint64_t _retryAt;
    IOPMAssertionID _awake, _active;
    // Desktop spanning several displays: copied into one picture on the GPU.
    id<MTLCommandQueue> _gpu;
    CVMetalTextureCacheRef _cache;
    CVPixelBufferPoolRef _pool;
    dispatch_queue_t _q;

    // Input state. bv_host_input is called from one thread at a time.
    pthread_mutex_t _inMu;
    CGEventSourceRef _src;
    CGPoint _pos;
    CGEventFlags _mods;
    uint32_t _buttons;
    int64_t _clicks;
    uint64_t _clickAt;
    CGPoint _clickPos;
    uint32_t _clickButton;
    double _sx, _sy, _rx, _ry;  // scroll and movement smaller than one step, kept for the next
    NSMutableIndexSet *_keys;
    BOOL _capsSeen, _capsBase;  // Caps Lock as it was before the viewer's first change, put back when it leaves

    // Pointer state, for bv_host_cursor.
    CGPoint _curPos;
    uint64_t _curSerial, _curMovedAt;
    int _curSeed;
    BOOL _curKnown;
    NSData *_curImage;
    bv_cursor _cur;
}

- (instancetype)initWithConfig:(const bv_stream_config *)c {
    if (!(self = [super init])) return nil;
    _cfg = *c;
    pthread_mutex_init(&_mu, NULL);
    pthread_cond_init(&_cond, NULL);
    pthread_mutex_init(&_inMu, NULL);
    _keys = [NSMutableIndexSet new];
    _q = dispatch_queue_create("bloodvnc.capture", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
    _src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    if (_src) CGEventSourceSetLocalEventsSuppressionInterval(_src, 0);
    return self;
}

- (int32_t)start {
    __block SCShareableContent *content = nil;
    __block NSError *err = nil;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    [SCShareableContent getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:YES
                                                 completionHandler:^(SCShareableContent *c, NSError *e) {
        content = c, err = e;
        dispatch_semaphore_signal(sem);
    }];
    if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) return bvm_fail(BV_E_AGAIN, @"screen capture didn't answer");
    if (!content) return bvm_fail(err.code == SCStreamErrorUserDeclined ? BV_E_PERMISSION : BV_E_AGAIN, @"screen capture: %@", err.localizedDescription);

    NSMutableArray<SCDisplay *> *want = [NSMutableArray new];
    for (SCDisplay *d in content.displays)
        if (_cfg.target_kind != BV_TARGET_MONITOR || d.displayID == (CGDirectDisplayID)_cfg.target_id) [want addObject:d];
    if (!want.count) return bvm_fail(_cfg.target_kind == BV_TARGET_MONITOR ? BV_E_GONE : BV_E_AGAIN, @"that display isn't available");

    CGRect region = CGRectNull;
    double scale = 0, hz = 0;
    for (SCDisplay *d in want) {
        region = CGRectUnion(region, CGDisplayBounds(d.displayID));
        scale = MAX(scale, display_scale(d.displayID));
        hz = MAX(hz, display_hz(d.displayID));
    }
    // Never larger than the real pixels; the client scales up better than the encoder can.
    double k = scale;
    if (_cfg.width) k = MIN(k, _cfg.width / region.size.width);
    if (_cfg.height) k = MIN(k, _cfg.height / region.size.height);
    uint32_t codec = (_cfg.codecs & BV_CODEC_HEVC) ? BV_CODEC_HEVC : BV_CODEC_H264;
    double most = codec == BV_CODEC_HEVC ? 8192 : 4096;
    k = MIN(k, most / MAX(region.size.width, region.size.height));
    uint32_t w = (uint32_t)lround(region.size.width * k) & ~1u, h = (uint32_t)lround(region.size.height * k) & ~1u;
    uint32_t fps = _cfg.max_fps ? MIN(_cfg.max_fps, (uint32_t)lround(hz)) : (uint32_t)lround(hz);
    if (w < 16 || h < 16) return bvm_fail(BV_E_INVALID, @"the requested size is too small");

    NSMutableArray *sources = [NSMutableArray new];
    for (SCDisplay *d in want) {
        BVSource *s = [BVSource new];
        s->display = d.displayID;
        s->bounds = CGDisplayBounds(d.displayID);
        s->origin = CGPointMake((uint32_t)lround((s->bounds.origin.x - region.origin.x) * k) & ~1u, (uint32_t)lround((s->bounds.origin.y - region.origin.y) * k) & ~1u);
        s->mu = &_mu;
        s->cond = &_cond;
        SCStreamConfiguration *sc = [SCStreamConfiguration new];
        sc.width = MIN((uint32_t)lround(s->bounds.size.width * k) & ~1u, w - (uint32_t)s->origin.x);
        sc.height = MIN((uint32_t)lround(s->bounds.size.height * k) & ~1u, h - (uint32_t)s->origin.y);
        sc.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;  // what the encoder takes without converting
        sc.colorMatrix = kCGDisplayStreamYCbCrMatrix_ITU_R_709_2;
        sc.colorSpaceName = kCGColorSpaceSRGB;
        sc.minimumFrameInterval = CMTimeMake(1, (int32_t)fps);
        sc.queueDepth = 4;
        sc.scalesToFit = YES;
        sc.showsCursor = (_cfg.flags & BV_STREAM_CURSOR_IN_VIDEO) != 0;
        SCContentFilter *f = [[SCContentFilter alloc] initWithDisplay:d excludingWindows:@[]];
        s->stream = [[SCStream alloc] initWithFilter:f configuration:sc delegate:s];
        s->config = sc;
        NSError *e = nil;
        if (![s->stream addStreamOutput:s type:SCStreamOutputTypeScreen sampleHandlerQueue:_q error:&e])
            return bvm_fail(BV_E_FAIL, @"screen capture: %@", e.localizedDescription);
        __block NSError *se = nil;
        dispatch_semaphore_t started = dispatch_semaphore_create(0);
        [s->stream startCaptureWithCompletionHandler:^(NSError *e2) { se = e2; dispatch_semaphore_signal(started); }];
        if (dispatch_semaphore_wait(started, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) || se) {
            for (BVSource *o in sources) [o->stream stopCaptureWithCompletionHandler:nil];
            return bvm_fail(se.code == SCStreamErrorUserDeclined ? BV_E_PERMISSION : BV_E_AGAIN, @"screen capture: %@", se.localizedDescription ?: @"no answer");
        }
        [sources addObject:s];
    }

    if (!_enc || w != _w || h != _h) {
        uint64_t next = _enc ? _enc.nextId : 1;
        BVEncoder *enc = [[BVEncoder alloc] initWithWidth:w height:h codec:codec fps:fps kbps:_cfg.bitrate_kbps];
        if (!enc) {
            for (BVSource *o in sources) [o->stream stopCaptureWithCompletionHandler:nil];
            return BV_E_UNSUPPORTED;
        }
        enc.nextId = next;
        [_enc invalidate];
        _enc = enc;
        _resized = YES;
        if (_pool) CVPixelBufferPoolRelease(_pool);
        _pool = NULL;
    }
    pthread_mutex_lock(&_mu);
    _sources = sources;
    _region = region;
    _w = w, _h = h;
    pthread_mutex_unlock(&_mu);
    return 0;
}

- (void)stopSources {
    pthread_mutex_lock(&_mu);
    NSArray<BVSource *> *old = _sources;
    _sources = nil;
    pthread_mutex_unlock(&_mu);
    for (BVSource *s in old) {
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        [s->stream stopCaptureWithCompletionHandler:^(NSError *e) { dispatch_semaphore_signal(sem); }];
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
    }
    dispatch_sync(_q, ^{});  // no callback is still using our lock
}

// Copies every display's newest picture into one. Returns a retained buffer.
- (CVPixelBufferRef)compose:(NSArray *)parts CF_RETURNS_RETAINED {
    if (!_gpu) {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        _gpu = [dev newCommandQueue];
        CVMetalTextureCacheCreate(NULL, NULL, dev, NULL, &_cache);
    }
    if (!_pool) {
        NSDictionary *a = @{(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange), (id)kCVPixelBufferWidthKey: @(_w),
                            (id)kCVPixelBufferHeightKey: @(_h), (id)kCVPixelBufferMetalCompatibilityKey: @YES, (id)kCVPixelBufferIOSurfacePropertiesKey: @{}};
        CVPixelBufferPoolCreate(NULL, NULL, (__bridge CFDictionaryRef)a, &_pool);
    }
    CVPixelBufferRef out = NULL;
    if (!_pool || CVPixelBufferPoolCreatePixelBuffer(NULL, _pool, &out)) return NULL;
    // Gaps between displays must be black, and pool buffers keep old contents.
    CVPixelBufferLockBaseAddress(out, 0);
    memset(CVPixelBufferGetBaseAddressOfPlane(out, 0), 16, CVPixelBufferGetBytesPerRowOfPlane(out, 0) * CVPixelBufferGetHeightOfPlane(out, 0));
    memset(CVPixelBufferGetBaseAddressOfPlane(out, 1), 128, CVPixelBufferGetBytesPerRowOfPlane(out, 1) * CVPixelBufferGetHeightOfPlane(out, 1));
    CVPixelBufferUnlockBaseAddress(out, 0);
    NSMutableArray *keep = [NSMutableArray new];
    id<MTLTexture> (^tex)(CVPixelBufferRef, size_t) = ^id<MTLTexture>(CVPixelBufferRef pb, size_t plane) {
        CVMetalTextureRef t = NULL;
        CVMetalTextureCacheCreateTextureFromImage(NULL, self->_cache, pb, NULL, plane ? MTLPixelFormatRG8Unorm : MTLPixelFormatR8Unorm,
                                                  CVPixelBufferGetWidthOfPlane(pb, plane), CVPixelBufferGetHeightOfPlane(pb, plane), plane, &t);
        if (!t) return nil;
        [keep addObject:(__bridge_transfer id)t];
        return CVMetalTextureGetTexture(t);
    };
    id<MTLCommandBuffer> cb = [_gpu commandBuffer];
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    for (NSArray *p in parts) {
        CVPixelBufferRef pb = (__bridge CVPixelBufferRef)p[0];
        CGPoint o = [p[1] pointValue];
        for (size_t plane = 0; plane < 2; plane++) {
            id<MTLTexture> from = tex(pb, plane), to = tex(out, plane);
            NSUInteger x = (NSUInteger)o.x >> plane, y = (NSUInteger)o.y >> plane;
            if (!from || !to || x >= to.width || y >= to.height) continue;
            [b copyFromTexture:from sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                    sourceSize:MTLSizeMake(MIN(from.width, to.width - x), MIN(from.height, to.height - y), 1)
                     toTexture:to destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(x, y, 0)];
        }
    }
    [b endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    return out;
}

- (int32_t)deliver:(bv_frame *)info to:(uint8_t *)buf cap:(size_t)cap {
    if (_pending.length > cap) return bvm_fail(BV_E_SPACE, @"frame needs %zu bytes", (size_t)_pending.length);
    memcpy(buf, _pending.bytes, _pending.length);
    *info = _pendingInfo;
    int32_t n = (int32_t)_pending.length;
    _pending = nil;
    return n;
}

- (int32_t)next:(uint32_t)timeout info:(bv_frame *)info buf:(uint8_t *)buf cap:(size_t)cap {
    if (_pending) return [self deliver:info to:buf cap:cap];
    uint64_t end = bvm_now_ns() + (uint64_t)timeout * 1000000;
    NSMutableArray *parts = [NSMutableArray new];
    uint64_t at = 0;
    for (;;) {
        pthread_mutex_lock(&_mu);
        BOOL fresh = NO, all = _sources.count > 0, bad = !_sources.count, moved = NO;
        for (BVSource *s in _sources) {
            fresh |= s->fresh, all &= s->newest != NULL, bad |= s->stopped;
            moved |= !CGRectEqualToRect(s->bounds, CGDisplayBounds(s->display));
        }
        if (_closed) { pthread_mutex_unlock(&_mu); return bvm_fail(BV_E_GONE, @"the stream has stopped"); }
        if (!bad && !moved && all && (fresh || _force)) {
            for (BVSource *s in _sources) {
                [parts addObject:@[(__bridge id)s->newest, [NSValue valueWithPoint:s->origin]]];
                if (s->fresh) at = MAX(at, s->at);
                s->fresh = NO;
            }
            if (!at) at = bvm_now_ns();
            _force = NO;
            pthread_mutex_unlock(&_mu);
            break;
        }
        uint64_t now = bvm_now_ns();
        if (now >= end) { pthread_mutex_unlock(&_mu); return 0; }
        if (!bad && !moved) {
            wait_ms(&_cond, &_mu, MIN((end - now) / 1000000 + 1, 1000));
            pthread_mutex_unlock(&_mu);
            continue;
        }
        pthread_mutex_unlock(&_mu);
        // A display slept, woke, moved or changed size: start again, at most twice a second.
        if (now < _retryAt) {
            [NSThread sleepForTimeInterval:MIN(_retryAt, end) > now ? (MIN(_retryAt, end) - now) / 1e9 : 0];
            continue;
        }
        _retryAt = now + 500000000;
        [self stopSources];
        int32_t r = [self start];
        if (r == BV_E_GONE || r == BV_E_PERMISSION) return r;
        if (r < 0 && bvm_now_ns() >= end) return BV_E_AGAIN;
    }

    uint64_t t0 = bvm_now_ns();
    CVPixelBufferRef pb = parts.count == 1 ? CVPixelBufferRetain((__bridge CVPixelBufferRef)parts[0][0]) : [self compose:parts];
    if (!pb) return bvm_fail(BV_E_FAIL, @"couldn't combine the displays");
    bv_frame f = {0};
    NSData *d = [_enc encode:pb info:&f];
    CVPixelBufferRelease(pb);
    if (!d) { [self nudge]; return BV_E_AGAIN; }
    f.capture_ns = at;
    f.encode_ns = bvm_now_ns() - t0;
    if (_resized) f.flags |= BV_FRAME_RESIZED, _resized = NO;
    _pending = d;
    _pendingInfo = f;
    return [self deliver:info to:buf cap:cap];
}

- (void)nudge {
    pthread_mutex_lock(&_mu);
    _force = YES;
    pthread_cond_broadcast(&_cond);
    pthread_mutex_unlock(&_mu);
}

// ---- Input ----

- (CGPoint)pointX:(int32_t)x y:(int32_t)y {
    pthread_mutex_lock(&_mu);
    CGRect r = _region;
    pthread_mutex_unlock(&_mu);
    double fx = MIN(65535, MAX(0, x)) / 65535.0, fy = MIN(65535, MAX(0, y)) / 65535.0;
    return CGPointMake(r.origin.x + fx * (r.size.width - 1), r.origin.y + fy * (r.size.height - 1));
}

- (void)post:(CGEventRef)e {
    if (!e) return;
    CGEventPost(kCGHIDEventTap, e);
    CFRelease(e);
}

static CGEventFlags modifier_bit(uint32_t usage) {
    switch (usage) {
    case 224: return kCGEventFlagMaskControl | NX_DEVICELCTLKEYMASK;
    case 225: return kCGEventFlagMaskShift | NX_DEVICELSHIFTKEYMASK;
    case 226: return kCGEventFlagMaskAlternate | NX_DEVICELALTKEYMASK;
    case 227: return kCGEventFlagMaskCommand | NX_DEVICELCMDKEYMASK;
    case 228: return kCGEventFlagMaskControl | NX_DEVICERCTLKEYMASK;
    case 229: return kCGEventFlagMaskShift | NX_DEVICERSHIFTKEYMASK;
    case 230: return kCGEventFlagMaskAlternate | NX_DEVICERALTKEYMASK;
    case 231: return kCGEventFlagMaskCommand | NX_DEVICERCMDKEYMASK;
    default: return 0;
    }
}

- (void)rebuildMods {
    __block CGEventFlags f = 0;
    [_keys enumerateIndexesInRange:NSMakeRange(224, 8) options:0 usingBlock:^(NSUInteger u, BOOL *stop) { f |= modifier_bit((uint32_t)u); }];
    _mods = f;
}

// on: 1, 0, or -1 for the other way round.
- (void)caps:(int)on {
    io_connect_t c = IO_OBJECT_NULL;
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(kIOHIDSystemClass));
    if (s && !IOServiceOpen(s, mach_task_self(), kIOHIDParamConnectType, &c)) {
        bool was = false;
        if (!IOHIDGetModifierLockState(c, kIOHIDCapsLockState, &was)) {
            if (!_capsSeen) _capsSeen = YES, _capsBase = was;
            if (on != was) IOHIDSetModifierLockState(c, kIOHIDCapsLockState, !was);
        }
        IOServiceClose(c);
    }
    if (s) IOObjectRelease(s);
}

- (void)key:(uint32_t)usage value:(int32_t)v {
    if (usage == 57) {  // caps lock is a state, not a key, for synthetic events
        if (v == 1) [self caps:-1];
        return;
    }
    uint16_t k = bvm_hid_to_mac(usage);
    if (k == 0xFFFF) return;
    if (v) [_keys addIndex:usage];
    else [_keys removeIndex:usage];
    if (modifier_bit(usage)) [self rebuildMods];
    CGEventRef e = CGEventCreateKeyboardEvent(_src, k, v != 0);
    if (!e) return;
    CGEventFlags keep = CGEventGetFlags(e) & (kCGEventFlagMaskNumericPad | kCGEventFlagMaskSecondaryFn | kCGEventFlagMaskAlphaShift);
    CGEventSetFlags(e, keep | _mods);
    if (v == 2) CGEventSetIntegerValueField(e, kCGKeyboardEventAutorepeat, 1);
    [self post:e];
}

- (void)moveTo:(CGPoint)p dx:(double)dx dy:(double)dy {
    _pos = p;
    // Apps read whole steps, so carry the rest over.
    _rx += dx, _ry += dy;
    dx = trunc(_rx), dy = trunc(_ry);
    _rx -= dx, _ry -= dy;
    CGEventType t = _buttons & 2 ? kCGEventLeftMouseDragged : _buttons & 8 ? kCGEventRightMouseDragged : _buttons ? kCGEventOtherMouseDragged : kCGEventMouseMoved;
    CGMouseButton b = _buttons & 2 ? kCGMouseButtonLeft : _buttons & 8 ? kCGMouseButtonRight : _buttons & 16 ? 3 : _buttons & 32 ? 4 : kCGMouseButtonCenter;
    CGEventRef e = CGEventCreateMouseEvent(_src, t, p, b);
    if (!e) return;
    CGEventSetFlags(e, _mods);
    CGEventSetIntegerValueField(e, kCGMouseEventDeltaX, (int64_t)lround(dx));
    CGEventSetIntegerValueField(e, kCGMouseEventDeltaY, (int64_t)lround(dy));
    CGEventSetDoubleValueField(e, kCGEventUnacceleratedPointerMovementX, dx);
    CGEventSetDoubleValueField(e, kCGEventUnacceleratedPointerMovementY, dy);
    [self post:e];
}

- (void)button:(uint32_t)code down:(BOOL)down {
    static const CGMouseButton btn[6] = {0, kCGMouseButtonLeft, kCGMouseButtonCenter, kCGMouseButtonRight, 3, 4};
    if (code < 1 || code > 5) return;
    if (down) {
        uint64_t now = bvm_now_ns();
        BOOL again = code == _clickButton && now - _clickAt < (uint64_t)(NSEvent.doubleClickInterval * 1e9) && hypot(_pos.x - _clickPos.x, _pos.y - _clickPos.y) < 5;
        _clicks = again ? _clicks + 1 : 1;
        _clickAt = now, _clickPos = _pos, _clickButton = code;
        _buttons |= 1u << code;
    } else {
        if (!(_buttons & 1u << code)) return;
        _buttons &= ~(1u << code);
    }
    CGEventType t = code == 1 ? (down ? kCGEventLeftMouseDown : kCGEventLeftMouseUp)
                  : code == 3 ? (down ? kCGEventRightMouseDown : kCGEventRightMouseUp)
                              : (down ? kCGEventOtherMouseDown : kCGEventOtherMouseUp);
    CGEventRef e = CGEventCreateMouseEvent(_src, t, _pos, btn[code]);
    if (!e) return;
    CGEventSetFlags(e, _mods);
    CGEventSetIntegerValueField(e, kCGMouseEventClickState, _clicks);
    [self post:e];
}

- (void)releaseAll {
    NSIndexSet *held = [_keys copy];
    [held enumerateIndexesUsingBlock:^(NSUInteger u, BOOL *stop) { [self key:(uint32_t)u value:0]; }];
    for (uint32_t b = 1; b <= 5; b++) [self button:b down:NO];
    if (_capsSeen) [self caps:_capsBase];
    _capsSeen = NO;
}

- (int32_t)input:(const bv_input *)ev count:(size_t)n {
    if (!CGPreflightPostEventAccess()) {
        static dispatch_once_t once;
        dispatch_once(&once, ^{ CGRequestPostEventAccess(); });
        return bvm_fail(BV_E_PERMISSION, @"allow BloodVNC in System Settings > Privacy & Security > Accessibility");
    }
    pthread_mutex_lock(&_inMu);
    // Games move the pointer themselves, so a captured mouse starts from where it really is.
    for (size_t i = 0; i < n; i++) {
        if (ev[i].type != BV_IN_REL_MOVE && !(ev[i].type == BV_IN_BUTTON && ev[i].flags & BV_IN_NO_POS)) continue;
        CGEventRef now = CGEventCreate(NULL);
        if (now) _pos = CGEventGetLocation(now), CFRelease(now);
        break;
    }
    for (size_t i = 0; i < n; i++) {
        const bv_input *e = &ev[i];
        switch (e->type) {
        case BV_IN_MOVE: {
            CGPoint p = [self pointX:e->x y:e->y];
            [self moveTo:p dx:p.x - _pos.x dy:p.y - _pos.y];
            break;
        }
        case BV_IN_REL_MOVE: {
            double dx = e->x / 65536.0, dy = e->y / 65536.0;
            pthread_mutex_lock(&_mu);
            CGRect r = _region;
            pthread_mutex_unlock(&_mu);
            CGPoint p = {MIN(CGRectGetMaxX(r) - 1, MAX(r.origin.x, _pos.x + dx)), MIN(CGRectGetMaxY(r) - 1, MAX(r.origin.y, _pos.y + dy))};
            [self moveTo:p dx:dx dy:dy];
            break;
        }
        case BV_IN_BUTTON: {
            CGPoint p = e->flags & BV_IN_NO_POS ? _pos : [self pointX:e->x y:e->y];
            if (!CGPointEqualToPoint(p, _pos)) [self moveTo:p dx:p.x - _pos.x dy:p.y - _pos.y];
            [self button:e->code down:e->value != 0];
            break;
        }
        case BV_IN_SCROLL: {
            _sx += e->x / 120.0 * 40, _sy += e->y / 120.0 * 40;  // points
            int32_t ix = (int32_t)_sx, iy = (int32_t)_sy;
            if (!ix && !iy) break;
            _sx -= ix, _sy -= iy;
            CGEventRef c = CGEventCreateScrollWheelEvent(_src, kCGScrollEventUnitPixel, 2, -iy, -ix);
            if (c) CGEventSetFlags(c, _mods);
            [self post:c];
            break;
        }
        case BV_IN_KEY: [self key:e->code value:e->value]; break;
        case BV_IN_TEXT: {
            UniChar u[2];
            UniCharCount len = e->code > 0xFFFF ? 2 : 1;
            if (e->code > 0x10FFFF || (e->code >= 0xD800 && e->code < 0xE000)) break;
            if (len == 2) u[0] = 0xD800 + ((e->code - 0x10000) >> 10), u[1] = 0xDC00 + ((e->code - 0x10000) & 0x3FF);
            else u[0] = (UniChar)e->code;
            for (int down = 1; down >= 0; down--) {
                CGEventRef c = CGEventCreateKeyboardEvent(_src, 0, down);
                if (!c) break;
                CGEventSetFlags(c, 0);
                CGEventKeyboardSetUnicodeString(c, len, u);
                [self post:c];
            }
            break;
        }
        case BV_IN_RELEASE_ALL: [self releaseAll]; break;
        case BV_IN_LOCKS: if (e->value & BV_LOCK_CAPS) [self caps:e->code & BV_LOCK_CAPS ? 1 : 0]; break;
        default: break;
        }
    }
    pthread_mutex_unlock(&_inMu);
    return 0;
}

// ---- Pointer ----

// The pointer as it looks now, whichever app set it.
- (BOOL)readPointer:(double)scale {
    NSCursor *c = NSCursor.currentSystemCursor;
    NSImage *img = c.image;
    if (!img || img.size.width < 1) return NO;
    uint32_t w = (uint32_t)MIN(512, ceil(img.size.width * scale)), h = (uint32_t)MIN(512, ceil(img.size.height * scale));
    NSMutableData *d = [NSMutableData dataWithLength:(size_t)w * h * 4];
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef cg = CGBitmapContextCreate(d.mutableBytes, w, h, 8, w * 4, cs, (CGBitmapInfo)kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    CGColorSpaceRelease(cs);
    if (!cg) return NO;
    CGContextSetInterpolationQuality(cg, kCGInterpolationHigh);
    NSRect r = NSMakeRect(0, 0, w, h);
    CGImageRef ci = [img CGImageForProposedRect:&r context:nil hints:nil];
    if (ci) CGContextDrawImage(cg, CGRectMake(0, 0, w, h), ci);
    CGContextRelease(cg);
    if (!ci) return NO;
    uint32_t hx = (uint32_t)lround(c.hotSpot.x * scale), hy = (uint32_t)lround(c.hotSpot.y * scale);
    if ([d isEqualToData:_curImage] && hx == _cur.hot_x && hy == _cur.hot_y) return NO;
    _curImage = d;
    _cur.width = w, _cur.height = h, _cur.hot_x = hx, _cur.hot_y = hy;
    _curSerial++;
    return YES;
}

- (int32_t)cursor:(uint32_t)timeout known:(uint64_t)known info:(bv_cursor *)info buf:(uint8_t *)buf cap:(size_t)cap {
    static int (*seed)(void);
    static dispatch_once_t once;
    dispatch_once(&once, ^{ seed = (int (*)(void))dlsym(RTLD_DEFAULT, "CGSCurrentCursorSeed"); });
    uint64_t end = bvm_now_ns() + (uint64_t)timeout * 1000000;
    for (;;) {
        pthread_mutex_lock(&_mu);
        CGRect r = _region;
        double k = r.size.width > 0 ? _w / r.size.width : 1;
        BOOL closed = _closed;
        pthread_mutex_unlock(&_mu);
        if (closed) return bvm_fail(BV_E_GONE, @"the stream has stopped");
        int s = seed ? seed() : (int)(bvm_now_ns() / 100000000);  // without the change counter, look ten times a second
        if (!_curKnown || s != _curSeed) {
            _curSeed = s;
            _curKnown = YES;
            [self readPointer:k];
        }
        CGEventRef e = CGEventCreate(NULL);
        CGPoint p = e ? CGEventGetLocation(e) : _curPos;
        if (e) CFRelease(e);
        uint32_t visible = CGRectContainsPoint(r, p) && CGCursorIsVisible();
        BOOL moved = !CGPointEqualToPoint(p, _curPos) || visible != _cur.visible;
        uint64_t now = bvm_now_ns();
        if (moved) _curPos = p, _curMovedAt = now;
        _cur.visible = visible;
        _cur.serial = _curSerial;
        _cur.x = (int32_t)lround(MIN(1, MAX(0, (p.x - r.origin.x) / MAX(1, r.size.width - 1))) * 65535);
        _cur.y = (int32_t)lround(MIN(1, MAX(0, (p.y - r.origin.y) / MAX(1, r.size.height - 1))) * 65535);
        if (_curSerial != known && _curImage) {
            if (_curImage.length > cap) return bvm_fail(BV_E_SPACE, @"pointer image needs %zu bytes", (size_t)_curImage.length);
            *info = _cur;
            memcpy(buf, _curImage.bytes, _curImage.length);
            return (int32_t)_curImage.length;
        }
        if (moved) { *info = _cur; return 1; }
        if (now >= end) return 0;
        // macOS doesn't announce pointer movement without another approval. Follow it closely while
        // it moves and glance at it otherwise.
        double nap = now - _curMovedAt < 500000000 ? 0.008 : 0.05;
        [NSThread sleepForTimeInterval:MIN(nap, (end - now) / 1e9)];
    }
}

- (void)close {
    pthread_mutex_lock(&_mu);
    _closed = YES;
    pthread_cond_broadcast(&_cond);
    pthread_mutex_unlock(&_mu);
    pthread_mutex_lock(&_inMu);
    [self releaseAll];
    pthread_mutex_unlock(&_inMu);
    [self stopSources];
    if (_awake) IOPMAssertionRelease(_awake);
    // macOS only lets go of this one by itself when display sleep is on.
    if (_active) IOPMAssertionRelease(_active);
    _awake = _active = 0;
}
- (void)dealloc {
    [_enc invalidate];
    if (_src) CFRelease(_src);
    if (_cache) CFRelease(_cache);
    if (_pool) CVPixelBufferPoolRelease(_pool);
    pthread_mutex_destroy(&_mu);
    pthread_cond_destroy(&_cond);
    pthread_mutex_destroy(&_inMu);
}
@end

#define STREAM(h)                                              \
    BVStream *s = bvm_handle_get(h, BVStream.class);           \
    if (!s) return bvm_fail(BV_E_GONE, @"the stream has stopped")

int32_t bv_host_stream_start(const bv_stream_config *cfg, uint64_t *stream) {
    @autoreleasepool {
        if (!cfg || !stream) return bvm_fail(BV_E_INVALID, @"missing argument");
        if (cfg->target_kind == BV_TARGET_WORKSPACE) return bvm_fail(BV_E_UNSUPPORTED, @"macOS can't show a Space that isn't on screen");
        if (!(cfg->codecs & (BV_CODEC_HEVC | BV_CODEC_H264))) return bvm_fail(BV_E_UNSUPPORTED, @"no video format in common");
        if (!CGPreflightScreenCaptureAccess()) {
            static dispatch_once_t once;
            dispatch_once(&once, ^{ CGRequestScreenCaptureAccess(); });
            return bvm_fail(BV_E_PERMISSION, @"allow BloodVNC in System Settings > Privacy & Security > Screen & System Audio Recording");
        }
        BVStream *s = [[BVStream alloc] initWithConfig:cfg];
        // Wake the display and keep it on only while someone is watching.
        IOPMAssertionDeclareUserActivity(CFSTR("BloodVNC connection"), kIOPMUserActiveRemote, &s->_active);
        IOPMAssertionCreateWithName(kIOPMAssertPreventUserIdleDisplaySleep, kIOPMAssertionLevelOn, CFSTR("BloodVNC connection"), &s->_awake);
        int32_t r = [s start];
        if (r < 0) { [s close]; return r; }
        *stream = bvm_handle_add(s);
        return 0;
    }
}
int32_t bv_host_stream_next(uint64_t h, uint32_t ms, bv_frame *info, uint8_t *buf, size_t cap) {
    @autoreleasepool { STREAM(h); return [s next:ms info:info buf:buf cap:cap]; }
}
int32_t bv_host_stream_recover(uint64_t h, uint64_t good) {
    @autoreleasepool { STREAM(h); [s->_enc recoverFrom:good]; [s nudge]; return 0; }
}
int32_t bv_host_stream_tune(uint64_t h, uint32_t kbps, uint32_t fps) {
    @autoreleasepool {
        STREAM(h);
        [s->_enc tuneKbps:kbps fps:fps];
        if (fps) {
            pthread_mutex_lock(&s->_mu);
            s->_cfg.max_fps = fps;
            NSArray<BVSource *> *src = s->_sources;
            pthread_mutex_unlock(&s->_mu);
            for (BVSource *o in src) {
                o->config.minimumFrameInterval = CMTimeMake(1, (int32_t)fps);
                [o->stream updateConfiguration:o->config completionHandler:nil];
            }
        }
        return 0;
    }
}
int32_t bv_host_stream_stop(uint64_t h) {
    @autoreleasepool { STREAM(h); [s close]; bvm_handle_drop(h); return 0; }
}
int32_t bv_host_cursor(uint64_t h, uint32_t ms, uint64_t known, bv_cursor *info, uint8_t *buf, size_t cap) {
    @autoreleasepool { STREAM(h); return [s cursor:ms known:known info:info buf:buf cap:cap]; }
}
// Relative movement needs Accessibility approval and an unlocked session. Checked at most once a second.
int32_t bv_host_features(uint64_t h) {
    static _Atomic uint64_t at;
    static _Atomic int32_t mask;
    uint64_t now = bvm_now_ns();
    if (at && now - at < NSEC_PER_SEC) return mask;
    at = now;
    @autoreleasepool {
        NSDictionary *d = CFBridgingRelease(CGSessionCopyCurrentDictionary());
        BOOL ok = d && ![d[@"CGSSessionScreenIsLocked"] boolValue] && [d[(id)kCGSessionLoginDoneKey] boolValue] && CGPreflightPostEventAccess();
        return mask = ok ? BV_FEATURE_RELATIVE : 0;
    }
}
int32_t bv_host_input(uint64_t h, const bv_input *ev, size_t n) {
    @autoreleasepool { STREAM(h); return [s input:ev count:n]; }
}
int32_t bv_host_presence(const uint8_t *who, size_t len) {
    @autoreleasepool {
        NSString *w = [[NSString alloc] initWithBytes:who length:len encoding:NSUTF8StringEncoding];
        if (!w) return bvm_fail(BV_E_INVALID, @"name isn't UTF-8");
        bvm_tray_presence(w);
        return 0;
    }
}
