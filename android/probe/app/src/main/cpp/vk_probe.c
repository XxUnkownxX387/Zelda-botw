// LSFG-Enhanced Vulkan Probe for BOTWRecompAndroid
// Matches BOTW device selection logic and checks all LSFG-required capabilities
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include "sb.h"

#define VK_FN(name) PFN_##name name
typedef struct {
    VkInstance inst;
    VK_FN(vkGetInstanceProcAddr);
    VK_FN(vkEnumerateInstanceVersion);
    VK_FN(vkCreateInstance);
    VK_FN(vkDestroyInstance);
    VK_FN(vkEnumeratePhysicalDevices);
    VK_FN(vkGetPhysicalDeviceProperties);
    VK_FN(vkGetPhysicalDeviceProperties2);
    VK_FN(vkGetPhysicalDeviceFeatures2);
    VK_FN(vkGetPhysicalDeviceFormatProperties);
    VK_FN(vkGetPhysicalDeviceFormatProperties2);
    VK_FN(vkGetPhysicalDeviceMemoryProperties);
    VK_FN(vkGetPhysicalDeviceQueueFamilyProperties);
    VK_FN(vkEnumerateDeviceExtensionProperties);
    VK_FN(vkCreateDevice);
    VK_FN(vkGetDeviceProcAddr);
} Vk;

static const char *vk_result(VkResult r) {
    switch (r) {
    case VK_SUCCESS: return "VK_SUCCESS";
    case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
    case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
    case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
    case VK_ERROR_INCOMPATIBLE_DRIVER: return "VK_ERROR_INCOMPATIBLE_DRIVER";
    case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
    default: return "?";
    }
}

static void ver(Sb *b, uint32_t v) {
    sb_printf(b, "%u.%u.%u", VK_API_VERSION_MAJOR(v), VK_API_VERSION_MINOR(v), VK_API_VERSION_PATCH(v));
}

static bool has_ext(const VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(e[i].extensionName, name)) return true;
    return false;
}

#define YN(x) ((x) ? "YES" : "NO")

// LSFG-required formats
typedef struct { VkFormat f; const char *name; } Fmt;
#define F(x) {VK_FORMAT_##x, #x}
static const Fmt k_lsfg_formats[] = {
    F(R8G8B8A8_UNORM), F(R8_UNORM), F(R16G16B16A16_SFLOAT),
};
#undef F

static void check_lsfg_formats(Sb *b, Vk *v, VkPhysicalDevice pd) {
    sb_printf(b, "\n=== LSFG-REQUIRED FORMATS (raw VkFormatFeatureFlags) ===\n");
    sb_printf(b, "Format                   SAMPLED  LINEAR  STORAGE  ST+LIN  RAW_FLAGS\n");
    for (size_t i = 0; i < sizeof k_lsfg_formats / sizeof *k_lsfg_formats; i++) {
        VkFormatProperties p;
        v->vkGetPhysicalDeviceFormatProperties(pd, k_lsfg_formats[i].f, &p);
        VkFormatFeatureFlags o = p.optimalTilingFeatures;
        bool sampled = o & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        bool linear = o & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        bool storage = o & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
        bool st_lin = storage && linear;
        sb_printf(b, "  %-26s %s        %s       %s        %s        0x%08x\n", k_lsfg_formats[i].name,
                YN(sampled), YN(linear), YN(storage), YN(st_lin), o);
        
        // Also check linear tiling
        VkFormatFeatureFlags l = p.linearTilingFeatures;
        bool l_storage = l & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
        bool l_linear = l & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        if (l_storage || l_linear) {
            sb_printf(b, "    (linear tiling: STORAGE=%s LINEAR=%s flags=0x%08x)\n", 
                    YN(l_storage), YN(l_linear), l);
        }
        
        // Check buffer features
        VkFormatFeatureFlags bf = p.bufferFeatures;
        bool bf_vertex = bf & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT;
        if (bf_vertex) {
            sb_printf(b, "    (buffer: VERTEX_BUFFER=YES flags=0x%08x)\n", bf);
        }
    }
    
    // Also check with vkGetPhysicalDeviceFormatProperties2 if available
    sb_printf(b, "\n  --- vkGetPhysicalDeviceFormatProperties2 (Vulkan 1.1+) ---\n");
    for (size_t i = 0; i < sizeof k_lsfg_formats / sizeof *k_lsfg_formats; i++) {
        VkFormatProperties2 fp2 = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2};
        v->vkGetPhysicalDeviceFormatProperties2(pd, k_lsfg_formats[i].f, &fp2);
        VkFormatFeatureFlags o = fp2.formatProperties.optimalTilingFeatures;
        sb_printf(b, "  %-26s optimal=0x%08x linear=0x%08x buffer=0x%08x\n", k_lsfg_formats[i].name,
                o, fp2.formatProperties.linearTilingFeatures, fp2.formatProperties.bufferFeatures);
    }
}

static void check_lsfg_features(Sb *b, Vk *v, VkPhysicalDevice pd) {
    sb_printf(b, "\n=== LSFG-REQUIRED FEATURES (raw VkBool32 values) ===\n");

    // Vulkan 1.2 features
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan11Features f11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &f12};
    VkPhysicalDeviceFeatures2 have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f11};
    v->vkGetPhysicalDeviceFeatures2(pd, &have);

    // Core LSFG requirements (device.c:871)
    sb_printf(b, "  shaderFloat16                    = %u  (VK 1.2, MANDATORY for FP16 shaders)\n", f12.shaderFloat16);
    sb_printf(b, "  shaderStorageImageExtendedFormats = %u  (VK 1.0 core, MANDATORY device.c:871)\n", have.features.shaderStorageImageExtendedFormats);
    sb_printf(b, "  shaderStorageImageWriteWithoutFormat = %u  (VK 1.0 core, MANDATORY device.c:871)\n", have.features.shaderStorageImageWriteWithoutFormat);
    
    // Additional useful features
    sb_printf(b, "  bufferDeviceAddress              = %u  (VK 1.2, REQUIRED for shader addresses)\n", f12.bufferDeviceAddress);
    sb_printf(b, "  timelineSemaphore                = %u  (VK 1.2, REQUIRED for frame sync)\n", f12.timelineSemaphore);
    sb_printf(b, "  scalarBlockLayout                = %u  (VK 1.2)\n", f12.scalarBlockLayout);
    sb_printf(b, "  shaderInt8                       = %u  (VK 1.2)\n", f12.shaderInt8);
    sb_printf(b, "  samplerMirrorClampToEdge         = %u  (VK 1.2)\n", f12.samplerMirrorClampToEdge);
    sb_printf(b, "  uniformAndStorageBuffer8BitAccess = %u  (VK 1.2)\n", f12.uniformAndStorageBuffer8BitAccess);
    sb_printf(b, "  storageBuffer8BitAccess          = %u  (VK 1.2)\n", f12.storageBuffer8BitAccess);
    sb_printf(b, "  storageBuffer16BitAccess         = %u  (VK 1.1)\n", f11.storageBuffer16BitAccess);
    sb_printf(b, "  shaderInt16                      = %u  (VK 1.0 core)\n", have.features.shaderInt16);
    sb_printf(b, "  shaderInt64                      = %u  (VK 1.0 core)\n", have.features.shaderInt64);
    sb_printf(b, "  shaderFloat64                    = %u  (VK 1.0 core)\n", have.features.shaderFloat64);

    // Vulkan 1.3 features
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features f12b = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13};
    VkPhysicalDeviceVulkan11Features f11b = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &f12b};
    VkPhysicalDeviceFeatures2 have2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f11b};
    v->vkGetPhysicalDeviceFeatures2(pd, &have2);

    sb_printf(b, "  dynamicRendering                 = %u  (VK 1.3, REQUIRED device.c)\n", f13.dynamicRendering);
    sb_printf(b, "  synchronization2                 = %u  (VK 1.3, REQUIRED for barriers)\n", f13.synchronization2);
    sb_printf(b, "  maintenance4                     = %u  (VK 1.3)\n", f13.maintenance4);
    sb_printf(b, "  shaderDemoteToHelperInvocation   = %u  (VK 1.3)\n", f13.shaderDemoteToHelperInvocation);
    sb_printf(b, "  shaderTerminateInvocation        = %u  (VK 1.3)\n", f13.shaderTerminateInvocation);

    // VK_EXT_robustness2 - CRITICAL for nullDescriptor
    VkPhysicalDeviceRobustness2FeaturesEXT rb2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 have3 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &rb2};
    v->vkGetPhysicalDeviceFeatures2(pd, &have3);

    sb_printf(b, "\n=== VK_EXT_ROBUSTNESS2 FEATURES ===\n");
    sb_printf(b, "  nullDescriptor                   = %u  (CRITICAL for LSFG unbound descriptors)\n", rb2.nullDescriptor);
    sb_printf(b, "  robustBufferAccess2              = %u\n", rb2.robustBufferAccess2);
    sb_printf(b, "  robustImageAccess2               = %u\n", rb2.robustImageAccess2);

    // Extension support
    uint32_t ne = 0;
    v->vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, NULL);
    VkExtensionProperties *ep = malloc(ne ? ne * sizeof *ep : sizeof *ep);
    v->vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, ep);

    sb_printf(b, "\n=== LSFG-REQUIRED EXTENSIONS (presence only) ===\n");
    bool ext_robustness2 = has_ext(ep, ne, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);
    bool ext_sync2 = has_ext(ep, ne, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
    bool ext_timeline = has_ext(ep, ne, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
    bool ext_dyn_render = has_ext(ep, ne, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
    bool ext_buf_addr = has_ext(ep, ne, VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
    bool ext_ahb = has_ext(ep, ne, "VK_ANDROID_external_memory_android_hardware_buffer");
    bool ext_desc_idx = has_ext(ep, ne, VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME);

    sb_printf(b, "  VK_EXT_robustness2                 = %u  (enables nullDescriptor feature)\n", ext_robustness2);
    sb_printf(b, "  VK_KHR_synchronization2            = %u  (required for fine barriers)\n", ext_sync2);
    sb_printf(b, "  VK_KHR_timeline_semaphore          = %u  (required for frame sync)\n", ext_timeline);
    sb_printf(b, "  VK_KHR_dynamic_rendering           = %u  (required device.c)\n", ext_dyn_render);
    sb_printf(b, "  VK_KHR_buffer_device_address       = %u  (required for shader addresses)\n", ext_buf_addr);
    sb_printf(b, "  VK_ANDROID_external_memory_android_hardware_buffer = %u\n", ext_ahb);
    sb_printf(b, "  VK_EXT_descriptor_indexing         = %u\n", ext_desc_idx);

    free(ep);

    // Summary classification with raw values
    sb_printf(b, "\n=== LSFG CAPABILITY CLASSIFICATION (raw values) ===\n");
    bool mandatory_ok = f12.shaderFloat16 && have.features.shaderStorageImageExtendedFormats && have.features.shaderStorageImageWriteWithoutFormat;
    bool ext_ok = ext_robustness2 && ext_sync2 && ext_timeline && ext_dyn_render && ext_buf_addr;
    
    sb_printf(b, "MANDATORY (device.c:871): shaderFloat16=%u + storageImageExtendedFormats=%u + storageImageWriteWithoutFormat=%u\n",
            f12.shaderFloat16, have.features.shaderStorageImageExtendedFormats, have.features.shaderStorageImageWriteWithoutFormat);
    sb_printf(b, "  -> %s\n", mandatory_ok ? "ALL PRESENT (1)" : "MISSING (0) - LSFG DISABLED by device.c");
    
    sb_printf(b, "CRITICAL EXTENSIONS: robustness2=%u + sync2=%u + timeline=%u + dyn_render=%u + buffer_device_address=%u\n",
            ext_robustness2, ext_sync2, ext_timeline, ext_dyn_render, ext_buf_addr);
    sb_printf(b, "  -> %s\n", ext_ok ? "ALL PRESENT (1)" : "SOME MISSING (0) - may limit functionality");
    
    sb_printf(b, "nullDescriptor (robustness2 feature): %u\n", rb2.nullDescriptor);
    sb_printf(b, "  -> %s\n", rb2.nullDescriptor ? "NATIVE SUPPORT (1) - optimal" : "MISSING (0) - WORKAROUND: blank 1x1 image (lsfg_chain.c:218)");
}

static void check_subgroups(Sb *b, Vk *v, VkPhysicalDevice pd) {
    sb_printf(b, "\n=== SUBGROUP SUPPORT (shader translator) ===\n");
    VkPhysicalDeviceSubgroupProperties sub = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
    VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &sub};
    v->vkGetPhysicalDeviceProperties2(pd, &p2);
    sb_printf(b, "  subgroupSize                    = %u\n", sub.subgroupSize);
    sb_printf(b, "  supportedStages                 = 0x%08x\n", sub.supportedStages);
    sb_printf(b, "  supportedOperations             = 0x%08x\n", sub.supportedOperations);
    bool has_shuffle = sub.supportedOperations & VK_SUBGROUP_FEATURE_SHUFFLE_BIT;
    bool has_shuffle_rel = sub.supportedOperations & VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT;
    bool has_arithmetic = sub.supportedOperations & VK_SUBGROUP_FEATURE_ARITHMETIC_BIT;
    bool has_ballot = sub.supportedOperations & VK_SUBGROUP_FEATURE_BALLOT_BIT;
    bool has_vote = sub.supportedOperations & VK_SUBGROUP_FEATURE_VOTE_BIT;
    bool has_basic = sub.supportedOperations & VK_SUBGROUP_FEATURE_BASIC_BIT;
    bool has_quad = sub.supportedOperations & VK_SUBGROUP_FEATURE_QUAD_BIT;
    bool has_clustered = sub.supportedOperations & VK_SUBGROUP_FEATURE_CLUSTERED_BIT;
    sb_printf(b, "    BASIC=%u VOTE=%u ARITHMETIC=%u BALLOT=%u SHUFFLE=%u SHUFFLE_REL=%u CLUSTERED=%u QUAD=%u\n",
            has_basic, has_vote, has_arithmetic, has_ballot, has_shuffle, has_shuffle_rel, has_clustered, has_quad);
    if (!has_shuffle || !has_shuffle_rel) {
        sb_printf(b, "  ^^^ WARNING: dxbc-spirv translator needs SHUFFLE + SHUFFLE_RELATIVE\n");
    }
}

static void check_memory(Sb *b, Vk *v, VkPhysicalDevice pd) {
    sb_printf(b, "\n=== MEMORY PROPERTIES ===\n");
    VkPhysicalDeviceMemoryProperties mp;
    v->vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    sb_printf(b, "  Heaps: %u, Types: %u\n", mp.memoryHeapCount, mp.memoryTypeCount);
    for (uint32_t i = 0; i < mp.memoryHeapCount; i++) {
        sb_printf(b, "  Heap %u: %.2f GB %s\n", i, (double)mp.memoryHeaps[i].size / (1ull << 30),
                mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? "DEVICE_LOCAL" : "");
    }
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
        sb_printf(b, "  Type %u (heap %u):%s%s%s%s\n", i, mp.memoryTypes[i].heapIndex,
                f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? " DEVICE_LOCAL" : "",
                f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? " HOST_VISIBLE" : "",
                f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT ? " COHERENT" : "",
                f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? " CACHED" : "");
    }
}

static void print_driver_info(Sb *b, Vk *v, VkPhysicalDevice pd, uint32_t device_index) {
    VkPhysicalDeviceDriverProperties drv = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceIDProperties id = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceVulkan13Properties p13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES, .pNext = &id};
    VkPhysicalDeviceVulkan11Properties p11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES, .pNext = &p13};
    VkPhysicalDeviceDriverProperties drv2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, .pNext = &p11};
    VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &drv2};
    v->vkGetPhysicalDeviceProperties2(pd, &p2);
    VkPhysicalDeviceProperties *p = &p2.properties;
    
    sb_printf(b, "=== GPU %u INFO ===\n", device_index);
    sb_printf(b, "  Device Name  : %s\n", p->deviceName);
    sb_printf(b, "  Vendor ID    : 0x%04x\n", p->vendorID);
    sb_printf(b, "  Device ID    : 0x%04x\n", p->deviceID);
    sb_printf(b, "  Device Type  : %u (0=OTHER,1=INTEGRATED,2=DISCRETE,3=VIRTUAL,4=CPU)\n", p->deviceType);
    char verbuf[32]; ver(b, p->apiVersion);
    sb_printf(b, "  API Version  : "); ver(b, p->apiVersion); sb_printf(b, "\n");
    sb_printf(b, "  Driver Ver   : 0x%08x\n", p->driverVersion);
    sb_printf(b, "  Driver Name  : %s\n", drv2.driverName);
    sb_printf(b, "  Driver Info  : %s\n", drv2.driverInfo);
    sb_printf(b, "  Conformance  : %u.%u.%u.%u\n", drv2.conformanceVersion.major, drv2.conformanceVersion.minor,
            drv2.conformanceVersion.subminor, drv2.conformanceVersion.patch);
    sb_printf(b, "  Driver UUID  : "); 
    for (int i = 0; i < VK_UUID_SIZE; i++) sb_printf(b, "%02x", drv2.driverUUID[i]); sb_printf(b, "\n");
    sb_printf(b, "  Device UUID  : "); 
    for (int i = 0; i < VK_UUID_SIZE; i++) sb_printf(b, "%02x", id.deviceUUID[i]); sb_printf(b, "\n");
    
    // Queue families
    uint32_t nq = 0;
    v->vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, NULL);
    VkQueueFamilyProperties qf[16];
    if (nq > 16) nq = 16;
    v->vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    sb_printf(b, "\n  Queue Families (%u):\n", nq);
    for (uint32_t i = 0; i < nq; i++) {
        sb_printf(b, "    [%u] flags=0x%08x count=%u timestampValidBits=%u\n", i, 
                qf[i].queueFlags, qf[i].queueCount, qf[i].timestampValidBits);
    }
}

void vk_probe(Sb *b, void *lib) {
    Vk v = {0};
    v.vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    if (!v.vkGetInstanceProcAddr) {
        sb_printf(b, "ERROR: vkGetInstanceProcAddr missing\n");
        return;
    }
#define LOAD(fn) v.fn = (PFN_##fn)v.vkGetInstanceProcAddr(VK_NULL_HANDLE, #fn)
    LOAD(vkEnumerateInstanceVersion);
    LOAD(vkCreateInstance);
    LOAD(vkDestroyInstance);
    LOAD(vkEnumeratePhysicalDevices);
    LOAD(vkGetPhysicalDeviceProperties2);
    LOAD(vkGetPhysicalDeviceFeatures2);
    LOAD(vkGetPhysicalDeviceFormatProperties);
    LOAD(vkGetPhysicalDeviceFormatProperties2);
    LOAD(vkGetPhysicalDeviceMemoryProperties);
    LOAD(vkGetPhysicalDeviceQueueFamilyProperties);
    LOAD(vkEnumerateDeviceExtensionProperties);
    LOAD(vkCreateDevice);
    LOAD(vkGetDeviceProcAddr);
#undef LOAD
    
    uint32_t iv = VK_API_VERSION_1_0;
    if (v.vkEnumerateInstanceVersion) v.vkEnumerateInstanceVersion(&iv);
    sb_printf(b, "Instance API: "); ver(b, iv); sb_printf(b, "\n");
    
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "LASProbe", .pEngineName = "LARecomp", .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkResult r = v.vkCreateInstance(&ci, NULL, &v.inst);
    if (r != VK_SUCCESS) {
        sb_printf(b, "ERROR: vkCreateInstance: %s\n", vk_result(r));
        return;
    }
#define LOADI(fn) v.fn = (PFN_##fn)v.vkGetInstanceProcAddr(v.inst, #fn)
    LOADI(vkDestroyInstance);
    LOADI(vkEnumeratePhysicalDevices);
    LOADI(vkGetPhysicalDeviceProperties2);
    LOADI(vkGetPhysicalDeviceFeatures2);
    LOADI(vkGetPhysicalDeviceFormatProperties);
    LOADI(vkGetPhysicalDeviceFormatProperties2);
    LOADI(vkGetPhysicalDeviceMemoryProperties);
    LOADI(vkGetPhysicalDeviceQueueFamilyProperties);
    LOADI(vkEnumerateDeviceExtensionProperties);
    LOADI(vkCreateDevice);
    LOADI(vkGetDeviceProcAddr);
#undef LOADI
    
    uint32_t n = 0;
    v.vkEnumeratePhysicalDevices(v.inst, &n, NULL);
    VkPhysicalDevice pds[4];
    if (n > 4) n = 4;
    v.vkEnumeratePhysicalDevices(v.inst, &n, pds);
    if (!n) { sb_printf(b, "ERROR: no physical devices\n"); v.vkDestroyInstance(v.inst, NULL); return; }
    
    // BOTW selects first device with graphics queue - mimic that
    int selected = -1;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t nq = 0;
        v.vkGetPhysicalDeviceQueueFamilyProperties(pds[i], &nq, NULL);
        VkQueueFamilyProperties qf[16];
        if (nq > 16) nq = 16;
        v.vkGetPhysicalDeviceQueueFamilyProperties(pds[i], &nq, qf);
        for (uint32_t j = 0; j < nq; j++) {
            if (qf[j].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                selected = i;
                break;
            }
        }
        if (selected >= 0) break;
    }
    if (selected < 0) selected = 0;
    
    sb_printf(b, "=== DEVICE SELECTION (BOTW logic: first with graphics queue) ===\n");
    sb_printf(b, "Total GPUs: %u, Selected: %d\n", n, selected);
    if (selected >= 0 && (uint32_t)selected != 0) {
        sb_printf(b, "NOTE: BOTW would also pick GPU %d\n", selected);
    }
    
    for (uint32_t i = 0; i < n; i++) {
        print_driver_info(b, &v, pds[i], i);
        if ((int)i == selected) {
            sb_printf(b, "\n>>> SELECTED DEVICE FOR LSFG CHECKS <<<\n");
            check_lsfg_features(b, &v, pds[i]);
            check_lsfg_formats(b, &v, pds[i]);
            check_subgroups(b, &v, pds[i]);
        }
        check_memory(b, &v, pds[i]);
        
        // Also list all extensions for this device
        uint32_t ne = 0;
        v.vkEnumerateDeviceExtensionProperties(pds[i], NULL, &ne, NULL);
        VkExtensionProperties *ep = malloc(ne ? ne * sizeof *ep : sizeof *ep);
        v.vkEnumerateDeviceExtensionProperties(pds[i], NULL, &ne, ep);
        sb_printf(b, "\n  All extensions (%u):\n", ne);
        for (uint32_t j = 0; j < ne; j++) {
            sb_printf(b, "    %s (spec v%u)\n", ep[j].extensionName, ep[j].specVersion);
        }
        free(ep);
    }
    
    v.vkDestroyInstance(v.inst, NULL);
}
