// The viewer window: decoded 4:2:0 straight into a Metal layer, input out as HID events.
#import "bv_mac.h"
#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <os/lock.h>

static NSString *const kShader = @
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct V { float4 pos [[position]]; float2 uv; };\n"
    "struct U { float4 rect; float2 src; float full; float pad; };\n"
    "vertex V vs(uint i [[vertex_id]], constant U &u [[buffer(0)]]) {\n"
    "  float2 c = float2(i & 1, i >> 1); V o;\n"
    "  o.pos = float4(mix(u.rect.xy, u.rect.zw, c), 0, 1); o.uv = c; return o; }\n"
    // Catmull-Rom on luma keeps text crisp when the picture is scaled; at 1:1 it is an exact copy.
    "static float luma(texture2d<float> t, float2 uv, float2 size) {\n"
    "  constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
    "  float2 p = uv * size, c = floor(p - 0.5) + 0.5, f = p - c;\n"
    "  float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f)), w1 = 1.0 + f * f * (-2.5 + 1.5 * f);\n"
    "  float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f)), w3 = f * f * (-0.5 + 0.5 * f);\n"
    "  float2 w12 = w1 + w2, t0 = (c - 1.0) / size, t3 = (c + 2.0) / size, t12 = (c + w2 / w12) / size;\n"
    "  float r = t.sample(s, float2(t12.x, t0.y)).r * w12.x * w0.y + t.sample(s, float2(t0.x, t12.y)).r * w0.x * w12.y\n"
    "    + t.sample(s, t12).r * w12.x * w12.y + t.sample(s, float2(t3.x, t12.y)).r * w3.x * w12.y\n"
    "    + t.sample(s, float2(t12.x, t3.y)).r * w12.x * w3.y;\n"
    "  float n = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;\n"
    "  return r / n; }\n"
    "fragment float4 video(V in [[stage_in]], constant U &u [[buffer(0)]], texture2d<float> y [[texture(0)]], texture2d<float> c [[texture(1)]]) {\n"
    "  constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
    // H.264 and HEVC default chroma siting is left-aligned, a quarter chroma texel from centre.
    "  float2 uv = c.sample(s, in.uv + float2(0.5 / u.src.x, 0)).rg - 128.0 / 255.0;\n"
    "  float l = luma(y, in.uv, u.src);\n"
    "  if (u.full < 0.5) { l = (l - 16.0 / 255.0) * 255.0 / 219.0; uv *= 255.0 / 224.0; }\n"
    "  return float4(saturate(float3(l + 1.5748 * uv.y, l - 0.187324 * uv.x - 0.468124 * uv.y, l + 1.8556 * uv.x)), 1); }\n"
    "fragment float4 image(V in [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
    "  constexpr sampler s(filter::nearest); return t.sample(s, in.uv); }\n";

typedef struct { float rect[4]; float src[2]; float full, pad; } uniforms;

@interface BVContentView : NSView
@property(nonatomic) NSCursor *remoteCursor;
@end
@implementation BVContentView
- (BOOL)isOpaque { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent *)e { return YES; }
- (BOOL)wantsUpdateLayer { return YES; }
- (void)keyDown:(NSEvent *)e {}  // handled before dispatch; stops the system beep
- (void)resetCursorRects { [self addCursorRect:self.bounds cursor:self.remoteCursor ?: NSCursor.arrowCursor]; }
@end

@interface BVView : NSObject <NSWindowDelegate>
@end

@implementation BVView {
@public
    NSWindow *_window;
    BVContentView *_content;
    CAMetalLayer *_layer;
    id<MTLCommandQueue> _queue;
    id<MTLRenderPipelineState> _video, _image;
    CVMetalTextureCacheRef _cache;
    dispatch_queue_t _present;
    BVDecoder *_decoder;
    uint32_t _flags;
    BOOL _hidden, _grabbing, _overlayHover;
    void *_hotkeyMode;
    NSMutableArray<NSValue *> *_events;  // main thread
    NSMutableIndexSet *_down;            // HID usages held

    os_unfair_lock _mu;  // guards everything below
    CVPixelBufferRef _latest;
    uint64_t _latestId, _submittedAt;
    BOOL _full, _queued;
    id<MTLTexture> _overlay;
    CGRect _overlayRect;  // window pixels
    CGSize _drawable, _source;
    bv_view_stats _stats;
}

- (instancetype)initWithConfig:(const bv_view_config *)c title:(NSString *)title {
    if (!(self = [super init])) return nil;
    _mu = OS_UNFAIR_LOCK_INIT;
    _events = [NSMutableArray new];
    _down = [NSMutableIndexSet new];
    _decoder = [BVDecoder new];
    _hidden = (c->flags & BV_VIEW_HIDDEN) != 0;
    _present = dispatch_queue_create("bloodvnc.present", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));

    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) { bvm_fail(BV_E_UNSUPPORTED, @"no Metal device"); return nil; }
    _queue = [dev newCommandQueue];
    CVMetalTextureCacheCreate(NULL, NULL, dev, NULL, &_cache);
    NSError *e = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kShader options:nil error:&e];
    if (!lib) { bvm_fail(BV_E_FAIL, @"shader: %@", e.localizedDescription); return nil; }
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"vs"];
    pd.fragmentFunction = [lib newFunctionWithName:@"video"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    _video = [dev newRenderPipelineStateWithDescriptor:pd error:&e];
    pd.fragmentFunction = [lib newFunctionWithName:@"image"];
    pd.colorAttachments[0].blendingEnabled = YES;
    pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
    pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
    pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    _image = [dev newRenderPipelineStateWithDescriptor:pd error:&e];
    if (!_video || !_image) { bvm_fail(BV_E_FAIL, @"pipeline: %@", e.localizedDescription); return nil; }

    _layer = [CAMetalLayer layer];
    _layer.device = dev;
    _layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    _layer.framebufferOnly = !_hidden;  // hidden views are read back by tests
    _layer.displaySyncEnabled = NO;     // show it now, not at the next refresh
    _layer.maximumDrawableCount = 3;
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    _layer.colorspace = cs;
    CGColorSpaceRelease(cs);

    if (_hidden) {
        _drawable = CGSizeMake(c->width ?: 1280, c->height ?: 720);
        _layer.drawableSize = _drawable;
        return self;
    }

    [NSApplication sharedApplication];
    NSApp.activationPolicy = NSApplicationActivationPolicyRegular;
    NSScreen *screen = NSScreen.mainScreen;
    if (!screen) { bvm_fail(BV_E_UNSUPPORTED, @"no display to open a window on"); return nil; }
    CGFloat scale = screen.backingScaleFactor;
    NSSize room = screen.visibleFrame.size;
    NSSize want = c->width && c->height ? NSMakeSize(c->width / scale, c->height / scale) : NSMakeSize(room.width * 0.8, room.height * 0.8);
    CGFloat fit = MIN(1, MIN(room.width / want.width, (room.height - 28) / want.height));
    want = NSMakeSize(floor(want.width * fit), floor(want.height * fit));
    _window = [[NSWindow alloc] initWithContentRect:(NSRect){NSZeroPoint, want}
                                          styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                            backing:NSBackingStoreBuffered defer:NO];
    if (!_window) { bvm_fail(BV_E_FAIL, @"can't open a window"); return nil; }
    _window.releasedWhenClosed = NO;
    _window.title = title;
    _window.delegate = self;
    _window.backgroundColor = NSColor.blackColor;
    _window.titlebarAppearsTransparent = YES;
    _window.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    _window.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
    _window.acceptsMouseMovedEvents = YES;
    _content = [[BVContentView alloc] initWithFrame:(NSRect){NSZeroPoint, want}];
    _content.layer = _layer;
    _content.wantsLayer = YES;
    _window.contentView = _content;
    [_window makeFirstResponder:_content];
    [_window center];
    [NSApp finishLaunching];
    [_window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    [self measure];
    [self setFlags:c->flags];
    return self;
}

- (void)push:(bv_event)e {
    // Collapse pointer motion so a slow reader never replays old positions.
    if (e.type == BV_EV_INPUT && e.input.type == BV_IN_MOVE && _events.count) {
        bv_event last;
        [_events.lastObject getValue:&last size:sizeof last];
        if (last.type == BV_EV_INPUT && last.input.type == BV_IN_MOVE) [_events removeLastObject];
    }
    [_events addObject:[NSValue valueWithBytes:&e objCType:@encode(bv_event)]];
}
- (void)input:(bv_input)i { [self push:(bv_event){.type = BV_EV_INPUT, .input = i}]; }

- (void)measure {
    NSSize px = [_content convertSizeToBacking:_content.bounds.size];
    CGFloat scale = _window.backingScaleFactor;
    _layer.contentsScale = scale;
    os_unfair_lock_lock(&_mu);
    BOOL same = CGSizeEqualToSize(px, _drawable);
    _drawable = px;
    os_unfair_lock_unlock(&_mu);
    if (same || px.width < 1 || px.height < 1) return;
    _layer.drawableSize = px;
    [self push:(bv_event){.type = BV_EV_RESIZE, .a = (int32_t)px.width, .b = (int32_t)px.height, .c = (int32_t)lround(scale * 1000)}];
    [self redraw];
}

// Video rectangle in window pixels, top-left origin. Exact 1:1 when it fits that way.
static CGRect fit(CGSize src, CGSize dst) {
    if (src.width < 1 || src.height < 1) return (CGRect){CGPointZero, dst};
    CGFloat k = MIN(dst.width / src.width, dst.height / src.height);
    CGFloat w = round(src.width * k), h = round(src.height * k);
    return CGRectMake(floor((dst.width - w) / 2), floor((dst.height - h) / 2), w, h);
}

- (void)redraw {
    os_unfair_lock_lock(&_mu);
    BOOL go = !_queued;
    _queued = YES;
    os_unfair_lock_unlock(&_mu);
    if (go) dispatch_async(_present, ^{ @autoreleasepool { [self draw]; } });
}

- (void)draw {
    os_unfair_lock_lock(&_mu);
    _queued = NO;
    CVPixelBufferRef pb = _latest ? CVPixelBufferRetain(_latest) : NULL;
    uint64_t frame = _latestId, at = _submittedAt;
    BOOL full = _full;
    id<MTLTexture> ov = _overlay;
    CGRect or = _overlayRect;
    CGSize dst = _drawable;
    os_unfair_lock_unlock(&_mu);
    id<CAMetalDrawable> d = [_layer nextDrawable];
    if (!d) { if (pb) CVPixelBufferRelease(pb); return; }
    CVMetalTextureRef ty = NULL, tc = NULL;
    CGSize src = CGSizeZero;
    if (pb) {
        src = CGSizeMake(CVPixelBufferGetWidth(pb), CVPixelBufferGetHeight(pb));
        CVMetalTextureCacheCreateTextureFromImage(NULL, _cache, pb, NULL, MTLPixelFormatR8Unorm, src.width, src.height, 0, &ty);
        CVMetalTextureCacheCreateTextureFromImage(NULL, _cache, pb, NULL, MTLPixelFormatRG8Unorm, CVPixelBufferGetWidthOfPlane(pb, 1),
                                                  CVPixelBufferGetHeightOfPlane(pb, 1), 1, &tc);
    }
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = d.texture;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    id<MTLCommandBuffer> cb = [_queue commandBuffer];
    id<MTLRenderCommandEncoder> en = [cb renderCommandEncoderWithDescriptor:rp];
    uniforms (^place)(CGRect) = ^(CGRect r) {
        return (uniforms){{(float)(r.origin.x / dst.width * 2 - 1), (float)(1 - r.origin.y / dst.height * 2),
                           (float)(CGRectGetMaxX(r) / dst.width * 2 - 1), (float)(1 - CGRectGetMaxY(r) / dst.height * 2)},
                          {(float)src.width, (float)src.height}, full ? 1.f : 0.f, 0};
    };
    if (ty && tc) {
        uniforms u = place(fit(src, dst));
        [en setRenderPipelineState:_video];
        [en setVertexBytes:&u length:sizeof u atIndex:0];
        [en setFragmentBytes:&u length:sizeof u atIndex:0];
        [en setFragmentTexture:CVMetalTextureGetTexture(ty) atIndex:0];
        [en setFragmentTexture:CVMetalTextureGetTexture(tc) atIndex:1];
        [en drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    }
    if (ov) {
        uniforms u = place(or);
        [en setRenderPipelineState:_image];
        [en setVertexBytes:&u length:sizeof u atIndex:0];
        [en setFragmentTexture:ov atIndex:0];
        [en drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    }
    [en endEncoding];
    [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {  // the GPU is finished with the decoder's surface
        if (ty) CFRelease(ty);
        if (tc) CFRelease(tc);
        if (pb) CVPixelBufferRelease(pb);
        if (!pb) return;
        uint64_t now = bvm_now_ns();
        os_unfair_lock_lock(&self->_mu);
        if (frame > self->_stats.last_id) {
            self->_stats.last_id = frame;
            self->_stats.present_ns = now - at;
            self->_stats.presented_at_ns = now;
        }
        os_unfair_lock_unlock(&self->_mu);
    }];
    [cb presentDrawable:d];
    [cb commit];
}

- (int32_t)submit:(const bv_frame *)info data:(const uint8_t *)data length:(size_t)len {
    uint64_t t0 = bvm_now_ns();
    int32_t st = 0;
    CVPixelBufferRef pb = [_decoder decode:data length:len info:info status:&st];
    if (!pb) return st;
    uint64_t t1 = bvm_now_ns();
    os_unfair_lock_lock(&_mu);
    if (_latest) CVPixelBufferRelease(_latest);
    if (_queued) _stats.dropped++;  // the previous one was never drawn
    _latest = pb;
    _latestId = info->id;
    _submittedAt = t0;
    _full = (info->flags & BV_FRAME_FULL_RANGE) != 0;
    _source = CGSizeMake(info->width, info->height);
    _stats.decode_ns = t1 - t0;
    _stats.hardware = _decoder.hardware;
    os_unfair_lock_unlock(&_mu);
    [self redraw];
    return 0;
}

// ---- Input ----

- (NSPoint)pixel:(NSEvent *)e {
    NSPoint p = [_content convertPointToBacking:[_content convertPoint:e.locationInWindow fromView:nil]];
    return NSMakePoint(p.x, _drawable.height - p.y);
}

- (void)releaseAll {
    [_down removeAllIndexes];
    [self input:(bv_input){.type = BV_IN_RELEASE_ALL}];
}

- (void)key:(uint32_t)usage value:(int32_t)v {
    if (usage == 0xFFFF) return;
    if (v) [_down addIndex:usage];
    else if (![_down containsIndex:usage]) return;
    else [_down removeIndex:usage];
    [self input:(bv_input){.type = BV_IN_KEY, .code = usage, .value = v}];
}

// Returns YES when the event was ours and AppKit must not see it.
- (BOOL)handle:(NSEvent *)e {
    if (e.window != _window || !_window.isKeyWindow) return NO;
    switch (e.type) {
    case NSEventTypeKeyDown: {
        NSEventModifierFlags all = NSEventModifierFlagControl | NSEventModifierFlagOption | NSEventModifierFlagCommand;
        if ((e.modifierFlags & all) == all && !e.isARepeat) {
            int32_t a = e.keyCode == kVK_ANSI_B ? 1 : e.keyCode == kVK_ANSI_F ? 2 : e.keyCode == kVK_ANSI_D ? 3 : 0;
            if (a) {
                [self releaseAll];
                [self push:(bv_event){.type = BV_EV_HOTKEY, .a = a}];
                return YES;
            }
        }
        [self key:bvm_mac_to_hid(e.keyCode) value:e.isARepeat ? 2 : 1];
        return YES;
    }
    case NSEventTypeKeyUp:
        [self key:bvm_mac_to_hid(e.keyCode) value:0];
        return YES;
    case NSEventTypeFlagsChanged: {
        uint32_t u = bvm_mac_to_hid(e.keyCode);
        if (u == 57) {  // caps lock reports one change per press
            [self key:u value:1];
            [self key:u value:0];
            return YES;
        }
        static const NSUInteger bit[8] = {NX_DEVICELCTLKEYMASK, NX_DEVICELSHIFTKEYMASK, NX_DEVICELALTKEYMASK, NX_DEVICELCMDKEYMASK,
                                          NX_DEVICERCTLKEYMASK, NX_DEVICERSHIFTKEYMASK, NX_DEVICERALTKEYMASK, NX_DEVICERCMDKEYMASK};
        if (u >= 224 && u < 232) [self key:u value:(e.modifierFlags & bit[u - 224]) ? 1 : 0];
        return YES;
    }
    default: break;
    }

    int32_t code = 0, value = -1;
    switch (e.type) {
    case NSEventTypeLeftMouseDown: code = 1, value = 1; break;
    case NSEventTypeLeftMouseUp: code = 1, value = 0; break;
    case NSEventTypeRightMouseDown: code = 3, value = 1; break;
    case NSEventTypeRightMouseUp: code = 3, value = 0; break;
    case NSEventTypeOtherMouseDown:
    case NSEventTypeOtherMouseUp: {
        NSInteger b = e.buttonNumber;
        code = b == 2 ? 2 : b == 3 ? 4 : b == 4 ? 5 : 0;
        value = e.type == NSEventTypeOtherMouseDown;
        if (!code) return NO;
        break;
    }
    case NSEventTypeMouseMoved:
    case NSEventTypeLeftMouseDragged:
    case NSEventTypeRightMouseDragged:
    case NSEventTypeOtherMouseDragged:
    case NSEventTypeScrollWheel: break;
    default: return NO;
    }
    NSPoint p = [self pixel:e];
    BOOL inside = p.x >= 0 && p.y >= 0 && p.x < _drawable.width && p.y < _drawable.height;
    if (!inside && value == 1) return NO;  // title bar and resize edges stay the window's

    os_unfair_lock_lock(&_mu);
    BOOL over = _overlay && CGRectContainsPoint(_overlayRect, p);
    CGRect or = _overlayRect, r = fit(_source, _drawable);
    os_unfair_lock_unlock(&_mu);
    if (over || _overlayHover) {
        int32_t phase = !over ? 3 : e.type == NSEventTypeLeftMouseDown ? 1 : e.type == NSEventTypeLeftMouseUp ? 2 : 0;
        _overlayHover = over;
        [self push:(bv_event){.type = BV_EV_OVERLAY, .a = (int32_t)(p.x - or.origin.x), .b = (int32_t)(p.y - or.origin.y), .c = phase}];
        if (over) return YES;
    }
    int32_t x = (int32_t)lround(MIN(1, MAX(0, (p.x - r.origin.x) / MAX(1, r.size.width - 1))) * 65535);
    int32_t y = (int32_t)lround(MIN(1, MAX(0, (p.y - r.origin.y) / MAX(1, r.size.height - 1))) * 65535);
    if (e.type == NSEventTypeScrollWheel) {
        // Trackpads report points; one wheel notch is about ten of them.
        CGFloat k = e.hasPreciseScrollingDeltas ? 12 : 120;
        int32_t sx = (int32_t)lround(-e.scrollingDeltaX * k), sy = (int32_t)lround(-e.scrollingDeltaY * k);
        if (sx || sy) [self input:(bv_input){.type = BV_IN_SCROLL, .x = sx, .y = sy}];
        return YES;
    }
    if (value >= 0) [self input:(bv_input){.type = BV_IN_BUTTON, .code = (uint32_t)code, .x = x, .y = y, .value = value}];
    else [self input:(bv_input){.type = BV_IN_MOVE, .x = x, .y = y}];
    return YES;
}

- (void)setFlags:(uint32_t)f {
    _flags = f;
    if (_hidden) return;
    BOOL isFull = (_window.styleMask & NSWindowStyleMaskFullScreen) != 0;
    if (isFull != ((f & BV_VIEW_FULLSCREEN) != 0)) [_window toggleFullScreen:nil];
    [self grab:(f & BV_VIEW_GRAB_KEYS) && _window.isKeyWindow];
}

// Sends system shortcuts such as Cmd-Tab to the remote machine. macOS honours it only with Accessibility approval.
- (void)grab:(BOOL)on {
    if (on == _grabbing) return;
    _grabbing = on;
    if (on) _hotkeyMode = PushSymbolicHotKeyMode(kHIHotKeyModeAllDisabled);
    else if (_hotkeyMode) { PopSymbolicHotKeyMode(_hotkeyMode); _hotkeyMode = NULL; }
}

- (BOOL)windowShouldClose:(NSWindow *)w { [self push:(bv_event){.type = BV_EV_CLOSE}]; return NO; }
- (void)windowDidResize:(NSNotification *)n { [self measure]; }
- (void)windowDidChangeBackingProperties:(NSNotification *)n { [self measure]; }
- (void)windowDidBecomeKey:(NSNotification *)n {
    [self push:(bv_event){.type = BV_EV_FOCUS, .a = 1}];
    [self grab:(_flags & BV_VIEW_GRAB_KEYS) != 0];
}
- (void)windowDidResignKey:(NSNotification *)n {
    [self grab:NO];
    [self releaseAll];
    [self push:(bv_event){.type = BV_EV_FOCUS, .a = 0}];
}

- (int32_t)poll:(uint32_t)ms events:(bv_event *)out max:(size_t)max {
    if (_hidden) {
        if (!_events.count && ms) [NSThread sleepForTimeInterval:ms / 1000.0];
    } else {
        NSDate *until = _events.count ? NSDate.distantPast : [NSDate dateWithTimeIntervalSinceNow:ms / 1000.0];
        for (;;) {
            NSEvent *e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:until inMode:NSDefaultRunLoopMode dequeue:YES];
            if (!e) break;
            if (![self handle:e]) [NSApp sendEvent:e];
            until = NSDate.distantPast;
        }
    }
    size_t n = MIN(max, _events.count);
    for (size_t i = 0; i < n; i++) [_events[i] getValue:&out[i] size:sizeof *out];
    [_events removeObjectsInRange:NSMakeRange(0, n)];
    return (int32_t)n;
}

- (void)close {
    [self grab:NO];
    _window.delegate = nil;
    [_window orderOut:nil];
    [_window close];
    dispatch_sync(_present, ^{});
    [_decoder invalidate];
}
- (void)dealloc {
    if (_latest) CVPixelBufferRelease(_latest);
    if (_cache) CFRelease(_cache);
}
@end

#define VIEW(h)                                              \
    BVView *v = bvm_handle_get(h, BVView.class);             \
    if (!v) return bvm_fail(BV_E_GONE, @"the window is closed")

int32_t bv_view_open(const bv_view_config *cfg, const uint8_t *title, size_t n, uint64_t *view) {
    @autoreleasepool {
        if (!cfg || !view) return bvm_fail(BV_E_INVALID, @"missing argument");
        if (!(cfg->flags & BV_VIEW_HIDDEN) && !NSThread.isMainThread) return bvm_fail(BV_E_INVALID, @"open the window on the main thread");
        NSString *t = [[NSString alloc] initWithBytes:title length:n encoding:NSUTF8StringEncoding] ?: @"BloodVNC";
        BVView *v = [[BVView alloc] initWithConfig:cfg title:t];
        if (!v) return BV_E_FAIL;
        *view = bvm_handle_add(v);
        return 0;
    }
}
int32_t bv_view_submit(uint64_t h, const bv_frame *info, const uint8_t *data, size_t len) {
    @autoreleasepool { VIEW(h); return [v submit:info data:data length:len]; }
}
int32_t bv_view_poll(uint64_t h, uint32_t ms, bv_event *ev, size_t max) {
    @autoreleasepool { VIEW(h); return [v poll:ms events:ev max:max]; }
}
int32_t bv_view_set(uint64_t h, uint32_t flags) {
    @autoreleasepool { VIEW(h); [v setFlags:flags]; return 0; }
}
int32_t bv_view_title(uint64_t h, const uint8_t *title, size_t n) {
    @autoreleasepool {
        VIEW(h);
        NSString *t = [[NSString alloc] initWithBytes:title length:n encoding:NSUTF8StringEncoding];
        if (!t) return bvm_fail(BV_E_INVALID, @"title isn't UTF-8");
        dispatch_async(dispatch_get_main_queue(), ^{ v->_window.title = t; });
        return 0;
    }
}
int32_t bv_view_cursor(uint64_t h, const bv_cursor *c, const uint8_t *bgra, size_t len) {
    @autoreleasepool {
        VIEW(h);
        if (v->_hidden) return 0;
        NSCursor *cur = nil;
        if (c->visible) {
            if (!len) return 0;  // position only; the local pointer already leads
            if (!c->width || !c->height || c->width > 512 || c->height > 512 || len < (size_t)c->width * c->height * 4)
                return bvm_fail(BV_E_INVALID, @"bad pointer image");
            NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL pixelsWide:c->width pixelsHigh:c->height
                bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:c->width * 4 bitsPerPixel:32];
            uint8_t *d = rep.bitmapData;
            for (size_t i = 0; i < (size_t)c->width * c->height; i++) d[i * 4] = bgra[i * 4 + 2], d[i * 4 + 1] = bgra[i * 4 + 1], d[i * 4 + 2] = bgra[i * 4], d[i * 4 + 3] = bgra[i * 4 + 3];
            os_unfair_lock_lock(&v->_mu);
            CGFloat k = v->_source.width > 0 ? fit(v->_source, v->_drawable).size.width / v->_source.width : 1;
            os_unfair_lock_unlock(&v->_mu);
            k /= v->_layer.contentsScale ?: 1;
            NSImage *img = [[NSImage alloc] initWithSize:NSMakeSize(c->width * k, c->height * k)];
            [img addRepresentation:rep];
            cur = [[NSCursor alloc] initWithImage:img hotSpot:NSMakePoint(c->hot_x * k, c->hot_y * k)];
        } else {
            cur = [[NSCursor alloc] initWithImage:[[NSImage alloc] initWithSize:NSMakeSize(1, 1)] hotSpot:NSZeroPoint];
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            v->_content.remoteCursor = cur;
            [v->_window invalidateCursorRectsForView:v->_content];
        });
        return 0;
    }
}
int32_t bv_view_overlay(uint64_t h, int32_t x, int32_t y, uint32_t w, uint32_t ht, const uint8_t *bgra, size_t len) {
    @autoreleasepool {
        VIEW(h);
        id<MTLTexture> t = nil;
        if (w) {
            if (!ht || w > 8192 || ht > 8192 || len < (size_t)w * ht * 4) return bvm_fail(BV_E_INVALID, @"bad overlay image");
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:ht mipmapped:NO];
            t = [v->_layer.device newTextureWithDescriptor:td];
            [t replaceRegion:MTLRegionMake2D(0, 0, w, ht) mipmapLevel:0 withBytes:bgra bytesPerRow:w * 4];
        }
        os_unfair_lock_lock(&v->_mu);
        v->_overlay = t;
        v->_overlayRect = CGRectMake(x, y, w, ht);
        os_unfair_lock_unlock(&v->_mu);
        [v redraw];
        return 0;
    }
}
int32_t bv_view_get_stats(uint64_t h, bv_view_stats *out) {
    @autoreleasepool {
        VIEW(h);
        os_unfair_lock_lock(&v->_mu);
        *out = v->_stats;
        os_unfair_lock_unlock(&v->_mu);
        return 0;
    }
}
int32_t bv_view_close(uint64_t h) {
    @autoreleasepool { VIEW(h); [v close]; bvm_handle_drop(h); return 0; }
}
