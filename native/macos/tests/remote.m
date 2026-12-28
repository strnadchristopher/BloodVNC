// Put into the real viewer with DYLD_INSERT_LIBRARIES, for tests against a real host. It plays a fixed script of
// keys, clicks and movement inside that one process, so the Mac's own pointer, focus and clipboard stay untouched.
// It also saves what the window drew to $SHOTS. Times in the output are seconds since the first picture.
#import "../bv_mac.h"
#import "quiet.h"
#import <Carbon/Carbon.h>
#import <ImageIO/ImageIO.h>
#import <objc/message.h>

static double g_t0;
static double t(void) { return CACurrentMediaTime() - g_t0; }
#define SAY(...) (fprintf(stderr, "mac %6.2f ", t()), fprintf(stderr, __VA_ARGS__), fputc('\n', stderr))

static CGError assoc(boolean_t on) { SAY("pointer %s", on ? "free" : "held"); return 0; }
static CGError warp(CGPoint p) { return 0; }
static CGError hide(CGDirectDisplayID d) { return 0; }
static CGError show(CGDirectDisplayID d) { return 0; }
__attribute__((used, section("__DATA,__interpose"))) static const struct { const void *to, *from; } g_swap[] = {
    {assoc, CGAssociateMouseAndMouseCursorPosition}, {warp, CGWarpMouseCursorPosition}, {hide, CGDisplayHideCursor}, {show, CGDisplayShowCursor}};

static BOOL yes(id w, SEL s) { return YES; }
static NSWindow *win(void) {
    for (NSWindow *w in NSApp.windows) if (w.isVisible && w.contentView.layer.class == CAMetalLayer.class) return w;
    for (NSWindow *w in NSApp.windows) if (w.isVisible && w.styleMask & NSWindowStyleMaskTitled) return w;
    return nil;
}
static void key(unsigned short code, NSEventModifierFlags m, BOOL down) {
    [NSApp postEvent:[NSEvent keyEventWithType:down ? NSEventTypeKeyDown : NSEventTypeKeyUp location:NSZeroPoint modifierFlags:m timestamp:0
                                  windowNumber:win().windowNumber context:nil characters:@"x" charactersIgnoringModifiers:@"x" isARepeat:NO keyCode:code] atStart:NO];
}
static void tap(unsigned short code) { key(code, 0, YES), key(code, 0, NO); }
static void chord(unsigned short code) {
    const NSEventModifierFlags m = NSEventModifierFlagControl | NSEventModifierFlagOption | NSEventModifierFlagShift;
    key(code, m, YES), key(code, m, NO);
}
static void click(NSEventType type, double fx, double fy) {
    NSWindow *w = win();
    NSSize z = w.contentView.bounds.size;
    [NSApp postEvent:[NSEvent mouseEventWithType:type location:NSMakePoint(z.width * fx, z.height * (1 - fy)) modifierFlags:0 timestamp:NSProcessInfo.processInfo.systemUptime
                                    windowNumber:w.windowNumber context:nil eventNumber:0 clickCount:1 pressure:1] atStart:NO];
}
// On the bar: points right of the middle and down from the top edge.
static void bar(NSEventType type, double dx, double y) {
    NSSize z = win().contentView.bounds.size;
    click(type, 0.5 + dx / z.width, y / z.height);
}
static void press(double dx) { bar(NSEventTypeLeftMouseDown, dx, 20), bar(NSEventTypeLeftMouseUp, dx, 20); }
// Full screen would take over the desktop of whoever is using this Mac, so the window only says it changed.
static BOOL full;
static IMP g_mask;
static NSWindowStyleMask mask(NSWindow *w, SEL s) { return ((NSWindowStyleMask (*)(id, SEL))g_mask)(w, s) | (full ? NSWindowStyleMaskFullScreen : 0); }
static void turned(NSWindow *w, SEL s, id sender) {
    full = !full;
    SAY("the window was asked to %s full screen", full ? "enter" : "leave");
    id<NSWindowDelegate> d = w.delegate;
    NSNotification *n = [NSNotification notificationWithName:@"test" object:w];
    if (full) [d windowWillEnterFullScreen:n], [d windowDidEnterFullScreen:n];
    else [d windowWillExitFullScreen:n], [d windowDidExitFullScreen:n];
}
static void turn(double x, double y) {
    CGEventRef c = CGEventCreateMouseEvent(NULL, kCGEventMouseMoved, CGPointZero, kCGMouseButtonLeft);
    CGEventSetTimestamp(c, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    CGEventSetDoubleValueField(c, kCGEventUnacceleratedPointerMovementX, x);
    CGEventSetDoubleValueField(c, kCGEventUnacceleratedPointerMovementY, y);
    [NSApp postEvent:[NSEvent eventWithCGEvent:c] atStart:NO];
    CFRelease(c);
}

static IOSurfaceRef g_io;  // what the last frame was drawn into
static id keep_drawable(CAMetalLayer *l, SEL s) {
    l.framebufferOnly = NO;
    id<CAMetalDrawable> d = ((id (*)(id, SEL))g_drawable)(l, s);
    [d addPresentedHandler:^(id<MTLDrawable> x) {
        if (!g_t0) g_t0 = CACurrentMediaTime();
        g_onscreen++;
        id<MTLTexture> tex = ((id<CAMetalDrawable>)x).texture;
        if (![(NSObject *)tex respondsToSelector:@selector(iosurface)]) return;
        IOSurfaceRef io = ((IOSurfaceRef (*)(id, SEL))objc_msgSend)(tex, @selector(iosurface));
        if (io) CFRetain(io);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (g_io) CFRelease(g_io);
            g_io = io;
        });
    }];
    return d;
}
static void shot(NSString *name) {
    const char *dir = getenv("SHOTS");
    IOSurfaceRef io = g_io;
    if (!dir || !io) { SAY("no picture for %s", name.UTF8String); return; }
    IOSurfaceLock(io, kIOSurfaceLockReadOnly, NULL);
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(IOSurfaceGetBaseAddress(io), IOSurfaceGetWidth(io), IOSurfaceGetHeight(io), 8, IOSurfaceGetBytesPerRow(io), cs,
                                           kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef i = c ? CGBitmapContextCreateImage(c) : NULL;
    IOSurfaceUnlock(io, kIOSurfaceLockReadOnly, NULL);
    if (i) {
        NSURL *u = [NSURL fileURLWithPath:[NSString stringWithFormat:@"%s/%@.png", dir, name]];
        CGImageDestinationRef o = CGImageDestinationCreateWithURL((__bridge CFURLRef)u, CFSTR("public.png"), 1, NULL);
        CGImageDestinationAddImage(o, i, NULL);
        SAY("saved %s %zux%zu %s", name.UTF8String, CGImageGetWidth(i), CGImageGetHeight(i), CGImageDestinationFinalize(o) ? "" : "FAILED");
        CFRelease(o), CGImageRelease(i);
    }
    CGContextRelease(c), CGColorSpaceRelease(cs);
}

static void play(void) {
    __block double at = 1;
    void (^then)(double, dispatch_block_t) = ^(double wait, dispatch_block_t b) {
        at += wait;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(at * NSEC_PER_SEC)), dispatch_get_main_queue(), b);
    };
    then(0, ^{ shot(@"bar-first"); });
    then(5, ^{ shot(@"bar-handle"); SAY("rest on the handle, then point at full screen"); bar(NSEventTypeMouseMoved, 0, 3); });
    then(0.6, ^{ bar(NSEventTypeMouseMoved, -86, 20); });
    then(0.5, ^{ shot(@"bar-fullscreen"); press(-86); });
    then(0.6, ^{ shot(@"bar-leave"); press(-86); });
    then(0.5, ^{ SAY("the bar's capture button"); bar(NSEventTypeMouseMoved, 0, 20); });
    then(0.3, ^{ press(0); });
    then(0.6, ^{ shot(@"bar-captured"); chord(kVK_ANSI_Z); });
    then(0.4, ^{ shot(@"bar-released"); });
    then(0.5, ^{ SAY("click, then type hello"); click(NSEventTypeMouseMoved, 0.25, 0.25); click(NSEventTypeLeftMouseDown, 0.25, 0.25); click(NSEventTypeLeftMouseUp, 0.25, 0.25); });
    then(0.5, ^{ tap(kVK_ANSI_H), tap(kVK_ANSI_E), tap(kVK_ANSI_L), tap(kVK_ANSI_L), tap(kVK_ANSI_O); });
    then(0.5, ^{ shot(@"free"); });
    then(0.2, ^{ SAY("copy on the Mac"); [g_board clearContents]; [g_board setString:@"from the Mac \u2713" forType:NSPasteboardTypeString]; });
    then(1.5, ^{ SAY("Mac clipboard now: %s", [g_board stringForType:NSPasteboardTypeString].UTF8String); });
    then(0.2, ^{ SAY("shortcut Z, capture"); chord(kVK_ANSI_Z); });
    then(1, ^{ SAY("turn 200 x (7,-3), past every edge"); });
    for (int i = 0; i < 200; i++) then(0.004, ^{ turn(7, -3); });
    then(0.5, ^{ SAY("click while captured"); click(NSEventTypeLeftMouseDown, 0.9, 0.9); click(NSEventTypeLeftMouseUp, 0.9, 0.9); });
    then(0.5, ^{ shot(@"captured"); SAY("hold W and the left button, then shortcut Z"); key(kVK_ANSI_W, 0, YES); click(NSEventTypeLeftMouseDown, 0.5, 0.5); });
    then(0.5, ^{ chord(kVK_ANSI_Z); });
    // The game holds the pointer by now, so any position that got through would turn its view.
    then(0.5, ^{ SAY("move over the picture after the release"); });
    for (int i = 0; i < 40; i++) then(0.01, ^{ click(NSEventTypeMouseMoved, 0.2 + i * 0.015, 0.8); });
    then(1, ^{ shot(@"released"); chord(kVK_ANSI_Z); });
    then(1, ^{ SAY("hold W, then another app takes focus"); key(kVK_ANSI_W, 0, YES); });
    then(0.5, ^{ [NSNotificationCenter.defaultCenter postNotificationName:NSApplicationDidResignActiveNotification object:NSApp]; });
    then(1, ^{ chord(kVK_ANSI_Z); });
    then(1, ^{ SAY("hold W, then STALL"); key(kVK_ANSI_W, 0, YES); });
    then(8, ^{ shot(@"stalled"); chord(kVK_ANSI_Z); });
    then(1, ^{ key(kVK_ANSI_W, 0, YES); });
    then(0.5, ^{ SAY("shortcut Q while captured with W held; %d frames reached the screen", g_onscreen); chord(kVK_ANSI_Q); });
}

__attribute__((constructor)) static void start(void) {
    unsetenv("DYLD_INSERT_LIBRARIES");
    if (strcmp(getprogname(), "bloodvnc")) return;
    quiet_on();
    method_setImplementation(class_getInstanceMethod(CAMetalLayer.class, @selector(nextDrawable)), (IMP)keep_drawable);
    method_setImplementation(class_getInstanceMethod(NSWindow.class, @selector(toggleFullScreen:)), (IMP)turned);
    g_mask = method_setImplementation(class_getInstanceMethod(NSWindow.class, @selector(styleMask)), (IMP)mask);
    method_setImplementation(class_getInstanceMethod(NSWindow.class, @selector(isKeyWindow)), (IMP)yes);
    method_setImplementation(class_getInstanceMethod(NSApplication.class, @selector(isActive)), (IMP)yes);
    dispatch_source_t s = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_timer(s, DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC, 0);
    dispatch_source_set_event_handler(s, ^{ if (g_t0) { dispatch_source_cancel(s); SAY("first picture"); play(); } });
    dispatch_resume(s);
}
