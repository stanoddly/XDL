# Defer Vulkan memory defrag while a command buffer is open

SDL's Vulkan backend can defragment memory on any submit when no window is claimed, and otherwise on a submit that requested a swapchain texture. Defrag copies each texture and buffer of an allocation to new memory and points its container at the copy. It only skips allocations that a transfer references, so a texture or buffer that another command buffer, still open, renders to or writes as storage can be moved. That command buffer still holds the old one, so its writes land there, and every later use reads the copy without them. Validation reports nothing.

For example, command buffer A clears texture T to red and stays open. Creating a large texture then submits and moves T. A's submit clears the old T, and T reads back with its color from before A.

Since SDL 3.4.22 (upstream `932647423`, libsdl-org/SDL#16685), defrag returns the old texture or buffer to its default layout after the copy, so an open command buffer that only reads it reads it correctly. Writes are still lost.

This patch counts open command buffers and lets a submit defragment only when no other one is open. For example, with an upload command buffer and a frame command buffer open, submitting the uploads defers defrag, and submitting the frame then runs it.

Some apps now defragment rarely or never:

- With a window claimed, only a submit that requested a swapchain texture can defragment. An app whose uploads are still open when it submits its frame never defragments.
- An app that always keeps another command buffer open never defragments, and one that often does defragments rarely. `SDL_CreateGPUTexture` also opens and submits a command buffer of its own, which counts.

While defrag waits, free space in the queued allocations cannot be reused and no more allocations are queued, so the app can use more memory.

Defrag also reads each texture's container, which `SDL_ReleaseGPUTexture` on another thread frees at once. Defrag now holds the dispose lock, so the release waits until defrag has finished. Before this, a release during defrag was a use-after-free.

Defrag can still act on a texture or buffer that another thread is creating. Before it has a container, defrag can crash. For a texture, after that but before its first barrier, defrag copies it from the wrong layout, and validation reports `VUID-vkCmdDraw-None-09600` with layout `UNDEFINED`. This affects apps that create resources on one thread while another submits. Stock SDL has this too.

## Testing

On Vulkan, with validation on and no window claimed:

1. Create many small color target textures, such as 200 of 64 x 64 RGBA, release every second one, and submit, to leave holes in memory. Clear one of the remaining textures, T, to blue, and submit.
2. Acquire command buffer A, clear T to red in a render pass, and keep A open.
3. Create a texture larger than 2 MiB, such as 1024 x 1024 RGBA, which finds no hole and marks the allocations for defrag. Creating a texture also submits.
4. Submit A, wait for it, and download T.

Stock SDL moves T at step 3, and T reads blue. With this patch, T moves when A is submitted, after A's clear, and reads red. Neither reports a validation error. A temporary log in `VULKAN_INTERNAL_DefragmentMemory` shows which submit moved T.

For the dispose lock, add threads that repeatedly create and release textures of mixed sizes, and build with AddressSanitizer. Stock SDL reports a `heap-use-after-free` in `VULKAN_Submit`, on memory freed by `VULKAN_ReleaseTexture`, within a few runs. With this patch, AddressSanitizer reports no use-after-free. With validation on, these threads can still report the `UNDEFINED` case above.
