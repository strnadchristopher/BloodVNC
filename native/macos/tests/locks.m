// Caps Lock and held modifiers never outlive a viewer: the real Mac viewer's events go straight into the real Mac host.
// Safe on a Mac someone is using. Caps Lock belongs to the whole Mac, so its state is replaced here; posted keys are
// recorded instead of sent, and the window never reaches the screen. So macOS obeying those calls is NOT tested.
#import "../bv_mac.h"
#import "quiet.h"
#import <Carbon/Carbon.h>
#import <IOKit/hidsystem/IOHIDLib.h>

// Never called here; replaced so that this program can't move the real pointer at all.
CGError CGAssociateMouseAndMouseCursorPosition(boolean_t on) { return 0; }
CGError CGWarpMouseCursorPosition(CGPoint p) { return 0; }
CGError CGDisplayHideCursor(CGDirectDisplayID d) { return 0; }
CGError CGDisplayShowCursor(CGDirectDisplayID d) { return 0; }

static bool g_caps;  // the host's Caps Lock
static int g_sets;
static NSMutableIndexSet *g_held;  // keys down at the host, as Mac key codes
static NSMutableArray<NSString *> *g_log;
static kern_return_t caps_get(io_connect_t c, int which, bool *on) { *on = g_caps; return 0; }
static kern_return_t caps_set(io_connect_t c, int which, bool on) { g_caps = on, g_sets++; return 0; }
static void posted(CGEventTapLocation at, CGEventRef e) {
    NSUInteger k = (NSUInteger)CGEventGetIntegerValueField(e, kCGKeyboardEventKeycode);
    NSEventType t = (NSEventType)CGEventGetType(e);
    bool down = t == NSEventTypeKeyDown || (t == NSEventTypeFlagsChanged && ![g_held containsIndex:k]);
    if (down) [g_held addIndex:k];
    else [g_held removeIndex:k];
    [g_log addObject:[NSString stringWithFormat:@"%lu%s%s", (unsigned long)k, down ? "+" : "-", g_caps ? "C" : ""]];
}
static bool allowed(void) { return true; }
#define IOHIDGetModifierLockState caps_get
#define IOHIDSetModifierLockState caps_set
#define CGEventPost posted
#define CGPreflightPostEventAccess allowed
#import "../bv_host.m"
#undef IOHIDGetModifierLockState

static int g_bad;
#define CHECK(c, ...) do { bool ok_ = (c); printf(ok_ ? "ok    " : "FAIL  "); printf(__VA_ARGS__); puts(""); g_bad += !ok_; } while (0)
enum { LOCKS = 8 };  // BV_IN_LOCKS, as a number so this also builds against older code

static BOOL yes(id w, SEL s) { return YES; }
static void nowhere(NSWindow *w, SEL s, id sender) {}
static NSEventModifierFlags g_flags;  // the viewer's keyboard
static NSEventModifierFlags flags(id cls, SEL s) { return g_flags; }

static uint64_t v, h;
static NSWindow *w;
static int g_told;
static void pump(void) {
    bv_event e[64];
    g_told = 0;
    for (int quiet = 0; quiet < 3;) {
        int n = bv_view_poll(v, 5, e, 64);
        quiet = n > 0 ? 0 : quiet + 1;
        for (int i = 0; i < n; i++) {
            if (e[i].type != BV_EV_INPUT) continue;
            g_told += e[i].input.type == LOCKS;
            if (h) bv_host_input(h, &e[i].input, 1);
        }
    }
}
static void key(NSEventType t, unsigned short code, BOOL again) {
    [NSApp postEvent:[NSEvent keyEventWithType:t location:NSZeroPoint modifierFlags:g_flags timestamp:0 windowNumber:w.windowNumber context:nil
                                    characters:@"x" charactersIgnoringModifiers:@"x" isARepeat:again keyCode:code] atStart:NO];
    pump();
}
static void press_caps(void) { g_flags ^= NSEventModifierFlagCapsLock; key(NSEventTypeFlagsChanged, kVK_CapsLock, NO); }
static void focus(BOOL on) {
    NSNotification *n = [NSNotification notificationWithName:@"test" object:w];
    if (on) [w.delegate windowDidBecomeKey:n];
    else [w.delegate windowDidResignKey:n];
    pump();
}
static void join(void) {
    bv_stream_config c = {0};
    h = bvm_handle_add([[BVStream alloc] initWithConfig:&c]);
}
static void gone(void) { bv_host_stream_stop(h); h = 0; }  // what the host does when a viewer leaves, however it left

int main(void) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        g_held = [NSMutableIndexSet new], g_log = [NSMutableArray new];

        // Reading is harmless, and shows that the host's way in to Caps Lock still works on this macOS.
        io_connect_t c = IO_OBJECT_NULL;
        io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(kIOHIDSystemClass));
        bool real = false;
        kern_return_t o = IOServiceOpen(s, mach_task_self(), kIOHIDParamConnectType, &c);
        kern_return_t g = o ? o : IOHIDGetModifierLockState(c, kIOHIDCapsLockState, &real);
        CHECK(!o && !g, "macOS lets this program read the real Caps Lock (open %x, read %x)", o, g);
        if (!o) IOServiceClose(c);

        quiet_on();
        method_setImplementation(class_getInstanceMethod(NSWindow.class, @selector(makeKeyAndOrderFront:)), (IMP)nowhere);
        method_setImplementation(class_getInstanceMethod(NSWindow.class, @selector(isKeyWindow)), (IMP)yes);
        method_setImplementation(class_getClassMethod(NSEvent.class, @selector(modifierFlags)), (IMP)flags);
        bv_view_config vc = {.width = 640, .height = 360, .codec = BV_CODEC_HEVC};
        if (bv_view_open(&vc, (const uint8_t *)"BloodVNC locks test", 19, &v)) { puts("FAIL  no window"); return 1; }
        for (NSWindow *x in NSApp.windows) if ([x.title isEqualToString:@"BloodVNC locks test"]) w = x;
        CHECK(w && w.delegate && !w.isVisible, "the viewer's window exists and is not on the screen");
        pump();

        join();
        focus(YES);
        CHECK(!g_caps && !g_sets, "both off: joining changes nothing");
        press_caps();
        CHECK(g_caps, "Caps Lock pressed in the viewer: host on");
        gone();
        CHECK(!g_caps, "viewer gone with Caps Lock on: host off");

        g_caps = false;
        join();
        focus(YES);
        CHECK(g_caps, "joined again with Caps Lock still on at the viewer: host on");
        focus(NO);
        CHECK(!g_caps, "viewer lost focus: host off");
        press_caps();  // off again, while the viewer is elsewhere: this one isn't for the host
        g_caps = false;
        focus(YES);
        CHECK(!g_caps, "turned off elsewhere, focus back: host off");

        g_caps = true;  // somebody at the host's own keyboard
        key(NSEventTypeKeyDown, kVK_ANSI_A, NO);
        CHECK(!g_caps && [g_log.lastObject isEqualToString:@"0+"], "host drifted: put right before the next key is typed (%s)", g_log.lastObject.UTF8String);
        key(NSEventTypeKeyDown, kVK_ANSI_A, YES);
        CHECK(!g_told && [g_held containsIndex:kVK_ANSI_A], "a repeating key doesn't send the state again");
        key(NSEventTypeKeyUp, kVK_ANSI_A, NO);
        CHECK(!g_held.count, "key released");
        gone();

        g_caps = true;
        join();
        focus(YES);
        CHECK(!g_caps, "Caps Lock was on at the host before: follows the viewer, off");
        gone();
        CHECK(g_caps, "viewer gone: on again, as the host had it");

        g_caps = false;
        join();
        bv_input old[2] = {{.type = BV_IN_KEY, .code = 57, .value = 1}, {.type = BV_IN_KEY, .code = 57}};
        bv_host_input(h, old, 2);
        CHECK(g_caps, "a viewer without the fix presses Caps Lock: host on");
        gone();
        CHECK(!g_caps, "and when it is gone: host off");
        g_caps = true;
        join();
        bv_input num = {.type = LOCKS, .code = 0, .value = 2};
        bv_host_input(h, &num, 1);
        CHECK(g_caps, "a viewer that only knows about Num Lock leaves Caps Lock alone");
        gone();
        g_caps = false;

        const struct { const char *name; unsigned short code; NSEventModifierFlags f; } mod[] = {
            {"shift", kVK_Shift, NSEventModifierFlagShift | NX_DEVICELSHIFTKEYMASK}, {"ctrl", kVK_Control, NSEventModifierFlagControl | NX_DEVICELCTLKEYMASK},
            {"option", kVK_Option, NSEventModifierFlagOption | NX_DEVICELALTKEYMASK}, {"command", kVK_Command, NSEventModifierFlagCommand | NX_DEVICELCMDKEYMASK}};
        for (int i = 0; i < 4; i++) {
            join();
            focus(YES);
            g_flags = mod[i].f;
            key(NSEventTypeFlagsChanged, mod[i].code, NO);
            bool down = [g_held containsIndex:mod[i].code];
            gone();
            CHECK(down && !g_held.count, "viewer gone while holding %s: pressed, then released at the host", mod[i].name);
            g_flags = 0;
            focus(NO);
        }
        CHECK(!w.isVisible, "the window never reached the screen");
        bv_view_close(v);
        printf("%d failed\n", g_bad);
    }
    return g_bad != 0;
}
