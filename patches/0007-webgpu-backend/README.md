# WebGPU GPU backend for the browser

Adds a WebGPU driver for the SDL GPU API on Emscripten, because stock SDL has no GPU backend there. It is the backend from [XDL_wgpu](https://github.com/stanoddly/XDL_wgpu), based on the original by [The Stickmahn](https://github.com/TheeStickmahn/SDL_wgpu). In XDL it builds into the SDL library, so an app links no separate library.

The driver name is `webgpu`, and `SDL_HINT_GPU_DRIVER` works as usual. Shaders are WGSL:

```c
#include <SDL3/SDL.h>
#include <XDL/XDL.h>

SDL_GPUDevice *device = SDL_CreateGPUDevice(XDL_GPU_SHADERFORMAT_WGSL, debug, NULL);
SDL_GPUShaderCreateInfo info = { .code = wgsl_source, .code_size = wgsl_size, .format = XDL_GPU_SHADERFORMAT_WGSL, .entrypoint = "main", ... };
```

Bindings that cannot include the header define the bit themselves: `1u << 6`. The bit, the property names and their strings are in `XDL/XDL.h`.

The GPU render driver stays off on Emscripten, because the backend has no renderer shaders and, without asyncify, creating the render driver's device can hang instead of falling back.

## Sampling textures

A texture binding declared `texture_*<f32>` takes its sample type from the texture bound at draw time. For example, a shadow map declared `texture_2d<f32>` and bound to a `D32_FLOAT` texture needs a sampler with nearest filtering and no comparison. The same holds for the 16-bit unorm and snorm formats, such as `R16_UNORM`, and for the 32-bit float formats on a device without `float32-filterable`. With any other sampler, the draw or dispatch is skipped, and `SDL_GetError()` names the bindings and the format, such as `@group(2) @binding(1) needs a nearest, non-comparison sampler for depth32float at @binding(0)`. A binding declared `texture_depth_*` takes comparison samplers as before.

WebGPU fixes sample types in the pipeline, so `SDL_CreateGPUGraphicsPipeline` and `SDL_CreateGPUComputePipeline` only keep the description. The backend creates the WebGPU pipeline at the first draw or dispatch that uses it, and one more for each new set of slots with unfilterable textures. WebGPU reports an error in the description at that draw. A blit from an unfilterable texture samples with a nearest sampler, even when it asks for linear filtering.

The 16-bit unorm and snorm formats need the `texture-formats-tier1` feature. With it, they can be sampled.

A sampler's `max_lod` limits the levels it reads, as on the other backends. For example, a sampler with `max_lod = 0` reads only level 0 of a texture with mips. The original backend read every level when `max_lod` was 0.

## Blocking calls

WebGPU is asynchronous. The adapter and device requests, `SDL_WaitForGPUFences`, `SDL_WaitForGPUIdle` and `SDL_WaitAndAcquireGPUSwapchainTexture` spin on `SDL_DelayNS`, which yields to the browser only under `-sASYNCIFY` or `-sJSPI`. Without one of those, they never return.

An app that cannot use them, such as one on the .NET browser runtime, must not block:

1. Get the `WGPUInstance`, `WGPUAdapter` and `WGPUDevice` itself, asynchronously, and pass all three to `SDL_CreateGPUDeviceWithProperties()` with the `XDL_PROP_GPU_DEVICE_CREATE_WEBGPU_*` properties and `XDL_PROP_GPU_DEVICE_CREATE_SHADERS_WGSL_BOOLEAN`. The device must have the `depth-clip-control` and `indirect-first-instance` features, unless `SDL_PROP_GPU_DEVICE_CREATE_FEATURE_DEPTH_CLAMPING_BOOLEAN` and `SDL_PROP_GPU_DEVICE_CREATE_FEATURE_INDIRECT_DRAW_FIRST_INSTANCE_BOOLEAN` are false. Otherwise creating the SDL device fails.
2. Per frame, use only `SDL_AcquireGPUSwapchainTexture()` and `SDL_QueryGPUFence()`.

## Device name and device loss

`SDL_PROP_GPU_DEVICE_NAME_STRING` holds the adapter's description. Browsers often leave the description empty for privacy, so the name then joins the adapter's vendor, architecture and device, such as `amd rdna-4`. It stays unset when all of them are empty. WebGPU reports no driver, so the driver properties stay unset.

An adopted device gets no device-lost callback, because WebGPU takes that callback only when it creates a device. The backend watches the JavaScript device's `lost` promise instead. After the loss, `SDL_AcquireGPUCommandBuffer` fails with "WebGPU device has been lost", as it does for a device SDL created. For an adopted device, SDL does not log the reason; read it from `device.lost` in the page.

## Linking

`SDL3::SDL3-static` carries `--use-port=emdawnwebgpu` in its link interface. An app that links the archive directly must pass that flag itself, or link the prebuilt `emdawnwebgpu.a` and JavaScript libraries of the browser zip instead, as a .NET app does (see the [README](../../README.md#browser)). The port compiles into the Emscripten cache at link time, so it needs a writable cache.

## Testing

`tests/webgpu` runs in headless Chromium. It needs the .NET 11 `wasm-tools` workload or your own Emscripten 6.0.3, plus Node.js and a Chromium:

```sh
tools/apply.sh
source tools/emsdk-env.sh
emcmake cmake -S tests/webgpu -B build/webgpu-test -DCMAKE_BUILD_TYPE=Release
cmake --build build/webgpu-test --parallel
tests/webgpu/run-test.sh
```

It prints `GPU driver 0: webgpu`, passes its readbacks, submits its frames, and ends with `XDL WebGPU test PASSED`. It also adopts a device that the page requested, checks its name, and destroys it in the page to check that SDL notices the loss.

The script runs the page twice. The second run hides `float32-filterable` and the `texture-formats` tiers from the adapter, so the test also covers a device without them. Both runs sample depth, 32-bit float and, where supported, 16-bit unorm and snorm textures, check that a draw or dispatch with a wrong sampler is skipped while the next one runs, and must pass.

The test also generates mipmaps for a 4 × 1 texture, whose smaller levels have a height of 1, and for a 2 × 2 sRGB texture, which must average in linear light. It checks that a sampler with `max_lod = 0` reads only level 0.
