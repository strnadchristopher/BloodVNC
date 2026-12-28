// Live desktop test, about 20 seconds: a visible window, the menu bar item and the clipboard code.
// Needs no privacy approval and never touches the user's focus, pointer or clipboard; see quiet.h.
#import "../bv_mac.h"
#import "quiet.h"
#include <sys/resource.h>
#import <Carbon/Carbon.h>
#import <IOKit/IOKitLib.h>

static int g_bad;
#define CHECK(c, ...) do { bool ok_ = (c); printf(ok_ ? "ok    " : "FAIL  "); printf(__VA_ARGS__); puts(""); g_bad += !ok_; } while (0)

static BOOL quiet_key(id w, SEL s) { return YES; }

static CVPixelBufferRef picture(int w, int h, int n) {
    CVPixelBufferRef pb = NULL;
    NSDictionary *a = @{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}, (id)kCVPixelBufferMetalCompatibilityKey: @YES};
    CVPixelBufferCreate(NULL, w, h, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, (__bridge CFDictionaryRef)a, &pb);
    CVPixelBufferLockBaseAddress(pb, 0);
    for (int p = 0; p < 2; p++) {
        uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, p);
        size_t r = CVPixelBufferGetBytesPerRowOfPlane(pb, p);
        for (int j = 0; j < h >> p; j++)
            for (int i = 0; i < w; i++) y[j * r + i] = p ? 128 : (((j + n * 3) / 12 * 7919 + i / 9 * 104729) >> 4) & 3 ? 30 : 210;
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return pb;
}
static double cpu(void) {
    struct rusage r;
    getrusage(RUSAGE_SELF, &r);
    return r.ru_utime.tv_sec + r.ru_stime.tv_sec + (r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1e6;
}
// The whole Mac's GPU, so other apps count too.
static int gpu(void) {
    io_iterator_t it;
    int best = -1;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &it)) return -1;
    for (io_object_t o; (o = IOIteratorNext(it)); IOObjectRelease(o)) {
        NSDictionary *d = CFBridgingRelease(IORegistryEntryCreateCFProperty(o, CFSTR("PerformanceStatistics"), NULL, 0));
        if (d[@"Device Utilization %"]) best = [d[@"Device Utilization %"] intValue];
    }
    IOObjectRelease(it);
    return best;
}
static int cmp(const void *a, const void *b) { double x = *(double *)a, y = *(double *)b; return (x > y) - (x < y); }
static void line(const char *n, double *v, int c) {
    qsort(v, c, sizeof *v, cmp);
    printf("      %-28s p50 %6.2f  p99 %6.2f  max %6.2f ms\n", n, v[c / 2], v[c * 99 / 100], v[c - 1]);
}
static int drain(uint64_t v, uint32_t ms, uint32_t type, bv_event *hit) {
    bv_event e[64];
    int found = 0;
    uint64_t end = bvm_now_ns() + ms * 1000000ull;
    do {
        int n = bv_view_poll(v, 10, e, 64);
        for (int i = 0; i < n; i++) if (e[i].type == type) found++, *hit = e[i];
    } while (bvm_now_ns() < end);
    return found;
}
static void key(NSWindow *w, NSEventType t, NSEventModifierFlags m, unsigned short code) {
    [NSApp postEvent:[NSEvent keyEventWithType:t location:NSZeroPoint modifierFlags:m timestamp:0 windowNumber:w.windowNumber context:nil
                                    characters:@"x" charactersIgnoringModifiers:@"x" isARepeat:NO keyCode:code] atStart:NO];
}

static void window_test(void) {
    uint64_t v = 0;
    pid_t front = NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;
    bv_view_config c = {.width = 960, .height = 540, .codec = BV_CODEC_HEVC};
    int32_t r = bv_view_open(&c, (const uint8_t *)"BloodVNC test", 13, &v);
    uint8_t m[256];
    int32_t mn = r < 0 ? bv_last_error(m, sizeof m) : 0;
    CHECK(!r, "window opens %.*s", mn, m);
    if (r) return;
    bv_event e = {0};
    drain(v, 600, 0, &e);
    NSWindow *w = nil;
    for (NSWindow *x in NSApp.windows) if ([x.title isEqualToString:@"BloodVNC test"]) w = x;
    CHECK(w.isVisible && (w.occlusionState & NSWindowOcclusionStateVisible), "it is visible on the desktop, scale %.0f", w.backingScaleFactor);

    double base = 0;
    for (int i = 0; i < 10; i++) base += gpu(), usleep(100000);
    enum { W = 2560, H = 1440, N = 300 };
    BVEncoder *enc = [[BVEncoder alloc] initWithWidth:W height:H codec:BV_CODEC_HEVC fps:60 kbps:0];
    CVPixelBufferRef src[16];
    for (int i = 0; i < 16; i++) src[i] = picture(W, H, i);
    static double lat[N];
    int shown = 0, gn = 0;
    double busy = 0, c0 = cpu(), spent = 0;
    int on0 = g_onscreen, never0 = g_never;
    uint64_t t0 = bvm_now_ns();
    for (int i = 0; i < N; i++) @autoreleasepool {
        uint64_t due = t0 + i * 16666667ull, now = bvm_now_ns();
        if (due > now) bv_view_poll(v, (uint32_t)((due - now) / 1000000), &e, 1);
        bv_frame f = {0};
        double k = cpu();
        NSData *d = [enc encode:src[i % 16] info:&f];
        spent += cpu() - k;
        int was = g_onscreen;
        double at = CACurrentMediaTime();
        if (bv_view_submit(v, &f, d.bytes, d.length)) { CHECK(false, "frame %d refused", i); break; }
        for (int q = 0; q < 200 && g_onscreen == was; q++) usleep(200);
        if (g_onscreen > was) lat[shown++] = (g_presented - at) * 1e3;
        if (i % 20 == 0) busy += gpu(), gn++;
    }
    double secs = (bvm_now_ns() - t0) / 1e9;
    CHECK(shown > N * 9 / 10, "HEVC 2560x1440, one frame at a time: %d of %d frames seen reaching the display (%d on screen, %d dropped) in %.1f s", shown, N,
          g_onscreen - on0, g_never - never0, secs);
    if (shown) line("submit to on the display", lat, shown);
    printf("      viewer CPU %.1f%% of a core without the test encoder; whole-Mac GPU %.0f%% before, %.0f%% during\n", 100 * (cpu() - c0 - spent) / secs,
           base / 10, busy / gn);
    c0 = cpu();
    drain(v, 5000, 0, &e);
    struct task_vm_info vm;
    mach_msg_type_number_t cnt = TASK_VM_INFO_COUNT;
    task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &cnt);
    printf("      still picture for 5 s: CPU %.2f%% of a core, memory %.0f MB including test pictures\n", 100 * (cpu() - c0) / 5, vm.phys_footprint / 1048576.0);

    e = (bv_event){0};
    [w setContentSize:NSMakeSize(800, 450)];
    CHECK(drain(v, 300, BV_EV_RESIZE, &e) && e.a == (int)(800 * w.backingScaleFactor), "resizing reports %dx%d pixels, scale %d", e.a, e.b, e.c);

    // Events posted only to this process, with the window told it has focus.
    CHECK(NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier == front || !w.isKeyWindow, "the user's app kept focus");
    IMP old = method_setImplementation(class_getInstanceMethod(NSWindow.class, @selector(isKeyWindow)), (IMP)quiet_key);
    key(w, NSEventTypeKeyDown, 0, kVK_ANSI_A);
    CHECK(drain(v, 100, BV_EV_INPUT, &e) && e.input.type == BV_IN_KEY && e.input.code == 4 && e.input.value == 1, "A arrives as HID key 4");
    key(w, NSEventTypeKeyUp, 0, kVK_ANSI_A);
    CHECK(drain(v, 100, BV_EV_INPUT, &e) && e.input.code == 4 && !e.input.value, "and is released");
    const int hot[4] = {kVK_ANSI_B, kVK_ANSI_F, kVK_ANSI_Q, kVK_ANSI_Z};
    for (int i = 0; i < 4; i++) {
        key(w, NSEventTypeKeyDown, NSEventModifierFlagControl | NSEventModifierFlagOption | NSEventModifierFlagShift, hot[i]);
        CHECK(drain(v, 100, BV_EV_HOTKEY, &e) && e.a == i + 1, "Ctrl-Opt-Shift-%c gives hotkey %d", "BFQZ"[i], e.a);
    }
    method_setImplementation(class_getInstanceMethod(NSWindow.class, @selector(isKeyWindow)), old);

    [w performClose:nil];
    CHECK(drain(v, 300, BV_EV_CLOSE, &e), "the close button reports a close");
    CHECK(!bv_view_close(v) && !w.isVisible, "the window goes away");
    for (int i = 0; i < 16; i++) CVPixelBufferRelease(src[i]);
}

static void tray_set(const char *j) { bv_shell_tray_set((const uint8_t *)j, strlen(j)); }

int main(void) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        printf("general clipboard access setting: %ld (0 or 1 means macOS would ask)\n", (long)NSPasteboard.generalPasteboard.accessBehavior);
        quiet_on();

        CHECK(!bv_shell_tray_open((const uint8_t *)"BloodVNC", 8), "menu bar item opens");
        tray_set("{\"status\":\"idle\",\"items\":[{\"id\":1,\"text\":\"Open BloodVNC\"},{\"id\":0},{\"id\":2,\"text\":\"Quit\"}]}");
        bv_shell_tray_poll(800);
        NSStatusBarButton *b = g_item.button;
        NSRect f = b.window.frame;
        printf("      item visible %d, window %s, frame %.0f,%.0f %.0fx%.0f\n", g_item.isVisible, b.window ? b.window.className.UTF8String : "none", f.origin.x, f.origin.y,
               f.size.width, f.size.height);
        CHECK(g_item.isVisible && b.image && b.window.isVisible && f.size.width > 0, "it is in the menu bar");

        window_test();

        // The window is closed; the process and its menu bar item must still work.
        CHECK(bv_shell_tray_poll(200) == 0 && b.window.isVisible, "after the window closes the menu bar item stays");
        NSMenu *menu = g_item.menu;
        CHECK(menu.numberOfItems == 3 && menu.itemArray[1].isSeparatorItem, "its menu has %ld rows", (long)menu.numberOfItems);
        if (menu.numberOfItems) {
            [menu performActionForItemAtIndex:0];
            CHECK(bv_shell_tray_poll(100) == 1, "choosing Open BloodVNC is reported");
        }
        bv_host_presence((const uint8_t *)"Test device", 11);
        bv_shell_tray_poll(200);
        CHECK([b.title containsString:@"Test device"], "a connected device is named in the menu bar");
        bv_host_presence((const uint8_t *)"", 0);
        double c0 = cpu();
        bv_shell_tray_poll(3000);
        printf("      menu bar only, 3 s: CPU %.2f%% of a core\n", 100 * (cpu() - c0) / 3);
        CHECK(!bv_shell_tray_close(), "menu bar item closes");

        uint8_t t[64];
        const char *in = "h\xc3\xa9llo \xe2\x9c\x93";
        bv_clipboard_next(0, t, sizeof t);
        CHECK(!bv_clipboard_set((const uint8_t *)in, strlen(in)) && [[g_board stringForType:NSPasteboardTypeString] isEqualToString:@(in)], "text from the other computer lands");
        CHECK(!bv_clipboard_next(300, t, sizeof t), "and isn't sent back");
        [g_board clearContents];
        [g_board setString:@(in) forType:NSPasteboardTypeString];
        int n = bv_clipboard_next(500, t, sizeof t);
        CHECK(n == (int)strlen(in) && !memcmp(t, in, n), "copied text is picked up");
        [g_board clearContents];
        [g_board setString:@"secret" forType:NSPasteboardTypeString];
        [g_board setString:@"" forType:@"org.nspasteboard.ConcealedType"];
        CHECK(!bv_clipboard_next(500, t, sizeof t), "text marked as a password stays here");
        [g_board releaseGlobally];
        printf(g_bad ? "%d failed\n" : "all passed\n", g_bad);
    }
    return g_bad != 0;
}
