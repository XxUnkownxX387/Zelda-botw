// ReShade FX -> Vulkan execution self-test (step B).
//
// The step A compiler turns Example.fx into two SPIR-V modules (vertex and pixel).
// This file runs them on the real device, offscreen, and proves the GPU produced
// the expected pixels:
//
//   source:  64x64 RGBA8, five vertical stripes (red, green, blue, white, gray)
//   shader:  Example.fx, pixel shader lerps the sampled colour to its luma
//   amounts: 0.0, 0.5, 1.0, written to the real UBO at the offset the compiler gave
//   output:  read back through a host-visible buffer and checked per pixel
//
// It uses the project's Vulkan device, queue, VMA allocator, dynamic-rendering /
// render-pass abstraction (vk_begin_rendering, vk_rp_compat) and the step A FX
// compiler. No second Vulkan device, no swapchain, no game image, no game code.
//
// Everything is guarded by LARECOMP_FX_VK_TEST=1. Without it this file does no
// work at all.

#ifdef __ANDROID__

#include "fx_vk.h"

#include "fx_compiler.hpp"
#include "fx_example_source.h"

#include "../nvn/vulkan/vk.h"
#include "../rt.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <time.h>

namespace {

constexpr uint32_t kWidth = 64;
constexpr uint32_t kHeight = 64;
constexpr int kStripeCount = 5;
constexpr int kTolerance = 2;  // 8-bit UNORM rounding (float shader -> RGBA8 attachment)

struct Pixel {
	uint8_t r, g, b, a;
};

const Pixel kStripes[kStripeCount] = {
	{255, 0, 0, 255},
	{0, 255, 0, 255},
	{0, 0, 255, 255},
	{255, 255, 255, 255},
	{128, 128, 128, 255},
};

const char *vk_result_name(VkResult r) {
	switch (r) {
	case VK_SUCCESS: return "VK_SUCCESS";
	case VK_NOT_READY: return "VK_NOT_READY";
	case VK_TIMEOUT: return "VK_TIMEOUT";
	case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
	case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
	case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
	case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
	case VK_ERROR_MEMORY_MAP_FAILED: return "VK_ERROR_MEMORY_MAP_FAILED";
	case VK_ERROR_LAYER_NOT_PRESENT: return "VK_ERROR_LAYER_NOT_PRESENT";
	case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
	case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
	case VK_ERROR_INCOMPATIBLE_DRIVER: return "VK_ERROR_INCOMPATIBLE_DRIVER";
	case VK_ERROR_TOO_MANY_OBJECTS: return "VK_ERROR_TOO_MANY_OBJECTS";
	case VK_ERROR_FORMAT_NOT_SUPPORTED: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
	case VK_ERROR_FRAGMENTED_POOL: return "VK_ERROR_FRAGMENTED_POOL";
	case VK_ERROR_OUT_OF_POOL_MEMORY: return "VK_ERROR_OUT_OF_POOL_MEMORY";
	case VK_ERROR_INVALID_EXTERNAL_HANDLE: return "VK_ERROR_INVALID_EXTERNAL_HANDLE";
	case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
	case VK_ERROR_UNKNOWN: return "VK_ERROR_UNKNOWN";
	default: return "unknown VkResult";
	}
}

double now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1.0e6;
}

// All test objects, released in reverse creation order. The destructor also runs
// on the error paths, so a failed step never leaks.
struct Resources {
	VkShaderModule vs = VK_NULL_HANDLE;
	VkShaderModule ps = VK_NULL_HANDLE;

	VkBuffer ubo = VK_NULL_HANDLE;
	VmaAllocation ubo_alloc = VK_NULL_HANDLE;
	void *ubo_ptr = nullptr;

	VkBuffer staging = VK_NULL_HANDLE;
	VmaAllocation staging_alloc = VK_NULL_HANDLE;
	void *staging_ptr = nullptr;

	VkBuffer readback = VK_NULL_HANDLE;
	VmaAllocation readback_alloc = VK_NULL_HANDLE;
	void *readback_ptr = nullptr;

	VkImage src = VK_NULL_HANDLE;
	VmaAllocation src_alloc = VK_NULL_HANDLE;
	VkImageView src_view = VK_NULL_HANDLE;

	VkImage dst = VK_NULL_HANDLE;
	VmaAllocation dst_alloc = VK_NULL_HANDLE;
	VkImageView dst_view = VK_NULL_HANDLE;
	VkImageLayout dst_layout = VK_IMAGE_LAYOUT_UNDEFINED;

	VkSampler sampler = VK_NULL_HANDLE;

	VkDescriptorSetLayout set_layout[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
	VkDescriptorPool desc_pool = VK_NULL_HANDLE;
	VkDescriptorSet desc_set[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
	VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
	VkPipeline pipeline = VK_NULL_HANDLE;

	VkCommandPool cmd_pool = VK_NULL_HANDLE;
	VkCommandBuffer cmd = VK_NULL_HANDLE;
	VkFence fence = VK_NULL_HANDLE;
	VkQueryPool query = VK_NULL_HANDLE;

	~Resources() { release(); }

	void release(void) {
		// The classic render-pass path caches framebuffers by view; drop ours
		// before the view goes (dynamic rendering has no such cache).
		if (dst_view != VK_NULL_HANDLE) {
			vk_rp_forget_view(dst_view);
			vkDestroyImageView(g_vk.dev, dst_view, NULL);
			dst_view = VK_NULL_HANDLE;
		}
		if (src_view != VK_NULL_HANDLE) {
			vkDestroyImageView(g_vk.dev, src_view, NULL);
			src_view = VK_NULL_HANDLE;
		}
		if (dst != VK_NULL_HANDLE) {
			vmaDestroyImage(g_vk.vma, dst, dst_alloc);
			dst = VK_NULL_HANDLE;
			dst_alloc = VK_NULL_HANDLE;
		}
		if (src != VK_NULL_HANDLE) {
			vmaDestroyImage(g_vk.vma, src, src_alloc);
			src = VK_NULL_HANDLE;
			src_alloc = VK_NULL_HANDLE;
		}
		if (readback != VK_NULL_HANDLE) {
			vmaDestroyBuffer(g_vk.vma, readback, readback_alloc);
			readback = VK_NULL_HANDLE;
			readback_alloc = VK_NULL_HANDLE;
			readback_ptr = nullptr;
		}
		if (staging != VK_NULL_HANDLE) {
			vmaDestroyBuffer(g_vk.vma, staging, staging_alloc);
			staging = VK_NULL_HANDLE;
			staging_alloc = VK_NULL_HANDLE;
			staging_ptr = nullptr;
		}
		if (ubo != VK_NULL_HANDLE) {
			vmaDestroyBuffer(g_vk.vma, ubo, ubo_alloc);
			ubo = VK_NULL_HANDLE;
			ubo_alloc = VK_NULL_HANDLE;
			ubo_ptr = nullptr;
		}
		if (query != VK_NULL_HANDLE) {
			vkDestroyQueryPool(g_vk.dev, query, NULL);
			query = VK_NULL_HANDLE;
		}
		if (fence != VK_NULL_HANDLE) {
			vkDestroyFence(g_vk.dev, fence, NULL);
			fence = VK_NULL_HANDLE;
		}
		if (cmd_pool != VK_NULL_HANDLE) {
			vkDestroyCommandPool(g_vk.dev, cmd_pool, NULL);
			cmd_pool = VK_NULL_HANDLE;
			cmd = VK_NULL_HANDLE;
		}
		if (pipeline != VK_NULL_HANDLE) {
			vkDestroyPipeline(g_vk.dev, pipeline, NULL);
			pipeline = VK_NULL_HANDLE;
		}
		if (pipe_layout != VK_NULL_HANDLE) {
			vkDestroyPipelineLayout(g_vk.dev, pipe_layout, NULL);
			pipe_layout = VK_NULL_HANDLE;
		}
		if (desc_pool != VK_NULL_HANDLE) {
			vkDestroyDescriptorPool(g_vk.dev, desc_pool, NULL);
			desc_pool = VK_NULL_HANDLE;
			desc_set[0] = desc_set[1] = VK_NULL_HANDLE;
		}
		for (int i = 0; i < 2; ++i) {
			if (set_layout[i] != VK_NULL_HANDLE) {
				vkDestroyDescriptorSetLayout(g_vk.dev, set_layout[i], NULL);
				set_layout[i] = VK_NULL_HANDLE;
			}
		}
		if (sampler != VK_NULL_HANDLE) {
			vkDestroySampler(g_vk.dev, sampler, NULL);
			sampler = VK_NULL_HANDLE;
		}
		if (ps != VK_NULL_HANDLE) {
			vkDestroyShaderModule(g_vk.dev, ps, NULL);
			ps = VK_NULL_HANDLE;
		}
		if (vs != VK_NULL_HANDLE) {
			vkDestroyShaderModule(g_vk.dev, vs, NULL);
			vs = VK_NULL_HANDLE;
		}
	}
};

#define FX_VK_CHECK(step, expr)                                                                       \
	do {                                                                                              \
		VkResult fxr_ = (expr);                                                                       \
		if (fxr_ != VK_SUCCESS) {                                                                     \
			LOG("[fx-vk] %s failed: VkResult %d (%s)\n", (step), (int)fxr_, vk_result_name(fxr_));    \
			return false;                                                                             \
		}                                                                                             \
	} while (0)

bool begin_command_buffer(Resources &r) {
	VkResult res = vkResetCommandPool(g_vk.dev, r.cmd_pool, 0);
	if (res != VK_SUCCESS) {
		LOG("[fx-vk] vkResetCommandPool failed: VkResult %d (%s)\n", (int)res, vk_result_name(res));
		return false;
	}
	VkCommandBufferBeginInfo bi = {};
	bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	res = vkBeginCommandBuffer(r.cmd, &bi);
	if (res != VK_SUCCESS) {
		LOG("[fx-vk] vkBeginCommandBuffer failed: VkResult %d (%s)\n", (int)res, vk_result_name(res));
		return false;
	}
	return true;
}

bool submit_and_wait(Resources &r, const char *what) {
	VkResult res = vkEndCommandBuffer(r.cmd);
	if (res != VK_SUCCESS) {
		LOG("[fx-vk] %s: vkEndCommandBuffer failed: VkResult %d (%s)\n", what, (int)res, vk_result_name(res));
		return false;
	}
	VkSubmitInfo si = {};
	si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	si.commandBufferCount = 1;
	si.pCommandBuffers = &r.cmd;
	res = vkResetFences(g_vk.dev, 1, &r.fence);
	if (res != VK_SUCCESS) {
		LOG("[fx-vk] %s: vkResetFences failed: VkResult %d (%s)\n", what, (int)res, vk_result_name(res));
		return false;
	}
	res = vkQueueSubmit(g_vk.queue, 1, &si, r.fence);
	if (res != VK_SUCCESS) {
		LOG("[fx-vk] %s: vkQueueSubmit failed: VkResult %d (%s)\n", what, (int)res, vk_result_name(res));
		return false;
	}
	res = vkWaitForFences(g_vk.dev, 1, &r.fence, VK_TRUE, UINT64_MAX);
	if (res != VK_SUCCESS) {
		LOG("[fx-vk] %s: vkWaitForFences failed: VkResult %d (%s)\n", what, (int)res, vk_result_name(res));
		// The GPU may still be using the objects: make the error path safe.
		vkDeviceWaitIdle(g_vk.dev);
		return false;
	}
	return true;
}

void image_barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout old_layout, VkImageLayout new_layout,
                   VkPipelineStageFlags src_stage, VkAccessFlags src_access, VkPipelineStageFlags dst_stage,
                   VkAccessFlags dst_access) {
	VkImageMemoryBarrier b = {};
	b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	b.oldLayout = old_layout;
	b.newLayout = new_layout;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = image;
	b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	b.subresourceRange.baseMipLevel = 0;
	b.subresourceRange.levelCount = 1;
	b.subresourceRange.baseArrayLayer = 0;
	b.subresourceRange.layerCount = 1;
	b.srcAccessMask = src_access;
	b.dstAccessMask = dst_access;
	vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1, &b);
}

bool run_fx_vk_test(void) {
	LOG("[fx-vk] LARECOMP_FX_VK_TEST=1: compiling Example.fx\n");

	const fx::CompileResult compiled = fx::compile_fx(kFxExampleSource, "Example.fx");
	if (!compiled.ok) {
		LOG("[fx-vk] compile failed: %zu error(s)\n", compiled.errors.size());
		for (const std::string &e : compiled.errors)
			LOG("[fx-vk] error: %s\n", e.c_str());
		return false;
	}
	LOG("[fx-vk] compiled: %zu technique(s), %zu pass(es), UBO %u bytes\n", compiled.technique_count,
	    compiled.passes.size(), compiled.uniform_buffer_size);
	if (compiled.passes.empty()) {
		LOG("[fx-vk] no pass produced\n");
		return false;
	}

	const fx::CompiledPass &pass = compiled.passes[0];
	LOG("[fx-vk] technique '%s', pass '%s', VS entry '%s', PS entry '%s'\n", pass.technique_name.c_str(),
	    pass.pass_name.empty() ? "(unnamed)" : pass.pass_name.c_str(), pass.vs_entry_point.c_str(),
	    pass.ps_entry_point.c_str());

	const fx::UniformInfo *amount = nullptr;
	for (const fx::UniformInfo &u : compiled.uniforms) {
		if (u.name == "Amount") {
			amount = &u;
			break;
		}
	}
	if (amount == nullptr) {
		LOG("[fx-vk] uniform 'Amount' not found in the compiled effect\n");
		return false;
	}
	if (amount->size != 4 || amount->offset + 4 > compiled.uniform_buffer_size) {
		LOG("[fx-vk] uniform 'Amount' unusable: offset %u, size %u, UBO %u\n", amount->offset, amount->size,
		    compiled.uniform_buffer_size);
		return false;
	}
	LOG("[fx-vk] uniform Amount: offset %u, size %u (read from the compiler)\n", amount->offset, amount->size);

	LOG("[fx-vk] device: %s (vendor 0x%04x, API %u.%u), dynamic rendering %d, sync2 %d\n",
	    g_vk.props.deviceName, g_vk.props.vendorID, VK_API_VERSION_MAJOR(g_vk.api), VK_API_VERSION_MINOR(g_vk.api),
	    g_vk.dyn_render ? 1 : 0, g_vk.sync2 ? 1 : 0);

	const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
	VkFormatProperties fp = {};
	vkGetPhysicalDeviceFormatProperties(g_vk.phys, format, &fp);
	const VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
	                                    VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
	LOG("[fx-vk] RGBA8 optimal features 0x%08x (need 0x%08x)\n", fp.optimalTilingFeatures, needed);
	if ((fp.optimalTilingFeatures & needed) != needed) {
		LOG("[fx-vk] FAIL: RGBA8 lacks sampled/color-attachment/transfer support on this GPU\n");
		return false;
	}

	bool timestamps = false;
	uint32_t nqf = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nqf, NULL);
	if (nqf > 0) {
		std::vector<VkQueueFamilyProperties> qf(nqf);
		vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nqf, qf.data());
		if (g_vk.qfam < nqf && qf[g_vk.qfam].timestampValidBits > 0 && g_vk.props.limits.timestampPeriod > 0.0f) {
			timestamps = true;
			LOG("[fx-vk] timestamps: yes (%u valid bits, %.2f ns period)\n", qf[g_vk.qfam].timestampValidBits,
			    g_vk.props.limits.timestampPeriod);
		}
	}
	if (!timestamps)
		LOG("[fx-vk] timestamps: no (GPU timing will be reported as unavailable)\n");

	Resources r;

	// ---- shader modules (the real entry point names from the compiler) ----
	double t = now_ms();
	VkShaderModuleCreateInfo smi = {};
	smi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	smi.codeSize = pass.vs_spirv.size() * sizeof(uint32_t);
	smi.pCode = pass.vs_spirv.data();
	FX_VK_CHECK("vkCreateShaderModule(VS)", vkCreateShaderModule(g_vk.dev, &smi, NULL, &r.vs));
	smi.codeSize = pass.ps_spirv.size() * sizeof(uint32_t);
	smi.pCode = pass.ps_spirv.data();
	FX_VK_CHECK("vkCreateShaderModule(PS)", vkCreateShaderModule(g_vk.dev, &smi, NULL, &r.ps));
	LOG("[fx-vk] shader modules created in %.3f ms: VS %zu bytes, PS %zu bytes\n", now_ms() - t,
	    pass.vs_spirv.size() * sizeof(uint32_t), pass.ps_spirv.size() * sizeof(uint32_t));

	const VkDeviceSize pixel_bytes = (VkDeviceSize)kWidth * kHeight * 4;

	// ---- uniform buffer: written at the compiler's offset, bound with its size ----
	{
		const VkDeviceSize ubo_size = 16;  // >= the 4-byte block; offset 0 stays aligned
		VkBufferCreateInfo bi = {};
		bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		bi.size = ubo_size;
		bi.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
		bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		VmaAllocationCreateInfo ai = {};
		ai.usage = VMA_MEMORY_USAGE_AUTO;
		ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo info = {};
		FX_VK_CHECK("vmaCreateBuffer(UBO)", vmaCreateBuffer(g_vk.vma, &bi, &ai, &r.ubo, &r.ubo_alloc, &info));
		r.ubo_ptr = info.pMappedData;
		if (r.ubo_ptr == nullptr) {
			LOG("[fx-vk] UBO allocation is not mapped\n");
			return false;
		}
	}

	// ---- source image: five vertical stripes ----
	{
		VkBufferCreateInfo bi = {};
		bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		bi.size = pixel_bytes;
		bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
		bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		VmaAllocationCreateInfo ai = {};
		ai.usage = VMA_MEMORY_USAGE_AUTO;
		ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo info = {};
		FX_VK_CHECK("vmaCreateBuffer(staging)", vmaCreateBuffer(g_vk.vma, &bi, &ai, &r.staging, &r.staging_alloc, &info));
		r.staging_ptr = info.pMappedData;
		if (r.staging_ptr == nullptr) {
			LOG("[fx-vk] staging allocation is not mapped\n");
			return false;
		}
		uint8_t *dst = (uint8_t *)r.staging_ptr;
		for (uint32_t y = 0; y < kHeight; ++y) {
			for (uint32_t x = 0; x < kWidth; ++x) {
				int stripe = (int)((x * (uint32_t)kStripeCount) / kWidth);
				if (stripe >= kStripeCount) stripe = kStripeCount - 1;
				const Pixel &p = kStripes[stripe];
				uint8_t *o = dst + ((size_t)y * kWidth + x) * 4;
				o[0] = p.r;
				o[1] = p.g;
				o[2] = p.b;
				o[3] = p.a;
			}
		}
		FX_VK_CHECK("vmaFlushAllocation(staging)", vmaFlushAllocation(g_vk.vma, r.staging_alloc, 0, pixel_bytes));

		VkImageCreateInfo ii = {};
		ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		ii.imageType = VK_IMAGE_TYPE_2D;
		ii.format = format;
		ii.extent.width = kWidth;
		ii.extent.height = kHeight;
		ii.extent.depth = 1;
		ii.mipLevels = 1;
		ii.arrayLayers = 1;
		ii.samples = VK_SAMPLE_COUNT_1_BIT;
		ii.tiling = VK_IMAGE_TILING_OPTIMAL;
		ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
		ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		VmaAllocationCreateInfo iai = {};
		iai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
		FX_VK_CHECK("vmaCreateImage(source)", vmaCreateImage(g_vk.vma, &ii, &iai, &r.src, &r.src_alloc, NULL));

		VkImageViewCreateInfo vi = {};
		vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		vi.image = r.src;
		vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vi.format = format;
		vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		vi.subresourceRange.levelCount = 1;
		vi.subresourceRange.layerCount = 1;
		FX_VK_CHECK("vkCreateImageView(source)", vkCreateImageView(g_vk.dev, &vi, NULL, &r.src_view));
	}

	// ---- sampler: nearest, clamp to edge (texel centres give exact source values) ----
	{
		VkSamplerCreateInfo si = {};
		si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
		si.magFilter = VK_FILTER_NEAREST;
		si.minFilter = VK_FILTER_NEAREST;
		si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
		si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		si.minLod = 0.0f;
		si.maxLod = 0.0f;
		FX_VK_CHECK("vkCreateSampler", vkCreateSampler(g_vk.dev, &si, NULL, &r.sampler));
	}

	// ---- destination image (colour attachment + transfer source) ----
	{
		VkImageCreateInfo ii = {};
		ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		ii.imageType = VK_IMAGE_TYPE_2D;
		ii.format = format;
		ii.extent.width = kWidth;
		ii.extent.height = kHeight;
		ii.extent.depth = 1;
		ii.mipLevels = 1;
		ii.arrayLayers = 1;
		ii.samples = VK_SAMPLE_COUNT_1_BIT;
		ii.tiling = VK_IMAGE_TILING_OPTIMAL;
		ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
		ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		VmaAllocationCreateInfo iai = {};
		iai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
		FX_VK_CHECK("vmaCreateImage(destination)", vmaCreateImage(g_vk.vma, &ii, &iai, &r.dst, &r.dst_alloc, NULL));

		VkImageViewCreateInfo vi = {};
		vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		vi.image = r.dst;
		vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vi.format = format;
		vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		vi.subresourceRange.levelCount = 1;
		vi.subresourceRange.layerCount = 1;
		FX_VK_CHECK("vkCreateImageView(destination)", vkCreateImageView(g_vk.dev, &vi, NULL, &r.dst_view));
	}

	// ---- readback buffer (host visible) ----
	{
		VkBufferCreateInfo bi = {};
		bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		bi.size = pixel_bytes;
		bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		VmaAllocationCreateInfo ai = {};
		ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
		ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo info = {};
		FX_VK_CHECK("vmaCreateBuffer(readback)", vmaCreateBuffer(g_vk.vma, &bi, &ai, &r.readback, &r.readback_alloc, &info));
		r.readback_ptr = info.pMappedData;
		if (r.readback_ptr == nullptr) {
			LOG("[fx-vk] readback allocation is not mapped\n");
			return false;
		}
	}

	// ---- descriptor sets: set 0 = UBO, set 1 = combined image sampler (as the SPIR-V declares) ----
	{
		VkDescriptorSetLayoutBinding b0 = {};
		b0.binding = 0;
		b0.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		b0.descriptorCount = 1;
		b0.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
		VkDescriptorSetLayoutCreateInfo l0 = {};
		l0.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		l0.bindingCount = 1;
		l0.pBindings = &b0;
		FX_VK_CHECK("vkCreateDescriptorSetLayout(set 0)", vkCreateDescriptorSetLayout(g_vk.dev, &l0, NULL, &r.set_layout[0]));

		VkDescriptorSetLayoutBinding b1 = b0;
		b1.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		VkDescriptorSetLayoutCreateInfo l1 = l0;
		l1.pBindings = &b1;
		FX_VK_CHECK("vkCreateDescriptorSetLayout(set 1)", vkCreateDescriptorSetLayout(g_vk.dev, &l1, NULL, &r.set_layout[1]));

		VkDescriptorPoolSize sizes[2] = {};
		sizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		sizes[0].descriptorCount = 1;
		sizes[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		sizes[1].descriptorCount = 1;
		VkDescriptorPoolCreateInfo pci = {};
		pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		pci.maxSets = 2;
		pci.poolSizeCount = 2;
		pci.pPoolSizes = sizes;
		FX_VK_CHECK("vkCreateDescriptorPool", vkCreateDescriptorPool(g_vk.dev, &pci, NULL, &r.desc_pool));

		VkDescriptorSetAllocateInfo ai = {};
		ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
		ai.descriptorPool = r.desc_pool;
		ai.descriptorSetCount = 2;
		ai.pSetLayouts = r.set_layout;
		FX_VK_CHECK("vkAllocateDescriptorSets", vkAllocateDescriptorSets(g_vk.dev, &ai, r.desc_set));

		VkDescriptorBufferInfo dbi = {};
		dbi.buffer = r.ubo;
		dbi.offset = 0;
		dbi.range = amount->size;
		VkDescriptorImageInfo dii = {};
		dii.sampler = r.sampler;
		dii.imageView = r.src_view;
		dii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

		VkWriteDescriptorSet w[2] = {};
		w[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		w[0].dstSet = r.desc_set[0];
		w[0].dstBinding = 0;
		w[0].descriptorCount = 1;
		w[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		w[0].pBufferInfo = &dbi;
		w[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		w[1].dstSet = r.desc_set[1];
		w[1].dstBinding = 0;
		w[1].descriptorCount = 1;
		w[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		w[1].pImageInfo = &dii;
		vkUpdateDescriptorSets(g_vk.dev, 2, w, 0, NULL);
		LOG("[fx-vk] descriptor sets: set 0 binding 0 = UBO (%u bytes), set 1 binding 0 = combined image sampler\n",
		    amount->size);
	}

	// ---- pipeline layout ----
	{
		VkPipelineLayoutCreateInfo ci = {};
		ci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
		ci.setLayoutCount = 2;
		ci.pSetLayouts = r.set_layout;
		FX_VK_CHECK("vkCreatePipelineLayout", vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &r.pipe_layout));
	}

	// ---- graphics pipeline ----
	{
		VkPipelineShaderStageCreateInfo stages[2] = {};
		stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
		stages[0].module = r.vs;
		stages[0].pName = pass.vs_entry_point.c_str();
		stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
		stages[1].module = r.ps;
		stages[1].pName = pass.ps_entry_point.c_str();

		VkPipelineVertexInputStateCreateInfo vi = {};
		vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

		VkPipelineInputAssemblyStateCreateInfo ia = {};
		ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
		ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

		VkViewport viewport = {};
		viewport.width = (float)kWidth;
		viewport.height = (float)kHeight;
		viewport.minDepth = 0.0f;
		viewport.maxDepth = 1.0f;
		VkRect2D scissor = {};
		scissor.extent.width = kWidth;
		scissor.extent.height = kHeight;
		VkPipelineViewportStateCreateInfo vp = {};
		vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
		vp.viewportCount = 1;
		vp.pViewports = &viewport;
		vp.scissorCount = 1;
		vp.pScissors = &scissor;

		VkPipelineRasterizationStateCreateInfo rs = {};
		rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
		rs.polygonMode = VK_POLYGON_MODE_FILL;
		rs.cullMode = VK_CULL_MODE_NONE;
		rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
		rs.lineWidth = 1.0f;

		VkPipelineMultisampleStateCreateInfo ms = {};
		ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
		ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

		VkPipelineDepthStencilStateCreateInfo ds = {};
		ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;

		VkPipelineColorBlendAttachmentState ca = {};
		ca.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
		                    VK_COLOR_COMPONENT_A_BIT;
		VkPipelineColorBlendStateCreateInfo cb = {};
		cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
		cb.attachmentCount = 1;
		cb.pAttachments = &ca;

		VkPipelineRenderingCreateInfo ri = {};
		ri.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
		ri.colorAttachmentCount = 1;
		ri.pColorAttachmentFormats = &format;

		VkGraphicsPipelineCreateInfo pi = {};
		pi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
		pi.stageCount = 2;
		pi.pStages = stages;
		pi.pVertexInputState = &vi;
		pi.pInputAssemblyState = &ia;
		pi.pViewportState = &vp;
		pi.pRasterizationState = &rs;
		pi.pMultisampleState = &ms;
		pi.pDepthStencilState = &ds;
		pi.pColorBlendState = &cb;
		pi.layout = r.pipe_layout;
		pi.basePipelineIndex = -1;
		if (g_vk.dyn_render) {
			pi.pNext = &ri;
		} else {
			VkRenderPass rp = vk_rp_compat(1, &format, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
			if (rp == VK_NULL_HANDLE) {
				LOG("[fx-vk] vk_rp_compat returned no render pass\n");
				return false;
			}
			pi.renderPass = rp;
		}

		t = now_ms();
		FX_VK_CHECK("vkCreateGraphicsPipelines",
		            vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &r.pipeline));
		LOG("[fx-vk] pipeline created in %.3f ms (VS '%s', PS '%s')\n", now_ms() - t, pass.vs_entry_point.c_str(),
		    pass.ps_entry_point.c_str());
	}

	// ---- command pool, command buffer, fence, optional timestamp queries ----
	{
		VkCommandPoolCreateInfo ci = {};
		ci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
		ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		ci.queueFamilyIndex = g_vk.qfam;
		FX_VK_CHECK("vkCreateCommandPool", vkCreateCommandPool(g_vk.dev, &ci, NULL, &r.cmd_pool));

		VkCommandBufferAllocateInfo ai = {};
		ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		ai.commandPool = r.cmd_pool;
		ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		ai.commandBufferCount = 1;
		FX_VK_CHECK("vkAllocateCommandBuffers", vkAllocateCommandBuffers(g_vk.dev, &ai, &r.cmd));

		VkFenceCreateInfo fi = {};
		fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
		FX_VK_CHECK("vkCreateFence", vkCreateFence(g_vk.dev, &fi, NULL, &r.fence));

		if (timestamps) {
			VkQueryPoolCreateInfo qi = {};
			qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
			qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
			qi.queryCount = 3;
			FX_VK_CHECK("vkCreateQueryPool", vkCreateQueryPool(g_vk.dev, &qi, NULL, &r.query));
		}
	}

	// ---- upload the source image, once ----
	{
		if (!begin_command_buffer(r)) return false;
		image_barrier(r.cmd, r.src, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT,
		              VK_ACCESS_TRANSFER_WRITE_BIT);
		VkBufferImageCopy region = {};
		region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		region.imageSubresource.layerCount = 1;
		region.imageExtent.width = kWidth;
		region.imageExtent.height = kHeight;
		region.imageExtent.depth = 1;
		vkCmdCopyBufferToImage(r.cmd, r.staging, r.src, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
		image_barrier(r.cmd, r.src, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
		              VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
		if (!submit_and_wait(r, "source upload")) return false;
		LOG("[fx-vk] source image uploaded (64x64 RGBA8, five stripes)\n");
	}

	const float amounts[3] = {0.0f, 0.5f, 1.0f};
	bool all_ok = true;

	for (int ai = 0; ai < 3; ++ai) {
		const float value = amounts[ai];

		// The uniform is written at the offset and with the size the compiler reported.
		memcpy((uint8_t *)r.ubo_ptr + amount->offset, &value, sizeof value);
		FX_VK_CHECK("vmaFlushAllocation(UBO)", vmaFlushAllocation(g_vk.vma, r.ubo_alloc, amount->offset, sizeof value));

		if (!begin_command_buffer(r)) return false;

		if (r.query != VK_NULL_HANDLE)
			vkCmdResetQueryPool(r.cmd, r.query, 0, 3);

		// Destination to GENERAL (the project's render-target layout; vk_rp_compat matches it).
		VkPipelineStageFlags src_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
		VkAccessFlags src_access = 0;
		if (r.dst_layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
			src_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
			src_access = VK_ACCESS_TRANSFER_READ_BIT;
		} else if (r.dst_layout == VK_IMAGE_LAYOUT_GENERAL) {
			src_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
			src_access = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		}
		image_barrier(r.cmd, r.dst, r.dst_layout, VK_IMAGE_LAYOUT_GENERAL, src_stage, src_access,
		              VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		              VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT);
		r.dst_layout = VK_IMAGE_LAYOUT_GENERAL;

		if (r.query != VK_NULL_HANDLE)
			vkCmdWriteTimestamp(r.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, r.query, 0);

		VkRenderingAttachmentInfo ca = {};
		ca.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
		ca.imageView = r.dst_view;
		ca.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
		ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		ca.clearValue.color.float32[0] = 0.0f;
		ca.clearValue.color.float32[1] = 0.0f;
		ca.clearValue.color.float32[2] = 0.0f;
		ca.clearValue.color.float32[3] = 1.0f;
		VkRenderingInfo ri = {};
		ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
		ri.renderArea.extent.width = kWidth;
		ri.renderArea.extent.height = kHeight;
		ri.layerCount = 1;
		ri.colorAttachmentCount = 1;
		ri.pColorAttachments = &ca;
		if (!vk_begin_rendering(r.cmd, &ri, &format, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT)) {
			LOG("[fx-vk] vk_begin_rendering failed\n");
			return false;
		}
		vkCmdBindPipeline(r.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r.pipeline);
		vkCmdBindDescriptorSets(r.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r.pipe_layout, 0, 2, r.desc_set, 0, NULL);
		vkCmdDraw(r.cmd, 3, 1, 0, 0);
		vk_end_rendering(r.cmd);

		if (r.query != VK_NULL_HANDLE)
			vkCmdWriteTimestamp(r.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.query, 1);

		image_barrier(r.cmd, r.dst, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		              VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
		r.dst_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

		VkBufferImageCopy region = {};
		region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		region.imageSubresource.layerCount = 1;
		region.imageExtent.width = kWidth;
		region.imageExtent.height = kHeight;
		region.imageExtent.depth = 1;
		vkCmdCopyImageToBuffer(r.cmd, r.dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r.readback, 1, &region);

		if (r.query != VK_NULL_HANDLE)
			vkCmdWriteTimestamp(r.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.query, 2);

		double submit_start = now_ms();
		if (!submit_and_wait(r, "FX pass")) return false;
		double submit_ms = now_ms() - submit_start;

		uint64_t ts[3] = {0, 0, 0};
		bool ts_ok = false;
		if (r.query != VK_NULL_HANDLE) {
			VkResult qr = vkGetQueryPoolResults(g_vk.dev, r.query, 0, 3, sizeof ts, ts, sizeof(uint64_t),
			                                   VK_QUERY_RESULT_64_BIT);
			if (qr == VK_SUCCESS)
				ts_ok = true;
			else
				LOG("[fx-vk] vkGetQueryPoolResults: VkResult %d (%s)\n", (int)qr, vk_result_name(qr));
		}
		double render_ms = -1.0, copy_ms = -1.0;
		if (ts_ok) {
			const double period = (double)g_vk.props.limits.timestampPeriod;
			render_ms = (double)(ts[1] - ts[0]) * period / 1.0e6;
			copy_ms = (double)(ts[2] - ts[1]) * period / 1.0e6;
		}

		double readback_start = now_ms();
		FX_VK_CHECK("vmaInvalidateAllocation(readback)",
		            vmaInvalidateAllocation(g_vk.vma, r.readback_alloc, 0, pixel_bytes));
		std::vector<uint8_t> got((size_t)pixel_bytes);
		memcpy(got.data(), r.readback_ptr, (size_t)pixel_bytes);
		double readback_ms = now_ms() - readback_start;

		int max_diff = 0;
		size_t mismatches = 0;
		for (uint32_t y = 0; y < kHeight; ++y) {
			for (uint32_t x = 0; x < kWidth; ++x) {
				int stripe = (int)((x * (uint32_t)kStripeCount) / kWidth);
				if (stripe >= kStripeCount) stripe = kStripeCount - 1;
				const Pixel &p = kStripes[stripe];
				const float sr = (float)p.r / 255.0f;
				const float sg = (float)p.g / 255.0f;
				const float sb = (float)p.b / 255.0f;
				const float luma = 0.299f * sr + 0.587f * sg + 0.114f * sb;
				const float keep = 1.0f - value;
				const int er = (int)lroundf((sr * keep + luma * value) * 255.0f);
				const int eg = (int)lroundf((sg * keep + luma * value) * 255.0f);
				const int eb = (int)lroundf((sb * keep + luma * value) * 255.0f);
				const uint8_t *o = &got[((size_t)y * kWidth + x) * 4];
				int d = abs((int)o[0] - er);
				int dg = abs((int)o[1] - eg);
				int db = abs((int)o[2] - eb);
				int da = abs((int)o[3] - 255);
				if (dg > d) d = dg;
				if (db > d) d = db;
				if (da > d) d = da;
				if (d > max_diff) max_diff = d;
				if (d > kTolerance) ++mismatches;
			}
		}

		const bool ok = mismatches == 0;
		if (!ok) all_ok = false;

		if (ts_ok)
			LOG("[fx-vk] Amount %.2f: render %.3f ms GPU, copy %.3f ms GPU, submit+wait %.3f ms, readback+check %.3f ms\n",
			    value, render_ms, copy_ms, submit_ms, readback_ms);
		else
			LOG("[fx-vk] Amount %.2f: GPU timing unavailable, submit+wait %.3f ms, readback+check %.3f ms\n", value,
			    submit_ms, readback_ms);

		LOG("[fx-vk] Amount %.2f: %s (max channel diff %d, %zu/%u pixels outside +/-%d)\n", value,
		    ok ? "PASS" : "FAIL", max_diff, mismatches, kWidth * kHeight, kTolerance);
		LOG("[fx-vk]   sample x=%u y=%u: got (%u,%u,%u,%u)\n", 6u, kHeight / 2, got[((kHeight / 2) * kWidth + 6) * 4 + 0],
		    got[((kHeight / 2) * kWidth + 6) * 4 + 1], got[((kHeight / 2) * kWidth + 6) * 4 + 2],
		    got[((kHeight / 2) * kWidth + 6) * 4 + 3]);
		LOG("[fx-vk]   sample x=%u y=%u: got (%u,%u,%u,%u)\n", 19u, kHeight / 2,
		    got[((kHeight / 2) * kWidth + 19) * 4 + 0], got[((kHeight / 2) * kWidth + 19) * 4 + 1],
		    got[((kHeight / 2) * kWidth + 19) * 4 + 2], got[((kHeight / 2) * kWidth + 19) * 4 + 3]);
		LOG("[fx-vk]   sample x=%u y=%u: got (%u,%u,%u,%u)\n", 32u, kHeight / 2,
		    got[((kHeight / 2) * kWidth + 32) * 4 + 0], got[((kHeight / 2) * kWidth + 32) * 4 + 1],
		    got[((kHeight / 2) * kWidth + 32) * 4 + 2], got[((kHeight / 2) * kWidth + 32) * 4 + 3]);
		LOG("[fx-vk]   sample x=%u y=%u: got (%u,%u,%u,%u)\n", 45u, kHeight / 2,
		    got[((kHeight / 2) * kWidth + 45) * 4 + 0], got[((kHeight / 2) * kWidth + 45) * 4 + 1],
		    got[((kHeight / 2) * kWidth + 45) * 4 + 2], got[((kHeight / 2) * kWidth + 45) * 4 + 3]);
		LOG("[fx-vk]   sample x=%u y=%u: got (%u,%u,%u,%u)\n", 58u, kHeight / 2,
		    got[((kHeight / 2) * kWidth + 58) * 4 + 0], got[((kHeight / 2) * kWidth + 58) * 4 + 1],
		    got[((kHeight / 2) * kWidth + 58) * 4 + 2], got[((kHeight / 2) * kWidth + 58) * 4 + 3]);
	}

	r.release();
	LOG("[fx-vk] resources released\n");
	LOG("[fx-vk] %s\n", all_ok ? "PASS" : "FAIL");
	return all_ok;
}

} // namespace

extern "C" int fx_vk_selftest_if_requested(void) {
	const char *enabled = getenv("LARECOMP_FX_VK_TEST");
	if (enabled == nullptr || strcmp(enabled, "1") != 0)
		return 0;

	if (g_vk.dev == VK_NULL_HANDLE || g_vk.phys == VK_NULL_HANDLE || g_vk.queue == VK_NULL_HANDLE ||
	    g_vk.vma == VK_NULL_HANDLE) {
		LOG("[fx-vk] FAIL: the Vulkan device is not initialized\n");
		return 1;
	}

	return run_fx_vk_test() ? 0 : 1;
}

#else

#include "fx_vk.h"

extern "C" int fx_vk_selftest_if_requested(void) { return 0; }

#endif
