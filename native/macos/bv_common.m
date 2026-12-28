#import "bv_mac.h"
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>

static NSString *const kErrKey = @"bloodvnc.error";

int32_t bvm_fail(int32_t code, NSString *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    NSThread.currentThread.threadDictionary[kErrKey] = [[NSString alloc] initWithFormat:fmt arguments:ap];
    va_end(ap);
    return code;
}

int32_t bvm_put(NSString *s, uint8_t *buf, size_t cap) {
    NSData *d = [s dataUsingEncoding:NSUTF8StringEncoding];
    if (d.length > cap || d.length > INT32_MAX) return BV_E_SPACE;
    if (d.length) memcpy(buf, d.bytes, d.length);
    return (int32_t)d.length;
}

uint64_t bvm_now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

int32_t bv_last_error(uint8_t *buf, size_t cap) {
    @autoreleasepool { return bvm_put(NSThread.currentThread.threadDictionary[kErrKey] ?: @"", buf, cap); }
}

int32_t bv_abi_version(void) { return BV_ABI_VERSION; }

static NSMutableDictionary<NSNumber *, id> *g_handles;
static uint64_t g_next_handle = 1;
static pthread_mutex_t g_handle_mu = PTHREAD_MUTEX_INITIALIZER;

uint64_t bvm_handle_add(id obj) {
    pthread_mutex_lock(&g_handle_mu);
    if (!g_handles) g_handles = [NSMutableDictionary new];
    uint64_t h = g_next_handle++;
    g_handles[@(h)] = obj;
    pthread_mutex_unlock(&g_handle_mu);
    return h;
}

id bvm_handle_get(uint64_t h, Class cls) {
    pthread_mutex_lock(&g_handle_mu);
    id obj = g_handles[@(h)];
    pthread_mutex_unlock(&g_handle_mu);
    return [obj isKindOfClass:cls] ? obj : nil;
}

void bvm_handle_drop(uint64_t h) {
    pthread_mutex_lock(&g_handle_mu);
    id obj = g_handles[@(h)];
    [g_handles removeObjectForKey:@(h)];
    pthread_mutex_unlock(&g_handle_mu);
    (void)obj;  // released outside the lock
}

int32_t bv_shell_data_dir(uint8_t *buf, size_t cap) {
    @autoreleasepool {
        NSString *base = getuid() == 0 ? @"/Library/Application Support"
                                       : [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support"];
        NSString *dir = [base stringByAppendingPathComponent:@"BloodVNC"];
        // The login-screen host reads its owner's folder, so a device removed there is gone here too.
        const char *owner = getuid() == 0 ? getenv("BLOODVNC_OWNER_DATA") : NULL;
        if (owner) return bvm_put(@(owner), buf, cap);
        NSError *e = nil;
        if (![NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES
                                                      attributes:@{NSFilePosixPermissions: @0700} error:&e])
            return bvm_fail(BV_E_FAIL, @"can't create the data folder: %@", e.localizedDescription);
        if (chmod(dir.fileSystemRepresentation, 0700)) return bvm_fail(BV_E_FAIL, @"can't make the data folder private");
        return bvm_put(dir, buf, cap);
    }
}

// Index is the HID usage, value the virtual key code.
static const uint8_t kKeys[] = {
    [4] = 0,    [5] = 11,   [6] = 8,    [7] = 2,    [8] = 14,   [9] = 3,    [10] = 5,   [11] = 4,   [12] = 34,
    [13] = 38,  [14] = 40,  [15] = 37,  [16] = 46,  [17] = 45,  [18] = 31,  [19] = 35,  [20] = 12,  [21] = 15,
    [22] = 1,   [23] = 17,  [24] = 32,  [25] = 9,   [26] = 13,  [27] = 7,   [28] = 16,  [29] = 6,   [30] = 18,
    [31] = 19,  [32] = 20,  [33] = 21,  [34] = 23,  [35] = 22,  [36] = 26,  [37] = 28,  [38] = 25,  [39] = 29,
    [40] = 36,  [41] = 53,  [42] = 51,  [43] = 48,  [44] = 49,  [45] = 27,  [46] = 24,  [47] = 33,  [48] = 30,
    [49] = 42,  [50] = 42,  [51] = 41,  [52] = 39,  [53] = 50,  [54] = 43,  [55] = 47,  [56] = 44,  [57] = 57,
    [58] = 122, [59] = 120, [60] = 99,  [61] = 118, [62] = 96,  [63] = 97,  [64] = 98,  [65] = 100, [66] = 101,
    [67] = 109, [68] = 103, [69] = 111, [70] = 105, [71] = 107, [72] = 113, [73] = 114, [74] = 115, [75] = 116,
    [76] = 117, [77] = 119, [78] = 121, [79] = 124, [80] = 123, [81] = 125, [82] = 126, [83] = 71,  [84] = 75,
    [85] = 67,  [86] = 78,  [87] = 69,  [88] = 76,  [89] = 83,  [90] = 84,  [91] = 85,  [92] = 86,  [93] = 87,
    [94] = 88,  [95] = 89,  [96] = 91,  [97] = 92,  [98] = 82,  [99] = 65,  [100] = 10, [101] = 110, [103] = 81,
    [104] = 105, [105] = 107, [106] = 113, [107] = 106, [108] = 64, [109] = 79, [110] = 80, [111] = 90,
    [127] = 74, [128] = 72, [129] = 73, [135] = 94, [137] = 93, [144] = 104, [145] = 102,
    [224] = 59, [225] = 56, [226] = 58, [227] = 55, [228] = 62, [229] = 60, [230] = 61, [231] = 54,
};

uint16_t bvm_hid_to_mac(uint32_t usage) {
    if (usage >= sizeof kKeys) return 0xFFFF;
    return kKeys[usage] || usage == 4 ? kKeys[usage] : 0xFFFF;
}

uint32_t bvm_mac_to_hid(uint16_t key) {
    static uint8_t rev[128];
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        // Downwards, so the lowest usage wins where two share a key; F13-F15 prefer their own names.
        for (int u = sizeof kKeys - 1; u >= 4; u--)
            if (kKeys[u] || u == 4) rev[kKeys[u]] = (uint8_t)u;
        for (int u = 104; u <= 106; u++) rev[kKeys[u]] = (uint8_t)u;
    });
    return key < 128 && rev[key] ? rev[key] : 0xFFFF;
}
