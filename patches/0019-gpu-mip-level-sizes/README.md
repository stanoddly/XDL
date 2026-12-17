# Floor mip level sizes at 1

Each side of a mip level is `max(1, size >> level)`. In stock SDL, several places compute `size >> level` without the floor, so the smallest levels of a non-square texture can get a side of 0.

For example, a 1024 × 256 texture has 11 levels. Level 9 is 2 × 1 and level 10 is 1 × 1, but `256 >> 9` and `256 >> 10` are 0.

- `VULKAN_GenerateMipmaps` blits level 9 as 2 × 0 and level 10 as 1 × 0. The validation layer reports `VUID-vkCmdBlitImage-dstOffsets-12519`, and both levels stay undefined.
- `SDL_GPU_BlitCommon` divides by the source level's size to get its texture coordinates. With a source level of height 0, the coordinates are NaN or infinite, and the graphics APIs leave sampling at such coordinates undefined. Direct3D 12 and WebGPU generate mipmaps through it, so on Direct3D 12 level 10 samples level 9 at such coordinates, although `D3D12_GenerateMipmaps` floors its own region sizes. An app's own blit from such a level does the same on Direct3D 12, Metal and WebGPU.
- `BeginRenderPass` on Direct3D 12, Metal and Vulkan sizes the pass from its smallest target. A target of level 9 or 10 gives a height of 0. Direct3D 12 and Metal set a scissor of height 0, so a blit into such a level draws nothing, and on Direct3D 12 neither does mipmap generation. Vulkan creates a framebuffer of height 0, which the validation layer reports as `VUID-VkFramebufferCreateInfo-height-00887`, and does not clear the level.

This patch floors each computed size at 1 in all these places. Metal generates mipmaps with `generateMipmapsForTexture`, which is not affected. `0007-webgpu-backend` floors the sizes in `WEBGPU_GenerateMipmaps` itself.

## When to drop it

Upstream fixed the Vulkan part in `b6919f36` on main and in `2b466520` on release-3.4.x, after release-3.4.22. The Vulkan commit is the same change, so the export drops it at the first SDL release that contains it. The other parts stay until upstream floors them too.

## Testing

`testgpumipmaps` fills the levels below the first of small textures in four cases and downloads every level with `SDL_DownloadFromGPUTexture`. Every level below the first starts with a sentinel value, so a level that is skipped fails.

- A 4 × 1 `R8G8B8A8_UNORM` texture: levels 1 and 2 hold the averages of the levels above them. Its 2 × 1 and 1 × 1 levels have a height of 0 without the floor.
- A 2 × 2 `R8G8B8A8_UNORM_SRGB` texture with two black and two white texels: level 1 holds about 188, which is 0.5 in linear light, not 128. This checks that generation averages in linear light. Metal does not document whether `generateMipmapsForTexture` does.
- The 4 × 1 texture again, with levels 1 and 2 each cleared to red by a render pass. This checks `BeginRenderPass` on Vulkan, whose mipmap generation uses no render pass.
- The 4 × 1 texture again, with `SDL_BlitGPUTexture` copying a 1 × 1 red texture into levels 1 and 2. On Direct3D 12 and Metal a blit draws into the level, so this checks their `BeginRenderPass`. Metal's mipmap generation and a clear do not depend on the scissor.

Run it by hand with `SDL_GPU_DRIVER=vulkan` and `SDL_GPU_DRIVER=direct3d12`, and with `SDL_GPU_DRIVER=metal` on a Mac. It is not in `ctest`, because CI has no GPU. It must pass, and on Vulkan with the validation layer and on Direct3D 12 with the debug layer, it must report no validation messages. Stock SDL on Vulkan fails the 4 × 1 mipmap and clear cases.

No test fails without the shared blit part. A level 1 texel high returns its only row wherever it is sampled, so a result differs only where the GPU samples a NaN coordinate as no texel at all. `tests/webgpu` runs the same two cases through the WebGPU backend, which blits through `SDL_GPU_BlitCommon`; on Chromium over Vulkan on RADV they pass with and without that part.
