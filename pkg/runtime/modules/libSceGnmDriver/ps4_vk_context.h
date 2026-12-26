// SPDX-License-Identifier: GPL-2.0-or-later
// The process's one Vulkan instance, device and queue, shared by the Gnm renderer
// (ps4_gnm_vk.cpp) and the screen presenter (ps4_android_screen.cpp). Both submit to the same
// queue (VkQueue needs external synchronization: take queue_mu around vkQueueSubmit and
// vkQueuePresentKHR) and the renderer's images can be blitted by the presenter without leaving
// the device.
//
// Requires Vulkan 1.2 on the device (timeline semaphores are core there). The instance is created
// with the surface extensions on Android; PS4_GNM_VK_TEST builds (host tests) have none.
#pragma once

#if defined(__ANDROID__) || defined(PS4_GNM_VK_TEST)

#if defined(__ANDROID__)
#define VK_USE_PLATFORM_ANDROID_KHR 1
#endif
#include <vulkan/vulkan.h>

#include <mutex>

namespace ps4vk {

struct Context {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queue_family = 0;
    VkPhysicalDeviceProperties props{};
    VkPhysicalDeviceMemoryProperties mem{};
    // What the device was created with: the supported core features (but robust buffer access),
    // and VK_KHR_dynamic_rendering when the device has it (the renderer needs it).
    VkPhysicalDeviceFeatures features{};
    bool dynamic_rendering = false;
    bool host_query_reset = false; // vkResetQueryPool from the host (occlusion query pools are reset after their results are read)
    PFN_vkCmdBeginRenderingKHR cmd_begin_rendering = nullptr;
    PFN_vkCmdEndRenderingKHR cmd_end_rendering = nullptr;
    std::mutex queue_mu; // vkQueueSubmit / vkQueuePresentKHR / vkQueueWaitIdle
};

// Creates the instance and device on first use. Null when there is no Vulkan 1.2 device with a
// graphics queue and timeline semaphores (later calls do not try again).
Context* Get();

// A memory type of the device in `type_bits` with all of `want`; false when there is none.
bool FindMemoryType(const Context& c, uint32_t type_bits, VkMemoryPropertyFlags want, uint32_t* out);

} // namespace ps4vk

#endif
