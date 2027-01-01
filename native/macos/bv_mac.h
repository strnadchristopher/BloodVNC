// Shared internals of the macOS native library. Blood never sees this header.
#pragma once
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#include "../include/bloodvnc.h"

// Records the calling thread's error text and returns code.
int32_t bvm_fail(int32_t code, NSString *fmt, ...) NS_FORMAT_FUNCTION(2, 3);
int32_t bvm_put(NSString *s, uint8_t *buf, size_t cap);
uint64_t bvm_now_ns(void);  // same clock as mach_absolute_time, in ns

// Handle table: Blood holds a number, never a pointer.
uint64_t bvm_handle_add(id obj);
id bvm_handle_get(uint64_t h, Class cls);
void bvm_handle_drop(uint64_t h);

// USB HID page 7 usage <-> macOS virtual key code. 0xFFFF when there is none.
uint16_t bvm_hid_to_mac(uint32_t usage);
uint32_t bvm_mac_to_hid(uint16_t key);

// The menu bar item shows who is connected; empty clears it. Main thread not required.
void bvm_tray_presence(NSString *who);

// Hardware encoder, one frame in flight. Not thread safe except recover and tune.
@interface BVEncoder : NSObject
- (instancetype)initWithWidth:(uint32_t)w height:(uint32_t)h codec:(uint32_t)codec fps:(uint32_t)fps kbps:(uint32_t)kbps;
// Annex B bytes, or nil with the error recorded. Fills codec, id, size, flags and reference in info.
- (NSData *)encode:(CVPixelBufferRef)pixels info:(bv_frame *)info;
- (void)recoverFrom:(uint64_t)lastGood;
- (void)tuneKbps:(uint32_t)kbps fps:(uint32_t)fps;
- (void)invalidate;
@property(nonatomic) uint64_t nextId;
@end

void bvm_av1_failed(void);  // from now on, AV1 isn't offered

// Hardware decoder. Returns a retained 4:2:0 pixel buffer, or NULL with *status set to a BV_E_* code.
@interface BVDecoder : NSObject
- (CVPixelBufferRef)decode:(const uint8_t *)data length:(size_t)len info:(const bv_frame *)info status:(int32_t *)status CF_RETURNS_RETAINED;
@property(nonatomic, readonly) BOOL hardware;
- (void)invalidate;
@end
