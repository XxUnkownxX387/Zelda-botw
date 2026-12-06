// ReShade FX -> Vulkan execution self-test (step B).
//
// One-shot, offscreen: it compiles Example.fx with the step A compiler, creates the
// real Vulkan objects, renders into a private image and reads the pixels back. It
// never touches the game's rendering, textures, post_process() or settings.
//
// It does nothing unless LARECOMP_FX_VK_TEST=1. It must be called after the Vulkan
// device exists and before the game's threads are allowed to submit work (see
// runtime/nvn/vulkan/device.c ui_window_init).
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Returns 0 when the test is disabled or succeeds, 1 when it is enabled and fails.
int fx_vk_selftest_if_requested(void);

#ifdef __cplusplus
}
#endif
