/* Blood's UI asks for a graphics device without saying what it needs. If the driver misses any one of WebGPU's default
 * limits, as a Raspberry Pi's does by one, wgpu-native then allows only 4 storage buffers where the UI uses 6, and nothing
 * is drawn. This asks for all the driver has. window.sh links it in with --wrap.
 * Remove it once Blood does this itself: https://github.com/anomalyco/blood/issues/11934 */
#include <webgpu/webgpu.h>
WGPUFuture __real_wgpuAdapterRequestDevice(WGPUAdapter a, const WGPUDeviceDescriptor *d, WGPURequestDeviceCallbackInfo cb);
WGPUFuture __wrap_wgpuAdapterRequestDevice(WGPUAdapter a, const WGPUDeviceDescriptor *d, WGPURequestDeviceCallbackInfo cb) {
  WGPULimits all = WGPU_LIMITS_INIT;
  if (!d || !d->requiredLimits || wgpuAdapterGetLimits(a, &all) != WGPUStatus_Success) return __real_wgpuAdapterRequestDevice(a, d, cb);
  all.nextInChain = d->requiredLimits->nextInChain;
  all.maxTextureDimension2D = d->requiredLimits->maxTextureDimension2D; /* the only one the UI sets */
  WGPUDeviceDescriptor with = *d;
  with.requiredLimits = &all;
  return __real_wgpuAdapterRequestDevice(a, &with, cb);
}
