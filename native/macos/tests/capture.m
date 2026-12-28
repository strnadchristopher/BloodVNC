// Mouse capture, checked without touching the user's pointer or focus: the system calls that hide, move and
// freeze the pointer are replaced here, and events are posted only to this process. About 6 seconds.
#import "../bv_mac.h"
#import "quiet.h"
#import <Carbon/Carbon.h>

static _Atomic int g_free = 1, g_hidden, g_warps;  // what the real pointer would be doing
CGError CGAssociateMouseAndMouseCursorPosition(boolean_t on) { g_free = on != 0; return 0; }
CGError CGWarpMouseCursorPosition(CGPoint p) { g_warps++; return 0; }
CGError CGDisplayHideCursor(CGDirectDisplayID d) { g_hidden++; return 0; }
CGError CGDisplayShowCursor(CGDirectDisplayID d) { g_hidden--; return 0; }

static int g_bad;
#define CHECK(c, ...) do { bool ok_ = (c); printf(ok_ ? "ok    " : "FAIL  "); printf(__VA_ARGS__); puts(""); g_bad += !ok_; } while (0)
#define LOOSE (g_free && !g_hidden)
#define HELD (!g_free && g_hidden == 1)

static BOOL g_key = YES, g_active = YES;
static BOOL is_key(id w, SEL s) { return g_key; }
static BOOL is_active(id a, SEL s) { return g_active; }

static uint64_t v;
static NSWindow *w;
static bv_event ev[256];
static int n;
static void pump(int ms) {
    n = 0;
    uint64_t end = bvm_now_ns() + ms * 1000000ull;
    do n += bv_view_poll(v, 5, ev + n, 256 - n); while (bvm_now_ns() < end && n < 256);
}
static int find(uint32_t type) { for (int i = 0; i < n; i++) if (ev[i].type == type) return i; return -1; }
static int input(uint32_t type) { for (int i = 0; i < n; i++) if (ev[i].type == BV_EV_INPUT && ev[i].input.type == type) return i; return -1; }
static bool off(int why) {  // released everything, then said so, once
    int c = find(BV_EV_CAPTURE), r = input(BV_IN_RELEASE_ALL), k = 0;
    for (int i = 0; i < n; i++) k += ev[i].type == BV_EV_CAPTURE;
    return k == 1 && ev[c].a == 0 && ev[c].b == why && r >= 0 && r < c && LOOSE;
}
static bool on(void) {
    pump(10);
    int r = bv_view_set(v, BV_VIEW_CAPTURE);
    pump(10);
    int c = find(BV_EV_CAPTURE);
    return !r && c >= 0 && ev[c].a == 1 && HELD;
}
static void key(NSEventType t, NSEventModifierFlags m, unsigned short code) {
    [NSApp postEvent:[NSEvent keyEventWithType:t location:NSZeroPoint modifierFlags:m timestamp:0 windowNumber:w.windowNumber context:nil
                                    characters:@"x" charactersIgnoringModifiers:@"x" isARepeat:NO keyCode:code] atStart:NO];
}
static void mouse(CGEventType t, double x, double y) {
    CGEventRef c = CGEventCreateMouseEvent(NULL, t, CGPointMake(10, 10), kCGMouseButtonLeft);
    CGEventSetTimestamp(c, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    CGEventSetDoubleValueField(c, kCGEventUnacceleratedPointerMovementX, x);
    CGEventSetDoubleValueField(c, kCGEventUnacceleratedPointerMovementY, y);
    [NSApp postEvent:[NSEvent eventWithCGEvent:c] atStart:NO];
    CFRelease(c);
}

static void spot(NSEventType t, double at) {  // the same part of the way across and down
    NSSize z = w.contentView.bounds.size;
    [NSApp postEvent:[NSEvent mouseEventWithType:t location:NSMakePoint(z.width * at, z.height * (1 - at)) modifierFlags:0 timestamp:NSProcessInfo.processInfo.systemUptime
                                    windowNumber:w.windowNumber context:nil eventNumber:0 clickCount:1 pressure:1] atStart:NO];
}

int main(void) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        quiet_on();
        method_setImplementation(class_getInstanceMethod(NSWindow.class, @selector(isKeyWindow)), (IMP)is_key);
        method_setImplementation(class_getInstanceMethod(NSApplication.class, @selector(isActive)), (IMP)is_active);
        const NSEventModifierFlags hot = NSEventModifierFlagControl | NSEventModifierFlagOption | NSEventModifierFlagShift;
        bv_view_config c = {.width = 640, .height = 360, .codec = BV_CODEC_HEVC, .flags = BV_VIEW_CAPTURE};
        if (bv_view_open(&c, (const uint8_t *)"BloodVNC capture test", 21, &v)) { puts("FAIL  no window"); return 1; }
        for (NSWindow *x in NSApp.windows) if ([x.title isEqualToString:@"BloodVNC capture test"]) w = x;
        pump(300);
        CHECK(LOOSE && find(BV_EV_CAPTURE) < 0, "opening a window never captures");

        g_key = NO;
        CHECK(bv_view_set(v, BV_VIEW_CAPTURE) == BV_E_AGAIN && LOOSE, "refused without focus");
        g_key = YES;

        CHECK(on(), "capture starts; pointer hidden and held");
        for (int i = 0; i < 40; i++) mouse(kCGEventMouseMoved, 3, -2);
        pump(60);
        int64_t x = 0, y = 0;
        for (int i = 0; i < n; i++) if (ev[i].type == BV_EV_INPUT && ev[i].input.type == BV_IN_REL_MOVE) x += ev[i].input.x, y += ev[i].input.y;
        CHECK(x == 120 * 65536 && y == -80 * 65536 && input(BV_IN_MOVE) < 0, "40 moves add up exactly: %.2f, %.2f, no absolute moves", x / 65536., y / 65536.);
        mouse(kCGEventLeftMouseDown, 0, 0);
        pump(20);
        int b = input(BV_IN_BUTTON);
        CHECK(b >= 0 && ev[b].input.value == 1 && ev[b].input.flags == BV_IN_NO_POS, "a click carries no position");

        key(NSEventTypeKeyDown, 0, kVK_ANSI_W);
        key(NSEventTypeKeyDown, hot, kVK_ANSI_Z);
        key(NSEventTypeKeyUp, hot, kVK_ANSI_Z);
        mouse(kCGEventLeftMouseUp, 0, 0);
        pump(40);
        bool z = false;
        for (int i = 0; i < n; i++) z |= ev[i].type == BV_EV_INPUT && ev[i].input.type == BV_IN_KEY && ev[i].input.code == 29;
        CHECK(off(1) && find(BV_EV_HOTKEY) < 0, "the shortcut frees it while W and a button are held");
        CHECK(!z, "Z never goes to the host");
        key(NSEventTypeKeyDown, hot, kVK_ANSI_Z);
        pump(20);
        CHECK(find(BV_EV_HOTKEY) >= 0 && ev[find(BV_EV_HOTKEY)].a == 4 && LOOSE, "pressed again it only asks for capture");

        // Nothing has said the host's pointer is visible, as in a game that hides it.
        spot(NSEventTypeMouseMoved, 0.3);
        pump(20);
        CHECK(input(BV_IN_MOVE) < 0, "after the release, moving sends no position to a game that hides the pointer");
        spot(NSEventTypeLeftMouseDown, 0.3);
        spot(NSEventTypeLeftMouseUp, 0.3);
        spot(NSEventTypeMouseMoved, 0.4);
        pump(20);
        CHECK(input(BV_IN_BUTTON) >= 0 && !ev[input(BV_IN_BUTTON)].input.flags && input(BV_IN_MOVE) >= 0, "a click on the picture goes through, and moves count again");
        CHECK(on() && !bv_view_set(v, 0), "capture and release");
        bv_cursor seen = {.serial = 1, .x = 30000, .y = 30000, .visible = 1};
        bv_view_cursor(v, &seen, NULL, 0);
        seen.visible = 0;
        bv_view_cursor(v, &seen, NULL, 0);
        spot(NSEventTypeMouseMoved, 0.5);
        pump(20);
        CHECK(input(BV_IN_MOVE) >= 0, "moves count again once the host has shown its pointer");
        CHECK(on() && !bv_view_set(v, 0), "capture and release");
        static uint8_t bar[64 * 16 * 4];
        bv_view_overlay(v, 0, 0, 64, 16, bar, sizeof bar);
        spot(NSEventTypeMouseMoved, 0.005);
        pump(20);
        CHECK(find(BV_EV_OVERLAY) >= 0 && input(BV_IN_MOVE) < 0, "the bar still gets the pointer");
        bv_view_overlay(v, 0, 0, 0, 0, NULL, 0);
        bv_cursor there = {.serial = 2, .visible = 1};
        bv_view_cursor(v, &there, NULL, 0);
        CHECK(on() && !bv_view_set(v, 0), "capture and release with the host's pointer visible");
        spot(NSEventTypeMouseMoved, 0.6);
        pump(20);
        CHECK(input(BV_IN_MOVE) >= 0, "moves count at once");

        CHECK(on(), "capture");
        [NSNotificationCenter.defaultCenter postNotificationName:NSApplicationDidResignActiveNotification object:NSApp];
        CHECK(LOOSE, "another app takes focus: free at once, before anyone polls");
        CHECK(bv_view_set(v, BV_VIEW_CAPTURE) == BV_E_AGAIN && LOOSE, "a stale flag can't bring it back");
        pump(20);
        CHECK(off(2), "and focus loss is the reason given");
        pump(50);
        CHECK(LOOSE, "it stays free when focus returns");

        CHECK(on(), "capture");
        g_active = NO;
        pump(20);
        g_active = YES;
        CHECK(off(2), "focus lost without any notice is caught by the next poll");

        CHECK(on(), "capture");
        [NSNotificationCenter.defaultCenter postNotificationName:NSWindowDidResignKeyNotification object:w];
        CHECK(LOOSE, "another window takes the keyboard: free at once");
        pump(20);
        CHECK(off(2), "with the reason");

        CHECK(on(), "capture");
        [NSWorkspace.sharedWorkspace.notificationCenter postNotificationName:NSWorkspaceSessionDidResignActiveNotification object:nil];
        CHECK(LOOSE, "switching user frees it");
        pump(20);

        CHECK(on(), "capture");
        [w performClose:nil];
        pump(20);
        CHECK(off(2) && find(BV_EV_CLOSE) >= 0, "closing the window frees it");

        CHECK(on(), "capture");
        CHECK(!bv_view_set(v, 0) && LOOSE, "Blood can free it");
        pump(20);
        CHECK(off(4), "with the reason");

        CHECK(on(), "capture");
        usleep(1600000);
        CHECK(LOOSE, "a hung viewer lets go within 1.6 s");
        pump(20);
        CHECK(off(3), "and says error once it is back");

        CHECK(on(), "capture");
        CHECK(!bv_view_close(v) && LOOSE, "closing the view while captured frees it");
        [g_board releaseGlobally];
        printf(g_bad ? "%d failed\n" : "all passed\n", g_bad);
    }
    return g_bad != 0;
}
