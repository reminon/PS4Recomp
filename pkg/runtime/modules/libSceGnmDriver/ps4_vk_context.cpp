// SPDX-License-Identifier: GPL-2.0-or-later
#if defined(__ANDROID__) || defined(PS4_GNM_VK_TEST)

#include <string.h>
#include "ps4_vk_context.h"

#include <stdio.h>
#include <stdlib.h>

#include <vector>

#define LOG(...) fprintf(stderr, "[vk] " __VA_ARGS__)

namespace ps4vk {
namespace {

Context g_ctx;
std::once_flag g_once;
bool g_ok = false;

bool Create() {
    Context& c = g_ctx;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "PS4Recomp";
    app.apiVersion = VK_API_VERSION_1_2;
    std::vector<const char*> inst_exts;
#if defined(__ANDROID__)
    inst_exts.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
    inst_exts.push_back(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
#endif
    std::vector<const char*> layers;
#if defined(PS4_GNM_VK_TEST)
    if (getenv("PS4_VK_VALIDATE")) layers.push_back("VK_LAYER_KHRONOS_validation");
#endif
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = (uint32_t)inst_exts.size();
    ici.ppEnabledExtensionNames = inst_exts.data();
    ici.enabledLayerCount = (uint32_t)layers.size();
    ici.ppEnabledLayerNames = layers.data();
    VkResult r = vkCreateInstance(&ici, nullptr, &c.instance);
    if (r != VK_SUCCESS) {
        LOG("vkCreateInstance failed: VkResult %d (Vulkan 1.2 is required)\n", (int)r);
        return false;
    }

    uint32_t n = 0;
    vkEnumeratePhysicalDevices(c.instance, &n, nullptr);
    std::vector<VkPhysicalDevice> devs(n);
    vkEnumeratePhysicalDevices(c.instance, &n, devs.data());
    for (VkPhysicalDevice d : devs) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(d, &p);
        if (p.apiVersion < VK_API_VERSION_1_2) continue;
        VkPhysicalDeviceTimelineSemaphoreFeatures tl{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES};
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        f2.pNext = &tl;
        vkGetPhysicalDeviceFeatures2(d, &f2);
        if (!tl.timelineSemaphore) continue;
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(d, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> q(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(d, &qn, q.data());
        for (uint32_t i = 0; i < qn; ++i) {
            if ((q[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (q[i].queueFlags & VK_QUEUE_COMPUTE_BIT) &&
                (q[i].queueFlags & VK_QUEUE_TRANSFER_BIT)) {
                c.phys = d;
                c.queue_family = i;
                c.props = p;
                break;
            }
        }
        if (c.phys != VK_NULL_HANDLE) break;
    }
    if (c.phys == VK_NULL_HANDLE) {
        LOG("no Vulkan 1.2 device with a graphics+compute queue and timeline semaphores\n");
        return false;
    }
    LOG("Vulkan device %s (API %u.%u.%u)\n", c.props.deviceName, VK_API_VERSION_MAJOR(c.props.apiVersion),
        VK_API_VERSION_MINOR(c.props.apiVersion), VK_API_VERSION_PATCH(c.props.apiVersion));
    vkGetPhysicalDeviceMemoryProperties(c.phys, &c.mem);

    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = c.queue_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    // Everything the device supports of the core features goes on (the shaders the recompiler emits
    // use what the guest's did: 64-bit and 16-bit types, clip/cull distances, ...), except robust
    // buffer access, which costs time and that the shaders' own bounds checks replace.
    VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceDynamicRenderingFeaturesKHR dr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR};
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    f2.pNext = &f11;
    f11.pNext = &f12;
    uint32_t en = 0;
    vkEnumerateDeviceExtensionProperties(c.phys, nullptr, &en, nullptr);
    std::vector<VkExtensionProperties> have(en);
    vkEnumerateDeviceExtensionProperties(c.phys, nullptr, &en, have.data());
    auto has_ext = [&](const char* name) {
        for (const auto& e : have)
            if (strcmp(e.extensionName, name) == 0) return true;
        return false;
    };
    const bool want_dr = has_ext(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
    if (want_dr) f12.pNext = &dr;
    vkGetPhysicalDeviceFeatures2(c.phys, &f2);
    f2.features.robustBufferAccess = VK_FALSE;
    f12.timelineSemaphore = VK_TRUE;
    c.features = f2.features;
    c.host_query_reset = f12.hostQueryReset == VK_TRUE;
    std::vector<const char*> dev_exts;
#if defined(__ANDROID__)
    dev_exts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
#endif
    if (want_dr && dr.dynamicRendering) {
        dev_exts.push_back(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
        c.dynamic_rendering = true;
    } else {
        dr.dynamicRendering = VK_FALSE;
    }
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &f2;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = (uint32_t)dev_exts.size();
    dci.ppEnabledExtensionNames = dev_exts.data();
    r = vkCreateDevice(c.phys, &dci, nullptr, &c.device);
    if (r != VK_SUCCESS) {
        LOG("vkCreateDevice failed: VkResult %d\n", (int)r);
        return false;
    }
    vkGetDeviceQueue(c.device, c.queue_family, 0, &c.queue);
    if (c.dynamic_rendering) {
        c.cmd_begin_rendering = (PFN_vkCmdBeginRenderingKHR)vkGetDeviceProcAddr(c.device, "vkCmdBeginRenderingKHR");
        c.cmd_end_rendering = (PFN_vkCmdEndRenderingKHR)vkGetDeviceProcAddr(c.device, "vkCmdEndRenderingKHR");
        if (!c.cmd_begin_rendering || !c.cmd_end_rendering) c.dynamic_rendering = false;
    }
    LOG("dynamic rendering: %s\n", c.dynamic_rendering ? "yes" : "NO (the draw path needs it)");
    return true;
}

} // namespace

Context* Get() {
    std::call_once(g_once, [] { g_ok = Create(); });
    return g_ok ? &g_ctx : nullptr;
}

bool FindMemoryType(const Context& c, uint32_t type_bits, VkMemoryPropertyFlags want, uint32_t* out) {
    for (uint32_t i = 0; i < c.mem.memoryTypeCount; ++i) {
        if ((type_bits & (1u << i)) != 0 && (c.mem.memoryTypes[i].propertyFlags & want) == want) {
            *out = i;
            return true;
        }
    }
    return false;
}

} // namespace ps4vk

#endif
