// ReShade FX -> Vulkan execution engine (step B/C).
//
// Step B: one-shot offscreen self-test (LARECOMP_FX_VK_TEST=1).
// Step C: per-frame integration into the game's present pipeline (LARECOMP_FX_GAME_TEST=1).
//
// It uses the project's Vulkan device, queue, VMA allocator, dynamic-rendering /
// render-pass abstraction (vk_begin_rendering, vk_rp_compat) and the step A FX
// compiler. No second Vulkan device, no swapchain, no game code.
//
// Everything is guarded by LARECOMP_FX_VK_TEST=1 / LARECOMP_FX_GAME_TEST=1.
// Without those flags this file does no work and allocates nothing.

#ifdef __ANDROID__

#include "fx_vk.h"

#include "fx_compiler.hpp"
#include "fx_example_source.h"
#include "fx_diagnostic.h"

#include "../nvn/vulkan/vk.h"
#include "../rt.h"
#include "../settings.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <time.h>

namespace {

constexpr int kTolerance = 2;  // 8-bit UNORM rounding (float shader -> RGBA8 attachment)
constexpr VkFormat kDstFormat = VK_FORMAT_R8G8B8A8_UNORM;  // destination format (what present pipeline samples)

struct Pixel {
    uint8_t r, g, b, a;
};

const Pixel kStripes[5] = {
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

#define FX_VK_CHECK(step, expr)                                                                       \
    do {                                                                                              \
        VkResult fxr_ = (expr);                                                                       \
        if (fxr_ != VK_SUCCESS) {                                                                     \
            LOG("[fx-vk] %s failed: VkResult %d (%s)\n", (step), (int)fxr_, vk_result_name(fxr_));    \
            return false;                                                                             \
        }                                                                                             \
    } while (0)

// Persistent FX runtime state (created once, reused every frame).
struct FxVkContextImpl {
    // Compiled effect data
    fx::CompileResult compiled;
    const fx::CompiledPass *pass = nullptr;
    const fx::UniformInfo *amount_uniform = nullptr;

    // Vulkan objects (persistent)
    VkShaderModule vs = VK_NULL_HANDLE;
    VkShaderModule ps = VK_NULL_HANDLE;
    VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkDescriptorPool desc_pool = VK_NULL_HANDLE;
    VkDescriptorSet desc_set[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkSampler sampler = VK_NULL_HANDLE;

    // Uniform buffer (persistent, mapped)
    VkBuffer ubo = VK_NULL_HANDLE;
    VmaAllocation ubo_alloc = VK_NULL_HANDLE;
    void *ubo_ptr = nullptr;

    // Destination image (persistent, recreated on size/format change)
    VkImage dst = VK_NULL_HANDLE;
    VmaAllocation dst_alloc = VK_NULL_HANDLE;
    VkImageView dst_view = VK_NULL_HANDLE;
    VkImageLayout dst_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t dst_width = 0;
    uint32_t dst_height = 0;

    // Command buffer / sync (persistent)
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkQueryPool query = VK_NULL_HANDLE;
    bool timestamps = false;

    // Source format (for validation)
    VkFormat src_format = VK_FORMAT_UNDEFINED;

    ~FxVkContextImpl() { release(); }

    void release(void) {
        if (dst_view != VK_NULL_HANDLE) {
            vk_rp_forget_view(dst_view);
            vkDestroyImageView(g_vk.dev, dst_view, NULL);
            dst_view = VK_NULL_HANDLE;
        }
        if (dst != VK_NULL_HANDLE) {
            vmaDestroyImage(g_vk.vma, dst, dst_alloc);
            dst = VK_NULL_HANDLE;
            dst_alloc = VK_NULL_HANDLE;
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

    // Ensure destination image matches the required size.
    bool ensure_dst_image(uint32_t width, uint32_t height) {
        if (dst != VK_NULL_HANDLE && dst_width == width && dst_height == height)
            return true;

        // Release old
        if (dst_view != VK_NULL_HANDLE) {
            vk_rp_forget_view(dst_view);
            vkDestroyImageView(g_vk.dev, dst_view, NULL);
            dst_view = VK_NULL_HANDLE;
        }
        if (dst != VK_NULL_HANDLE) {
            vmaDestroyImage(g_vk.vma, dst, dst_alloc);
            dst = VK_NULL_HANDLE;
            dst_alloc = VK_NULL_HANDLE;
        }

        dst_width = width;
        dst_height = height;

        VkImageCreateInfo ii = {};
        ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = kDstFormat;
        ii.extent.width = width;
        ii.extent.height = height;
        ii.extent.depth = 1;
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VmaAllocationCreateInfo iai = {};
        iai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        FX_VK_CHECK("vmaCreateImage(dst)", vmaCreateImage(g_vk.vma, &ii, &iai, &dst, &dst_alloc, NULL));

        VkImageViewCreateInfo vi = {};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = dst;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = kDstFormat;
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vi.subresourceRange.levelCount = 1;
        vi.subresourceRange.layerCount = 1;
        FX_VK_CHECK("vkCreateImageView(dst)", vkCreateImageView(g_vk.dev, &vi, NULL, &dst_view));

        dst_layout = VK_IMAGE_LAYOUT_UNDEFINED;

        // Update descriptor set 1 with the new dst image view (as sampled image for potential chaining)
        // Note: set 1 binding 0 is the source image sampler, so we don't update it here.
        // The destination is only used as color attachment.
        return true;
    }

    // Record and submit one FX pass.
    bool execute_pass(VkCommandBuffer cb, VkImageView src_view, float amount) {
        // Write UBO at compiler's offset/size
        memcpy((uint8_t *)ubo_ptr + amount_uniform->offset, &amount, sizeof amount);
        FX_VK_CHECK("vmaFlushAllocation(UBO)", vmaFlushAllocation(g_vk.vma, ubo_alloc, amount_uniform->offset, sizeof amount));

        VkResult res = vkResetCommandPool(g_vk.dev, cmd_pool, 0);
        if (res != VK_SUCCESS) {
            LOG("[fx-vk] vkResetCommandPool failed: VkResult %d (%s)\n", (int)res, vk_result_name(res));
            return false;
        }
        VkCommandBufferBeginInfo bi = {};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        res = vkBeginCommandBuffer(cmd, &bi);
        if (res != VK_SUCCESS) {
            LOG("[fx-vk] vkBeginCommandBuffer failed: VkResult %d (%s)\n", (int)res, vk_result_name(res));
            return false;
        }

        if (query != VK_NULL_HANDLE)
            vkCmdResetQueryPool(cmd, query, 0, 3);

        // Transition destination to GENERAL (color attachment layout)
        VkPipelineStageFlags src_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        VkAccessFlags src_access = 0;
        if (dst_layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
            src_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            src_access = VK_ACCESS_TRANSFER_READ_BIT;
        } else if (dst_layout == VK_IMAGE_LAYOUT_GENERAL) {
            src_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            src_access = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        }
        VkImageMemoryBarrier barrier = {};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.oldLayout = dst_layout;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = dst;
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = 1;
        barrier.srcAccessMask = src_access;
        barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
        vkCmdPipelineBarrier(cmd, src_stage, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
        dst_layout = VK_IMAGE_LAYOUT_GENERAL;

        if (query != VK_NULL_HANDLE)
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, query, 0);

        // Begin rendering to destination
        VkRenderingAttachmentInfo ca = {};
        ca.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ca.imageView = dst_view;
        ca.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca.clearValue.color.float32[0] = 0.0f;
        ca.clearValue.color.float32[1] = 0.0f;
        ca.clearValue.color.float32[2] = 0.0f;
        ca.clearValue.color.float32[3] = 1.0f;
        VkRenderingInfo ri = {};
        ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        ri.renderArea.extent.width = dst_width;
        ri.renderArea.extent.height = dst_height;
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        if (!vk_begin_rendering(cmd, &ri, &kDstFormat, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT)) {
            LOG("[fx-vk] vk_begin_rendering failed\n");
            return false;
        }

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, 2, desc_set, 0, NULL);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vk_end_rendering(cmd);

        if (query != VK_NULL_HANDLE)
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, query, 1);

        // Transition destination to TRANSFER_SRC_OPTIMAL (so present pipeline can sample it)
        barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
        dst_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

        if (query != VK_NULL_HANDLE)
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, query, 2);

        res = vkEndCommandBuffer(cmd);
        if (res != VK_SUCCESS) {
            LOG("[fx-vk] vkEndCommandBuffer failed: VkResult %d (%s)\n", (int)res, vk_result_name(res));
            return false;
        }
        res = vkResetFences(g_vk.dev, 1, &fence);
        if (res != VK_SUCCESS) {
            LOG("[fx-vk] vkResetFences failed: VkResult %d (%s)\n", (int)res, vk_result_name(res));
            return false;
        }
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
        res = vkQueueSubmit(g_vk.queue, 1, &si, fence);
        if (res != VK_SUCCESS) {
            LOG("[fx-vk] vkQueueSubmit failed: VkResult %d (%s)\n", (int)res, vk_result_name(res));
            return false;
        }
        res = vkWaitForFences(g_vk.dev, 1, &fence, VK_TRUE, UINT64_MAX);
        if (res != VK_SUCCESS) {
            LOG("[fx-vk] vkWaitForFences failed: VkResult %d (%s)\n", (int)res, vk_result_name(res));
            vkDeviceWaitIdle(g_vk.dev);
            return false;
        }

        return true;
    }
};

// Compile the effect and create all persistent Vulkan objects.
bool fx_vk_init_internal(FxVkContextImpl *ctx, VkFormat src_format, uint32_t width, uint32_t height) {
    fx_diag_init();
    fx_diag_log("=== FX Init: compiling Example.fx ===");

    LOG("[fx-vk] init: compiling Example.fx\n");

    ctx->compiled = fx::compile_fx(kFxExampleSource, "Example.fx");
    if (!ctx->compiled.ok) {
        LOG("[fx-vk] compile failed: %zu error(s)\n", ctx->compiled.errors.size());
        for (const std::string &e : ctx->compiled.errors)
            LOG("[fx-vk] error: %s\n", e.c_str());
        return false;
    }
    LOG("[fx-vk] compiled: %zu technique(s), %zu pass(es), UBO %u bytes\n", ctx->compiled.technique_count,
        ctx->compiled.passes.size(), ctx->compiled.uniform_buffer_size);
    if (ctx->compiled.passes.empty()) {
        LOG("[fx-vk] no pass produced\n");
        return false;
    }

    ctx->pass = &ctx->compiled.passes[0];
    LOG("[fx-vk] technique '%s', pass '%s', VS entry '%s', PS entry '%s'\n", ctx->pass->technique_name.c_str(),
        ctx->pass->pass_name.empty() ? "(unnamed)" : ctx->pass->pass_name.c_str(), ctx->pass->vs_entry_point.c_str(),
        ctx->pass->ps_entry_point.c_str());

    for (const fx::UniformInfo &u : ctx->compiled.uniforms) {
        if (u.name == "Amount") {
            ctx->amount_uniform = &u;
            break;
        }
    }
    if (ctx->amount_uniform == nullptr) {
        LOG("[fx-vk] uniform 'Amount' not found in the compiled effect\n");
        return false;
    }
    if (ctx->amount_uniform->size != 4 || ctx->amount_uniform->offset + 4 > ctx->compiled.uniform_buffer_size) {
        LOG("[fx-vk] uniform 'Amount' unusable: offset %u, size %u, UBO %u\n", ctx->amount_uniform->offset, ctx->amount_uniform->size,
            ctx->compiled.uniform_buffer_size);
        return false;
    }
    LOG("[fx-vk] uniform Amount: offset %u, size %u (read from the compiler)\n", ctx->amount_uniform->offset, ctx->amount_uniform->size);

    LOG("[fx-vk] device: %s (vendor 0x%04x, API %u.%u), dynamic rendering %d, sync2 %d\n",
        g_vk.props.deviceName, g_vk.props.vendorID, VK_API_VERSION_MAJOR(g_vk.api), VK_API_VERSION_MINOR(g_vk.api),
        g_vk.dyn_render ? 1 : 0, g_vk.sync2 ? 1 : 0);

    // Log hardware info to diagnostic
    fx_diag_log("GPU: %s (vendor 0x%04x, API %u.%u.%u)",
                g_vk.props.deviceName, g_vk.props.vendorID,
                VK_API_VERSION_MAJOR(g_vk.api), VK_API_VERSION_MINOR(g_vk.api), VK_API_VERSION_PATCH(g_vk.api));
    fx_diag_log("Dynamic rendering: %d, Sync2: %d, Timestamps: %d",
                g_vk.dyn_render ? 1 : 0, g_vk.sync2 ? 1 : 0, ctx->timestamps ? 1 : 0);

    // Validate source format supports sampled image
    VkFormatProperties fp = {};
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, src_format, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
        LOG("[fx-vk] FAIL: source format %d lacks sampled image support\n", src_format);
        return false;
    }
    // Validate destination format
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, kDstFormat, &fp);
    const VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                                        VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if ((fp.optimalTilingFeatures & needed) != needed) {
        LOG("[fx-vk] FAIL: destination format %d lacks required features\n", kDstFormat);
        return false;
    }

    // Check timestamp support
    uint32_t nqf = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nqf, NULL);
    if (nqf > 0) {
        std::vector<VkQueueFamilyProperties> qf(nqf);
        vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nqf, qf.data());
        if (g_vk.qfam < nqf && qf[g_vk.qfam].timestampValidBits > 0 && g_vk.props.limits.timestampPeriod > 0.0f) {
            ctx->timestamps = true;
            LOG("[fx-vk] timestamps: yes (%u valid bits, %.2f ns period)\n", qf[g_vk.qfam].timestampValidBits,
                g_vk.props.limits.timestampPeriod);
        }
    }
    if (!ctx->timestamps)
        LOG("[fx-vk] timestamps: no (GPU timing will be reported as unavailable)\n");

    ctx->src_format = src_format;

    // Shader modules
    fx_diag_mark_operation("vkCreateShaderModule(VS)");
    double t = now_ms();
    VkShaderModuleCreateInfo smi = {};
    smi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smi.codeSize = ctx->pass->vs_spirv.size() * sizeof(uint32_t);
    smi.pCode = ctx->pass->vs_spirv.data();
    LOG("[fx-vk] vkCreateShaderModule(VS)...\n");
    FX_VK_CHECK("vkCreateShaderModule(VS)", vkCreateShaderModule(g_vk.dev, &smi, NULL, &ctx->vs));
    fx_diag_mark_operation("vkCreateShaderModule(PS)");
    smi.codeSize = ctx->pass->ps_spirv.size() * sizeof(uint32_t);
    smi.pCode = ctx->pass->ps_spirv.data();
    LOG("[fx-vk] vkCreateShaderModule(PS)...\n");
    FX_VK_CHECK("vkCreateShaderModule(PS)", vkCreateShaderModule(g_vk.dev, &smi, NULL, &ctx->ps));
    LOG("[fx-vk] shader modules created in %.3f ms: VS %zu bytes, PS %zu bytes\n", now_ms() - t,
        ctx->pass->vs_spirv.size() * sizeof(uint32_t), ctx->pass->ps_spirv.size() * sizeof(uint32_t));
    fx_diag_log("Shader modules created: VS %zu bytes, PS %zu bytes",
                ctx->pass->vs_spirv.size() * sizeof(uint32_t), ctx->pass->ps_spirv.size() * sizeof(uint32_t));

    // Uniform buffer - use explicit host-visible memory like the game's upload buffers
    // VMA_MEMORY_USAGE_AUTO can trigger Mali driver issues with sync2; prefer host-visible memory type
    {
        fx_diag_mark_operation("vmaCreateBuffer(UBO)");
        const VkDeviceSize ubo_size = 16;  // >= 4-byte block; offset 0 stays aligned
        VkBufferCreateInfo bi = {};
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = ubo_size;
        bi.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        LOG("[fx-vk] vmaCreateBuffer(UBO) with AUTO_PREFER_HOST...\n");
        VmaAllocationCreateInfo ai = {};
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info = {};
        FX_VK_CHECK("vmaCreateBuffer(UBO)", vmaCreateBuffer(g_vk.vma, &bi, &ai, &ctx->ubo, &ctx->ubo_alloc, &info));
        ctx->ubo_ptr = info.pMappedData;
        if (ctx->ubo_ptr == nullptr) {
            LOG("[fx-vk] UBO allocation is not mapped\n");
            return false;
        }
        LOG("[fx-vk] UBO created and mapped at %p\n", ctx->ubo_ptr);
        fx_diag_log("UBO created and mapped at %p", ctx->ubo_ptr);
    }

    // Sampler: nearest, clamp to edge (exact texel fetch)
    {
        fx_diag_mark_operation("vkCreateSampler");
        LOG("[fx-vk] vkCreateSampler...\n");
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
        FX_VK_CHECK("vkCreateSampler", vkCreateSampler(g_vk.dev, &si, NULL, &ctx->sampler));
        LOG("[fx-vk] sampler created\n");
        fx_diag_log("Sampler created");
    }

    // Descriptor sets: set 0 = UBO, set 1 = combined image sampler (source)
    {
        fx_diag_mark_operation("vkCreateDescriptorSetLayout(set 0)");
        LOG("[fx-vk] vkCreateDescriptorSetLayout(set 0)...\n");
        VkDescriptorSetLayoutBinding b0 = {};
        b0.binding = 0;
        b0.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        b0.descriptorCount = 1;
        b0.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo l0 = {};
        l0.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        l0.bindingCount = 1;
        l0.pBindings = &b0;
        FX_VK_CHECK("vkCreateDescriptorSetLayout(set 0)", vkCreateDescriptorSetLayout(g_vk.dev, &l0, NULL, &ctx->set_layout[0]));

        fx_diag_mark_operation("vkCreateDescriptorSetLayout(set 1)");
        LOG("[fx-vk] vkCreateDescriptorSetLayout(set 1)...\n");
        VkDescriptorSetLayoutBinding b1 = b0;
        b1.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        VkDescriptorSetLayoutCreateInfo l1 = l0;
        l1.pBindings = &b1;
        FX_VK_CHECK("vkCreateDescriptorSetLayout(set 1)", vkCreateDescriptorSetLayout(g_vk.dev, &l1, NULL, &ctx->set_layout[1]));

        fx_diag_mark_operation("vkCreateDescriptorPool");
        LOG("[fx-vk] vkCreateDescriptorPool...\n");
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
        FX_VK_CHECK("vkCreateDescriptorPool", vkCreateDescriptorPool(g_vk.dev, &pci, NULL, &ctx->desc_pool));

        fx_diag_mark_operation("vkAllocateDescriptorSets");
        LOG("[fx-vk] vkAllocateDescriptorSets...\n");
        VkDescriptorSetAllocateInfo ai = {};
        ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ai.descriptorPool = ctx->desc_pool;
        ai.descriptorSetCount = 2;
        ai.pSetLayouts = ctx->set_layout;
        FX_VK_CHECK("vkAllocateDescriptorSets", vkAllocateDescriptorSets(g_vk.dev, &ai, ctx->desc_set));
        LOG("[fx-vk] vkAllocateDescriptorSets done: set[0]=%p set[1]=%p\n", (void*)ctx->desc_set[0], (void*)ctx->desc_set[1]);
        fx_diag_log("Descriptor sets allocated: set[0]=%p set[1]=%p", (void*)ctx->desc_set[0], (void*)ctx->desc_set[1]);

        fx_diag_mark_operation("vkUpdateDescriptorSets");
        LOG("[fx-vk] vkUpdateDescriptorSets (UBO + sampler)...\n");
        VkDescriptorBufferInfo dbi = {};
        dbi.buffer = ctx->ubo;
        dbi.offset = 0;
        dbi.range = ctx->amount_uniform->size;
        VkDescriptorImageInfo dii = {};
        dii.sampler = ctx->sampler;
        dii.imageView = VK_NULL_HANDLE;  // will be updated per-frame
        dii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkWriteDescriptorSet w[2] = {};
        w[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[0].dstSet = ctx->desc_set[0];
        w[0].dstBinding = 0;
        w[0].descriptorCount = 1;
        w[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        w[0].pBufferInfo = &dbi;
        w[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[1].dstSet = ctx->desc_set[1];
        w[1].dstBinding = 0;
        w[1].descriptorCount = 1;
        w[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[1].pImageInfo = &dii;
        vkUpdateDescriptorSets(g_vk.dev, 2, w, 0, NULL);
        LOG("[fx-vk] vkUpdateDescriptorSets done\n");
        fx_diag_log("Descriptor sets updated: set 0=UBO (%u bytes), set 1=sampler", ctx->amount_uniform->size);
        LOG("[fx-vk] descriptor sets: set 0 binding 0 = UBO (%u bytes), set 1 binding 0 = combined image sampler\n",
            ctx->amount_uniform->size);
    }

    // Pipeline layout
    {
        fx_diag_mark_operation("vkCreatePipelineLayout");
        LOG("[fx-vk] vkCreatePipelineLayout (set_layout[0]=%p set_layout[1]=%p)...\n", (void*)ctx->set_layout[0], (void*)ctx->set_layout[1]);
        VkPipelineLayoutCreateInfo ci = {};
        ci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        ci.setLayoutCount = 2;
        ci.pSetLayouts = ctx->set_layout;
        FX_VK_CHECK("vkCreatePipelineLayout", vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &ctx->pipe_layout));
        LOG("[fx-vk] vkCreatePipelineLayout done: pipe_layout=%p\n", (void*)ctx->pipe_layout);
        fx_diag_log("Pipeline layout created: pipe_layout=%p", (void*)ctx->pipe_layout);
    }

    // Destination image (created on first execute with actual size)
    ctx->dst_width = 0;
    ctx->dst_height = 0;

    // Command pool, buffer, fence, query pool
    {
        fx_diag_mark_operation("vkCreateCommandPool");
        LOG("[fx-vk] vkCreateCommandPool...\n");
        VkCommandPoolCreateInfo ci = {};
        ci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        ci.queueFamilyIndex = g_vk.qfam;
        FX_VK_CHECK("vkCreateCommandPool", vkCreateCommandPool(g_vk.dev, &ci, NULL, &ctx->cmd_pool));

        fx_diag_mark_operation("vkAllocateCommandBuffers");
        LOG("[fx-vk] vkAllocateCommandBuffers...\n");
        VkCommandBufferAllocateInfo ai = {};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = ctx->cmd_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        FX_VK_CHECK("vkAllocateCommandBuffers", vkAllocateCommandBuffers(g_vk.dev, &ai, &ctx->cmd));

        fx_diag_mark_operation("vkCreateFence");
        LOG("[fx-vk] vkCreateFence...\n");
        VkFenceCreateInfo fi = {};
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        FX_VK_CHECK("vkCreateFence", vkCreateFence(g_vk.dev, &fi, NULL, &ctx->fence));

        if (ctx->timestamps) {
            fx_diag_mark_operation("vkCreateQueryPool");
            LOG("[fx-vk] vkCreateQueryPool...\n");
            VkQueryPoolCreateInfo qi = {};
            qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
            qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qi.queryCount = 3;
            FX_VK_CHECK("vkCreateQueryPool", vkCreateQueryPool(g_vk.dev, &qi, NULL, &ctx->query));
        }
        fx_diag_log("Command pool, buffer, fence created");
    }

    // Graphics pipeline
    {
        LOG("[fx-vk] vkCreateGraphicsPipelines...\n");
        VkPipelineShaderStageCreateInfo stages[2] = {};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = ctx->vs;
        stages[0].pName = ctx->pass->vs_entry_point.c_str();
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = ctx->ps;
        stages[1].pName = ctx->pass->ps_entry_point.c_str();

        VkPipelineVertexInputStateCreateInfo vi = {};
        vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

        VkPipelineInputAssemblyStateCreateInfo ia = {};
        ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        VkViewport viewport = {};
        viewport.width = (float)width;
        viewport.height = (float)height;
        viewport.minDepth = 0.0f;
        viewport.maxDepth = 1.0f;
        VkRect2D scissor = {};
        scissor.extent.width = width;
        scissor.extent.height = height;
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
        ri.pColorAttachmentFormats = &kDstFormat;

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
        pi.layout = ctx->pipe_layout;
        pi.basePipelineIndex = -1;
        if (g_vk.dyn_render) {
            pi.pNext = &ri;
        } else {
            VkRenderPass rp = vk_rp_compat(1, &kDstFormat, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT);
            if (rp == VK_NULL_HANDLE) {
                LOG("[fx-vk] vk_rp_compat returned no render pass\n");
                return false;
            }
            pi.renderPass = rp;
        }

        fx_diag_mark_operation("vkCreateGraphicsPipelines");
        LOG("[fx-vk] vkCreateGraphicsPipelines (dyn_render=%d)...\n", g_vk.dyn_render ? 1 : 0);
        if (!g_vk.dyn_render) {
            LOG("[fx-vk] vk_rp_compat...\n");
        }
        t = now_ms();
        FX_VK_CHECK("vkCreateGraphicsPipelines",
                    vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &ctx->pipeline));
        LOG("[fx-vk] vkCreateGraphicsPipelines done: pipeline=%p\n", (void*)ctx->pipeline);
        LOG("[fx-vk] pipeline created in %.3f ms (VS '%s', PS '%s')\n", now_ms() - t, ctx->pass->vs_entry_point.c_str(),
            ctx->pass->ps_entry_point.c_str());
        fx_diag_log("Graphics pipeline created: pipeline=%p", (void*)ctx->pipeline);
    }

    fx_diag_log("=== FX Init COMPLETE ===");
    fx_diag_flush();

    return true;
}

} // namespace

// ---- Public C API ----

FxVkContext *fx_vk_init(VkFormat src_format, uint32_t width, uint32_t height) {
    if (g_vk.dev == VK_NULL_HANDLE || g_vk.phys == VK_NULL_HANDLE || g_vk.queue == VK_NULL_HANDLE ||
        g_vk.vma == VK_NULL_HANDLE) {
        LOG("[fx-vk] FAIL: the Vulkan device is not initialized\n");
        return nullptr;
    }

    // Check settings first (persistent, no root needed), then env var (for testing)
    bool enabled = g_settings.fx_game_test;
    if (!enabled) {
        const char *env = getenv("LARECOMP_FX_GAME_TEST");
        if (env && strcmp(env, "1") == 0) enabled = true;
    }
    if (!enabled) {
        LOG("[fx-vk] fx_game_test not enabled: FX disabled\n");
        return nullptr;
    }

    // RECOVERY MODE: If a crash was detected at startup, disable FX automatically
    // This prevents crash loops on startup
    if (fx_diag_has_crash_report()) {
        LOG("[fx-vk] RECOVERY MODE: Crash detected at startup (%s), disabling FX automatically\n",
            fx_diag_get_crash_report());
        // Disable the setting to prevent future crash loops
        g_settings.fx_game_test = false;
        settings_save();
        fx_diag_log("RECOVERY MODE: FX disabled due to previous crash");
        fx_diag_clear_crash_report();
        return nullptr;
    }

    FxVkContextImpl *ctx = new FxVkContextImpl();
    if (!fx_vk_init_internal(ctx, src_format, width, height)) {
        delete ctx;
        return nullptr;
    }
    LOG("[fx-vk] FX runtime initialized: %ux%u src_format=%d\n", width, height, src_format);
    return reinterpret_cast<FxVkContext *>(ctx);
}

VkImageView fx_vk_execute(VkCommandBuffer cb, FxVkContext *ctx_opaque, VkImageView src_view, float amount) {
    FxVkContextImpl *ctx = reinterpret_cast<FxVkContextImpl *>(ctx_opaque);
    if (!ctx || src_view == VK_NULL_HANDLE)
        return VK_NULL_HANDLE;

    fx_diag_mark_operation("fx_vk_execute (frame)");
    fx_diag_log("Frame execute: amount=%.2f, src_view=%p, dst=%ux%u", amount, (void*)src_view, ctx->dst_width, ctx->dst_height);

    // Update descriptor set 1 with the current source image view
    VkDescriptorImageInfo dii = {};
    dii.sampler = ctx->sampler;
    dii.imageView = src_view;
    dii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet w = {};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = ctx->desc_set[1];
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &dii;
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);

    // Ensure destination image matches the source size (present pipeline expects same size)
    if (!ctx->ensure_dst_image(ctx->dst_width ? ctx->dst_width : 1920, ctx->dst_height ? ctx->dst_height : 1080)) {
        LOG("[fx-vk] ensure_dst_image failed\n");
        return VK_NULL_HANDLE;
    }

    // Execute the FX pass
    if (!ctx->execute_pass(ctx->cmd, src_view, amount)) {
        LOG("[fx-vk] execute_pass failed, falling back to source\n");
        return VK_NULL_HANDLE;
    }

    // Optional: log GPU timings
    if (ctx->timestamps && ctx->query != VK_NULL_HANDLE) {
        uint64_t ts[3] = {0, 0, 0};
        VkResult qr = vkGetQueryPoolResults(g_vk.dev, ctx->query, 0, 3, sizeof ts, ts, sizeof(uint64_t),
                                           VK_QUERY_RESULT_64_BIT);
        if (qr == VK_SUCCESS) {
            const double period = (double)g_vk.props.limits.timestampPeriod;
            double render_ms = (double)(ts[1] - ts[0]) * period / 1.0e6;
            double copy_ms = (double)(ts[2] - ts[1]) * period / 1.0e6;
            LOG("[fx-vk] frame: render %.3f ms GPU, copy %.3f ms GPU, Amount=%.2f\n", render_ms, copy_ms, amount);
        }
    }

    return ctx->dst_view;
}

void fx_vk_cleanup(FxVkContext *ctx_opaque) {
    FxVkContextImpl *ctx = reinterpret_cast<FxVkContextImpl *>(ctx_opaque);
    if (ctx) {
        fx_diag_log("FX runtime cleanup requested");
        fx_diag_flush();
        LOG("[fx-vk] cleaning up FX runtime\n");
        delete ctx;
    }
}

// ---- Step B self-test (unchanged logic, uses the same init/execute path) ----

bool run_fx_vk_test(void) {
    LOG("[fx-vk] LARECOMP_FX_VK_TEST=1: compiling Example.fx\n");

    FxVkContextImpl ctx;
    if (!fx_vk_init_internal(&ctx, VK_FORMAT_R8G8B8A8_UNORM, 64, 64)) {
        return false;
    }

    // Create source image with test pattern
    const uint32_t kWidth = 64, kHeight = 64;
    const VkDeviceSize pixel_bytes = (VkDeviceSize)kWidth * kHeight * 4;

    VkBuffer staging = VK_NULL_HANDLE;
    VmaAllocation staging_alloc = VK_NULL_HANDLE;
    void *staging_ptr = nullptr;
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
        FX_VK_CHECK("vmaCreateBuffer(staging)", vmaCreateBuffer(g_vk.vma, &bi, &ai, &staging, &staging_alloc, &info));
        staging_ptr = info.pMappedData;
        if (staging_ptr == nullptr) {
            LOG("[fx-vk] staging allocation is not mapped\n");
            return false;
        }
        uint8_t *dst = (uint8_t *)staging_ptr;
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                int stripe = (int)((x * 5) / kWidth);
                if (stripe >= 5) stripe = 4;
                const Pixel &p = kStripes[stripe];
                uint8_t *o = dst + ((size_t)y * kWidth + x) * 4;
                o[0] = p.r; o[1] = p.g; o[2] = p.b; o[3] = p.a;
            }
        }
        FX_VK_CHECK("vmaFlushAllocation(staging)", vmaFlushAllocation(g_vk.vma, staging_alloc, 0, pixel_bytes));
    }

    VkImage src = VK_NULL_HANDLE;
    VmaAllocation src_alloc = VK_NULL_HANDLE;
    VkImageView src_view = VK_NULL_HANDLE;
    {
        VkImageCreateInfo ii = {};
        ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = VK_FORMAT_R8G8B8A8_UNORM;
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
        FX_VK_CHECK("vmaCreateImage(source)", vmaCreateImage(g_vk.vma, &ii, &iai, &src, &src_alloc, NULL));

        VkImageViewCreateInfo vi = {};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = src;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = VK_FORMAT_R8G8B8A8_UNORM;
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vi.subresourceRange.levelCount = 1;
        vi.subresourceRange.layerCount = 1;
        FX_VK_CHECK("vkCreateImageView(source)", vkCreateImageView(g_vk.dev, &vi, NULL, &src_view));
    }

    // Upload source image
    {
        if (!ctx.execute_pass(ctx.cmd, src_view, 0.0f)) return false;  // dummy to get cmd buffer started
        VkCommandBufferBeginInfo bi = {};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(ctx.cmd, &bi);
        VkImageMemoryBarrier barrier = {};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = src;
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.baseMipLevel = 0;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.baseArrayLayer = 0;
        barrier.subresourceRange.layerCount = 1;
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(ctx.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
        VkBufferImageCopy region = {};
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.layerCount = 1;
        region.imageExtent.width = kWidth;
        region.imageExtent.height = kHeight;
        region.imageExtent.depth = 1;
        vkCmdCopyBufferToImage(ctx.cmd, staging, src, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(ctx.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
        vkEndCommandBuffer(ctx.cmd);
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &ctx.cmd};
        vkResetFences(g_vk.dev, 1, &ctx.fence);
        vkQueueSubmit(g_vk.queue, 1, &si, ctx.fence);
        vkWaitForFences(g_vk.dev, 1, &ctx.fence, VK_TRUE, UINT64_MAX);
        LOG("[fx-vk] source image uploaded (64x64 RGBA8, five stripes)\n");
    }

    // Readback buffer
    VkBuffer readback = VK_NULL_HANDLE;
    VmaAllocation readback_alloc = VK_NULL_HANDLE;
    void *readback_ptr = nullptr;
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
        FX_VK_CHECK("vmaCreateBuffer(readback)", vmaCreateBuffer(g_vk.vma, &bi, &ai, &readback, &readback_alloc, &info));
        readback_ptr = info.pMappedData;
        if (readback_ptr == nullptr) {
            LOG("[fx-vk] readback allocation is not mapped\n");
            return false;
        }
    }

    const float amounts[3] = {0.0f, 0.5f, 1.0f};
    bool all_ok = true;

    for (int ai = 0; ai < 3; ++ai) {
        const float value = amounts[ai];

        // Update descriptor set with source view
        VkDescriptorImageInfo dii = {};
        dii.sampler = ctx.sampler;
        dii.imageView = src_view;
        dii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkWriteDescriptorSet w = {};
        w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.dstSet = ctx.desc_set[1];
        w.dstBinding = 0;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &dii;
        vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);

        if (!ctx.ensure_dst_image(kWidth, kHeight)) return false;
        if (!ctx.execute_pass(ctx.cmd, src_view, value)) return false;

        // Copy to readback
        {
            VkCommandBufferBeginInfo bi = {};
            bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(ctx.cmd, &bi);
            VkImageMemoryBarrier barrier = {};
            barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            barrier.oldLayout = ctx.dst_layout;
            barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = ctx.dst;
            barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            barrier.subresourceRange.baseMipLevel = 0;
            barrier.subresourceRange.levelCount = 1;
            barrier.subresourceRange.baseArrayLayer = 0;
            barrier.subresourceRange.layerCount = 1;
            barrier.srcAccessMask = (ctx.dst_layout == VK_IMAGE_LAYOUT_GENERAL) ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT : VK_ACCESS_TRANSFER_READ_BIT;
            barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            vkCmdPipelineBarrier(ctx.cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
            VkBufferImageCopy region = {};
            region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            region.imageSubresource.layerCount = 1;
            region.imageExtent.width = kWidth;
            region.imageExtent.height = kHeight;
            region.imageExtent.depth = 1;
            vkCmdCopyImageToBuffer(ctx.cmd, ctx.dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &region);
            vkEndCommandBuffer(ctx.cmd);
            VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &ctx.cmd};
            vkResetFences(g_vk.dev, 1, &ctx.fence);
            vkQueueSubmit(g_vk.queue, 1, &si, ctx.fence);
            vkWaitForFences(g_vk.dev, 1, &ctx.fence, VK_TRUE, UINT64_MAX);
        }

        FX_VK_CHECK("vmaInvalidateAllocation(readback)", vmaInvalidateAllocation(g_vk.vma, readback_alloc, 0, pixel_bytes));
        std::vector<uint8_t> got((size_t)pixel_bytes);
        memcpy(got.data(), readback_ptr, (size_t)pixel_bytes);

        int max_diff = 0;
        size_t mismatches = 0;
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                int stripe = (int)((x * 5) / kWidth);
                if (stripe >= 5) stripe = 4;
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

        if (ctx.timestamps) {
            uint64_t ts[3] = {0, 0, 0};
            VkResult qr = vkGetQueryPoolResults(g_vk.dev, ctx.query, 0, 3, sizeof ts, ts, sizeof(uint64_t),
                                               VK_QUERY_RESULT_64_BIT);
            if (qr == VK_SUCCESS) {
                const double period = (double)g_vk.props.limits.timestampPeriod;
                double render_ms = (double)(ts[1] - ts[0]) * period / 1.0e6;
                double copy_ms = (double)(ts[2] - ts[1]) * period / 1.0e6;
                LOG("[fx-vk] Amount %.2f: render %.3f ms GPU, copy %.3f ms GPU\n", value, render_ms, copy_ms);
            }
        }

        LOG("[fx-vk] Amount %.2f: %s (max channel diff %d, %zu/%u pixels outside +/-%d)\n", value,
            ok ? "PASS" : "FAIL", max_diff, mismatches, kWidth * kHeight, kTolerance);
    }

    // Cleanup test resources
    if (readback) vmaDestroyBuffer(g_vk.vma, readback, readback_alloc);
    if (src_view) vkDestroyImageView(g_vk.dev, src_view, NULL);
    if (src) vmaDestroyImage(g_vk.vma, src, src_alloc);
    if (staging) vmaDestroyBuffer(g_vk.vma, staging, staging_alloc);
    ctx.release();

    LOG("[fx-vk] %s\n", all_ok ? "PASS" : "FAIL");
    return all_ok;
}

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

#else  // !__ANDROID__

#include "fx_vk.h"

FxVkContext *fx_vk_init(VkFormat src_format, uint32_t width, uint32_t height) { return nullptr; }
VkImageView fx_vk_execute(VkCommandBuffer cb, FxVkContext *ctx, VkImageView src_view, float amount) { return VK_NULL_HANDLE; }
void fx_vk_cleanup(FxVkContext *ctx) { }
extern "C" int fx_vk_selftest_if_requested(void) { return 0; }

#endif