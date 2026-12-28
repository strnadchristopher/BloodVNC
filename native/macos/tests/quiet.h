// Lets a test open real windows on a Mac someone is using: never takes focus, ignores the real pointer,
// and swaps the general clipboard for a private one. Also records when each frame reached the screen.
#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>
#include <stdatomic.h>

static _Atomic int g_onscreen, g_never;  // frames that reached the display, and that were dropped before it
static double g_presented;               // when the last one did
static NSPasteboard *g_board;
static IMP g_drawable, g_status;
static NSStatusItem *g_item;  // the menu bar item the library made

static void quiet_front(NSWindow *w, SEL s, id sender) {
    w.ignoresMouseEvents = YES;
    [w setFrameOrigin:NSMakePoint(NSMaxX(w.screen.visibleFrame) - w.frame.size.width - 12, NSMinY(w.screen.visibleFrame) + 12)];
    [w orderFrontRegardless];
}
static void quiet_activate(id app, SEL s, BOOL b) {}
static BOOL quiet_policy(id app, SEL s, NSInteger p) { return YES; }
static NSPasteboard *quiet_board(id cls, SEL s) { return g_board; }
static id quiet_drawable(CAMetalLayer *l, SEL s) {
    id<CAMetalDrawable> d = ((id (*)(id, SEL))g_drawable)(l, s);
    [d addPresentedHandler:^(id<MTLDrawable> x) {
        if (x.presentedTime > 0) g_presented = x.presentedTime, g_onscreen++;
        else g_never++;
    }];
    return d;
}
static NSStatusItem *quiet_status(NSStatusBar *b, SEL s, CGFloat n) {
    return g_item = ((NSStatusItem *(*)(id, SEL, CGFloat))g_status)(b, s, n);
}
static void quiet_on(void) {
    [NSApplication sharedApplication];
    NSApp.activationPolicy = NSApplicationActivationPolicyAccessory;
    g_board = [NSPasteboard pasteboardWithUniqueName];
    method_setImplementation(class_getInstanceMethod(NSWindow.class, @selector(makeKeyAndOrderFront:)), (IMP)quiet_front);
    method_setImplementation(class_getInstanceMethod(NSApplication.class, @selector(activateIgnoringOtherApps:)), (IMP)quiet_activate);
    method_setImplementation(class_getInstanceMethod(NSApplication.class, @selector(setActivationPolicy:)), (IMP)quiet_policy);
    method_setImplementation(class_getClassMethod(NSPasteboard.class, @selector(generalPasteboard)), (IMP)quiet_board);
    g_status = method_setImplementation(class_getInstanceMethod(NSStatusBar.class, @selector(statusItemWithLength:)), (IMP)quiet_status);
    g_drawable = method_setImplementation(class_getInstanceMethod(CAMetalLayer.class, @selector(nextDrawable)), (IMP)quiet_drawable);
}
