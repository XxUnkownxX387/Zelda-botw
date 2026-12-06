// ReShade FX -> Vulkan execution engine (step B/C).
//
// Step B: one-shot offscreen self-test (LARECOMP_FX_VK_TEST=1).
// Step C: per-frame integration into the game's present pipeline (LARECOMP_FX_GAME_TEST=1).
//
// It uses the project's Vulkan device, queue, VMA allocator, and the step A FX compiler.
// No second Vulkan device, no swapchain ownership.
#pragma once

#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

// Opaque handle for the FX runtime state.
typedef struct FxVkContext FxVkContext;

// Initialize the FX runtime: compiles the effect, creates pipeline and persistent resources.
// Returns a context handle, or NULL on failure (logged).
// `src_format` is the format of the game image that will be fed to the effect.
// `width`/`height` are the dimensions of the game image.
// The context owns its destination image (created internally, format = VK_FORMAT_R8G8B8A8_UNORM).
FxVkContext *fx_vk_init(VkFormat src_format, uint32_t width, uint32_t height);

// Execute one FX pass: reads from `src_view`, writes to the context's internal destination image,
// and returns the destination image view (valid until next execute or cleanup).
// `cb` must be a command buffer outside any render pass.
// `amount` is the uniform value (0.0 to 1.0).
// Returns VK_NULL_HANDLE on failure (logged, falls back to src_view).
VkImageView fx_vk_execute(VkCommandBuffer cb, FxVkContext *ctx, VkImageView src_view, float amount);

// Clean up all FX resources.
void fx_vk_cleanup(FxVkContext *ctx);

// Step B self-test: runs the offscreen validation with Amount = 0.0, 0.5, 1.0.
// Does nothing unless LARECOMP_FX_VK_TEST=1.
// Returns 0 on success or disabled, 1 on failure.
int fx_vk_selftest_if_requested(void);

#ifdef __cplusplus
}
#endif