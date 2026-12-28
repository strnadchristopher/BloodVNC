// Puts the packaged app's own menu bar item up for a second and saves what it and the Dock icon look like.
// It draws its own window, so it needs no Screen Recording approval.   icons APP OUTPUT-DIR
#import "../bv_mac.h"
#import "quiet.h"

static NSString *g_app, *g_out;
static NSBundle *packaged(id cls, SEL s) { return [NSBundle bundleWithPath:g_app]; }
static id named(id cls, SEL s, NSString *n) { return [[NSBundle bundleWithPath:g_app] imageForResource:n]; }
static void save(NSBitmapImageRep *r, NSString *name) {
    BOOL ok = [[r representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:[g_out stringByAppendingPathComponent:name] atomically:YES];
    printf("%s %ldx%ld %s\n", name.UTF8String, r.pixelsWide, r.pixelsHigh, ok ? "saved" : "FAILED");
}
static void item(const char *status) {
    char j[128];
    snprintf(j, sizeof j, "{\"status\":\"%s\",\"items\":[{\"id\":1,\"text\":\"Open BloodVNC\"}]}", status);
    bv_shell_tray_set((const uint8_t *)j, strlen(j));
    bv_shell_tray_poll(700);
    NSStatusBarButton *b = g_item.button;
    NSRect f = b.window.frame;
    printf("%s: picture %s, template %d, %.0fx%.0f pt, in the menu bar %d at %.0f,%.0f, scale %.0f\n", status, b.image.name.UTF8String ?: "from the bundle", b.image.isTemplate,
           b.image.size.width, b.image.size.height, b.window.isVisible, f.origin.x, f.origin.y, b.window.backingScaleFactor);
    NSBitmapImageRep *r = [b bitmapImageRepForCachingDisplayInRect:b.bounds];
    [b cacheDisplayInRect:b.bounds toBitmapImageRep:r];
    save(r, [NSString stringWithFormat:@"menubar-%s.png", status]);
}
int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 3) return 2;
        g_app = @(argv[1]), g_out = @(argv[2]);
        quiet_on();
        method_setImplementation(class_getClassMethod(NSBundle.class, @selector(mainBundle)), (IMP)packaged);
        method_setImplementation(class_getClassMethod(NSImage.class, @selector(imageNamed:)), (IMP)named);
        if (bv_shell_tray_open((const uint8_t *)"BloodVNC", 8)) return 1;
        item("idle");
        item("connected");
        bv_shell_tray_close();
        NSImage *icon = [NSWorkspace.sharedWorkspace iconForFile:g_app];  // what Finder and the Dock show
        NSBitmapImageRep *r = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL pixelsWide:256 pixelsHigh:256 bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO
                                                                 colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:0 bitsPerPixel:0];
        NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithBitmapImageRep:r];
        [icon drawInRect:NSMakeRect(0, 0, 256, 256)];
        save(r, @"dock-icon.png");
    }
    return 0;
}
