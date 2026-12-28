// Menu bar item, start at login, the login-screen service, and the clipboard.
#import "bv_mac.h"
#import <AppKit/AppKit.h>
#import <ServiceManagement/ServiceManagement.h>
#include <os/lock.h>

static NSString *const kAgentPlist = @"io.github.strnadchristopher.bloodvnc.host.plist";
static NSString *const kLoginAgent = @"/Library/LaunchAgents/io.github.strnadchristopher.bloodvnc.login.plist";

// ---- Menu bar ----

@interface BVTray : NSObject
@end
@implementation BVTray {
@public
    NSStatusItem *_item;
    int32_t _picked;
    NSString *_status, *_who, *_title;
}
- (void)pick:(NSMenuItem *)i { _picked = (int32_t)i.tag; }
- (void)refresh {
    BOOL on = _who.length || [_status isEqualToString:@"connected"];
    BOOL attention = [_status isEqualToString:@"attention"];
    NSImage *img = attention ? nil : [NSImage imageNamed:on ? @"TrayConnectedTemplate" : @"TrayIdleTemplate"];
    // Our own pictures live in the app bundle; a bare program uses the system's.
    if (!img) img = [NSImage imageWithSystemSymbolName:attention ? @"exclamationmark.triangle" : on ? @"display.and.arrow.down" : @"display" accessibilityDescription:nil];
    img.accessibilityDescription = _title;
    img.template = YES;
    _item.button.image = img;
    _item.button.imagePosition = NSImageLeading;
    _item.button.title = _who.length ? [@" " stringByAppendingString:_who] : @"";
    _item.button.toolTip = _who.length ? [NSString stringWithFormat:@"%@ is connected", _who] : _title;
}
@end

static BVTray *g_tray;

static void on_main(dispatch_block_t b) {
    if (NSThread.isMainThread) b();
    else dispatch_async(dispatch_get_main_queue(), b);
}

void bvm_tray_presence(NSString *who) {
    on_main(^{
        if (!g_tray) return;
        g_tray->_who = who;
        [g_tray refresh];
    });
}

int32_t bv_shell_tray_open(const uint8_t *title, size_t len) {
    @autoreleasepool {
        if (!NSThread.isMainThread) return bvm_fail(BV_E_INVALID, @"open the menu bar item on the main thread");
        if (g_tray) return 0;
        [NSApplication sharedApplication];
        NSApp.activationPolicy = NSApplicationActivationPolicyAccessory;  // menu bar only, no Dock icon
        [NSApp finishLaunching];
        BVTray *t = [BVTray new];
        t->_title = [[NSString alloc] initWithBytes:title length:len encoding:NSUTF8StringEncoding] ?: @"BloodVNC";
        t->_status = @"idle";
        t->_item = [NSStatusBar.systemStatusBar statusItemWithLength:NSVariableStatusItemLength];
        if (!t->_item) return bvm_fail(BV_E_UNSUPPORTED, @"no menu bar in this session");
        t->_item.menu = [NSMenu new];
        t->_item.menu.autoenablesItems = NO;
        g_tray = t;
        [t refresh];
        return 0;
    }
}

int32_t bv_shell_tray_set(const uint8_t *json, size_t len) {
    @autoreleasepool {
        NSDictionary *d = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:json length:len] options:0 error:nil];
        if (![d isKindOfClass:NSDictionary.class] || ![d[@"items"] isKindOfClass:NSArray.class]) return bvm_fail(BV_E_INVALID, @"bad menu");
        on_main(^{
            if (!g_tray) return;
            NSMenu *m = g_tray->_item.menu;
            [m removeAllItems];
            for (NSDictionary *i in d[@"items"]) {
                NSInteger tag = [i[@"id"] integerValue];
                if (!tag) { [m addItem:NSMenuItem.separatorItem]; continue; }
                NSMenuItem *mi = [[NSMenuItem alloc] initWithTitle:[i[@"text"] description] ?: @"" action:@selector(pick:) keyEquivalent:@""];
                mi.target = g_tray;
                mi.tag = tag;
                mi.enabled = i[@"enabled"] ? [i[@"enabled"] boolValue] : YES;
                mi.state = [i[@"checked"] boolValue] ? NSControlStateValueOn : NSControlStateValueOff;
                [m addItem:mi];
            }
            g_tray->_status = [d[@"status"] description] ?: @"idle";
            [g_tray refresh];
        });
        return 0;
    }
}

int32_t bv_shell_tray_poll(uint32_t ms) {
    @autoreleasepool {
        if (!g_tray) return bvm_fail(BV_E_GONE, @"the menu bar item is closed");
        NSDate *until = [NSDate dateWithTimeIntervalSinceNow:ms / 1000.0];
        while (!g_tray->_picked) {
            NSEvent *e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:until inMode:NSDefaultRunLoopMode dequeue:YES];
            if (!e) break;
            [NSApp sendEvent:e];
        }
        int32_t p = g_tray->_picked;
        g_tray->_picked = 0;
        return p;
    }
}

int32_t bv_shell_tray_close(void) {
    @autoreleasepool {
        if (g_tray) [NSStatusBar.systemStatusBar removeStatusItem:g_tray->_item];
        g_tray = nil;
        return 0;
    }
}

// ---- Start at login: a launch agent inside the app bundle ----

int32_t bv_shell_autostart(int32_t action) {
    @autoreleasepool {
        if (!NSBundle.mainBundle.bundleIdentifier) return action ? bvm_fail(BV_E_UNSUPPORTED, @"start at login needs the app bundle") : 0;
        SMAppService *s = [SMAppService agentServiceWithPlistName:kAgentPlist];
        NSError *e = nil;
        if (action == 1 && s.status != SMAppServiceStatusEnabled && ![s registerAndReturnError:&e])
            return bvm_fail(s.status == SMAppServiceStatusRequiresApproval ? BV_E_PERMISSION : BV_E_FAIL, @"start at login: %@", e.localizedDescription);
        if (action == 2 && s.status != SMAppServiceStatusNotRegistered && ![s unregisterAndReturnError:&e])
            return bvm_fail(BV_E_FAIL, @"start at login: %@", e.localizedDescription);
        return s.status == SMAppServiceStatusEnabled;
    }
}

// ---- Login-screen service ----
// A launch agent limited to the login window, which macOS runs there as root. It is a second copy of
// the host with its own keys; it exits when someone logs in and that person's own host takes over.

int32_t bv_shell_service(int32_t action) {
    @autoreleasepool {
        NSString *script = [NSBundle.mainBundle pathForResource:@"login-service" ofType:@"sh"];
        if (action == 1 || action == 2) {
            if (!script) return bvm_fail(BV_E_UNSUPPORTED, @"the login service needs the app bundle");
            // macOS asks for an administrator itself; we never see the password.
            NSString *src = [NSString stringWithFormat:@"do shell script (quoted form of \"%@\") & \" %@ %u\" with administrator privileges",
                             [[script stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"] stringByReplacingOccurrencesOfString:@"\"" withString:@"\\\""],
                             action == 1 ? @"install" : @"remove", getuid()];
            NSDictionary *err = nil;
            if (![[[NSAppleScript alloc] initWithSource:src] executeAndReturnError:&err])
                return bvm_fail([err[NSAppleScriptErrorNumber] intValue] == -128 ? BV_E_PERMISSION : BV_E_FAIL, @"login service: %@", err[NSAppleScriptErrorMessage]);
        }
        return [NSFileManager.defaultManager fileExistsAtPath:kLoginAgent] ? 1 : 0;
    }
}

// ---- Clipboard ----

static os_unfair_lock g_clip_mu = OS_UNFAIR_LOCK_INIT;
static NSInteger g_clip_seen = -1;

int32_t bv_clipboard_next(uint32_t timeout_ms, uint8_t *buf, size_t cap) {
    uint64_t end = bvm_now_ns() + (uint64_t)timeout_ms * 1000000;
    for (;;) {
        @autoreleasepool {
            NSPasteboard *pb = NSPasteboard.generalPasteboard;
            os_unfair_lock_lock(&g_clip_mu);
            NSInteger c = pb.changeCount;
            if (g_clip_seen < 0) g_clip_seen = c;  // what was copied before connecting stays private
            BOOL changed = c != g_clip_seen;
            os_unfair_lock_unlock(&g_clip_mu);
            if (changed) {
                // Password managers mark what they copy; that never leaves this Mac.
                BOOL secret = [pb availableTypeFromArray:@[@"org.nspasteboard.ConcealedType", @"org.nspasteboard.TransientType"]] != nil;
                NSString *s = secret ? nil : [pb stringForType:NSPasteboardTypeString];
                int32_t n = s.length ? bvm_put(s, buf, cap) : 0;
                if (n == BV_E_SPACE) return bvm_fail(BV_E_SPACE, @"clipboard text is too long");
                os_unfair_lock_lock(&g_clip_mu);
                g_clip_seen = c;
                os_unfair_lock_unlock(&g_clip_mu);
                if (n) return n;
            }
        }
        uint64_t now = bvm_now_ns();
        if (now >= end) return 0;
        [NSThread sleepForTimeInterval:MIN(0.25, (end - now) / 1e9)];  // macOS has no change notification
    }
}

int32_t bv_clipboard_set(const uint8_t *text, size_t len) {
    @autoreleasepool {
        NSString *s = [[NSString alloc] initWithBytes:text length:len encoding:NSUTF8StringEncoding];
        if (!s) return bvm_fail(BV_E_INVALID, @"clipboard text isn't UTF-8");
        NSPasteboard *pb = NSPasteboard.generalPasteboard;
        os_unfair_lock_lock(&g_clip_mu);
        [pb clearContents];
        BOOL ok = [pb setString:s forType:NSPasteboardTypeString];
        g_clip_seen = pb.changeCount;
        os_unfair_lock_unlock(&g_clip_mu);
        return ok ? 0 : bvm_fail(BV_E_FAIL, @"couldn't set the clipboard");
    }
}
