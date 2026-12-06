// ReShade FX compiler self-test entry point.
//
// The test does nothing unless LARECOMP_FX_TEST=1 is set in the process
// environment. It is called once from plat_init(), before the render thread is
// created, and never touches Vulkan or the game image.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Returns 0 when the test is disabled or succeeds, 1 when it is enabled and
// fails.
int fx_selftest_if_requested(void);

#ifdef __cplusplus
}
#endif
