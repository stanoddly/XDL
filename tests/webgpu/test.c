/*
  XDL
  Copyright (C) 2026 Stan (stanoddly)

  This software is provided 'as-is', without any express or implied
  warranty.  In no event will the authors be held liable for any damages
  arising from the use of this software.

  Permission is granted to anyone to use this software for any purpose,
  including commercial applications, and to alter it and redistribute it
  freely, subject to the following restrictions:

  1. The origin of this software must not be misrepresented; you must not
     claim that you wrote the original software. If you use this software
     in a product, an acknowledgment in the product documentation would be
     appreciated but is not required.
  2. Altered source versions must be plainly marked as such, and must not be
     misrepresented as being the original software.
  3. This notice may not be removed or altered from any source distribution.
*/
// Smoke test for the WebGPU backend in XDL: uses only public headers and links only SDL3.a.
#define SDL_MAIN_USE_CALLBACKS 1
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <XDL/XDL.h>
#include <emscripten.h>
#include <webgpu/webgpu.h>

#define TEST_WIDTH 64
#define TEST_HEIGHT 4
#define NARROW_WIDTH 5
#define NARROW_HEIGHT 3
// Enough warm-up frames to fill the backend's pools with its default of 2 frames in flight.
#define WARM_UP_FRAMES 4
#define COUNTED_FRAMES 3
#define FRAMES_TO_SUBMIT (WARM_UP_FRAMES + COUNTED_FRAMES)

typedef struct AppState
{
    SDL_Window *window;
    SDL_GPUDevice *device;
    int frames_submitted;
    int futures_after_init;
    int presented_frame_allocations;
    SDL_GPUTexture *frame_source;
} AppState;

static SDL_malloc_func original_malloc;
static SDL_calloc_func original_calloc;
static SDL_realloc_func original_realloc;
static bool counting_allocations;
static int allocation_count;

static void *SDLCALL CountingMalloc(size_t size)
{
    allocation_count += counting_allocations;
    return original_malloc(size);
}

static void *SDLCALL CountingCalloc(size_t nmemb, size_t size)
{
    allocation_count += counting_allocations;
    return original_calloc(nmemb, size);
}

static void *SDLCALL CountingRealloc(void *mem, size_t size)
{
    allocation_count += counting_allocations;
    return original_realloc(mem, size);
}

// Promises emdawnwebgpu keeps for futures under Asyncify; each one the backend does not drop stays for the life of the page.
static int CountTrackedFutures(void)
{
    return EM_ASM_INT({ return Object.keys(WebGPU.Internals.futures).length; });
}

// Bind group and pipeline layouts emdawnwebgpu tracks; each one the backend does not release stays for the life of the page.
static int CountLiveLayouts(void)
{
    return EM_ASM_INT({ return Object.values(WebGPU.Internals.jsObjects).filter(o => o instanceof GPUBindGroupLayout || o instanceof GPUPipelineLayout).length; });
}

static int CountLivePipelines(void)
{
    return EM_ASM_INT({ return Object.values(WebGPU.Internals.jsObjects).filter(o => o instanceof GPURenderPipeline || o instanceof GPUComputePipeline).length; });
}

static int CountLiveResources(void)
{
    return EM_ASM_INT({
        return Object.values(WebGPU.Internals.jsObjects).filter(o => o instanceof GPURenderPipeline || o instanceof GPUComputePipeline || o instanceof GPUTexture || o instanceof GPUBuffer || o instanceof GPUSampler).length;
    });
}

static Uint32 BytesPerPixel(SDL_GPUTextureFormat format)
{
    return format == SDL_GPU_TEXTUREFORMAT_R8_UNORM ? 1 : 4;
}

// Clears a width x height texture to (1, 0.5, 0.25, 1) and downloads it to out_pixels + offset, tightly packed.
static bool ClearAndDownload(SDL_GPUDevice *device, SDL_GPUTextureFormat format, Uint32 width, Uint32 height, Uint32 offset, Uint8 *out_pixels)
{
    SDL_GPUTextureCreateInfo texture_info = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = format,
        .usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
        .width = width,
        .height = height,
        .layer_count_or_depth = 1,
        .num_levels = 1,
    };
    SDL_GPUTexture *texture = SDL_CreateGPUTexture(device, &texture_info);
    if (!texture) {
        return SDL_SetError("SDL_CreateGPUTexture: %s", SDL_GetError());
    }

    Uint32 byte_count = offset + width * height * BytesPerPixel(format);
    SDL_GPUTransferBufferCreateInfo transfer_info = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = byte_count };
    SDL_GPUTransferBuffer *transfer = SDL_CreateGPUTransferBuffer(device, &transfer_info);
    if (!transfer) {
        return SDL_SetError("SDL_CreateGPUTransferBuffer: %s", SDL_GetError());
    }

    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(device);
    SDL_GPUColorTargetInfo color_target = {
        .texture = texture,
        .clear_color = { 1.0f, 0.5f, 0.25f, 1.0f },
        .load_op = SDL_GPU_LOADOP_CLEAR,
        .store_op = SDL_GPU_STOREOP_STORE,
    };
    SDL_GPURenderPass *render_pass = SDL_BeginGPURenderPass(cmd, &color_target, 1, NULL);
    SDL_EndGPURenderPass(render_pass);

    SDL_GPUCopyPass *copy_pass = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureRegion region = { .texture = texture, .w = width, .h = height, .d = 1 };
    SDL_GPUTextureTransferInfo destination = { .transfer_buffer = transfer, .offset = offset };
    SDL_DownloadFromGPUTexture(copy_pass, &region, &destination);
    SDL_EndGPUCopyPass(copy_pass);

    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (!fence) {
        return SDL_SetError("SDL_SubmitGPUCommandBufferAndAcquireFence: %s", SDL_GetError());
    }
    SDL_WaitForGPUFences(device, true, &fence, 1);
    SDL_ReleaseGPUFence(device, fence);

    const Uint8 *mapped = SDL_MapGPUTransferBuffer(device, transfer, false);
    if (!mapped) {
        return SDL_SetError("SDL_MapGPUTransferBuffer: %s", SDL_GetError());
    }
    SDL_memcpy(out_pixels, mapped, byte_count);
    SDL_UnmapGPUTransferBuffer(device, transfer);

    // A second map must see the same bytes.
    mapped = SDL_MapGPUTransferBuffer(device, transfer, false);
    if (!mapped || SDL_memcmp(out_pixels, mapped, byte_count) != 0) {
        return SDL_SetError("second map differs from the first");
    }
    SDL_UnmapGPUTransferBuffer(device, transfer);

    SDL_ReleaseGPUTransferBuffer(device, transfer);
    SDL_ReleaseGPUTexture(device, texture);
    return true;
}

// Uploads a width x height x depth RGBA8 3D texture from a transfer buffer whose slices are rows_per_layer rows apart,
// with filler in the extra rows, and downloads it tightly packed to out_pixels.
static bool UploadAndDownload3D(SDL_GPUDevice *device, Uint32 width, Uint32 height, Uint32 depth, Uint32 rows_per_layer, Uint8 *out_pixels)
{
    SDL_GPUTextureCreateInfo texture_info = {
        .type = SDL_GPU_TEXTURETYPE_3D,
        .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER,
        .width = width,
        .height = height,
        .layer_count_or_depth = depth,
        .num_levels = 1,
    };
    SDL_GPUTexture *texture = SDL_CreateGPUTexture(device, &texture_info);
    if (!texture) {
        return SDL_SetError("SDL_CreateGPUTexture: %s", SDL_GetError());
    }

    Uint32 row_bytes = width * 4;
    Uint32 upload_bytes = row_bytes * rows_per_layer * depth;
    SDL_GPUTransferBufferCreateInfo upload_info = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = upload_bytes };
    SDL_GPUTransferBuffer *upload = SDL_CreateGPUTransferBuffer(device, &upload_info);
    Uint32 download_bytes = row_bytes * height * depth;
    SDL_GPUTransferBufferCreateInfo download_info = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = download_bytes };
    SDL_GPUTransferBuffer *download = SDL_CreateGPUTransferBuffer(device, &download_info);
    if (!upload || !download) {
        return SDL_SetError("SDL_CreateGPUTransferBuffer: %s", SDL_GetError());
    }

    // Slice z is filled with byte z + 1 and the filler rows with 0xEE.
    Uint8 *mapped = SDL_MapGPUTransferBuffer(device, upload, false);
    if (!mapped) {
        return SDL_SetError("SDL_MapGPUTransferBuffer: %s", SDL_GetError());
    }
    SDL_memset(mapped, 0xEE, upload_bytes);
    for (Uint32 z = 0; z < depth; z++) {
        SDL_memset(mapped + z * rows_per_layer * row_bytes, (int)(z + 1), height * row_bytes);
    }
    SDL_UnmapGPUTransferBuffer(device, upload);

    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(device);
    SDL_GPUCopyPass *copy_pass = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureRegion region = { .texture = texture, .w = width, .h = height, .d = depth };
    SDL_GPUTextureTransferInfo source = { .transfer_buffer = upload, .rows_per_layer = rows_per_layer };
    SDL_UploadToGPUTexture(copy_pass, &source, &region, false);
    SDL_GPUTextureTransferInfo destination = { .transfer_buffer = download };
    SDL_DownloadFromGPUTexture(copy_pass, &region, &destination);
    SDL_EndGPUCopyPass(copy_pass);

    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (!fence) {
        return SDL_SetError("SDL_SubmitGPUCommandBufferAndAcquireFence: %s", SDL_GetError());
    }
    SDL_WaitForGPUFences(device, true, &fence, 1);
    SDL_ReleaseGPUFence(device, fence);

    mapped = SDL_MapGPUTransferBuffer(device, download, false);
    if (!mapped) {
        return SDL_SetError("SDL_MapGPUTransferBuffer: %s", SDL_GetError());
    }
    SDL_memcpy(out_pixels, mapped, download_bytes);
    SDL_UnmapGPUTransferBuffer(device, download);

    SDL_ReleaseGPUTransferBuffer(device, upload);
    SDL_ReleaseGPUTransferBuffer(device, download);
    SDL_ReleaseGPUTexture(device, texture);
    return true;
}

// Records a frame like an app's render loop: uniform pushes, a render pass with color and depth targets, a submit with a fence.
static bool SubmitOffscreenFrame(SDL_GPUDevice *device, SDL_GPUTexture *color, SDL_GPUTexture *depth)
{
    static const float uniforms[16] = { 0 };

    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(device);
    if (!cmd) {
        return SDL_SetError("SDL_AcquireGPUCommandBuffer: %s", SDL_GetError());
    }
    for (int i = 0; i < 3; i++) {
        SDL_PushGPUVertexUniformData(cmd, 0, uniforms, sizeof(uniforms));
        SDL_PushGPUFragmentUniformData(cmd, 0, uniforms, sizeof(uniforms));
        SDL_PushGPUComputeUniformData(cmd, 0, uniforms, sizeof(uniforms));
    }

    SDL_GPUColorTargetInfo color_target = { .texture = color, .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_STORE };
    SDL_GPUDepthStencilTargetInfo depth_target = {
        .texture = depth,
        .clear_depth = 1.0f,
        .load_op = SDL_GPU_LOADOP_CLEAR,
        .store_op = SDL_GPU_STOREOP_DONT_CARE,
        .stencil_load_op = SDL_GPU_LOADOP_DONT_CARE,
        .stencil_store_op = SDL_GPU_STOREOP_DONT_CARE,
    };
    SDL_EndGPURenderPass(SDL_BeginGPURenderPass(cmd, &color_target, 1, &depth_target));

    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    if (!fence) {
        return SDL_SetError("SDL_SubmitGPUCommandBufferAndAcquireFence: %s", SDL_GetError());
    }
    SDL_WaitForGPUFences(device, true, &fence, 1);
    SDL_ReleaseGPUFence(device, fence);
    return true;
}

// Counts the SDL allocator calls of COUNTED_FRAMES frames that follow WARM_UP_FRAMES frames.
static bool CountFrameAllocations(SDL_GPUDevice *device, int *out_count)
{
    SDL_GPUTextureCreateInfo color_info = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        .usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
        .width = TEST_WIDTH,
        .height = TEST_HEIGHT,
        .layer_count_or_depth = 1,
        .num_levels = 1,
    };
    SDL_GPUTextureCreateInfo depth_info = color_info;
    depth_info.format = SDL_GPU_TEXTUREFORMAT_D16_UNORM;
    depth_info.usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET;
    SDL_GPUTexture *color = SDL_CreateGPUTexture(device, &color_info);
    SDL_GPUTexture *depth = SDL_CreateGPUTexture(device, &depth_info);
    if (!color || !depth) {
        return SDL_SetError("SDL_CreateGPUTexture: %s", SDL_GetError());
    }

    bool success = true;
    for (int i = 0; i < WARM_UP_FRAMES && success; i++) {
        success = SubmitOffscreenFrame(device, color, depth);
    }
    allocation_count = 0;
    counting_allocations = true;
    for (int i = 0; i < COUNTED_FRAMES && success; i++) {
        success = SubmitOffscreenFrame(device, color, depth);
    }
    counting_allocations = false;
    *out_count = allocation_count;

    SDL_ReleaseGPUTexture(device, color);
    SDL_ReleaseGPUTexture(device, depth);
    return success;
}

// Source of the copies and the blit in every presented frame. Copies need the swapchain format, so a change of composition needs a new source.
static SDL_GPUTexture *CreateFrameSource(SDL_GPUDevice *device, SDL_GPUTextureFormat format)
{
    SDL_GPUTextureCreateInfo info = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = format,
        .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER,
        .width = 1,
        .height = 1,
        .layer_count_or_depth = 1,
        .num_levels = 1,
    };
    return SDL_CreateGPUTexture(device, &info);
}

// Waiting for all of a finished fence and a pending one must not return before the pending one finishes.
static bool WaitForFinishedAndPendingFences(SDL_GPUDevice *device, bool *out_pending_finished)
{
    SDL_GPUBufferCreateInfo buffer_info = { .usage = SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, .size = 64 * 1024 * 1024 };
    SDL_GPUBuffer *source = SDL_CreateGPUBuffer(device, &buffer_info);
    SDL_GPUBuffer *destination = SDL_CreateGPUBuffer(device, &buffer_info);
    if (!source || !destination) {
        return SDL_SetError("SDL_CreateGPUBuffer: %s", SDL_GetError());
    }

    SDL_GPUFence *fences[2];
    for (int i = 0; i < 2; i++) {
        SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(device);
        if (!cmd) {
            return SDL_SetError("SDL_AcquireGPUCommandBuffer: %s", SDL_GetError());
        }
        // Copying a large buffer many times keeps the second fence pending while the first one is polled again.
        if (i == 1) {
            SDL_GPUCopyPass *copy_pass = SDL_BeginGPUCopyPass(cmd);
            for (int copy = 0; copy < 256; copy++) {
                SDL_CopyGPUBufferToBuffer(copy_pass, &(SDL_GPUBufferLocation){ .buffer = source }, &(SDL_GPUBufferLocation){ .buffer = destination }, buffer_info.size, false);
            }
            SDL_EndGPUCopyPass(copy_pass);
        }
        fences[i] = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
        if (!fences[i]) {
            return SDL_SetError("SDL_SubmitGPUCommandBufferAndAcquireFence: %s", SDL_GetError());
        }
        if (i == 0) {
            SDL_WaitForGPUFences(device, true, fences, 1);
        }
    }

    SDL_WaitForGPUFences(device, true, fences, 2);
    *out_pending_finished = SDL_QueryGPUFence(device, fences[1]);
    SDL_WaitForGPUIdle(device);
    SDL_ReleaseGPUFence(device, fences[0]);
    SDL_ReleaseGPUFence(device, fences[1]);
    SDL_ReleaseGPUBuffer(device, source);
    SDL_ReleaseGPUBuffer(device, destination);
    return true;
}

static SDL_GPUShader *CreateShader(SDL_GPUDevice *device, const char *code, SDL_GPUShaderStage stage, Uint32 num_samplers)
{
    SDL_GPUShaderCreateInfo info = {
        .code = (const Uint8 *)code,
        .code_size = SDL_strlen(code),
        .entrypoint = "main",
        .format = XDL_GPU_SHADERFORMAT_WGSL,
        .stage = stage,
        .num_samplers = num_samplers,
    };
    return SDL_CreateGPUShader(device, &info);
}

static SDL_GPUGraphicsPipeline *CreatePipeline(SDL_GPUDevice *device, const char *vertex_code, Uint32 vertex_samplers, const char *fragment_code, Uint32 fragment_samplers)
{
    SDL_GPUShader *vertex_shader = CreateShader(device, vertex_code, SDL_GPU_SHADERSTAGE_VERTEX, vertex_samplers);
    SDL_GPUShader *fragment_shader = CreateShader(device, fragment_code, SDL_GPU_SHADERSTAGE_FRAGMENT, fragment_samplers);
    if (!vertex_shader || !fragment_shader) {
        return NULL;
    }

    SDL_GPUColorTargetDescription color_target_description = { .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM };
    SDL_GPUGraphicsPipelineCreateInfo info = {
        .vertex_shader = vertex_shader,
        .fragment_shader = fragment_shader,
        .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .target_info = { .color_target_descriptions = &color_target_description, .num_color_targets = 1 },
    };
    SDL_GPUGraphicsPipeline *pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
    SDL_ReleaseGPUShader(device, vertex_shader);
    SDL_ReleaseGPUShader(device, fragment_shader);
    return pipeline;
}

// Uploads data to the start of buffer and waits for the upload.
static bool UploadToBuffer(SDL_GPUDevice *device, SDL_GPUBuffer *buffer, const void *data, Uint32 size)
{
    SDL_GPUTransferBufferCreateInfo transfer_info = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = size };
    SDL_GPUTransferBuffer *transfer = SDL_CreateGPUTransferBuffer(device, &transfer_info);
    if (!transfer) {
        return SDL_SetError("SDL_CreateGPUTransferBuffer: %s", SDL_GetError());
    }
    void *mapped = SDL_MapGPUTransferBuffer(device, transfer, false);
    if (!mapped) {
        return SDL_SetError("SDL_MapGPUTransferBuffer: %s", SDL_GetError());
    }
    SDL_memcpy(mapped, data, size);
    SDL_UnmapGPUTransferBuffer(device, transfer);

    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(device);
    SDL_GPUCopyPass *copy_pass = SDL_BeginGPUCopyPass(cmd);
    SDL_UploadToGPUBuffer(copy_pass, &(SDL_GPUTransferBufferLocation){ .transfer_buffer = transfer }, &(SDL_GPUBufferRegion){ .buffer = buffer, .size = size }, false);
    SDL_EndGPUCopyPass(copy_pass);
    if (!SDL_SubmitGPUCommandBuffer(cmd)) {
        return SDL_SetError("SDL_SubmitGPUCommandBuffer: %s", SDL_GetError());
    }
    SDL_WaitForGPUIdle(device);
    SDL_ReleaseGPUTransferBuffer(device, transfer);
    return true;
}

static SDL_GPUBuffer *CreateBufferWithData(SDL_GPUDevice *device, SDL_GPUBufferUsageFlags usage, const void *data, Uint32 size)
{
    SDL_GPUBuffer *buffer = SDL_CreateGPUBuffer(device, &(SDL_GPUBufferCreateInfo){ .usage = usage, .size = size });
    if (!buffer || !UploadToBuffer(device, buffer, data, size)) {
        return NULL;
    }
    return buffer;
}

// A 1x1 texture with sampler usage. With texel NULL it is a D16_UNORM texture cleared to depth 0.5, otherwise it holds the uploaded texel.
static SDL_GPUTexture *CreateSampledTexture(SDL_GPUDevice *device, SDL_GPUTextureFormat format, const void *texel, Uint32 texel_size)
{
    SDL_GPUTextureCreateInfo info = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = format,
        // WebGPU allows a depth format only with depth usage.
        .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | (texel ? 0 : SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET),
        .width = 1,
        .height = 1,
        .layer_count_or_depth = 1,
        .num_levels = 1,
    };
    SDL_GPUTexture *texture = SDL_CreateGPUTexture(device, &info);
    if (!texture) {
        return NULL;
    }

    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(device);
    SDL_GPUTransferBuffer *transfer = NULL;
    if (texel) {
        // SDL asserts on a transfer buffer smaller than 4 bytes, which a 16-bit texel is.
        SDL_GPUTransferBufferCreateInfo transfer_info = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = SDL_max(texel_size, 4) };
        transfer = SDL_CreateGPUTransferBuffer(device, &transfer_info);
        void *mapped = transfer ? SDL_MapGPUTransferBuffer(device, transfer, false) : NULL;
        if (!mapped) {
            return NULL;
        }
        SDL_memcpy(mapped, texel, texel_size);
        SDL_UnmapGPUTransferBuffer(device, transfer);
        SDL_GPUCopyPass *copy_pass = SDL_BeginGPUCopyPass(cmd);
        SDL_UploadToGPUTexture(copy_pass, &(SDL_GPUTextureTransferInfo){ .transfer_buffer = transfer }, &(SDL_GPUTextureRegion){ .texture = texture, .w = 1, .h = 1, .d = 1 }, false);
        SDL_EndGPUCopyPass(copy_pass);
    } else {
        SDL_GPUDepthStencilTargetInfo depth_target = { .texture = texture, .clear_depth = 0.5f, .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_STORE };
        SDL_EndGPURenderPass(SDL_BeginGPURenderPass(cmd, NULL, 0, &depth_target));
    }
    if (!SDL_SubmitGPUCommandBuffer(cmd)) {
        return NULL;
    }
    SDL_WaitForGPUIdle(device);
    if (transfer) {
        SDL_ReleaseGPUTransferBuffer(device, transfer);
    }
    return texture;
}

typedef enum DrawCall
{
    DRAW_PRIMITIVES,
    DRAW_INDEXED_PRIMITIVES,
    DRAW_PRIMITIVES_INDIRECT,
    DRAW_INDEXED_PRIMITIVES_INDIRECT,
} DrawCall;

typedef struct TestDraw
{
    SDL_GPUGraphicsPipeline *pipeline;
    SDL_GPUTextureSamplerBinding vertex_bindings[2];
    Uint32 num_vertex_bindings;
    SDL_GPUTextureSamplerBinding fragment_bindings[2];
    Uint32 num_fragment_bindings;
    SDL_GPUBuffer *vertex_buffer;
    DrawCall call;
    // NULL when the draw must run. Otherwise the draw must be skipped with an error that contains this text.
    const char *expected_error;
} TestDraw;

// Records each draw into its own pixel of a count x 1 RGBA8 target cleared to 0, in one render pass, and downloads the pixels.
// Draws a fullscreen triangle of 3 vertices in any of the four ways, with indices 0, 1, 2 for the indexed ones.
static bool RunDraws(SDL_GPUDevice *device, const TestDraw *draws, Uint32 count, Uint8 *out_pixels)
{
    static const Uint16 indices[4] = { 0, 1, 2, 0 };
    Uint32 indirect[9] = { 0 };
    *(SDL_GPUIndirectDrawCommand *)&indirect[0] = (SDL_GPUIndirectDrawCommand){ .num_vertices = 3, .num_instances = 1 };
    *(SDL_GPUIndexedIndirectDrawCommand *)&indirect[4] = (SDL_GPUIndexedIndirectDrawCommand){ .num_indices = 3, .num_instances = 1 };

    SDL_GPUTextureCreateInfo target_info = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        .usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
        .width = count,
        .height = 1,
        .layer_count_or_depth = 1,
        .num_levels = 1,
    };
    SDL_GPUTexture *target = SDL_CreateGPUTexture(device, &target_info);
    SDL_GPUBuffer *index_buffer = CreateBufferWithData(device, SDL_GPU_BUFFERUSAGE_INDEX, indices, sizeof(indices));
    SDL_GPUBuffer *indirect_buffer = CreateBufferWithData(device, SDL_GPU_BUFFERUSAGE_INDIRECT, indirect, sizeof(indirect));
    SDL_GPUTransferBufferCreateInfo transfer_info = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = count * 4 };
    SDL_GPUTransferBuffer *transfer = SDL_CreateGPUTransferBuffer(device, &transfer_info);
    if (!target || !index_buffer || !indirect_buffer || !transfer) {
        return SDL_SetError("Creating the draw resources failed: %s", SDL_GetError());
    }

    char failure[256] = "";
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(device);
    SDL_GPUColorTargetInfo color_target = { .texture = target, .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_STORE };
    SDL_GPURenderPass *render_pass = SDL_BeginGPURenderPass(cmd, &color_target, 1, NULL);
    for (Uint32 i = 0; i < count; i++) {
        const TestDraw *draw = &draws[i];
        SDL_SetGPUViewport(render_pass, &(SDL_GPUViewport){ .x = (float)i, .y = 0.0f, .w = 1.0f, .h = 1.0f, .min_depth = 0.0f, .max_depth = 1.0f });
        SDL_BindGPUGraphicsPipeline(render_pass, draw->pipeline);
        if (draw->vertex_buffer) {
            SDL_BindGPUVertexBuffers(render_pass, 0, &(SDL_GPUBufferBinding){ .buffer = draw->vertex_buffer }, 1);
        }
        if (draw->call == DRAW_INDEXED_PRIMITIVES || draw->call == DRAW_INDEXED_PRIMITIVES_INDIRECT) {
            SDL_BindGPUIndexBuffer(render_pass, &(SDL_GPUBufferBinding){ .buffer = index_buffer }, SDL_GPU_INDEXELEMENTSIZE_16BIT);
        }
        if (draw->num_vertex_bindings > 0) {
            SDL_BindGPUVertexSamplers(render_pass, 0, draw->vertex_bindings, draw->num_vertex_bindings);
        }
        if (draw->num_fragment_bindings > 0) {
            SDL_BindGPUFragmentSamplers(render_pass, 0, draw->fragment_bindings, draw->num_fragment_bindings);
        }

        // SDL keeps the last error, so a draw is judged only by the error it sets itself.
        SDL_ClearError();
        switch (draw->call) {
        case DRAW_PRIMITIVES:
            SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);
            break;
        case DRAW_INDEXED_PRIMITIVES:
            SDL_DrawGPUIndexedPrimitives(render_pass, 3, 1, 0, 0, 0);
            break;
        case DRAW_PRIMITIVES_INDIRECT:
            SDL_DrawGPUPrimitivesIndirect(render_pass, indirect_buffer, 0, 1);
            break;
        case DRAW_INDEXED_PRIMITIVES_INDIRECT:
            SDL_DrawGPUIndexedPrimitivesIndirect(render_pass, indirect_buffer, 16, 1);
            break;
        }
        const char *error = SDL_GetError();
        bool as_expected = draw->expected_error ? SDL_strstr(error, draw->expected_error) != NULL : error[0] == '\0';
        if (!as_expected && failure[0] == '\0') {
            SDL_snprintf(failure, sizeof(failure), "Draw %u set the error \"%s\" instead of \"%s\"", i, error, draw->expected_error ? draw->expected_error : "");
        }
    }
    SDL_EndGPURenderPass(render_pass);

    SDL_GPUCopyPass *copy_pass = SDL_BeginGPUCopyPass(cmd);
    SDL_DownloadFromGPUTexture(copy_pass, &(SDL_GPUTextureRegion){ .texture = target, .w = count, .h = 1, .d = 1 }, &(SDL_GPUTextureTransferInfo){ .transfer_buffer = transfer });
    SDL_EndGPUCopyPass(copy_pass);
    if (!SDL_SubmitGPUCommandBuffer(cmd)) {
        return SDL_SetError("SDL_SubmitGPUCommandBuffer: %s", SDL_GetError());
    }
    SDL_WaitForGPUIdle(device);

    const Uint8 *mapped = SDL_MapGPUTransferBuffer(device, transfer, false);
    if (!mapped) {
        return SDL_SetError("SDL_MapGPUTransferBuffer: %s", SDL_GetError());
    }
    SDL_memcpy(out_pixels, mapped, count * 4);
    SDL_UnmapGPUTransferBuffer(device, transfer);

    SDL_ReleaseGPUTransferBuffer(device, transfer);
    SDL_ReleaseGPUBuffer(device, indirect_buffer);
    SDL_ReleaseGPUBuffer(device, index_buffer);
    SDL_ReleaseGPUTexture(device, target);
    if (failure[0] != '\0') {
        return SDL_SetError("%s", failure);
    }
    return true;
}

// Checks one channel of the pixels from RunDraws: 0 is red, 1 green. A negative expected value stands for a skipped draw, whose pixel stays 0.
static bool CheckChannel(const Uint8 *pixels, Uint32 draw, int channel, int expected)
{
    int actual = pixels[draw * 4 + channel];
    int wanted = expected < 0 ? 0 : expected;
    // 0.5 in D16_UNORM and 0.75 in R32_FLOAT land between two 8-bit values.
    if (SDL_abs(actual - wanted) > 1) {
        return SDL_SetError("Draw %u wrote %d to channel %d instead of %d", draw, actual, channel, wanted);
    }
    return true;
}

#define FULLSCREEN_VERTEX_CODE \
    "@vertex fn main(@builtin(vertex_index) index: u32) -> @builtin(position) vec4f {\n" \
    "    return vec4f(vec2f(f32(index & 1u), f32(index >> 1u)) * 4.0 - 1.0, 0.0, 1.0);\n" \
    "}\n"

#define SAMPLING_FRAGMENT_CODE \
    "@group(2) @binding(0) var fragment_texture: texture_2d<f32>;\n" \
    "@group(2) @binding(1) var fragment_sampler: sampler;\n" \
    "@fragment fn main() -> @location(0) vec4f {\n" \
    "    return textureSample(fragment_texture, fragment_sampler, vec2f(0.5));\n" \
    "}\n"

// The textures and samplers the sampling tests bind.
typedef struct SamplingResources
{
    SDL_GPUTexture *rgba8;
    SDL_GPUTexture *d16;
    SDL_GPUTexture *r32f;
    SDL_GPUSampler *nearest;
    SDL_GPUSampler *linear;
    SDL_GPUSampler *comparison;
} SamplingResources;

// RGBA8 holds (255, 128, 64, 255), D16 depth 0.5 and R32F 0.75. The comparison sampler is nearest.
static bool CreateSamplingResources(SDL_GPUDevice *device, SamplingResources *resources)
{
    static const Uint8 rgba8_texel[4] = { 255, 128, 64, 255 };
    static const float r32f_texel = 0.75f;
    resources->rgba8 = CreateSampledTexture(device, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, rgba8_texel, sizeof(rgba8_texel));
    resources->d16 = CreateSampledTexture(device, SDL_GPU_TEXTUREFORMAT_D16_UNORM, NULL, 0);
    resources->r32f = CreateSampledTexture(device, SDL_GPU_TEXTUREFORMAT_R32_FLOAT, &r32f_texel, sizeof(r32f_texel));
    resources->nearest = SDL_CreateGPUSampler(device, &(SDL_GPUSamplerCreateInfo){ 0 });
    resources->linear = SDL_CreateGPUSampler(device, &(SDL_GPUSamplerCreateInfo){ .min_filter = SDL_GPU_FILTER_LINEAR, .mag_filter = SDL_GPU_FILTER_LINEAR, .mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR });
    resources->comparison = SDL_CreateGPUSampler(device, &(SDL_GPUSamplerCreateInfo){ .compare_op = SDL_GPU_COMPAREOP_LESS, .enable_compare = true });
    if (!resources->rgba8 || !resources->d16 || !resources->r32f || !resources->nearest || !resources->linear || !resources->comparison) {
        return SDL_SetError("Creating the sampling resources failed: %s", SDL_GetError());
    }
    return true;
}

static void ReleaseSamplingResources(SDL_GPUDevice *device, SamplingResources *resources)
{
    SDL_ReleaseGPUSampler(device, resources->comparison);
    SDL_ReleaseGPUSampler(device, resources->linear);
    SDL_ReleaseGPUSampler(device, resources->nearest);
    SDL_ReleaseGPUTexture(device, resources->r32f);
    SDL_ReleaseGPUTexture(device, resources->d16);
    SDL_ReleaseGPUTexture(device, resources->rgba8);
}

// Bind groups for the same texture and sampler must follow the layout of each pipeline variant and stage.
// One pipeline samples RGBA8 with a linear sampler, then D16 with a nearest one in the same pass. Its texture binding is unfilterable
// only for D16, and the linear sampler would fail if it were unfilterable for RGBA8 too. Then one pipeline samples in both stages.
static bool DrawWithSharedSamplers(SDL_GPUDevice *device)
{
    static const char sampling_vertex_code[] =
        "@group(0) @binding(0) var vertex_texture: texture_2d<f32>;\n"
        "@group(0) @binding(1) var vertex_sampler: sampler;\n"
        "@vertex fn main(@builtin(vertex_index) index: u32) -> @builtin(position) vec4f {\n"
        "    let uv = vec2f(f32(index & 1u), f32(index >> 1u));\n"
        "    return vec4f(uv * 4.0 - 1.0, textureSampleLevel(vertex_texture, vertex_sampler, uv, 0.0).r * 0.5, 1.0);\n"
        "}\n";

    SamplingResources resources = { 0 };
    SDL_GPUGraphicsPipeline *fragment_pipeline = CreatePipeline(device, FULLSCREEN_VERTEX_CODE, 0, SAMPLING_FRAGMENT_CODE, 1);
    SDL_GPUGraphicsPipeline *both_stages_pipeline = CreatePipeline(device, sampling_vertex_code, 1, SAMPLING_FRAGMENT_CODE, 1);
    if (!fragment_pipeline || !both_stages_pipeline) {
        return SDL_SetError("Creating the pipelines failed: %s", SDL_GetError());
    }
    if (!CreateSamplingResources(device, &resources)) {
        return false;
    }

    SDL_GPUTextureSamplerBinding rgba8_linear = { .texture = resources.rgba8, .sampler = resources.linear };
    TestDraw draws[] = {
        { .pipeline = fragment_pipeline, .fragment_bindings = { rgba8_linear }, .num_fragment_bindings = 1 },
        { .pipeline = fragment_pipeline, .fragment_bindings = { { .texture = resources.d16, .sampler = resources.nearest } }, .num_fragment_bindings = 1 },
        { .pipeline = both_stages_pipeline, .vertex_bindings = { rgba8_linear }, .num_vertex_bindings = 1, .fragment_bindings = { rgba8_linear }, .num_fragment_bindings = 1 },
    };
    Uint8 pixels[SDL_arraysize(draws) * 4];
    if (!RunDraws(device, draws, SDL_arraysize(draws), pixels) || !CheckChannel(pixels, 0, 0, 255) || !CheckChannel(pixels, 1, 0, 128) || !CheckChannel(pixels, 2, 0, 255)) {
        return false;
    }

    ReleaseSamplingResources(device, &resources);
    SDL_ReleaseGPUGraphicsPipeline(device, both_stages_pipeline);
    SDL_ReleaseGPUGraphicsPipeline(device, fragment_pipeline);
    return true;
}

// Creates a pipeline from vertex input and blend state on this function's stack, and releases its shaders before returning.
// The backend creates the WebGPU pipeline only at the first draw, so it must have copied all of it.
static SDL_GPUGraphicsPipeline *CreatePipelineFromStackState(SDL_GPUDevice *device)
{
    static const char vertex_code[] =
        "@vertex fn main(@location(0) position: vec2f) -> @builtin(position) vec4f {\n"
        "    return vec4f(position, 0.0, 1.0);\n"
        "}\n";
    static const char fragment_code[] = "@fragment fn main() -> @location(0) vec4f { return vec4f(0.0, 1.0, 0.0, 1.0); }\n";
    SDL_GPUShader *vertex_shader = CreateShader(device, vertex_code, SDL_GPU_SHADERSTAGE_VERTEX, 0);
    SDL_GPUShader *fragment_shader = CreateShader(device, fragment_code, SDL_GPU_SHADERSTAGE_FRAGMENT, 0);
    if (!vertex_shader || !fragment_shader) {
        return NULL;
    }

    SDL_GPUVertexBufferDescription buffer_description = { .slot = 0, .pitch = 2 * sizeof(float), .input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX };
    SDL_GPUVertexAttribute attribute = { .location = 0, .buffer_slot = 0, .format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, .offset = 0 };
    SDL_GPUColorTargetDescription color_target_description = {
        .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        .blend_state = {
            .src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
            .dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ZERO,
            .color_blend_op = SDL_GPU_BLENDOP_ADD,
            .src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE,
            .dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO,
            .alpha_blend_op = SDL_GPU_BLENDOP_ADD,
            .enable_blend = true,
        },
    };
    SDL_GPUGraphicsPipelineCreateInfo info = {
        .vertex_shader = vertex_shader,
        .fragment_shader = fragment_shader,
        .vertex_input_state = { .vertex_buffer_descriptions = &buffer_description, .num_vertex_buffers = 1, .vertex_attributes = &attribute, .num_vertex_attributes = 1 },
        .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .target_info = { .color_target_descriptions = &color_target_description, .num_color_targets = 1 },
    };
    SDL_GPUGraphicsPipeline *pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
    SDL_ReleaseGPUShader(device, vertex_shader);
    SDL_ReleaseGPUShader(device, fragment_shader);
    return pipeline;
}

// A texture_*<f32> binding takes its sample type from the bound texture. An unfilterable texture needs a sampler that neither filters nor compares,
// or the draw is skipped with an error. A skipped draw must not invalidate the commands after it, so each is followed by a draw that must run.
static bool SampleUnfilterableTextures(SDL_GPUDevice *device, bool float32_filterable)
{
    static const char two_slot_fragment_code[] =
        "@group(2) @binding(0) var first_texture: texture_2d<f32>;\n"
        "@group(2) @binding(1) var first_sampler: sampler;\n"
        "@group(2) @binding(2) var second_texture: texture_2d<f32>;\n"
        "@group(2) @binding(3) var second_sampler: sampler;\n"
        "@fragment fn main() -> @location(0) vec4f {\n"
        "    return vec4f(textureSample(first_texture, first_sampler, vec2f(0.5)).r, textureSample(second_texture, second_sampler, vec2f(0.5)).r, 0.0, 1.0);\n"
        "}\n";
    static const char vertex_stage_vertex_code[] =
        "struct Output { @builtin(position) position: vec4f, @location(0) value: f32 }\n"
        "@group(0) @binding(0) var vertex_texture: texture_2d<f32>;\n"
        "@group(0) @binding(1) var vertex_sampler: sampler;\n"
        "@vertex fn main(@builtin(vertex_index) index: u32) -> Output {\n"
        "    let uv = vec2f(f32(index & 1u), f32(index >> 1u));\n"
        "    return Output(vec4f(uv * 4.0 - 1.0, 0.0, 1.0), textureSampleLevel(vertex_texture, vertex_sampler, vec2f(0.5), 0.0).r);\n"
        "}\n";
    static const char vertex_stage_fragment_code[] =
        "@group(2) @binding(0) var fragment_texture: texture_2d<f32>;\n"
        "@group(2) @binding(1) var fragment_sampler: sampler;\n"
        "@fragment fn main(@location(0) value: f32) -> @location(0) vec4f {\n"
        "    return vec4f(value, textureSample(fragment_texture, fragment_sampler, vec2f(0.5)).g, 0.0, 1.0);\n"
        "}\n";
    static const float triangle[6] = { -1.0f, -1.0f, 3.0f, -1.0f, -1.0f, 3.0f };
    static const Uint16 r16_unorm_texel = 32768;
    static const Sint16 r16_snorm_texel = 16384;
    static const char d16_error[] = "@group(2) @binding(1) needs a nearest, non-comparison sampler for depth16unorm at @binding(0)";

    SamplingResources resources = { 0 };
    SDL_GPUGraphicsPipeline *fragment_pipeline = CreatePipeline(device, FULLSCREEN_VERTEX_CODE, 0, SAMPLING_FRAGMENT_CODE, 1);
    SDL_GPUGraphicsPipeline *two_slot_pipeline = CreatePipeline(device, FULLSCREEN_VERTEX_CODE, 0, two_slot_fragment_code, 2);
    SDL_GPUGraphicsPipeline *vertex_stage_pipeline = CreatePipeline(device, vertex_stage_vertex_code, 1, vertex_stage_fragment_code, 1);
    SDL_GPUGraphicsPipeline *stack_state_pipeline = CreatePipelineFromStackState(device);
    SDL_GPUBuffer *vertex_buffer = CreateBufferWithData(device, SDL_GPU_BUFFERUSAGE_VERTEX, triangle, sizeof(triangle));
    if (!fragment_pipeline || !two_slot_pipeline || !vertex_stage_pipeline || !stack_state_pipeline || !vertex_buffer) {
        return SDL_SetError("Creating the pipelines failed: %s", SDL_GetError());
    }
    if (!CreateSamplingResources(device, &resources)) {
        return false;
    }

    // The caller has checked that the 16-bit norm formats are supported exactly when the device has texture-formats-tier1.
    bool r16_norm_supported = SDL_GPUTextureSupportsFormat(device, SDL_GPU_TEXTUREFORMAT_R16_UNORM, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_SAMPLER);
    SDL_GPUTexture *r16_unorm = r16_norm_supported ? CreateSampledTexture(device, SDL_GPU_TEXTUREFORMAT_R16_UNORM, &r16_unorm_texel, sizeof(r16_unorm_texel)) : NULL;
    SDL_GPUTexture *r16_snorm = r16_norm_supported ? CreateSampledTexture(device, SDL_GPU_TEXTUREFORMAT_R16_SNORM, &r16_snorm_texel, sizeof(r16_snorm_texel)) : NULL;
    if (r16_norm_supported && (!r16_unorm || !r16_snorm)) {
        return SDL_SetError("Creating the 16-bit norm textures failed: %s", SDL_GetError());
    }

    SDL_GPUTextureSamplerBinding rgba8_linear = { .texture = resources.rgba8, .sampler = resources.linear };
    SDL_GPUTextureSamplerBinding d16_nearest = { .texture = resources.d16, .sampler = resources.nearest };
    SDL_GPUTextureSamplerBinding d16_comparison = { .texture = resources.d16, .sampler = resources.comparison };
    // Each entry is a draw and the red value it must write, then green or -1 to leave it unchecked. A red value of -1 marks a skipped draw.
    struct
    {
        TestDraw draw;
        int red;
        int green;
    } cases[] = {
        { { .pipeline = fragment_pipeline, .fragment_bindings = { { .texture = resources.r32f, .sampler = resources.nearest } }, .num_fragment_bindings = 1 }, 191, -1 },
        { { .pipeline = fragment_pipeline, .fragment_bindings = { { .texture = resources.r32f, .sampler = resources.linear } }, .num_fragment_bindings = 1,
            .expected_error = float32_filterable ? NULL : "@group(2) @binding(1) needs a nearest, non-comparison sampler for r32float at @binding(0)" },
          float32_filterable ? 191 : -1, -1 },
        { { .pipeline = fragment_pipeline, .fragment_bindings = { rgba8_linear }, .num_fragment_bindings = 1 }, 255, -1 },
        { { .pipeline = fragment_pipeline, .fragment_bindings = { d16_comparison }, .num_fragment_bindings = 1, .expected_error = d16_error }, -1, -1 },
        { { .pipeline = fragment_pipeline, .fragment_bindings = { rgba8_linear }, .num_fragment_bindings = 1 }, 255, -1 },
        { { .pipeline = fragment_pipeline, .fragment_bindings = { d16_comparison }, .num_fragment_bindings = 1, .call = DRAW_INDEXED_PRIMITIVES, .expected_error = d16_error }, -1, -1 },
        { { .pipeline = fragment_pipeline, .fragment_bindings = { rgba8_linear }, .num_fragment_bindings = 1, .call = DRAW_INDEXED_PRIMITIVES }, 255, -1 },
        { { .pipeline = fragment_pipeline, .fragment_bindings = { d16_comparison }, .num_fragment_bindings = 1, .call = DRAW_PRIMITIVES_INDIRECT, .expected_error = d16_error }, -1, -1 },
        { { .pipeline = fragment_pipeline, .fragment_bindings = { rgba8_linear }, .num_fragment_bindings = 1, .call = DRAW_PRIMITIVES_INDIRECT }, 255, -1 },
        { { .pipeline = fragment_pipeline, .fragment_bindings = { d16_comparison }, .num_fragment_bindings = 1, .call = DRAW_INDEXED_PRIMITIVES_INDIRECT, .expected_error = d16_error }, -1, -1 },
        { { .pipeline = fragment_pipeline, .fragment_bindings = { rgba8_linear }, .num_fragment_bindings = 1, .call = DRAW_INDEXED_PRIMITIVES_INDIRECT }, 255, -1 },
        // An unfilterable texture in slot 1 must change the bindings of slot 1, not those of slot 0.
        { { .pipeline = two_slot_pipeline, .fragment_bindings = { rgba8_linear, d16_nearest }, .num_fragment_bindings = 2 }, 255, 128 },
        // An unfilterable texture in the vertex stage must not change the fragment stage's bindings.
        { { .pipeline = vertex_stage_pipeline, .vertex_bindings = { d16_nearest }, .num_vertex_bindings = 1, .fragment_bindings = { rgba8_linear }, .num_fragment_bindings = 1 }, 128, 128 },
        { { .pipeline = stack_state_pipeline, .vertex_buffer = vertex_buffer }, 0, 255 },
        { { .pipeline = fragment_pipeline, .fragment_bindings = { { .texture = r16_unorm, .sampler = resources.nearest } }, .num_fragment_bindings = 1 }, 128, -1 },
        { { .pipeline = fragment_pipeline, .fragment_bindings = { { .texture = r16_unorm, .sampler = resources.linear } }, .num_fragment_bindings = 1,
            .expected_error = "@group(2) @binding(1) needs a nearest, non-comparison sampler for r16unorm at @binding(0)" },
          -1, -1 },
        { { .pipeline = fragment_pipeline, .fragment_bindings = { { .texture = r16_snorm, .sampler = resources.nearest } }, .num_fragment_bindings = 1 }, 128, -1 },
    };
    // The 16-bit norm cases are last, so they can be left out.
    Uint32 count = SDL_arraysize(cases) - (r16_norm_supported ? 0 : 3);

    TestDraw draws[SDL_arraysize(cases)];
    for (Uint32 i = 0; i < count; i++) {
        draws[i] = cases[i].draw;
    }
    Uint8 pixels[SDL_arraysize(cases) * 4];
    if (!RunDraws(device, draws, count, pixels)) {
        return false;
    }
    for (Uint32 i = 0; i < count; i++) {
        if (!CheckChannel(pixels, i, 0, cases[i].red) || (cases[i].green >= 0 && !CheckChannel(pixels, i, 1, cases[i].green))) {
            return false;
        }
    }
    SDL_Log("Sampled unfilterable textures in %u draws (32-bit float filterable: %s, R16_UNORM and R16_SNORM: %s)", count, float32_filterable ? "yes" : "no", r16_norm_supported ? "sampled" : "unsupported");

    if (r16_unorm) {
        SDL_ReleaseGPUTexture(device, r16_unorm);
    }
    if (r16_snorm) {
        SDL_ReleaseGPUTexture(device, r16_snorm);
    }
    ReleaseSamplingResources(device, &resources);
    SDL_ReleaseGPUBuffer(device, vertex_buffer);
    SDL_ReleaseGPUGraphicsPipeline(device, stack_state_pipeline);
    SDL_ReleaseGPUGraphicsPipeline(device, vertex_stage_pipeline);
    SDL_ReleaseGPUGraphicsPipeline(device, two_slot_pipeline);
    SDL_ReleaseGPUGraphicsPipeline(device, fragment_pipeline);
    return true;
}

// One compute pipeline samples RGBA8 with a linear sampler, then D16 with a nearest one, and writes the red value to the element its uniform names.
// D16 with a comparison sampler is skipped through both dispatch calls, and the dispatch after each must still run.
static bool SampleInCompute(SDL_GPUDevice *device)
{
    static const char code[] =
        "@group(0) @binding(0) var source: texture_2d<f32>;\n"
        "@group(0) @binding(1) var source_sampler: sampler;\n"
        "@group(1) @binding(0) var<storage, read_write> values: array<f32>;\n"
        "@group(2) @binding(0) var<uniform> element: vec4u;\n"
        "@compute @workgroup_size(1) fn main() {\n"
        "    values[element.x] = textureSampleLevel(source, source_sampler, vec2f(0.5), 0.0).r;\n"
        "}\n";
    static const float sentinels[6] = { -1.0f, -1.0f, -1.0f, -1.0f, -1.0f, -1.0f };
    static const SDL_GPUIndirectDispatchCommand dispatch = { 1, 1, 1 };
    static const char d16_error[] = "@group(0) @binding(1) needs a nearest, non-comparison sampler for depth16unorm at @binding(0)";

    SDL_GPUComputePipelineCreateInfo info = {
        .code = (const Uint8 *)code,
        .code_size = sizeof(code) - 1,
        .entrypoint = "main",
        .format = XDL_GPU_SHADERFORMAT_WGSL,
        .num_samplers = 1,
        .num_readwrite_storage_buffers = 1,
        .num_uniform_buffers = 1,
        .threadcount_x = 1,
        .threadcount_y = 1,
        .threadcount_z = 1,
    };
    SamplingResources resources = { 0 };
    SDL_GPUComputePipeline *pipeline = SDL_CreateGPUComputePipeline(device, &info);
    SDL_GPUBuffer *values = CreateBufferWithData(device, SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE, sentinels, sizeof(sentinels));
    SDL_GPUBuffer *indirect_buffer = CreateBufferWithData(device, SDL_GPU_BUFFERUSAGE_INDIRECT, &dispatch, sizeof(dispatch));
    SDL_GPUTransferBuffer *transfer = SDL_CreateGPUTransferBuffer(device, &(SDL_GPUTransferBufferCreateInfo){ .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = sizeof(sentinels) });
    if (!pipeline || !values || !indirect_buffer || !transfer) {
        return SDL_SetError("Creating the compute resources failed: %s", SDL_GetError());
    }
    if (!CreateSamplingResources(device, &resources)) {
        return false;
    }

    struct
    {
        SDL_GPUTextureSamplerBinding binding;
        bool indirect;
        const char *expected_error;
        float expected;
    } cases[] = {
        { { resources.rgba8, resources.linear }, false, NULL, 1.0f },
        { { resources.d16, resources.nearest }, false, NULL, 0.5f },
        { { resources.d16, resources.comparison }, false, d16_error, -1.0f },
        { { resources.rgba8, resources.linear }, false, NULL, 1.0f },
        { { resources.d16, resources.comparison }, true, d16_error, -1.0f },
        { { resources.rgba8, resources.linear }, true, NULL, 1.0f },
    };

    char failure[256] = "";
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(device);
    SDL_GPUComputePass *compute_pass = SDL_BeginGPUComputePass(cmd, NULL, 0, &(SDL_GPUStorageBufferReadWriteBinding){ .buffer = values }, 1);
    SDL_BindGPUComputePipeline(compute_pass, pipeline);
    for (Uint32 i = 0; i < SDL_arraysize(cases); i++) {
        Uint32 element[4] = { i, 0, 0, 0 };
        SDL_PushGPUComputeUniformData(cmd, 0, element, sizeof(element));
        SDL_BindGPUComputeSamplers(compute_pass, 0, &cases[i].binding, 1);
        SDL_ClearError();
        if (cases[i].indirect) {
            SDL_DispatchGPUComputeIndirect(compute_pass, indirect_buffer, 0);
        } else {
            SDL_DispatchGPUCompute(compute_pass, 1, 1, 1);
        }
        const char *error = SDL_GetError();
        bool as_expected = cases[i].expected_error ? SDL_strstr(error, cases[i].expected_error) != NULL : error[0] == '\0';
        if (!as_expected && failure[0] == '\0') {
            SDL_snprintf(failure, sizeof(failure), "Dispatch %u set the error \"%s\"", i, error);
        }
    }
    SDL_EndGPUComputePass(compute_pass);

    SDL_GPUCopyPass *copy_pass = SDL_BeginGPUCopyPass(cmd);
    SDL_DownloadFromGPUBuffer(copy_pass, &(SDL_GPUBufferRegion){ .buffer = values, .size = sizeof(sentinels) }, &(SDL_GPUTransferBufferLocation){ .transfer_buffer = transfer });
    SDL_EndGPUCopyPass(copy_pass);
    if (!SDL_SubmitGPUCommandBuffer(cmd)) {
        return SDL_SetError("SDL_SubmitGPUCommandBuffer: %s", SDL_GetError());
    }
    SDL_WaitForGPUIdle(device);

    float results[SDL_arraysize(sentinels)];
    const float *mapped = SDL_MapGPUTransferBuffer(device, transfer, false);
    if (!mapped) {
        return SDL_SetError("SDL_MapGPUTransferBuffer: %s", SDL_GetError());
    }
    SDL_memcpy(results, mapped, sizeof(results));
    SDL_UnmapGPUTransferBuffer(device, transfer);
    if (failure[0] != '\0') {
        return SDL_SetError("%s", failure);
    }
    for (Uint32 i = 0; i < SDL_arraysize(cases); i++) {
        // D16_UNORM stores 0.5 to within one step of 1/65535.
        if (SDL_fabsf(results[i] - cases[i].expected) > 1.5f / 65535.0f) {
            return SDL_SetError("Dispatch %u wrote %f instead of %f", i, results[i], cases[i].expected);
        }
    }
    SDL_Log("Sampled in compute: %.5f %.5f %.1f %.1f %.1f %.1f", results[0], results[1], results[2], results[3], results[4], results[5]);

    ReleaseSamplingResources(device, &resources);
    SDL_ReleaseGPUTransferBuffer(device, transfer);
    SDL_ReleaseGPUBuffer(device, indirect_buffer);
    SDL_ReleaseGPUBuffer(device, values);
    SDL_ReleaseGPUComputePipeline(device, pipeline);
    return true;
}

// A linear blit from a 32-bit float texture must work whether the device can filter 32-bit floats or not.
static bool BlitFloatTexture(SDL_GPUDevice *device, float *out_value)
{
    static const float texel = 0.75f;
    SDL_GPUTexture *source = CreateSampledTexture(device, SDL_GPU_TEXTUREFORMAT_R32_FLOAT, &texel, sizeof(texel));
    SDL_GPUTextureCreateInfo destination_info = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = SDL_GPU_TEXTUREFORMAT_R32_FLOAT,
        .usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
        .width = 2,
        .height = 2,
        .layer_count_or_depth = 1,
        .num_levels = 1,
    };
    SDL_GPUTexture *destination = SDL_CreateGPUTexture(device, &destination_info);
    SDL_GPUTransferBuffer *transfer = SDL_CreateGPUTransferBuffer(device, &(SDL_GPUTransferBufferCreateInfo){ .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = sizeof(float) });
    if (!source || !destination || !transfer) {
        return SDL_SetError("Creating the blit resources failed: %s", SDL_GetError());
    }

    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(device);
    SDL_GPUBlitInfo blit = {
        .source = { .texture = source, .w = 1, .h = 1 },
        .destination = { .texture = destination, .w = 2, .h = 2 },
        .filter = SDL_GPU_FILTER_LINEAR,
    };
    SDL_BlitGPUTexture(cmd, &blit);
    SDL_GPUCopyPass *copy_pass = SDL_BeginGPUCopyPass(cmd);
    SDL_DownloadFromGPUTexture(copy_pass, &(SDL_GPUTextureRegion){ .texture = destination, .w = 1, .h = 1, .d = 1 }, &(SDL_GPUTextureTransferInfo){ .transfer_buffer = transfer });
    SDL_EndGPUCopyPass(copy_pass);
    if (!SDL_SubmitGPUCommandBuffer(cmd)) {
        return SDL_SetError("SDL_SubmitGPUCommandBuffer: %s", SDL_GetError());
    }
    SDL_WaitForGPUIdle(device);

    const float *mapped = SDL_MapGPUTransferBuffer(device, transfer, false);
    if (!mapped) {
        return SDL_SetError("SDL_MapGPUTransferBuffer: %s", SDL_GetError());
    }
    *out_value = *mapped;
    SDL_UnmapGPUTransferBuffer(device, transfer);

    SDL_ReleaseGPUTransferBuffer(device, transfer);
    SDL_ReleaseGPUTexture(device, destination);
    SDL_ReleaseGPUTexture(device, source);
    return true;
}

static Uint32 LevelSize(Uint32 size, Uint32 level)
{
    return SDL_max(1u, size >> level);
}

static Uint32 LevelsByteCount(Uint32 width, Uint32 height, Uint32 first_level, Uint32 num_levels)
{
    Uint32 count = 0;
    for (Uint32 level = first_level; level < num_levels; level++) {
        count += LevelSize(width, level) * LevelSize(height, level) * 4;
    }
    return count;
}

// Uploads every level of a width x height RGBA8 texture from pixels, which holds the levels tightly packed one after another.
static bool UploadLevels(SDL_GPUDevice *device, SDL_GPUTexture *texture, Uint32 width, Uint32 height, Uint32 num_levels, const Uint8 *pixels)
{
    Uint32 size = LevelsByteCount(width, height, 0, num_levels);
    SDL_GPUTransferBuffer *transfer = SDL_CreateGPUTransferBuffer(device, &(SDL_GPUTransferBufferCreateInfo){ .usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = size });
    void *mapped = transfer ? SDL_MapGPUTransferBuffer(device, transfer, false) : NULL;
    if (!mapped) {
        return SDL_SetError("Creating the upload buffer failed: %s", SDL_GetError());
    }
    SDL_memcpy(mapped, pixels, size);
    SDL_UnmapGPUTransferBuffer(device, transfer);

    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(device);
    SDL_GPUCopyPass *copy_pass = SDL_BeginGPUCopyPass(cmd);
    for (Uint32 level = 0; level < num_levels; level++) {
        SDL_GPUTextureTransferInfo source = { .transfer_buffer = transfer, .offset = LevelsByteCount(width, height, 0, level) };
        SDL_GPUTextureRegion destination = { .texture = texture, .mip_level = level, .w = LevelSize(width, level), .h = LevelSize(height, level), .d = 1 };
        SDL_UploadToGPUTexture(copy_pass, &source, &destination, false);
    }
    SDL_EndGPUCopyPass(copy_pass);
    if (!SDL_SubmitGPUCommandBuffer(cmd)) {
        return SDL_SetError("SDL_SubmitGPUCommandBuffer: %s", SDL_GetError());
    }
    SDL_WaitForGPUIdle(device);
    SDL_ReleaseGPUTransferBuffer(device, transfer);
    return true;
}

// Uploads level0 to a width x height texture, generates its mipmaps, and downloads levels 1 and up tightly packed to out_pixels.
// Those levels start with a sentinel value, so a level that generation skips keeps it.
static bool GenerateMipmapsAndDownload(SDL_GPUDevice *device, SDL_GPUTextureFormat format, Uint32 width, Uint32 height, Uint32 num_levels, const Uint8 *level0, Uint8 *out_pixels)
{
    Uint32 level0_size = LevelsByteCount(width, height, 0, 1);
    Uint32 size = LevelsByteCount(width, height, 1, num_levels);
    Uint8 pixels[256];
    if (level0_size + size > sizeof(pixels)) {
        return SDL_SetError("The texture is too large for the test");
    }
    SDL_memcpy(pixels, level0, level0_size);
    SDL_memset(pixels + level0_size, 0x11, size);

    SDL_GPUTextureCreateInfo texture_info = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = format,
        .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
        .width = width,
        .height = height,
        .layer_count_or_depth = 1,
        .num_levels = num_levels,
    };
    SDL_GPUTexture *texture = SDL_CreateGPUTexture(device, &texture_info);
    SDL_GPUTransferBuffer *transfer = SDL_CreateGPUTransferBuffer(device, &(SDL_GPUTransferBufferCreateInfo){ .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = size });
    if (!texture || !transfer) {
        return SDL_SetError("Creating the mipmap resources failed: %s", SDL_GetError());
    }
    if (!UploadLevels(device, texture, width, height, num_levels, pixels)) {
        return false;
    }

    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(device);
    SDL_GenerateMipmapsForGPUTexture(cmd, texture);
    SDL_GPUCopyPass *copy_pass = SDL_BeginGPUCopyPass(cmd);
    for (Uint32 level = 1; level < num_levels; level++) {
        SDL_GPUTextureRegion source = { .texture = texture, .mip_level = level, .w = LevelSize(width, level), .h = LevelSize(height, level), .d = 1 };
        SDL_GPUTextureTransferInfo destination = { .transfer_buffer = transfer, .offset = LevelsByteCount(width, height, 1, level) };
        SDL_DownloadFromGPUTexture(copy_pass, &source, &destination);
    }
    SDL_EndGPUCopyPass(copy_pass);
    if (!SDL_SubmitGPUCommandBuffer(cmd)) {
        return SDL_SetError("SDL_SubmitGPUCommandBuffer: %s", SDL_GetError());
    }
    SDL_WaitForGPUIdle(device);

    const Uint8 *mapped = SDL_MapGPUTransferBuffer(device, transfer, false);
    if (!mapped) {
        return SDL_SetError("SDL_MapGPUTransferBuffer: %s", SDL_GetError());
    }
    SDL_memcpy(out_pixels, mapped, size);
    SDL_UnmapGPUTransferBuffer(device, transfer);

    SDL_ReleaseGPUTransferBuffer(device, transfer);
    SDL_ReleaseGPUTexture(device, texture);
    return true;
}

static bool BytesWithin(const Uint8 *actual, const Uint8 *expected, Uint32 count, int tolerance)
{
    for (Uint32 i = 0; i < count; i++) {
        if (SDL_abs(actual[i] - expected[i]) > tolerance) {
            return false;
        }
    }
    return true;
}

#define LEVEL_ONE_FRAGMENT_CODE \
    "@group(2) @binding(0) var fragment_texture: texture_2d<f32>;\n" \
    "@group(2) @binding(1) var fragment_sampler: sampler;\n" \
    "@fragment fn main() -> @location(0) vec4f {\n" \
    "    return textureSampleLevel(fragment_texture, fragment_sampler, vec2f(0.5), 1.0);\n" \
    "}\n"

// Samples level 1 of a 2 x 2 texture whose level 0 is red and level 1 green, with a sampler of max_lod 0 into pixel 0
// and one of max_lod 1000 into pixel 1.
static bool SampleLevelOneWithMaxLod(SDL_GPUDevice *device, Uint8 out_pixels[8])
{
    static const Uint8 levels[] = {
        255, 0, 0, 255, 255, 0, 0, 255,
        255, 0, 0, 255, 255, 0, 0, 255,
        0, 255, 0, 255
    };
    SDL_GPUTextureCreateInfo texture_info = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER,
        .width = 2,
        .height = 2,
        .layer_count_or_depth = 1,
        .num_levels = 2,
    };
    SDL_GPUTexture *texture = SDL_CreateGPUTexture(device, &texture_info);
    SDL_GPUSampler *clamped = SDL_CreateGPUSampler(device, &(SDL_GPUSamplerCreateInfo){ .mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST, .max_lod = 0.0f });
    SDL_GPUSampler *unclamped = SDL_CreateGPUSampler(device, &(SDL_GPUSamplerCreateInfo){ .mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST, .max_lod = 1000.0f });
    SDL_GPUGraphicsPipeline *pipeline = CreatePipeline(device, FULLSCREEN_VERTEX_CODE, 0, LEVEL_ONE_FRAGMENT_CODE, 1);
    if (!texture || !clamped || !unclamped || !pipeline) {
        return SDL_SetError("Creating the max_lod resources failed: %s", SDL_GetError());
    }
    if (!UploadLevels(device, texture, 2, 2, 2, levels)) {
        return false;
    }

    TestDraw draws[2] = {
        { .pipeline = pipeline, .fragment_bindings = { { .texture = texture, .sampler = clamped } }, .num_fragment_bindings = 1 },
        { .pipeline = pipeline, .fragment_bindings = { { .texture = texture, .sampler = unclamped } }, .num_fragment_bindings = 1 },
    };
    bool drawn = RunDraws(device, draws, 2, out_pixels);

    SDL_ReleaseGPUGraphicsPipeline(device, pipeline);
    SDL_ReleaseGPUSampler(device, unclamped);
    SDL_ReleaseGPUSampler(device, clamped);
    SDL_ReleaseGPUTexture(device, texture);
    return drawn;
}

static bool PixelsAreUniform(const Uint8 *pixels, Uint32 count, Uint32 bytes_per_pixel)
{
    for (Uint32 i = 1; i < count; i++) {
        if (SDL_memcmp(pixels, pixels + i * bytes_per_pixel, bytes_per_pixel) != 0) {
            return false;
        }
    }
    return true;
}

#define ORIGIN_VERTEX_CODE \
    "@vertex fn main() -> @builtin(position) vec4f {\n" \
    "    return vec4f(0.0);\n" \
    "}\n"

// Writes to the read-write storage buffer in slot 0.
static SDL_GPUComputePipeline *CreateComputePipeline(SDL_GPUDevice *device)
{
    static const char code[] =
        "@group(1) @binding(0) var<storage, read_write> values: array<u32>;\n"
        "@compute @workgroup_size(1) fn main() {\n"
        "    values[0] = 1u;\n"
        "}\n";

    SDL_GPUComputePipelineCreateInfo info = {
        .code = (const Uint8 *)code,
        .code_size = sizeof(code) - 1,
        .entrypoint = "main",
        .format = XDL_GPU_SHADERFORMAT_WGSL,
        .num_readwrite_storage_buffers = 1,
        .threadcount_x = 1,
        .threadcount_y = 1,
        .threadcount_z = 1,
    };
    return SDL_CreateGPUComputePipeline(device, &info);
}

// Records a draw with the graphics pipeline sampling source, and a dispatch with the compute pipeline writing to buffer.
static void RecordDrawAndDispatch(SDL_GPUCommandBuffer *cmd, SDL_GPUGraphicsPipeline *graphics_pipeline, SDL_GPUComputePipeline *compute_pipeline, SDL_GPUTexture *source, SDL_GPUSampler *sampler, SDL_GPUTexture *target, SDL_GPUBuffer *buffer)
{
    SDL_GPUColorTargetInfo color_target = { .texture = target, .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_STORE };
    SDL_GPURenderPass *render_pass = SDL_BeginGPURenderPass(cmd, &color_target, 1, NULL);
    SDL_BindGPUGraphicsPipeline(render_pass, graphics_pipeline);
    SDL_BindGPUFragmentSamplers(render_pass, 0, &(SDL_GPUTextureSamplerBinding){ .texture = source, .sampler = sampler }, 1);
    SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(render_pass);

    SDL_GPUComputePass *compute_pass = SDL_BeginGPUComputePass(cmd, NULL, 0, &(SDL_GPUStorageBufferReadWriteBinding){ .buffer = buffer }, 1);
    SDL_BindGPUComputePipeline(compute_pass, compute_pipeline);
    SDL_DispatchGPUCompute(compute_pass, 1, 1, 1);
    SDL_EndGPUComputePass(compute_pass);
}

// Creates a graphics and a compute pipeline, uses each once, counts the live WebGPU pipelines while both exist, then releases them.
// The backend creates a WebGPU pipeline at the first use, so creating one counts nothing. Layouts are not counted,
// because cached bind groups keep theirs until they expire.
static bool CreateAndReleasePipelines(SDL_GPUDevice *device, int *out_live_pipelines)
{
    SDL_GPUGraphicsPipeline *graphics_pipeline = CreatePipeline(device, ORIGIN_VERTEX_CODE, 0, SAMPLING_FRAGMENT_CODE, 1);
    SDL_GPUComputePipeline *compute_pipeline = CreateComputePipeline(device);
    SDL_GPUTextureCreateInfo texture_info = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
        .width = 4,
        .height = 4,
        .layer_count_or_depth = 1,
        .num_levels = 1,
    };
    SDL_GPUTexture *source = SDL_CreateGPUTexture(device, &texture_info);
    SDL_GPUTexture *target = SDL_CreateGPUTexture(device, &texture_info);
    SDL_GPUSampler *sampler = SDL_CreateGPUSampler(device, &(SDL_GPUSamplerCreateInfo){ 0 });
    SDL_GPUBuffer *buffer = SDL_CreateGPUBuffer(device, &(SDL_GPUBufferCreateInfo){ .usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE, .size = 4 });
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(device);
    if (!graphics_pipeline || !compute_pipeline || !source || !target || !sampler || !buffer || !cmd) {
        return SDL_SetError("Creating the resources failed: %s", SDL_GetError());
    }

    RecordDrawAndDispatch(cmd, graphics_pipeline, compute_pipeline, source, sampler, target, buffer);
    if (!SDL_SubmitGPUCommandBuffer(cmd)) {
        return SDL_SetError("SDL_SubmitGPUCommandBuffer: %s", SDL_GetError());
    }
    SDL_WaitForGPUIdle(device);
    *out_live_pipelines = CountLivePipelines();

    SDL_ReleaseGPUGraphicsPipeline(device, graphics_pipeline);
    SDL_ReleaseGPUComputePipeline(device, compute_pipeline);
    SDL_ReleaseGPUBuffer(device, buffer);
    SDL_ReleaseGPUSampler(device, sampler);
    SDL_ReleaseGPUTexture(device, target);
    SDL_ReleaseGPUTexture(device, source);
    // Released pipelines are destroyed once no command buffer uses them, which the wait checks for.
    SDL_WaitForGPUIdle(device);
    return true;
}

// Each wait runs a destroy pass. The backend used to force a destroy after 10000 failed attempts, even while referenced.
// The passes warn every 100 attempts, which is expected here.
static bool RunDestroyPasses(SDL_GPUDevice *device, int expected_live_resources)
{
    SDL_LogPriority gpu_log_priority = SDL_GetLogPriority(SDL_LOG_CATEGORY_GPU);
    SDL_SetLogPriority(SDL_LOG_CATEGORY_GPU, SDL_LOG_PRIORITY_ERROR);
    for (int i = 0; i <= 10000; i++) {
        SDL_WaitForGPUIdle(device);
    }
    SDL_SetLogPriority(SDL_LOG_CATEGORY_GPU, gpu_log_priority);
    if (CountLiveResources() != expected_live_resources) {
        return SDL_SetError("A destroy pass freed a resource that the recording command buffer still uses");
    }
    return true;
}

// Releases two pipelines, a texture, a sampler and a buffer while they are bound in a recording command buffer,
// runs many destroy passes, then uses them. Counts the live resources before the release and after the submission completes.
static bool UseReleasedResources(SDL_GPUDevice *device, int out_live_resources[2])
{
    SDL_GPUGraphicsPipeline *graphics_pipeline = CreatePipeline(device, ORIGIN_VERTEX_CODE, 0, SAMPLING_FRAGMENT_CODE, 1);
    SDL_GPUComputePipeline *compute_pipeline = CreateComputePipeline(device);
    SDL_GPUTextureCreateInfo texture_info = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
        .width = 4,
        .height = 4,
        .layer_count_or_depth = 1,
        .num_levels = 1,
    };
    SDL_GPUTexture *source = SDL_CreateGPUTexture(device, &texture_info);
    SDL_GPUTexture *target = SDL_CreateGPUTexture(device, &texture_info);
    SDL_GPUSampler *sampler = SDL_CreateGPUSampler(device, &(SDL_GPUSamplerCreateInfo){ 0 });
    SDL_GPUBuffer *buffer = SDL_CreateGPUBuffer(device, &(SDL_GPUBufferCreateInfo){ .usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE, .size = 4 });
    SDL_GPUCommandBuffer *warm_up_cmd = SDL_AcquireGPUCommandBuffer(device);
    if (!graphics_pipeline || !compute_pipeline || !source || !target || !sampler || !buffer || !warm_up_cmd) {
        return SDL_SetError("Creating the resources failed: %s", SDL_GetError());
    }

    // The backend creates each WebGPU pipeline at its first use, so a first draw and dispatch makes them count.
    RecordDrawAndDispatch(warm_up_cmd, graphics_pipeline, compute_pipeline, source, sampler, target, buffer);
    if (!SDL_SubmitGPUCommandBuffer(warm_up_cmd)) {
        return SDL_SetError("SDL_SubmitGPUCommandBuffer: %s", SDL_GetError());
    }
    SDL_WaitForGPUIdle(device);

    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(device);
    if (!cmd) {
        return SDL_SetError("SDL_AcquireGPUCommandBuffer: %s", SDL_GetError());
    }
    out_live_resources[0] = CountLiveResources();

    SDL_GPUColorTargetInfo color_target = { .texture = target, .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_STORE };
    SDL_GPURenderPass *render_pass = SDL_BeginGPURenderPass(cmd, &color_target, 1, NULL);
    SDL_BindGPUGraphicsPipeline(render_pass, graphics_pipeline);
    SDL_BindGPUFragmentSamplers(render_pass, 0, &(SDL_GPUTextureSamplerBinding){ .texture = source, .sampler = sampler }, 1);
    SDL_ReleaseGPUGraphicsPipeline(device, graphics_pipeline);
    SDL_ReleaseGPUTexture(device, source);
    SDL_ReleaseGPUSampler(device, sampler);
    if (!RunDestroyPasses(device, out_live_resources[0])) {
        return false;
    }
    SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(render_pass);

    SDL_GPUComputePass *compute_pass = SDL_BeginGPUComputePass(cmd, NULL, 0, &(SDL_GPUStorageBufferReadWriteBinding){ .buffer = buffer }, 1);
    SDL_BindGPUComputePipeline(compute_pass, compute_pipeline);
    SDL_ReleaseGPUComputePipeline(device, compute_pipeline);
    SDL_ReleaseGPUBuffer(device, buffer);
    if (!RunDestroyPasses(device, out_live_resources[0])) {
        return false;
    }
    SDL_DispatchGPUCompute(compute_pass, 1, 1, 1);
    SDL_EndGPUComputePass(compute_pass);

    if (!SDL_SubmitGPUCommandBuffer(cmd)) {
        return SDL_SetError("SDL_SubmitGPUCommandBuffer: %s", SDL_GetError());
    }
    SDL_WaitForGPUIdle(device);
    out_live_resources[1] = CountLiveResources();

    SDL_ReleaseGPUTexture(device, target);
    return true;
}

// SDL 3.4.20 lets a multisample texture have storage read usage. WebGPU forbids storage bindings on multisampled textures, so shaders read it as texture_multisampled_2d.
static bool ReadMultisampleStorageTexture(SDL_GPUDevice *device, Uint8 out_pixel[4])
{
    static const char vertex_code[] =
        "@vertex fn main(@builtin(vertex_index) index: u32) -> @builtin(position) vec4f {\n"
        "    return vec4f(f32(index & 1u) * 4.0 - 1.0, f32(index >> 1u) * 4.0 - 1.0, 0.0, 1.0);\n"
        "}\n";
    static const char fragment_code[] =
        "@group(2) @binding(0) var source: texture_multisampled_2d<f32>;\n"
        "@fragment fn main(@builtin(position) position: vec4f) -> @location(0) vec4f {\n"
        "    return textureLoad(source, vec2i(position.xy), 0);\n"
        "}\n";

    SDL_GPUShader *vertex_shader = CreateShader(device, vertex_code, SDL_GPU_SHADERSTAGE_VERTEX, 0);
    SDL_GPUShaderCreateInfo fragment_info = {
        .code = (const Uint8 *)fragment_code,
        .code_size = sizeof(fragment_code) - 1,
        .entrypoint = "main",
        .format = XDL_GPU_SHADERFORMAT_WGSL,
        .stage = SDL_GPU_SHADERSTAGE_FRAGMENT,
        .num_storage_textures = 1,
    };
    SDL_GPUShader *fragment_shader = SDL_CreateGPUShader(device, &fragment_info);
    if (!vertex_shader || !fragment_shader) {
        return SDL_SetError("Creating the shaders failed: %s", SDL_GetError());
    }

    SDL_GPUColorTargetDescription color_target_description = { .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM };
    SDL_GPUGraphicsPipelineCreateInfo pipeline_info = {
        .vertex_shader = vertex_shader,
        .fragment_shader = fragment_shader,
        .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .target_info = { .color_target_descriptions = &color_target_description, .num_color_targets = 1 },
    };
    SDL_GPUGraphicsPipeline *pipeline = SDL_CreateGPUGraphicsPipeline(device, &pipeline_info);
    SDL_ReleaseGPUShader(device, vertex_shader);
    SDL_ReleaseGPUShader(device, fragment_shader);

    SDL_GPUTextureCreateInfo multisample_info = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        .usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_GRAPHICS_STORAGE_READ,
        .width = 4,
        .height = 4,
        .layer_count_or_depth = 1,
        .num_levels = 1,
        .sample_count = SDL_GPU_SAMPLECOUNT_4,
    };
    SDL_GPUTexture *multisample = SDL_CreateGPUTexture(device, &multisample_info);
    SDL_GPUTextureCreateInfo target_info = multisample_info;
    target_info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    target_info.sample_count = SDL_GPU_SAMPLECOUNT_1;
    SDL_GPUTexture *target = SDL_CreateGPUTexture(device, &target_info);
    SDL_GPUTransferBufferCreateInfo transfer_info = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = 4 };
    SDL_GPUTransferBuffer *transfer = SDL_CreateGPUTransferBuffer(device, &transfer_info);
    if (!pipeline || !multisample || !target || !transfer) {
        return SDL_SetError("Creating the resources failed: %s", SDL_GetError());
    }

    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(device);
    SDL_GPUColorTargetInfo clear_target = {
        .texture = multisample,
        .clear_color = { 1.0f, 0.5f, 0.25f, 1.0f },
        .load_op = SDL_GPU_LOADOP_CLEAR,
        .store_op = SDL_GPU_STOREOP_STORE,
    };
    SDL_EndGPURenderPass(SDL_BeginGPURenderPass(cmd, &clear_target, 1, NULL));

    SDL_GPUColorTargetInfo draw_target = { .texture = target, .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_STORE };
    SDL_GPURenderPass *render_pass = SDL_BeginGPURenderPass(cmd, &draw_target, 1, NULL);
    SDL_BindGPUGraphicsPipeline(render_pass, pipeline);
    SDL_BindGPUFragmentStorageTextures(render_pass, 0, &multisample, 1);
    SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(render_pass);

    SDL_GPUCopyPass *copy_pass = SDL_BeginGPUCopyPass(cmd);
    SDL_GPUTextureRegion region = { .texture = target, .w = 1, .h = 1, .d = 1 };
    SDL_GPUTextureTransferInfo destination = { .transfer_buffer = transfer };
    SDL_DownloadFromGPUTexture(copy_pass, &region, &destination);
    SDL_EndGPUCopyPass(copy_pass);
    if (!SDL_SubmitGPUCommandBuffer(cmd)) {
        return SDL_SetError("SDL_SubmitGPUCommandBuffer: %s", SDL_GetError());
    }
    SDL_WaitForGPUIdle(device);

    Uint8 *mapped = SDL_MapGPUTransferBuffer(device, transfer, false);
    if (!mapped) {
        return SDL_SetError("SDL_MapGPUTransferBuffer: %s", SDL_GetError());
    }
    SDL_memcpy(out_pixel, mapped, 4);
    SDL_UnmapGPUTransferBuffer(device, transfer);

    SDL_ReleaseGPUTransferBuffer(device, transfer);
    SDL_ReleaseGPUTexture(device, target);
    SDL_ReleaseGPUTexture(device, multisample);
    SDL_ReleaseGPUGraphicsPipeline(device, pipeline);
    return true;
}

#define DEPTH_VERTEX_CODE(z) \
    "@vertex fn main(@builtin(vertex_index) index: u32) -> @builtin(position) vec4f {\n" \
    "    return vec4f(f32(index & 1u) * 4.0 - 1.0, f32(index >> 1u) * 4.0 - 1.0, " z ", 1.0);\n" \
    "}\n"

static SDL_GPUGraphicsPipeline *CreateDepthTestedPipeline(SDL_GPUDevice *device, const char *vertex_code, bool with_color)
{
    static const char fragment_code[] = "@fragment fn main() -> @location(0) vec4f { return vec4f(1.0, 0.0, 0.0, 1.0); }\n";
    SDL_GPUShader *vertex_shader = CreateShader(device, vertex_code, SDL_GPU_SHADERSTAGE_VERTEX, 0);
    SDL_GPUShader *fragment_shader = with_color ? CreateShader(device, fragment_code, SDL_GPU_SHADERSTAGE_FRAGMENT, 0) : NULL;
    if (!vertex_shader || (with_color && !fragment_shader)) {
        return NULL;
    }

    SDL_GPUColorTargetDescription color_target_description = { .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM };
    SDL_GPUGraphicsPipelineCreateInfo info = {
        .vertex_shader = vertex_shader,
        .fragment_shader = fragment_shader,
        .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .depth_stencil_state = { .compare_op = SDL_GPU_COMPAREOP_LESS, .enable_depth_test = true, .enable_depth_write = !with_color },
        .target_info = {
            .color_target_descriptions = with_color ? &color_target_description : NULL,
            .num_color_targets = with_color ? 1 : 0,
            .depth_stencil_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
            .has_depth_stencil_target = true,
        },
    };
    SDL_GPUGraphicsPipeline *pipeline = SDL_CreateGPUGraphicsPipeline(device, &info);
    SDL_ReleaseGPUShader(device, vertex_shader);
    if (fragment_shader) {
        SDL_ReleaseGPUShader(device, fragment_shader);
    }
    return pipeline;
}

// A pipeline without a fragment shader writes depth: a draw at z 0.75 behind its z 0.5 fails the depth test,
// while the same draw against a cleared depth buffer passes. Out pixels are those of the first and second color target.
static bool DrawDepthOnly(SDL_GPUDevice *device, Uint8 out_behind[4], Uint8 out_control[4])
{
    SDL_GPUGraphicsPipeline *depth_pipeline = CreateDepthTestedPipeline(device, DEPTH_VERTEX_CODE("0.5"), false);
    SDL_GPUGraphicsPipeline *color_pipeline = CreateDepthTestedPipeline(device, DEPTH_VERTEX_CODE("0.75"), true);
    SDL_GPUTextureCreateInfo depth_info = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
        .usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET,
        .width = 4,
        .height = 4,
        .layer_count_or_depth = 1,
        .num_levels = 1,
    };
    SDL_GPUTextureCreateInfo color_info = depth_info;
    color_info.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    color_info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    SDL_GPUTexture *depths[2] = { SDL_CreateGPUTexture(device, &depth_info), SDL_CreateGPUTexture(device, &depth_info) };
    SDL_GPUTexture *colors[2] = { SDL_CreateGPUTexture(device, &color_info), SDL_CreateGPUTexture(device, &color_info) };
    SDL_GPUTransferBufferCreateInfo transfer_info = { .usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = 8 };
    SDL_GPUTransferBuffer *transfer = SDL_CreateGPUTransferBuffer(device, &transfer_info);
    if (!depth_pipeline || !color_pipeline || !depths[0] || !depths[1] || !colors[0] || !colors[1] || !transfer) {
        return SDL_SetError("Creating the depth-only resources failed: %s", SDL_GetError());
    }

    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(device);
    SDL_GPUDepthStencilTargetInfo depth_only_target = { .texture = depths[0], .clear_depth = 1.0f, .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_STORE };
    SDL_GPURenderPass *render_pass = SDL_BeginGPURenderPass(cmd, NULL, 0, &depth_only_target);
    SDL_BindGPUGraphicsPipeline(render_pass, depth_pipeline);
    SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(render_pass);

    for (int i = 0; i < 2; i++) {
        SDL_GPUColorTargetInfo color_target = { .texture = colors[i], .clear_color = { 0.0f, 0.0f, 1.0f, 1.0f }, .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_STORE };
        SDL_GPUDepthStencilTargetInfo depth_target = { .texture = depths[i], .clear_depth = 1.0f, .load_op = i == 0 ? SDL_GPU_LOADOP_LOAD : SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_DONT_CARE };
        render_pass = SDL_BeginGPURenderPass(cmd, &color_target, 1, &depth_target);
        SDL_BindGPUGraphicsPipeline(render_pass, color_pipeline);
        SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);
        SDL_EndGPURenderPass(render_pass);
    }

    SDL_GPUCopyPass *copy_pass = SDL_BeginGPUCopyPass(cmd);
    for (Uint32 i = 0; i < 2; i++) {
        SDL_GPUTextureRegion region = { .texture = colors[i], .w = 1, .h = 1, .d = 1 };
        SDL_GPUTextureTransferInfo destination = { .transfer_buffer = transfer, .offset = i * 4 };
        SDL_DownloadFromGPUTexture(copy_pass, &region, &destination);
    }
    SDL_EndGPUCopyPass(copy_pass);
    if (!SDL_SubmitGPUCommandBuffer(cmd)) {
        return SDL_SetError("SDL_SubmitGPUCommandBuffer: %s", SDL_GetError());
    }
    SDL_WaitForGPUIdle(device);

    Uint8 *mapped = SDL_MapGPUTransferBuffer(device, transfer, false);
    if (!mapped) {
        return SDL_SetError("SDL_MapGPUTransferBuffer: %s", SDL_GetError());
    }
    SDL_memcpy(out_behind, mapped, 4);
    SDL_memcpy(out_control, mapped + 4, 4);
    SDL_UnmapGPUTransferBuffer(device, transfer);

    SDL_ReleaseGPUTransferBuffer(device, transfer);
    for (int i = 0; i < 2; i++) {
        SDL_ReleaseGPUTexture(device, colors[i]);
        SDL_ReleaseGPUTexture(device, depths[i]);
    }
    SDL_ReleaseGPUGraphicsPipeline(device, color_pipeline);
    SDL_ReleaseGPUGraphicsPipeline(device, depth_pipeline);
    return true;
}

static SDL_AssertState SDLCALL CountAssertion(const SDL_AssertData *data, void *userdata)
{
    SDL_Log("Assertion: %s", data->condition);
    (*(int *)userdata)++;
    return SDL_ASSERTION_IGNORE;
}

// In debug mode, binding a storage buffer created without the matching usage asserts, once for each of the four ways to bind one.
// Buffers with the matching usage bind in each of those ways without an assertion.
static bool BindStorageBuffersByUsage(SDL_GPUDevice *device, int *out_rejected, int *out_accepted_assertions)
{
    SDL_GPUBufferCreateInfo vertex_info = { .usage = SDL_GPU_BUFFERUSAGE_VERTEX, .size = 64 };
    SDL_GPUBufferCreateInfo storage_info = { .usage = SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, .size = 64 };
    SDL_GPUBufferCreateInfo compute_info = { .usage = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE, .size = 64 };
    SDL_GPUTextureCreateInfo target_info = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        .usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
        .width = 4,
        .height = 4,
        .layer_count_or_depth = 1,
        .num_levels = 1,
    };
    SDL_GPUBuffer *vertex_buffer = SDL_CreateGPUBuffer(device, &vertex_info);
    SDL_GPUBuffer *storage_buffer = SDL_CreateGPUBuffer(device, &storage_info);
    SDL_GPUBuffer *compute_buffer = SDL_CreateGPUBuffer(device, &compute_info);
    SDL_GPUTexture *target = SDL_CreateGPUTexture(device, &target_info);
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(device);
    if (!vertex_buffer || !storage_buffer || !compute_buffer || !target || !cmd) {
        return SDL_SetError("Creating the storage buffer binding resources failed: %s", SDL_GetError());
    }

    int assertions = 0;
    SDL_AssertionHandler original_handler = SDL_GetAssertionHandler(NULL);
    SDL_SetAssertionHandler(CountAssertion, &assertions);

    SDL_GPUColorTargetInfo color_target = { .texture = target, .load_op = SDL_GPU_LOADOP_CLEAR, .store_op = SDL_GPU_STOREOP_STORE };
    SDL_GPURenderPass *render_pass = SDL_BeginGPURenderPass(cmd, &color_target, 1, NULL);
    SDL_BindGPUVertexStorageBuffers(render_pass, 0, &storage_buffer, 1);
    SDL_BindGPUFragmentStorageBuffers(render_pass, 0, &storage_buffer, 1);
    SDL_EndGPURenderPass(render_pass);

    SDL_GPUStorageBufferReadWriteBinding accepted_binding = { .buffer = compute_buffer };
    SDL_GPUComputePass *accepted_pass = SDL_BeginGPUComputePass(cmd, NULL, 0, &accepted_binding, 1);
    if (accepted_pass) {
        SDL_EndGPUComputePass(accepted_pass);
    }
    SDL_GPUComputePass *compute_pass = SDL_BeginGPUComputePass(cmd, NULL, 0, NULL, 0);
    SDL_BindGPUComputeStorageBuffers(compute_pass, 0, &compute_buffer, 1);
    *out_accepted_assertions = assertions;
    SDL_BindGPUComputeStorageBuffers(compute_pass, 0, &vertex_buffer, 1);
    SDL_EndGPUComputePass(compute_pass);

    render_pass = SDL_BeginGPURenderPass(cmd, &color_target, 1, NULL);
    SDL_BindGPUVertexStorageBuffers(render_pass, 0, &vertex_buffer, 1);
    SDL_BindGPUFragmentStorageBuffers(render_pass, 0, &vertex_buffer, 1);
    SDL_EndGPURenderPass(render_pass);

    SDL_GPUStorageBufferReadWriteBinding read_write_binding = { .buffer = vertex_buffer };
    SDL_GPUComputePass *rejected_pass = SDL_BeginGPUComputePass(cmd, NULL, 0, &read_write_binding, 1);

    SDL_SetAssertionHandler(original_handler, NULL);
    *out_rejected = assertions - *out_accepted_assertions;

    SDL_CancelGPUCommandBuffer(cmd);
    SDL_ReleaseGPUTexture(device, target);
    SDL_ReleaseGPUBuffer(device, compute_buffer);
    SDL_ReleaseGPUBuffer(device, storage_buffer);
    SDL_ReleaseGPUBuffer(device, vertex_buffer);
    if (!accepted_pass) {
        return SDL_SetError("A compute pass did not begin with a read-write buffer created with COMPUTE_STORAGE_WRITE");
    }
    if (rejected_pass) {
        return SDL_SetError("A compute pass began with a read-write buffer created without COMPUTE_STORAGE_WRITE");
    }
    return true;
}

// Draws, caches bind groups and blits on a new device, then destroys it.
static bool UseAndDestroyDevice(void)
{
    SDL_GPUDevice *device = SDL_CreateGPUDevice(XDL_GPU_SHADERFORMAT_WGSL, true, NULL);
    if (!device) {
        return SDL_SetError("SDL_CreateGPUDevice: %s", SDL_GetError());
    }
    if (!DrawWithSharedSamplers(device)) {
        return false;
    }

    SDL_GPUTextureCreateInfo texture_info = {
        .type = SDL_GPU_TEXTURETYPE_2D,
        .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
        .usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
        .width = 4,
        .height = 4,
        .layer_count_or_depth = 1,
        .num_levels = 1,
    };
    SDL_GPUTexture *source = SDL_CreateGPUTexture(device, &texture_info);
    SDL_GPUTexture *destination = SDL_CreateGPUTexture(device, &texture_info);
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(device);
    if (!source || !destination || !cmd) {
        return SDL_SetError("Creating the blit resources failed: %s", SDL_GetError());
    }
    SDL_GPUBlitInfo blit = {
        .source = { .texture = source, .w = 4, .h = 4 },
        .destination = { .texture = destination, .w = 4, .h = 4 },
        .filter = SDL_GPU_FILTER_NEAREST,
    };
    SDL_BlitGPUTexture(cmd, &blit);
    if (!SDL_SubmitGPUCommandBuffer(cmd)) {
        return SDL_SetError("SDL_SubmitGPUCommandBuffer: %s", SDL_GetError());
    }
    SDL_WaitForGPUIdle(device);

    SDL_ReleaseGPUTexture(device, destination);
    SDL_ReleaseGPUTexture(device, source);
    SDL_DestroyGPUDevice(device);
    return true;
}

// run-test.mjs hides features from the adapter in its second run and sets this global.
EM_JS(bool, AreFeaturesHidden, (void), {
    return !!globalThis.xdlHiddenFeatures;
});

// SDL_CreateGPUDevice requests a high-performance adapter unless it is asked for low power, so this asks for the same one.
EM_ASYNC_JS(bool, AdapterHasFeature, (const char *name), {
    const adapter = await navigator.gpu.requestAdapter({ powerPreference: "high-performance" });
    return !!adapter && adapter.features.has(UTF8ToString(name));
});

EM_JS(bool, IsCanvasDisplayed, (void), {
    return getComputedStyle(document.querySelector("#canvas")).display !== "none";
});

// A window created hidden hides its canvas, SDL_ShowWindow and SDL_HideWindow show and hide it, and destroying the window shows it again.
static bool ShowAndHideWindow(void)
{
    SDL_Window *window = SDL_CreateWindow("XDL WebGPU test hidden window", 64, 64, SDL_WINDOW_HIDDEN);
    if (!window) {
        return SDL_SetError("SDL_CreateWindow(SDL_WINDOW_HIDDEN): %s", SDL_GetError());
    }
    bool created_hidden = !IsCanvasDisplayed();
    SDL_ShowWindow(window);
    bool shown = IsCanvasDisplayed();
    SDL_HideWindow(window);
    bool hidden = !IsCanvasDisplayed();
    SDL_DestroyWindow(window);
    bool destroyed_shown = IsCanvasDisplayed();
    SDL_Log("Canvas hidden at creation: %s, shown: %s, hidden: %s, shown after destroy: %s", created_hidden ? "yes" : "no", shown ? "yes" : "no", hidden ? "yes" : "no", destroyed_shown ? "yes" : "no");
    if (!created_hidden || !shown || !hidden || !destroyed_shown) {
        return SDL_SetError("The canvas did not follow the window's visibility");
    }
    return true;
}

// Requests an adapter and a device in the page, as an app that adopts them does, and imports both under the instance.
// Writes the device name the backend should report, which is empty when the browser hides every adapter field.
EM_ASYNC_JS(bool, RequestPageDevice, (WGPUInstance instance, WGPUAdapter *out_adapter, WGPUDevice *out_device, char *out_name, int name_size), {
    const adapter = await navigator.gpu.requestAdapter();
    if (!adapter) {
        return false;
    }
    const device = await adapter.requestDevice({ requiredFeatures: [...adapter.features] });
    globalThis.xdlTestPageDevice = device;
    const adapterPtr = WebGPU.importJsAdapter(adapter, instance);
    HEAPU32[out_adapter >> 2] = adapterPtr;
    HEAPU32[out_device >> 2] = WebGPU.importJsDevice(device, adapterPtr);
    const info = adapter.info;
    const name = info.description || [info.vendor, info.architecture, info.device].filter(Boolean).join(" ");
    const bytes = new TextEncoder().encode(name).subarray(0, name_size - 1);
    HEAPU8.set(bytes, out_name);
    HEAPU8[out_name + bytes.length] = 0;
    return true;
});

// Destroys the page's device and returns once its lost promise has settled, after the backend's own handler.
EM_ASYNC_JS(void, LosePageDevice, (void), {
    globalThis.xdlTestPageDevice.destroy();
    await globalThis.xdlTestPageDevice.lost;
});

EM_JS(int, CountDeviceLossWatches, (void), {
    return WebGPU.xdlDeviceLossWatches ? WebGPU.xdlDeviceLossWatches.size : 0;
});

// Adopts a device from the page and loses it there. The adopted device reports its adapter's name, fails to acquire command buffers
// after the loss, and destroying an adopted device drops the backend's watch on it.
static bool UseAndLoseAdoptedDevice(void)
{
    WGPUInstance instance = wgpuCreateInstance(NULL);
    WGPUAdapter adapter = NULL;
    WGPUDevice page_device = NULL;
    char expected_name[256];
    if (!instance || !RequestPageDevice(instance, &adapter, &page_device, expected_name, sizeof(expected_name))) {
        return SDL_SetError("Requesting a device in the page failed");
    }

    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetBooleanProperty(props, XDL_PROP_GPU_DEVICE_CREATE_SHADERS_WGSL_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, true);
    SDL_SetPointerProperty(props, XDL_PROP_GPU_DEVICE_CREATE_WEBGPU_INSTANCE_POINTER, instance);
    SDL_SetPointerProperty(props, XDL_PROP_GPU_DEVICE_CREATE_WEBGPU_ADAPTER_POINTER, adapter);
    SDL_SetPointerProperty(props, XDL_PROP_GPU_DEVICE_CREATE_WEBGPU_DEVICE_POINTER, page_device);

    // A device destroyed before its loss stops being watched.
    SDL_GPUDevice *device = SDL_CreateGPUDeviceWithProperties(props);
    if (!device) {
        return SDL_SetError("Adopting the page's device failed: %s", SDL_GetError());
    }
    int watches_while_adopted = CountDeviceLossWatches();
    SDL_DestroyGPUDevice(device);
    int watches_after_destroy = CountDeviceLossWatches();
    SDL_Log("Device loss watches: %d while a device is adopted, %d after destroying it", watches_while_adopted, watches_after_destroy);
    if (watches_while_adopted != 1 || watches_after_destroy != 0) {
        return SDL_SetError("Wrong number of device loss watches");
    }

    device = SDL_CreateGPUDeviceWithProperties(props);
    SDL_DestroyProperties(props);
    if (!device) {
        return SDL_SetError("Adopting the page's device again failed: %s", SDL_GetError());
    }

    const char *name = SDL_GetStringProperty(SDL_GetGPUDeviceProperties(device), SDL_PROP_GPU_DEVICE_NAME_STRING, NULL);
    SDL_Log("Adopted device name: \"%s\", page adapter name: \"%s\"", name ? name : "(unset)", expected_name);
    if (expected_name[0] == '\0' ? name != NULL : name == NULL || SDL_strcmp(name, expected_name) != 0) {
        return SDL_SetError("The adopted device's name does not match its adapter");
    }

    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(device);
    if (!cmd || !SDL_SubmitGPUCommandBuffer(cmd)) {
        return SDL_SetError("Submitting to the adopted device failed: %s", SDL_GetError());
    }
    SDL_WaitForGPUIdle(device);

    LosePageDevice();
    cmd = SDL_AcquireGPUCommandBuffer(device);
    SDL_Log("Acquiring a command buffer after the page lost the device: %s", cmd ? "succeeded" : SDL_GetError());
    if (cmd) {
        SDL_CancelGPUCommandBuffer(cmd);
        return SDL_SetError("A command buffer was acquired after the adopted device was lost");
    }

    SDL_DestroyGPUDevice(device);
    wgpuDeviceRelease(page_device);
    wgpuAdapterRelease(adapter);
    wgpuInstanceRelease(instance);
    return true;
}

SDL_AppResult SDL_AppInit(void **appstate, int argc, char **argv)
{
    SDL_free_func original_free;
    SDL_GetMemoryFunctions(&original_malloc, &original_calloc, &original_realloc, &original_free);
    SDL_SetMemoryFunctions(CountingMalloc, CountingCalloc, CountingRealloc, original_free);

    if (!SDL_Init(SDL_INIT_VIDEO)) {
        SDL_Log("SDL_Init failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }

    int driver_count = SDL_GetNumGPUDrivers();
    SDL_Log("SDL_GetNumGPUDrivers() = %d", driver_count);
    for (int i = 0; i < driver_count; i++) {
        SDL_Log("GPU driver %d: %s", i, SDL_GetGPUDriver(i));
    }

    // The GPU render driver is forced off on Emscripten, because it has no WGSL shaders and can hang without asyncify.
    for (int i = 0; i < SDL_GetNumRenderDrivers(); i++) {
        SDL_Log("Render driver %d: %s", i, SDL_GetRenderDriver(i));
        if (SDL_strcmp(SDL_GetRenderDriver(i), "gpu") == 0) {
            SDL_Log("The gpu render driver should not be available");
            return SDL_APP_FAILURE;
        }
    }

    AppState *state = SDL_calloc(1, sizeof(*state));
    *appstate = state;

    // PRIVATE keeps its stock meaning (a platform-private format) and must not select this backend.
    if (SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_PRIVATE, true, NULL) != NULL) {
        SDL_Log("SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_PRIVATE) unexpectedly succeeded");
        return SDL_APP_FAILURE;
    }
    SDL_Log("SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_PRIVATE) rejected: %s", SDL_GetError());

    if (!ShowAndHideWindow()) {
        SDL_Log("Showing and hiding a window failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }

    state->window = SDL_CreateWindow("XDL WebGPU test", 256, 256, 0);
    if (!state->window) {
        SDL_Log("SDL_CreateWindow failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    if (!IsCanvasDisplayed()) {
        SDL_Log("The canvas of a window created shown is hidden");
        return SDL_APP_FAILURE;
    }

    // Destroying a device must release the windows it still claims, so the window can be claimed again below.
    SDL_GPUDevice *transient_device = SDL_CreateGPUDevice(XDL_GPU_SHADERFORMAT_WGSL, true, NULL);
    if (!transient_device || !SDL_ClaimWindowForGPUDevice(transient_device, state->window)) {
        SDL_Log("Transient device setup failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    SDL_DestroyGPUDevice(transient_device);

    state->device = SDL_CreateGPUDevice(XDL_GPU_SHADERFORMAT_WGSL, true, NULL);
    if (!state->device) {
        SDL_Log("SDL_CreateGPUDevice failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    SDL_Log("Device shader formats: 0x%x", (unsigned)SDL_GetGPUShaderFormats(state->device));
    SDL_Log("Device driver: %s", SDL_GetGPUDeviceDriver(state->device));
    const char *device_name = SDL_GetStringProperty(SDL_GetGPUDeviceProperties(state->device), SDL_PROP_GPU_DEVICE_NAME_STRING, NULL);
    SDL_Log("Device name: %s", device_name ? device_name : "(unset)");

    if (!SDL_ClaimWindowForGPUDevice(state->device, state->window)) {
        SDL_Log("Claiming the window after destroying its previous device failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }

    // A window claimed by one device must not be claimable by another.
    SDL_GPUDevice *other_device = SDL_CreateGPUDevice(XDL_GPU_SHADERFORMAT_WGSL, true, NULL);
    if (!other_device) {
        SDL_Log("Second SDL_CreateGPUDevice failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    if (SDL_ClaimWindowForGPUDevice(other_device, state->window)) {
        SDL_Log("A second device claimed an already claimed window");
        return SDL_APP_FAILURE;
    }
    SDL_Log("Second claim rejected: %s", SDL_GetError());
    SDL_DestroyGPUDevice(other_device);

    // 256-byte rows at offset 0: WebGPU writes the app layout directly.
    static Uint8 pixels[TEST_WIDTH * TEST_HEIGHT * 4];
    if (!ClearAndDownload(state->device, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, TEST_WIDTH, TEST_HEIGHT, 0, pixels)) {
        SDL_Log("Clear and download failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    SDL_Log("Readback %dx%d: %u %u %u %u (uniform: %s)", TEST_WIDTH, TEST_HEIGHT, pixels[0], pixels[1], pixels[2], pixels[3], PixelsAreUniform(pixels, TEST_WIDTH * TEST_HEIGHT, 4) ? "yes" : "no");

    // Rows narrower than 256 bytes go through the padded staging buffer and are repacked on map.
    static Uint8 narrow_pixels[NARROW_WIDTH * NARROW_HEIGHT * 4];
    if (!ClearAndDownload(state->device, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, NARROW_WIDTH, NARROW_HEIGHT, 0, narrow_pixels)) {
        SDL_Log("Narrow clear and download failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    const Uint8 *last = narrow_pixels + (NARROW_WIDTH * NARROW_HEIGHT - 1) * 4;
    SDL_Log("Readback %dx%d last pixel: %u %u %u %u (uniform: %s)", NARROW_WIDTH, NARROW_HEIGHT, last[0], last[1], last[2], last[3], PixelsAreUniform(narrow_pixels, NARROW_WIDTH * NARROW_HEIGHT, 4) ? "yes" : "no");

    // 3-byte rows of a one-byte format: neither the rows nor the row offsets are 4-byte aligned.
    static Uint8 r8_pixels[3 * 2];
    if (!ClearAndDownload(state->device, SDL_GPU_TEXTUREFORMAT_R8_UNORM, 3, 2, 0, r8_pixels)) {
        SDL_Log("R8 clear and download failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    SDL_Log("Readback R8 3x2: %u %u %u / %u %u %u", r8_pixels[0], r8_pixels[1], r8_pixels[2], r8_pixels[3], r8_pixels[4], r8_pixels[5]);

    // 256-byte rows but a destination offset that is not texel aligned.
    static Uint8 offset_pixels[2 + TEST_WIDTH * 4];
    SDL_memset(offset_pixels, 7, sizeof(offset_pixels));
    if (!ClearAndDownload(state->device, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, TEST_WIDTH, 1, 2, offset_pixels)) {
        SDL_Log("Offset clear and download failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    SDL_Log("Readback %dx1 at offset 2: %u %u %u %u (uniform: %s)", TEST_WIDTH, offset_pixels[2], offset_pixels[3], offset_pixels[4], offset_pixels[5], PixelsAreUniform(offset_pixels + 2, TEST_WIDTH, 4) ? "yes" : "no");

    // Slices one row apart more than their height: every slice after the first must skip the filler row.
    static Uint8 volume_pixels[4 * 2 * 2 * 4];
    if (!UploadAndDownload3D(state->device, 4, 2, 2, 3, volume_pixels)) {
        SDL_Log("3D upload and download failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    bool slices_match = true;
    for (Uint32 i = 0; i < sizeof(volume_pixels); i++) {
        slices_match = slices_match && volume_pixels[i] == (i < sizeof(volume_pixels) / 2 ? 1 : 2);
    }
    SDL_Log("Upload 4x2x2 with rows_per_layer 3: slice 0 = %u, slice 1 = %u (match: %s)", volume_pixels[0], volume_pixels[sizeof(volume_pixels) / 2], slices_match ? "yes" : "no");
    if (!slices_match) {
        return SDL_APP_FAILURE;
    }

    bool pending_fence_finished = false;
    if (!WaitForFinishedAndPendingFences(state->device, &pending_fence_finished)) {
        SDL_Log("Fence wait test failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    SDL_Log("Waiting for all of a finished and a pending fence: pending fence finished: %s", pending_fence_finished ? "yes" : "no");
    if (!pending_fence_finished) {
        return SDL_APP_FAILURE;
    }

    // A used graphics and compute pipeline each hold one WebGPU pipeline, which releasing them destroys.
    int pipelines_before = CountLivePipelines();
    int pipelines_while_used = 0;
    if (!CreateAndReleasePipelines(state->device, &pipelines_while_used)) {
        SDL_Log("Creating and releasing pipelines failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    int pipelines_after = CountLivePipelines();
    SDL_Log("Live WebGPU pipelines: %d before creating pipelines, %d after using them, %d after releasing them", pipelines_before, pipelines_while_used, pipelines_after);
    if (pipelines_while_used != pipelines_before + 2 || pipelines_after != pipelines_before) {
        return SDL_APP_FAILURE;
    }

    // A released resource stays alive while a command buffer that bound it records or runs.
    int live_resources[2] = { 0 };
    if (!UseReleasedResources(state->device, live_resources)) {
        SDL_Log("Using released resources failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    SDL_Log("Live resources: %d before releasing 5 bound ones, %d after the submission", live_resources[0], live_resources[1]);
    if (live_resources[1] != live_resources[0] - 5) {
        return SDL_APP_FAILURE;
    }

    Uint8 multisample_pixel[4] = { 0 };
    if (!ReadMultisampleStorageTexture(state->device, multisample_pixel)) {
        SDL_Log("Reading a multisample storage texture failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    SDL_Log("Multisample storage texture: %u %u %u %u", multisample_pixel[0], multisample_pixel[1], multisample_pixel[2], multisample_pixel[3]);
    if (multisample_pixel[0] != 255 || multisample_pixel[3] != 255) {
        return SDL_APP_FAILURE;
    }

    // Creating and releasing a pipeline without a fragment shader leaves no layouts behind. The backend creates layouts only at a draw,
    // which is left out here, because cached bind groups keep their layouts until they expire. The first wait destroys resources released earlier.
    SDL_WaitForGPUIdle(state->device);
    int layouts_before_depth_only = CountLiveLayouts();
    SDL_GPUGraphicsPipeline *depth_only_pipeline = CreateDepthTestedPipeline(state->device, DEPTH_VERTEX_CODE("0.5"), false);
    if (!depth_only_pipeline) {
        SDL_Log("Creating a depth-only pipeline failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    SDL_ReleaseGPUGraphicsPipeline(state->device, depth_only_pipeline);
    SDL_WaitForGPUIdle(state->device);
    int layouts_after_depth_only = CountLiveLayouts();

    // A pipeline with a color target still needs a fragment shader, because WebGPU keeps color targets in the fragment state.
    SDL_GPUShader *depth_vertex_shader = CreateShader(state->device, DEPTH_VERTEX_CODE("0.5"), SDL_GPU_SHADERSTAGE_VERTEX, 0);
    if (!depth_vertex_shader) {
        SDL_Log("Creating the depth vertex shader failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    SDL_GPUColorTargetDescription color_without_fragment_target = { .format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM };
    SDL_GPUGraphicsPipelineCreateInfo color_without_fragment_info = {
        .vertex_shader = depth_vertex_shader,
        .primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST,
        .target_info = { .color_target_descriptions = &color_without_fragment_target, .num_color_targets = 1 },
    };
    int color_without_fragment_assertions = 0;
    SDL_AssertionHandler original_handler = SDL_GetAssertionHandler(NULL);
    SDL_SetAssertionHandler(CountAssertion, &color_without_fragment_assertions);
    SDL_GPUGraphicsPipeline *color_without_fragment = SDL_CreateGPUGraphicsPipeline(state->device, &color_without_fragment_info);
    SDL_SetAssertionHandler(original_handler, NULL);
    SDL_ReleaseGPUShader(state->device, depth_vertex_shader);
    SDL_Log("Pipeline with a color target and no fragment shader: %s, %d assertions", color_without_fragment ? "created" : "rejected", color_without_fragment_assertions);
    if (color_without_fragment || color_without_fragment_assertions != 1) {
        return SDL_APP_FAILURE;
    }

    Uint8 behind_pixel[4] = { 0 };
    Uint8 control_pixel[4] = { 0 };
    if (!DrawDepthOnly(state->device, behind_pixel, control_pixel)) {
        SDL_Log("Drawing with a depth-only pipeline failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    SDL_Log("Depth-only pipeline: pixel behind its depth %u %u %u %u, control pixel %u %u %u %u, live layouts %d before and %d after",
            behind_pixel[0], behind_pixel[1], behind_pixel[2], behind_pixel[3], control_pixel[0], control_pixel[1], control_pixel[2], control_pixel[3],
            layouts_before_depth_only, layouts_after_depth_only);
    if (behind_pixel[0] != 0 || behind_pixel[2] != 255 || control_pixel[0] != 255 || control_pixel[2] != 0 || layouts_after_depth_only != layouts_before_depth_only) {
        return SDL_APP_FAILURE;
    }

    int rejected_bindings = 0;
    int accepted_assertions = 0;
    if (!BindStorageBuffersByUsage(state->device, &rejected_bindings, &accepted_assertions)) {
        SDL_Log("Binding storage buffers by usage failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    SDL_Log("Storage buffer bindings: %d assertions for matching usage, %d of 4 rejected for wrong usage", accepted_assertions, rejected_bindings);
    if (accepted_assertions != 0 || rejected_bindings != 4) {
        return SDL_APP_FAILURE;
    }

    // Destroying a device must release every layout it created, including those of its blit pipelines and cached bind groups.
    int layouts_before_device = CountLiveLayouts();
    if (!UseAndDestroyDevice()) {
        SDL_Log("Using and destroying a device failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    int layouts_after_device = CountLiveLayouts();
    SDL_Log("Live layouts: %d before creating a device, %d after destroying it", layouts_before_device, layouts_after_device);
    if (layouts_after_device != layouts_before_device) {
        return SDL_APP_FAILURE;
    }

    if (!UseAndLoseAdoptedDevice()) {
        SDL_Log("Using and losing an adopted device failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }

    if (!DrawWithSharedSamplers(state->device)) {
        SDL_Log("Drawing with shared samplers failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    SDL_Log("Drew with the same texture and sampler under different bind group layouts");

    bool features_hidden = AreFeaturesHidden();
    bool float32_filterable = AdapterHasFeature("float32-filterable");
    bool texture_formats_tier1 = AdapterHasFeature("texture-formats-tier1");
    SDL_Log("Feature mode: %s", features_hidden ? "float32-filterable and the texture-formats tiers hidden" : "all adapter features");
    if (features_hidden && (float32_filterable || texture_formats_tier1)) {
        SDL_Log("float32-filterable or texture-formats-tier1 is still visible");
        return SDL_APP_FAILURE;
    }
    // The backend requests texture-formats-tier1 whenever the adapter has it, and samples the 16-bit norm formats only with it.
    static const SDL_GPUTextureFormat norm16_formats[] = { SDL_GPU_TEXTUREFORMAT_R16_UNORM, SDL_GPU_TEXTUREFORMAT_R16G16_UNORM, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_UNORM,
                                                           SDL_GPU_TEXTUREFORMAT_R16_SNORM, SDL_GPU_TEXTUREFORMAT_R16G16_SNORM, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_SNORM };
    for (int i = 0; i < SDL_arraysize(norm16_formats); i++) {
        if (SDL_GPUTextureSupportsFormat(state->device, norm16_formats[i], SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREUSAGE_SAMPLER) != texture_formats_tier1) {
            SDL_Log("16-bit norm format %d is reported as %s with texture-formats-tier1 %s", norm16_formats[i], texture_formats_tier1 ? "unsupported" : "supported", texture_formats_tier1 ? "present" : "absent");
            return SDL_APP_FAILURE;
        }
    }

    if (!SampleUnfilterableTextures(state->device, float32_filterable)) {
        SDL_Log("Sampling unfilterable textures failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    if (!SampleInCompute(state->device)) {
        SDL_Log("Sampling in compute failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    float blitted_value = 0.0f;
    if (!BlitFloatTexture(state->device, &blitted_value)) {
        SDL_Log("Blitting a 32-bit float texture failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    SDL_Log("Linear blit of a 32-bit float texture: %f", blitted_value);
    if (blitted_value != 0.75f) {
        return SDL_APP_FAILURE;
    }

    // A 4 x 1 texture has levels of 2 x 1 and 1 x 1. Each level averages pairs of the level above, and the sums are even.
    static const Uint8 narrow_level0[] = { 0, 10, 40, 40, 100, 30, 40, 80, 200, 250, 40, 120, 60, 150, 40, 160 };
    static const Uint8 narrow_expected[] = { 50, 20, 40, 60, 130, 200, 40, 140, 90, 110, 40, 100 };
    Uint8 narrow_levels[sizeof(narrow_expected)];
    if (!GenerateMipmapsAndDownload(state->device, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, 4, 1, 3, narrow_level0, narrow_levels)) {
        SDL_Log("Generating the mipmaps of a 4x1 texture failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    bool narrow_match = BytesWithin(narrow_levels, narrow_expected, sizeof(narrow_expected), 1);
    SDL_Log("Mipmaps of a 4x1 texture: level 1 starts %u %u %u %u, level 2 is %u %u %u %u (match: %s)",
            narrow_levels[0], narrow_levels[1], narrow_levels[2], narrow_levels[3], narrow_levels[8], narrow_levels[9], narrow_levels[10], narrow_levels[11], narrow_match ? "yes" : "no");
    if (!narrow_match) {
        return SDL_APP_FAILURE;
    }

    // Black and white average to 0.5 in linear light, which sRGB encodes as 188 of 255.
    static const Uint8 srgb_level0[] = { 0, 0, 0, 255, 255, 255, 255, 255, 255, 255, 255, 255, 0, 0, 0, 255 };
    static const Uint8 srgb_expected[] = { 188, 188, 188, 255 };
    Uint8 srgb_level1[sizeof(srgb_expected)];
    if (!GenerateMipmapsAndDownload(state->device, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB, 2, 2, 2, srgb_level0, srgb_level1)) {
        SDL_Log("Generating the mipmaps of a 2x2 sRGB texture failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    bool srgb_match = BytesWithin(srgb_level1, srgb_expected, sizeof(srgb_expected), 3);
    SDL_Log("Mipmaps of a 2x2 sRGB texture of black and white: level 1 is %u %u %u %u (match: %s)", srgb_level1[0], srgb_level1[1], srgb_level1[2], srgb_level1[3], srgb_match ? "yes" : "no");
    if (!srgb_match) {
        return SDL_APP_FAILURE;
    }

    Uint8 max_lod_pixels[8] = { 0 };
    if (!SampleLevelOneWithMaxLod(state->device, max_lod_pixels)) {
        SDL_Log("Sampling with max_lod failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    SDL_Log("Sampling level 1 with max_lod 0: %u %u %u %u, with max_lod 1000: %u %u %u %u",
            max_lod_pixels[0], max_lod_pixels[1], max_lod_pixels[2], max_lod_pixels[3], max_lod_pixels[4], max_lod_pixels[5], max_lod_pixels[6], max_lod_pixels[7]);
    if (!CheckChannel(max_lod_pixels, 0, 0, 255) || !CheckChannel(max_lod_pixels, 0, 1, 0) || !CheckChannel(max_lod_pixels, 1, 0, 0) || !CheckChannel(max_lod_pixels, 1, 1, 255)) {
        SDL_Log("%s", SDL_GetError());
        return SDL_APP_FAILURE;
    }

    // The backend reuses command buffers, fences and uniform staging memory, so a frame after warm-up allocates nothing.
    int frame_allocations = 0;
    if (!CountFrameAllocations(state->device, &frame_allocations)) {
        SDL_Log("Frame allocation test failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    SDL_Log("SDL allocations in %d frames after %d warm-up frames: %d", COUNTED_FRAMES, WARM_UP_FRAMES, frame_allocations);
    if (frame_allocations != 0) {
        return SDL_APP_FAILURE;
    }

    state->frame_source = CreateFrameSource(state->device, SDL_GetGPUSwapchainTextureFormat(state->device, state->window));
    if (!state->frame_source) {
        SDL_Log("SDL_CreateGPUTexture for the frame source failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }

    SDL_WaitForGPUIdle(state->device);
    state->futures_after_init = CountTrackedFutures();

    return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppIterate(void *appstate)
{
    AppState *state = appstate;

    // Halfway through warm-up, switch to SDR_LINEAR. A canvas has no sRGB format, so the backend renders through an sRGB view.
    // Asking whether a composition is supported must not change the current swapchain format.
    if (state->frames_submitted == WARM_UP_FRAMES / 2) {
        SDL_GPUTextureFormat sdr_format = SDL_GetGPUSwapchainTextureFormat(state->device, state->window);
        bool supported = SDL_WindowSupportsGPUSwapchainComposition(state->device, state->window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR_LINEAR);
        if (!supported || SDL_GetGPUSwapchainTextureFormat(state->device, state->window) != sdr_format) {
            SDL_Log("SDR_LINEAR query failed: supported %s, format %d before and %d after", supported ? "yes" : "no", sdr_format, SDL_GetGPUSwapchainTextureFormat(state->device, state->window));
            return SDL_APP_FAILURE;
        }
        if (!SDL_SetGPUSwapchainParameters(state->device, state->window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR_LINEAR, SDL_GPU_PRESENTMODE_VSYNC)) {
            SDL_Log("SDL_SetGPUSwapchainParameters(SDR_LINEAR) failed: %s", SDL_GetError());
            return SDL_APP_FAILURE;
        }
        SDL_GPUTextureFormat linear_format = SDL_GetGPUSwapchainTextureFormat(state->device, state->window);
        SDL_Log("SDR_LINEAR swapchain format: %d (sRGB: %s)", linear_format, linear_format == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB || linear_format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB ? "yes" : "no");
        if (linear_format != SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM_SRGB && linear_format != SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB) {
            return SDL_APP_FAILURE;
        }
        SDL_ReleaseGPUTexture(state->device, state->frame_source);
        state->frame_source = CreateFrameSource(state->device, linear_format);
        if (!state->frame_source) {
            SDL_Log("SDL_CreateGPUTexture for the SDR_LINEAR frame source failed: %s", SDL_GetError());
            return SDL_APP_FAILURE;
        }
    }

    allocation_count = 0;
    counting_allocations = state->frames_submitted >= WARM_UP_FRAMES;
    SDL_GPUCommandBuffer *cmd = SDL_AcquireGPUCommandBuffer(state->device);
    SDL_GPUTexture *swapchain_texture = NULL;
    if (!SDL_WaitAndAcquireGPUSwapchainTexture(cmd, state->window, &swapchain_texture, NULL, NULL)) {
        SDL_Log("SDL_WaitAndAcquireGPUSwapchainTexture failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }
    if (swapchain_texture) {
        SDL_GPUColorTargetInfo color_target = {
            .texture = swapchain_texture,
            .clear_color = { 0.1f, 0.2f, 0.3f, 1.0f },
            .load_op = SDL_GPU_LOADOP_CLEAR,
            .store_op = SDL_GPU_STOREOP_STORE,
        };
        SDL_EndGPURenderPass(SDL_BeginGPURenderPass(cmd, &color_target, 1, NULL));

        // A swapchain texture cannot be cycled. The second copy finds it in use by the first, so if it were cycled,
        // the frame would go to a new offscreen texture and WebGPU would report a destroyed texture used in a submit.
        SDL_GPUCopyPass *copy_pass = SDL_BeginGPUCopyPass(cmd);
        SDL_GPUTextureLocation source = { .texture = state->frame_source };
        SDL_GPUTextureLocation destination = { .texture = swapchain_texture };
        SDL_CopyGPUTextureToTexture(copy_pass, &source, &destination, 1, 1, 1, true);
        SDL_CopyGPUTextureToTexture(copy_pass, &source, &destination, 1, 1, 1, true);
        SDL_EndGPUCopyPass(copy_pass);

        // A blit binds a pipeline, a texture and a sampler, so it covers the bind group cache.
        SDL_GPUBlitInfo blit = {
            .source = { .texture = state->frame_source, .w = 1, .h = 1 },
            .destination = { .texture = swapchain_texture, .w = 16, .h = 16 },
            .load_op = SDL_GPU_LOADOP_LOAD,
            .filter = SDL_GPU_FILTER_NEAREST,
        };
        SDL_BlitGPUTexture(cmd, &blit);
    }
    bool submitted = SDL_SubmitGPUCommandBuffer(cmd);
    counting_allocations = false;
    state->presented_frame_allocations += allocation_count;
    if (!submitted) {
        SDL_Log("SDL_SubmitGPUCommandBuffer failed: %s", SDL_GetError());
        return SDL_APP_FAILURE;
    }

    state->frames_submitted++;
    SDL_Log("Frame %d submitted", state->frames_submitted);
    if (state->frames_submitted < FRAMES_TO_SUBMIT) {
        return SDL_APP_CONTINUE;
    }

    SDL_WaitForGPUIdle(state->device);
    int futures_after_frames = CountTrackedFutures();
    SDL_Log("Tracked futures: %d after init, %d after %d frames", state->futures_after_init, futures_after_frames, FRAMES_TO_SUBMIT);
    SDL_Log("SDL allocations in %d presented frames after %d warm-up frames: %d", COUNTED_FRAMES, WARM_UP_FRAMES, state->presented_frame_allocations);
    return futures_after_frames <= state->futures_after_init && state->presented_frame_allocations == 0 ? SDL_APP_SUCCESS : SDL_APP_FAILURE;
}

SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event)
{
    return event->type == SDL_EVENT_QUIT ? SDL_APP_SUCCESS : SDL_APP_CONTINUE;
}

void SDL_AppQuit(void *appstate, SDL_AppResult result)
{
    AppState *state = appstate;
    if (state) {
        if (state->device) {
            SDL_WaitForGPUIdle(state->device);
            SDL_ReleaseGPUTexture(state->device, state->frame_source);
            if (state->window) {
                SDL_ReleaseWindowFromGPUDevice(state->device, state->window);
            }
            SDL_DestroyGPUDevice(state->device);
        }
        SDL_DestroyWindow(state->window);
        SDL_free(state);
    }
    SDL_Log("XDL WebGPU test %s", result == SDL_APP_SUCCESS ? "PASSED" : "FAILED");
}
