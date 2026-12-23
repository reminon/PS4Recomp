// SPDX-License-Identifier: GPL-2.0-or-later
// The Android screen: presents the frames the guest flips onto the activity's window with Vulkan
// (the ps4_metal_screen.h interface that ps4_videoout.c uses, for the CPU path).
//
// ps4_metal_screen_present_frame takes a BGRA8 image (a detiled display buffer, or the guest's
// linear buffer as it is) and shows it letterboxed in the window:
//   host-visible staging buffer -> device image (vkCmdCopyBufferToImage)
//   -> swapchain image (vkCmdBlitImage, linear filter, aspect kept, black bars).
// The swapchain is FIFO, so a frame is shown on a refresh of the panel. The guest's flip rate
// (sceVideoOutSetFlipRate: 60, 30 or 20 Hz) is kept on the guest's own 60 Hz timeline
// (ps4_vblank_clock.h): in vsync mode a frame is shown no sooner than rate + 1 guest vblanks after
// the one before.
//
// The window comes from ps4_android_host.c. When it is lost (the app goes to the background) the
// swapchain and the surface are destroyed and frames are dropped, each after a refresh-long sleep, so
// the guest does not spin; the next window gets a new surface and swapchain. Gamma (sceVideoOutAdjustColor) is
// applied to the pixels with a 256-entry table when it differs from 1.0.
//
// Frames flow through one queue and one frame in flight: present_frame waits for the previous
// frame's fence before it overwrites the staging buffer. It is serialized by a mutex, so any
// thread may call it.

#if defined(__ANDROID__)

#include "ps4_vk_context.h"

#include <android/native_window.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

#include "ps4_android_host.h"
#include "ps4_android_present_shaders.h"
#include "ps4_output_gamma.h"
#include "ps4_metal_screen.h"
#include "ps4_present_queue.h"
#include "ps4_vblank_clock.h"

#define LOG(...) fprintf(stderr, "[android-screen] " __VA_ARGS__)

namespace {

constexpr uint64_t kFenceTimeoutNs = 2'000'000'000ull;
constexpr uint32_t kRefreshNs = 16'666'667u;

std::atomic<int> g_flip_rate{0};
std::atomic<int> g_flip_mode{PS4_FLIP_MODE_VSYNC};
std::atomic<int> g_hold_depth{1};
std::atomic<uint32_t> g_gamma_bits{0x3f800000u}; // 1.0f

struct Screen {
    std::mutex mutex;

    // The shared instance and device (ps4_vk_context.h), copied here once.
    ps4vk::Context* vk = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queue_family = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE; // signaled when the last submitted frame has finished
    VkSemaphore acquire_sem = VK_NULL_HANDLE;
    bool fence_pending = false;

    // The surface and swapchain of the current window.
    ANativeWindow* window = nullptr;
    uint32_t window_generation = ~0u;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat sc_format = VK_FORMAT_UNDEFINED;
    VkExtent2D sc_extent{};
    std::vector<VkImage> sc_images;
    std::vector<VkSemaphore> sc_render_sems; // one per swapchain image
    uint32_t sc_min_images = 0;

    // The frame image and its staging buffer, sized to the last frame.
    uint32_t frame_w = 0, frame_h = 0;
    VkImage frame_image = VK_NULL_HANDLE;
    VkDeviceMemory frame_mem = VK_NULL_HANDLE;
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory staging_mem = VK_NULL_HANDLE;
    uint8_t* staging_ptr = nullptr;
    bool frame_image_ready = false; // frame_layout is valid (the image has been used)
    VkImageLayout frame_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkFormat frame_fmt = VK_FORMAT_B8G8R8A8_UNORM;
    VkImageView frame_view = VK_NULL_HANDLE; // sampled by the output pass

    // The output pass (a renderer image whose format is sRGB, or a frame with output gamma): samples the frame image
    // and draws it, with the gamma curve, into the fitted rectangle of the swapchain image.
    VkRenderPass op_pass = VK_NULL_HANDLE;
    VkFormat op_pass_fmt = VK_FORMAT_UNDEFINED;
    VkDescriptorSetLayout op_dsl = VK_NULL_HANDLE;
    VkPipelineLayout op_layout = VK_NULL_HANDLE;
    VkPipeline op_pipe = VK_NULL_HANDLE;
    VkSampler op_sampler = VK_NULL_HANDLE;
    VkDescriptorPool op_pool = VK_NULL_HANDLE;
    VkDescriptorSet op_set = VK_NULL_HANDLE;
    bool op_failed = false;
    bool sc_color_usage = false; // the swapchain images can be color attachments
    std::vector<VkImageView> sc_views;
    std::vector<VkFramebuffer> sc_fbs;

    // Pacing on the guest's vblank timeline.
    uint64_t last_tick = 0;
    bool have_last_tick = false;

    std::vector<uint8_t> scratch; // gamma-corrected copy of a frame
    bool failed = false;          // device creation failed: no further attempts
};

Screen g;

bool Ok(VkResult r, const char* what) {
    if (r == VK_SUCCESS) return true;
    LOG("%s failed: VkResult %d\n", what, (int)r);
    return false;
}

// ---- Device ---------------------------------------------------------------------------------

bool CreateInstanceAndDevice() {
    g.vk = ps4vk::Get();
    if (!g.vk) return false;
    g.instance = g.vk->instance;
    g.phys = g.vk->phys;
    g.device = g.vk->device;
    g.queue = g.vk->queue;
    g.queue_family = g.vk->queue_family;

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = g.queue_family;
    if (!Ok(vkCreateCommandPool(g.device, &pci, nullptr, &g.pool), "vkCreateCommandPool")) return false;
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = g.pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    if (!Ok(vkAllocateCommandBuffers(g.device, &cai, &g.cmd), "vkAllocateCommandBuffers")) return false;
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (!Ok(vkCreateFence(g.device, &fci, nullptr, &g.fence), "vkCreateFence")) return false;
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    return Ok(vkCreateSemaphore(g.device, &sci, nullptr, &g.acquire_sem), "vkCreateSemaphore");
}

bool EnsureDevice() {
    if (g.device != VK_NULL_HANDLE) return true;
    if (g.failed) return false;
    if (!CreateInstanceAndDevice()) {
        g.failed = true;
        return false;
    }
    return true;
}

bool FindMemoryType(uint32_t type_bits, VkMemoryPropertyFlags want, uint32_t* out) {
    return ps4vk::FindMemoryType(*g.vk, type_bits, want, out);
}

// vkDeviceWaitIdle needs every queue externally synchronized.
void WaitIdle() {
    std::lock_guard<std::mutex> ql(g.vk->queue_mu);
    vkDeviceWaitIdle(g.device);
}

void WaitFence() {
    if (!g.fence_pending) return;
    if (vkWaitForFences(g.device, 1, &g.fence, VK_TRUE, kFenceTimeoutNs) != VK_SUCCESS) {
        LOG("the previous frame did not finish in 2 s\n");
        WaitIdle();
    }
    vkResetFences(g.device, 1, &g.fence);
    g.fence_pending = false;
}

// ---- Frame image and staging buffer ---------------------------------------------------------

void DestroyFrameResources() {
    if (g.device == VK_NULL_HANDLE) return;
    if (g.staging_ptr) vkUnmapMemory(g.device, g.staging_mem);
    g.staging_ptr = nullptr;
    vkDestroyBuffer(g.device, g.staging, nullptr);
    vkFreeMemory(g.device, g.staging_mem, nullptr);
    if (g.frame_view) vkDestroyImageView(g.device, g.frame_view, nullptr);
    g.frame_view = VK_NULL_HANDLE;
    vkDestroyImage(g.device, g.frame_image, nullptr);
    vkFreeMemory(g.device, g.frame_mem, nullptr);
    g.staging = VK_NULL_HANDLE;
    g.staging_mem = VK_NULL_HANDLE;
    g.frame_image = VK_NULL_HANDLE;
    g.frame_mem = VK_NULL_HANDLE;
    g.frame_w = g.frame_h = 0;
    g.frame_image_ready = false;
}

bool EnsureFrameResources(uint32_t w, uint32_t h, VkFormat fmt = VK_FORMAT_B8G8R8A8_UNORM) {
    if (g.frame_w == w && g.frame_h == h && g.frame_fmt == fmt && g.frame_image != VK_NULL_HANDLE) return true;
    DestroyFrameResources();
    g.frame_fmt = fmt;
    const VkDeviceSize bytes = (VkDeviceSize)w * h * 4;

    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = fmt;
    ii.extent = {w, h, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!Ok(vkCreateImage(g.device, &ii, nullptr, &g.frame_image), "vkCreateImage")) return false;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(g.device, g.frame_image, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    if (!FindMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &ai.memoryTypeIndex)) {
        LOG("no device-local memory type for the frame image\n");
        return false;
    }
    if (!Ok(vkAllocateMemory(g.device, &ai, nullptr, &g.frame_mem), "vkAllocateMemory(frame)")) return false;
    if (!Ok(vkBindImageMemory(g.device, g.frame_image, g.frame_mem, 0), "vkBindImageMemory")) return false;

    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (!Ok(vkCreateBuffer(g.device, &bi, nullptr, &g.staging), "vkCreateBuffer")) return false;
    vkGetBufferMemoryRequirements(g.device, g.staging, &req);
    ai.allocationSize = req.size;
    if (!FindMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                        &ai.memoryTypeIndex)) {
        LOG("no host-visible coherent memory type for the staging buffer\n");
        return false;
    }
    if (!Ok(vkAllocateMemory(g.device, &ai, nullptr, &g.staging_mem), "vkAllocateMemory(staging)")) return false;
    if (!Ok(vkBindBufferMemory(g.device, g.staging, g.staging_mem, 0), "vkBindBufferMemory")) return false;
    void* p = nullptr;
    if (!Ok(vkMapMemory(g.device, g.staging_mem, 0, VK_WHOLE_SIZE, 0, &p), "vkMapMemory")) return false;
    g.staging_ptr = static_cast<uint8_t*>(p);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = g.frame_image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (!Ok(vkCreateImageView(g.device, &vi, nullptr, &g.frame_view), "vkCreateImageView(frame)")) return false;
    if (g.op_set != VK_NULL_HANDLE) {
        VkDescriptorImageInfo di{g.op_sampler, g.frame_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        wr.dstSet = g.op_set;
        wr.descriptorCount = 1;
        wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wr.pImageInfo = &di;
        vkUpdateDescriptorSets(g.device, 1, &wr, 0, nullptr);
    }
    g.frame_w = w;
    g.frame_h = h;
    return true;
}

// ---- Surface and swapchain ------------------------------------------------------------------

void DestroySwapchain() {
    if (g.device == VK_NULL_HANDLE) return;
    WaitIdle();
    for (VkSemaphore s : g.sc_render_sems) vkDestroySemaphore(g.device, s, nullptr);
    g.sc_render_sems.clear();
    g.sc_images.clear();
    for (VkFramebuffer f : g.sc_fbs) vkDestroyFramebuffer(g.device, f, nullptr);
    for (VkImageView v : g.sc_views) vkDestroyImageView(g.device, v, nullptr);
    g.sc_fbs.clear();
    g.sc_views.clear();
    if (g.swapchain != VK_NULL_HANDLE) vkDestroySwapchainKHR(g.device, g.swapchain, nullptr);
    g.swapchain = VK_NULL_HANDLE;
    g.fence_pending = false;
    vkResetFences(g.device, 1, &g.fence);
}

void DestroySurface() {
    DestroySwapchain();
    if (g.surface != VK_NULL_HANDLE) vkDestroySurfaceKHR(g.instance, g.surface, nullptr);
    g.surface = VK_NULL_HANDLE;
    if (g.window) ANativeWindow_release(g.window);
    g.window = nullptr;
}

bool CreateSwapchain() {
    VkSurfaceCapabilitiesKHR caps;
    if (!Ok(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g.phys, g.surface, &caps), "surface capabilities")) return false;
    if ((caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) == 0) {
        LOG("the swapchain cannot be a transfer destination on this device\n");
        return false;
    }
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == 0xFFFFFFFFu) {
        extent.width = (uint32_t)ANativeWindow_getWidth(g.window);
        extent.height = (uint32_t)ANativeWindow_getHeight(g.window);
    }
    if (extent.width == 0 || extent.height == 0) return false;

    uint32_t fn = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g.phys, g.surface, &fn, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(fn);
    vkGetPhysicalDeviceSurfaceFormatsKHR(g.phys, g.surface, &fn, formats.data());
    // UNORM, not sRGB: the guest's pixels are already encoded for the display.
    VkSurfaceFormatKHR chosen{VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    for (const VkSurfaceFormatKHR& f : formats) {
        if (f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) {
            chosen = f;
            if (f.format == VK_FORMAT_B8G8R8A8_UNORM) break;
        }
    }
    if (chosen.format == VK_FORMAT_UNDEFINED) {
        LOG("the surface has no 8-bit UNORM format\n");
        return false;
    }

    // The guest image is not rotated for the panel: ask for an unrotated surface. When the panel
    // is mounted rotated, the system rotates the frame, which costs power but keeps it upright.
    VkSurfaceTransformFlagBitsKHR transform = caps.currentTransform;
    if ((caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) != 0) {
        transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    } else {
        LOG("the surface cannot be unrotated (transform 0x%x): the frame may be rotated\n", (unsigned)transform);
    }
    const int depth = g_hold_depth.load();
    uint32_t images = (uint32_t)std::clamp(depth + 1, 2, 3);
    images = std::max(images, caps.minImageCount);
    if (caps.maxImageCount != 0) images = std::min(images, caps.maxImageCount);

    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if ((caps.supportedCompositeAlpha & alpha) == 0) {
        alpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) != 0
                    ? VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR
                    : VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
    }

    VkSwapchainKHR old = g.swapchain;
    VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    sci.surface = g.surface;
    sci.minImageCount = images;
    sci.imageFormat = chosen.format;
    sci.imageColorSpace = chosen.colorSpace;
    sci.imageExtent = extent;
    sci.imageArrayLayers = 1;
    g.sc_color_usage = (caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0;
    sci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | (g.sc_color_usage ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0);
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = transform;
    sci.compositeAlpha = alpha;
    sci.presentMode = VK_PRESENT_MODE_FIFO_KHR; // always available
    sci.clipped = VK_TRUE;
    sci.oldSwapchain = old;
    VkSwapchainKHR created = VK_NULL_HANDLE;
    const VkResult r = vkCreateSwapchainKHR(g.device, &sci, nullptr, &created);
    for (VkSemaphore s : g.sc_render_sems) vkDestroySemaphore(g.device, s, nullptr);
    g.sc_render_sems.clear();
    if (old != VK_NULL_HANDLE) vkDestroySwapchainKHR(g.device, old, nullptr);
    g.swapchain = created;
    if (!Ok(r, "vkCreateSwapchainKHR")) return false;

    uint32_t n = 0;
    vkGetSwapchainImagesKHR(g.device, g.swapchain, &n, nullptr);
    g.sc_images.resize(n);
    vkGetSwapchainImagesKHR(g.device, g.swapchain, &n, g.sc_images.data());
    VkSemaphoreCreateInfo semi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (uint32_t i = 0; i < n; ++i) {
        VkSemaphore s;
        if (!Ok(vkCreateSemaphore(g.device, &semi, nullptr, &s), "vkCreateSemaphore")) return false;
        g.sc_render_sems.push_back(s);
    }
    g.sc_format = chosen.format;
    g.sc_extent = extent;
    g.sc_min_images = images;
    LOG("swapchain %ux%u, %u images, format %d\n", extent.width, extent.height, n, (int)chosen.format);
    return true;
}

// Brings the surface and swapchain in step with the activity's window. False when there is no
// window (or no way to draw to it).
bool EnsureTarget() {
    const uint32_t gen = ps4_android_window_generation();
    if (gen != g.window_generation) {
        DestroySurface();
        g.window_generation = gen;
        ANativeWindow* w = ps4_android_window_acquire();
        if (!w) return false;
        g.window = w;
        VkAndroidSurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
        sci.window = w;
        if (!Ok(vkCreateAndroidSurfaceKHR(g.instance, &sci, nullptr, &g.surface), "vkCreateAndroidSurfaceKHR")) {
            DestroySurface();
            return false;
        }
        VkBool32 supported = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(g.phys, g.queue_family, g.surface, &supported);
        if (!supported) {
            LOG("the graphics queue cannot present to this surface\n");
            DestroySurface();
            return false;
        }
    }
    if (g.surface == VK_NULL_HANDLE) return false;
    if (g.swapchain == VK_NULL_HANDLE && !CreateSwapchain()) return false;
    return true;
}

// ---- Gamma ----------------------------------------------------------------------------------

// Applies the output gamma to the colour channels of a BGRA frame; returns the pixels to upload.
const uint8_t* ApplyGamma(const void* pixels, size_t pitch, uint32_t w, uint32_t h, size_t* out_pitch) {
    float gamma;
    const uint32_t bits = g_gamma_bits.load();
    memcpy(&gamma, &bits, 4);
    if (!(gamma > 0.0f) || fabsf(gamma - 1.0f) < 1e-4f) {
        *out_pitch = pitch;
        return static_cast<const uint8_t*>(pixels);
    }
    uint8_t lut[256];
    for (int i = 0; i < 256; ++i) lut[i] = (uint8_t)lroundf(255.0f * powf((float)i / 255.0f, 1.0f / gamma));
    g.scratch.resize((size_t)w * h * 4);
    const uint8_t* src = static_cast<const uint8_t*>(pixels);
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* s = src + (size_t)y * pitch;
        uint8_t* d = g.scratch.data() + (size_t)y * w * 4;
        for (uint32_t x = 0; x < w; ++x) {
            d[4 * x + 0] = lut[s[4 * x + 0]];
            d[4 * x + 1] = lut[s[4 * x + 1]];
            d[4 * x + 2] = lut[s[4 * x + 2]];
            d[4 * x + 3] = s[4 * x + 3];
        }
    }
    *out_pitch = (size_t)w * 4;
    return g.scratch.data();
}

// ---- Pacing ---------------------------------------------------------------------------------

// In vsync mode a frame is shown no sooner than rate + 1 guest vblanks after the one before.
void PaceFlip() {
    if (g_flip_mode.load() != PS4_FLIP_MODE_VSYNC) return;
    const uint64_t epoch = ps4_vblank_epoch_ns();
    const uint64_t now_tick = ps4_vblank_ticks_at(epoch, ps4_vblank_now_ns());
    uint64_t target = now_tick;
    if (g.have_last_tick) target = std::max<uint64_t>(now_tick, g.last_tick + (uint64_t)(g_flip_rate.load() + 1));
    if (target > now_tick) ps4_vblank_wait_until_ns(ps4_vblank_tick_ns(epoch, target));
    g.last_tick = target;
    g.have_last_tick = true;
}

// ---- Recording ------------------------------------------------------------------------------

void Barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src_access,
             VkAccessFlags dst_access, VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

// The part of the swapchain image that shows a w x h frame: as large as fits, centred.
VkRect2D FitRect(uint32_t w, uint32_t h, VkExtent2D target) {
    const uint64_t lhs = (uint64_t)target.width * h; // frame wider than the target when lhs < rhs
    const uint64_t rhs = (uint64_t)target.height * w;
    VkRect2D r;
    if (lhs >= rhs) { // the target is wider (or as wide): bars left and right
        const uint32_t fw = (uint32_t)(((uint64_t)target.height * w) / h);
        r.extent = {std::max(1u, fw), target.height};
    } else {
        const uint32_t fh = (uint32_t)(((uint64_t)target.width * h) / w);
        r.extent = {target.width, std::max(1u, fh)};
    }
    r.offset = {(int32_t)((target.width - r.extent.width) / 2), (int32_t)((target.height - r.extent.height) / 2)};
    return r;
}

bool PresentLocked(const void* pixels, size_t pitch, uint32_t w, uint32_t h) {
    if (!EnsureTarget()) return false;
    if (!EnsureFrameResources(w, h, VK_FORMAT_B8G8R8A8_UNORM)) return false;

    WaitFence(); // the staging buffer is free again

    uint32_t index = 0;
    VkResult r = vkAcquireNextImageKHR(g.device, g.swapchain, kFenceTimeoutNs, g.acquire_sem, VK_NULL_HANDLE, &index);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        DestroySwapchain();
        return false;
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        Ok(r, "vkAcquireNextImageKHR");
        return false;
    }

    size_t src_pitch = 0;
    const uint8_t* src = ApplyGamma(pixels, pitch, w, h, &src_pitch);
    if (src_pitch == (size_t)w * 4) {
        memcpy(g.staging_ptr, src, (size_t)w * h * 4);
    } else {
        for (uint32_t y = 0; y < h; ++y) memcpy(g.staging_ptr + (size_t)y * w * 4, src + y * src_pitch, (size_t)w * 4);
    }

    VkCommandBuffer cmd = g.cmd;
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);

    // staging buffer -> frame image
    Barrier(cmd, g.frame_image, g.frame_image_ready ? g.frame_layout : VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, g.frame_image_ready ? (VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT) : 0,
            VK_ACCESS_TRANSFER_WRITE_BIT, g.frame_image_ready ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {w, h, 1};
    vkCmdCopyBufferToImage(cmd, g.staging, g.frame_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    Barrier(cmd, g.frame_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT);

    // black bars, then the frame blitted into the fitted rectangle
    VkImage target = g.sc_images[index];
    Barrier(cmd, target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    const VkClearColorValue black{};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
    const VkRect2D fit = FitRect(w, h, g.sc_extent);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {(int32_t)w, (int32_t)h, 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[0] = {fit.offset.x, fit.offset.y, 0};
    blit.dstOffsets[1] = {fit.offset.x + (int32_t)fit.extent.width, fit.offset.y + (int32_t)fit.extent.height, 1};
    vkCmdBlitImage(cmd, g.frame_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &blit, VK_FILTER_LINEAR);
    Barrier(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    vkEndCommandBuffer(cmd);
    g.frame_image_ready = true;
    g.frame_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &g.acquire_sem;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &g.sc_render_sems[index];
    {
        std::lock_guard<std::mutex> ql(g.vk->queue_mu);
        if (!Ok(vkQueueSubmit(g.queue, 1, &si, g.fence), "vkQueueSubmit")) return false;
    }
    g.fence_pending = true;

    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &g.sc_render_sems[index];
    pi.swapchainCount = 1;
    pi.pSwapchains = &g.swapchain;
    pi.pImageIndices = &index;
    {
        std::lock_guard<std::mutex> ql(g.vk->queue_mu);
        r = vkQueuePresentKHR(g.queue, &pi);
    }
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        // The window changed size: the next frame gets a new swapchain. The frame was not shown.
        WaitIdle();
        g.fence_pending = false;
        vkResetFences(g.device, 1, &g.fence);
        DestroySwapchain();
        return false;
    }
    // VK_SUBOPTIMAL_KHR is a success: the frame is shown (the system rotates it when the panel is
    // mounted rotated, see CreateSwapchain). Destroying the swapchain here would drop the frame that was
    // just queued, and every present would be suboptimal again on the new one.
    return r == VK_SUBOPTIMAL_KHR || Ok(r, "vkQueuePresentKHR");
}

// Presents a finished image of the renderer: it is blitted into the swapchain image like frame_image is.
bool PresentImageLocked(VkImage src, uint32_t w, uint32_t h) {
    if (!EnsureTarget()) return false;
    WaitFence(); // g.cmd is free again

    uint32_t index = 0;
    VkResult r = vkAcquireNextImageKHR(g.device, g.swapchain, kFenceTimeoutNs, g.acquire_sem, VK_NULL_HANDLE, &index);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        DestroySwapchain();
        return false;
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        Ok(r, "vkAcquireNextImageKHR");
        return false;
    }
    VkCommandBuffer cmd = g.cmd;
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);
    VkImage target = g.sc_images[index];
    Barrier(cmd, target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    const VkClearColorValue black{};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
    const VkRect2D fit = FitRect(w, h, g.sc_extent);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {(int32_t)w, (int32_t)h, 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[0] = {fit.offset.x, fit.offset.y, 0};
    blit.dstOffsets[1] = {fit.offset.x + (int32_t)fit.extent.width, fit.offset.y + (int32_t)fit.extent.height, 1};
    vkCmdBlitImage(cmd, src, VK_IMAGE_LAYOUT_GENERAL, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    Barrier(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    vkEndCommandBuffer(cmd);

    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &g.acquire_sem;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &g.sc_render_sems[index];
    {
        std::lock_guard<std::mutex> ql(g.vk->queue_mu);
        if (!Ok(vkQueueSubmit(g.queue, 1, &si, g.fence), "vkQueueSubmit")) return false;
    }
    g.fence_pending = true;
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &g.sc_render_sems[index];
    pi.swapchainCount = 1;
    pi.pSwapchains = &g.swapchain;
    pi.pImageIndices = &index;
    {
        std::lock_guard<std::mutex> ql(g.vk->queue_mu);
        r = vkQueuePresentKHR(g.queue, &pi);
    }
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        WaitIdle();
        g.fence_pending = false;
        vkResetFences(g.device, 1, &g.fence);
        DestroySwapchain();
        return false;
    }
    return r == VK_SUBOPTIMAL_KHR || Ok(r, "vkQueuePresentKHR");
}

// ---- Output pass ----------------------------------------------------------------------------

void DestroyOutputPass() {
    if (g.device == VK_NULL_HANDLE) return;
    if (g.op_pipe) vkDestroyPipeline(g.device, g.op_pipe, nullptr);
    if (g.op_layout) vkDestroyPipelineLayout(g.device, g.op_layout, nullptr);
    if (g.op_pool) vkDestroyDescriptorPool(g.device, g.op_pool, nullptr);
    if (g.op_dsl) vkDestroyDescriptorSetLayout(g.device, g.op_dsl, nullptr);
    if (g.op_sampler) vkDestroySampler(g.device, g.op_sampler, nullptr);
    if (g.op_pass) vkDestroyRenderPass(g.device, g.op_pass, nullptr);
    g.op_pipe = VK_NULL_HANDLE;
    g.op_layout = VK_NULL_HANDLE;
    g.op_pool = VK_NULL_HANDLE;
    g.op_dsl = VK_NULL_HANDLE;
    g.op_sampler = VK_NULL_HANDLE;
    g.op_pass = VK_NULL_HANDLE;
    g.op_set = VK_NULL_HANDLE;
    g.op_pass_fmt = VK_FORMAT_UNDEFINED;
}

VkShaderModule MakeShader(const uint32_t* code, size_t bytes) {
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = bytes;
    mi.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    return Ok(vkCreateShaderModule(g.device, &mi, nullptr, &m), "vkCreateShaderModule(output pass)") ? m : VK_NULL_HANDLE;
}

// Builds the render pass, pipeline and descriptor set of the output pass for the current swapchain format. False when the
// device cannot do it (the frame is then presented through the CPU path).
bool EnsureOutputPass() {
    if (g.op_failed) return false;
    if (!g.sc_color_usage) return false;
    if (g.op_pass != VK_NULL_HANDLE && g.op_pass_fmt == g.sc_format) return true;
    DestroyOutputPass();
    auto fail = [&]() {
        DestroyOutputPass();
        g.op_failed = true;
        LOG("the output pass could not be built: frames with output gamma go through the CPU\n");
        return false;
    };
    VkAttachmentDescription ad{};
    ad.format = g.sc_format;
    ad.samples = VK_SAMPLE_COUNT_1_BIT;
    ad.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; // the black bars
    ad.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ad.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    ad.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    ad.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ad.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    const VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    // the swapchain image is acquired with a semaphore the submit waits on at the color-output stage
    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 1;
    rpi.pAttachments = &ad;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    rpi.dependencyCount = 1;
    rpi.pDependencies = &dep;
    if (!Ok(vkCreateRenderPass(g.device, &rpi, nullptr, &g.op_pass), "vkCreateRenderPass(output pass)")) return fail();
    g.op_pass_fmt = g.sc_format;

    VkSamplerCreateInfo smi{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    smi.magFilter = smi.minFilter = VK_FILTER_LINEAR;
    smi.addressModeU = smi.addressModeV = smi.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (!Ok(vkCreateSampler(g.device, &smi, nullptr, &g.op_sampler), "vkCreateSampler(output pass)")) return fail();
    VkDescriptorSetLayoutBinding lb{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dli.bindingCount = 1;
    dli.pBindings = &lb;
    if (!Ok(vkCreateDescriptorSetLayout(g.device, &dli, nullptr, &g.op_dsl), "vkCreateDescriptorSetLayout(output pass)")) return fail();
    const VkPushConstantRange pcr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &g.op_dsl;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    if (!Ok(vkCreatePipelineLayout(g.device, &pli, nullptr, &g.op_layout), "vkCreatePipelineLayout(output pass)")) return fail();
    const VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 1;
    dpi.poolSizeCount = 1;
    dpi.pPoolSizes = &ps;
    if (!Ok(vkCreateDescriptorPool(g.device, &dpi, nullptr, &g.op_pool), "vkCreateDescriptorPool(output pass)")) return fail();
    VkDescriptorSetAllocateInfo dsa{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsa.descriptorPool = g.op_pool;
    dsa.descriptorSetCount = 1;
    dsa.pSetLayouts = &g.op_dsl;
    if (!Ok(vkAllocateDescriptorSets(g.device, &dsa, &g.op_set), "vkAllocateDescriptorSets(output pass)")) return fail();

    VkShaderModule vs = MakeShader(kPresentVertSpv, sizeof kPresentVertSpv);
    VkShaderModule fs = MakeShader(kPresentFragSpv, sizeof kPresentFragSpv);
    bool ok = vs && fs;
    if (ok) {
        VkPipelineShaderStageCreateInfo st[2]{};
        st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        st[0].module = vs;
        st[0].pName = "main";
        st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        st[1].module = fs;
        st[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rs.lineWidth = 1.f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState ba{};
        ba.colorWriteMask = 0xF;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1;
        cb.pAttachments = &ba;
        const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        ds.dynamicStateCount = 2;
        ds.pDynamicStates = dyn;
        VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.stageCount = 2;
        gi.pStages = st;
        gi.pVertexInputState = &vin;
        gi.pInputAssemblyState = &ia;
        gi.pViewportState = &vp;
        gi.pRasterizationState = &rs;
        gi.pMultisampleState = &ms;
        gi.pColorBlendState = &cb;
        gi.pDynamicState = &ds;
        gi.layout = g.op_layout;
        gi.renderPass = g.op_pass;
        ok = Ok(vkCreateGraphicsPipelines(g.device, VK_NULL_HANDLE, 1, &gi, nullptr, &g.op_pipe), "vkCreateGraphicsPipelines(output pass)");
    }
    if (vs) vkDestroyShaderModule(g.device, vs, nullptr);
    if (fs) vkDestroyShaderModule(g.device, fs, nullptr);
    if (!ok) return fail();
    if (g.frame_view != VK_NULL_HANDLE) {
        VkDescriptorImageInfo di{g.op_sampler, g.frame_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        wr.dstSet = g.op_set;
        wr.descriptorCount = 1;
        wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wr.pImageInfo = &di;
        vkUpdateDescriptorSets(g.device, 1, &wr, 0, nullptr);
    }
    return true;
}

// The framebuffer of swapchain image i (made on first use).
VkFramebuffer FramebufferOf(uint32_t i) {
    if (g.sc_views.size() != g.sc_images.size()) {
        g.sc_views.assign(g.sc_images.size(), VK_NULL_HANDLE);
        g.sc_fbs.assign(g.sc_images.size(), VK_NULL_HANDLE);
    }
    if (g.sc_fbs[i] != VK_NULL_HANDLE) return g.sc_fbs[i];
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = g.sc_images[i];
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = g.sc_format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (!Ok(vkCreateImageView(g.device, &vi, nullptr, &g.sc_views[i]), "vkCreateImageView(swapchain)")) return VK_NULL_HANDLE;
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = g.op_pass;
    fi.attachmentCount = 1;
    fi.pAttachments = &g.sc_views[i];
    fi.width = g.sc_extent.width;
    fi.height = g.sc_extent.height;
    fi.layers = 1;
    if (!Ok(vkCreateFramebuffer(g.device, &fi, nullptr, &g.sc_fbs[i]), "vkCreateFramebuffer(swapchain)")) return VK_NULL_HANDLE;
    return g.sc_fbs[i];
}

void FrameBarrier(VkCommandBuffer cmd, VkImageLayout to, VkAccessFlags dst_access, VkPipelineStageFlags dst_stage) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = g.frame_image_ready ? (VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT) : 0;
    b.dstAccessMask = dst_access;
    b.oldLayout = g.frame_image_ready ? g.frame_layout : VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = g.frame_image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, g.frame_image_ready ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, dst_stage, 0, 0,
                         nullptr, 0, nullptr, 1, &b);
    g.frame_layout = to;
}

// Presents a renderer image whose bytes are the display's: copies it (raw, an sRGB format is copied as its UNORM twin) into
// the frame image and shows that, with the gamma curve in the output pass when expo != 1, else with a blit.
bool PresentCopiedLocked(VkImage src, uint32_t w, uint32_t h, VkFormat unorm_fmt, float expo) {
    if (!EnsureTarget()) return false;
    const bool use_pass = fabsf(expo - 1.0f) >= 1e-4f;
    WaitFence(); // the frame image and its descriptor are not in use any more
    if (!EnsureFrameResources(w, h, unorm_fmt)) return false;
    if (use_pass && !EnsureOutputPass()) return false;

    uint32_t index = 0;
    VkResult r = vkAcquireNextImageKHR(g.device, g.swapchain, kFenceTimeoutNs, g.acquire_sem, VK_NULL_HANDLE, &index);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        DestroySwapchain();
        return false;
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        Ok(r, "vkAcquireNextImageKHR");
        return false;
    }
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (use_pass) {
        fb = FramebufferOf(index);
        if (fb == VK_NULL_HANDLE) return false;
    }
    VkCommandBuffer cmd = g.cmd;
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);

    FrameBarrier(cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageCopy cp{};
    cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.extent = {w, h, 1};
    vkCmdCopyImage(cmd, src, VK_IMAGE_LAYOUT_GENERAL, g.frame_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    g.frame_image_ready = true;
    const VkRect2D fit = FitRect(w, h, g.sc_extent);
    VkImage target = g.sc_images[index];
    VkPipelineStageFlags wait_stage;
    if (use_pass) {
        FrameBarrier(cmd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        VkClearValue clear{};
        VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rb.renderPass = g.op_pass;
        rb.framebuffer = fb;
        rb.renderArea = {{0, 0}, g.sc_extent};
        rb.clearValueCount = 1;
        rb.pClearValues = &clear;
        vkCmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g.op_pipe);
        const VkViewport vp{(float)fit.offset.x, (float)fit.offset.y, (float)fit.extent.width, (float)fit.extent.height, 0.f, 1.f};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &fit);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g.op_layout, 0, 1, &g.op_set, 0, nullptr);
        vkCmdPushConstants(cmd, g.op_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &expo);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRenderPass(cmd);
        wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    } else {
        FrameBarrier(cmd, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        Barrier(cmd, target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        const VkClearColorValue black{};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {(int32_t)w, (int32_t)h, 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[0] = {fit.offset.x, fit.offset.y, 0};
        blit.dstOffsets[1] = {fit.offset.x + (int32_t)fit.extent.width, fit.offset.y + (int32_t)fit.extent.height, 1};
        vkCmdBlitImage(cmd, g.frame_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                       VK_FILTER_LINEAR);
        Barrier(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    }
    vkEndCommandBuffer(cmd);

    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &g.acquire_sem;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &g.sc_render_sems[index];
    {
        std::lock_guard<std::mutex> ql(g.vk->queue_mu);
        if (!Ok(vkQueueSubmit(g.queue, 1, &si, g.fence), "vkQueueSubmit")) return false;
    }
    g.fence_pending = true;
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &g.sc_render_sems[index];
    pi.swapchainCount = 1;
    pi.pSwapchains = &g.swapchain;
    pi.pImageIndices = &index;
    {
        std::lock_guard<std::mutex> ql(g.vk->queue_mu);
        r = vkQueuePresentKHR(g.queue, &pi);
    }
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        WaitIdle();
        g.fence_pending = false;
        vkResetFences(g.device, 1, &g.fence);
        DestroySwapchain();
        return false;
    }
    return r == VK_SUBOPTIMAL_KHR || Ok(r, "vkQueuePresentKHR");
}

} // namespace

extern "C" {

int ps4_metal_screen_init(int width, int height, const char* title) {
    (void)width;
    (void)height;
    (void)title;
    std::lock_guard<std::mutex> lock(g.mutex);
    return EnsureDevice() ? 0 : -1;
}

int ps4_metal_screen_present_frame(const void* pixels, size_t pitch, int width, int height) {
    if (!pixels || width <= 0 || height <= 0 || pitch < (size_t)width * 4) return -1;
    std::lock_guard<std::mutex> lock(g.mutex);
    if (!EnsureDevice()) return -1;
    PaceFlip();
    if (PresentLocked(pixels, pitch, (uint32_t)width, (uint32_t)height)) return 0;
    // No window, or a swapchain that could not be built: the frame is dropped. Sleep a refresh so a
    // guest that flips in a loop does not spin while the app is in the background.
    struct timespec ts = {0, (long)kRefreshNs};
    nanosleep(&ts, nullptr);
    return -1;
}

int ps4_metal_screen_present_vk_image(uint64_t vk_image, int width, int height, int vk_format) {
    if (!vk_image || width <= 0 || height <= 0) return -2;
    float gamma;
    const uint32_t bits = g_gamma_bits.load();
    memcpy(&gamma, &bits, 4);
    const float expo = gamma > 0.0f ? ps4_output_gamma_param(gamma) : 1.0f;
    const bool curve = fabsf(expo - 1.0f) >= 1e-4f;
    // The UNORM format with the bytes of the image: an sRGB image's bytes are already the encoded values, which the
    // display wants as they are, so it is copied as its UNORM twin (the red/blue order is kept).
    VkFormat unorm = VK_FORMAT_UNDEFINED;
    bool plain = false;
    switch (vk_format) {
    case VK_FORMAT_B8G8R8A8_UNORM: unorm = VK_FORMAT_B8G8R8A8_UNORM; plain = true; break;
    case VK_FORMAT_R8G8B8A8_UNORM: unorm = VK_FORMAT_R8G8B8A8_UNORM; plain = true; break;
    case VK_FORMAT_B8G8R8A8_SRGB: unorm = VK_FORMAT_B8G8R8A8_UNORM; break;
    case VK_FORMAT_R8G8B8A8_SRGB: unorm = VK_FORMAT_R8G8B8A8_UNORM; break;
    default: return -2;
    }
    std::lock_guard<std::mutex> lock(g.mutex);
    if (!EnsureDevice()) return -2;
    // The curve needs the output pass: when the device cannot build it, the caller presents through the CPU.
    if (curve && EnsureTarget() && !EnsureOutputPass()) return -2;
    PaceFlip();
    const bool shown = plain && !curve ? PresentImageLocked((VkImage)vk_image, (uint32_t)width, (uint32_t)height)
                                       : PresentCopiedLocked((VkImage)vk_image, (uint32_t)width, (uint32_t)height, unorm, expo);
    if (shown) return 0;
    struct timespec ts = {0, (long)kRefreshNs};
    nanosleep(&ts, nullptr);
    return -1;
}

// The renderer asks for the title's step count of a flip (PS4_PRESENT_PACE=ticks:...). This
// presenter paces every frame on the guest's vblank timeline (PaceFlip) and has no step pacing, so
// it reads no word: with a pace other than the default it says so once.
uint64_t ps4_metal_screen_pace_word(const uint8_t* guest_mem, uint64_t guest_size) {
    (void)guest_mem;
    (void)guest_size;
    static std::atomic<bool> warned{false};
    const char* e = getenv("PS4_PRESENT_PACE");
    if (e && *e && strcmp(e, "vblank") != 0 && !warned.exchange(true))
        LOG("PS4_PRESENT_PACE=%s is not supported here: frames are paced on the guest's vblank\n", e);
    return PS4_PACE_NO_WORD;
}

void ps4_metal_screen_set_guest_flip_rate(int flip_rate) { g_flip_rate.store(std::clamp(flip_rate, 0, 2)); }

void ps4_metal_screen_set_guest_flip_mode(int flip_mode) { g_flip_mode.store(flip_mode); }

// Frames the guest may run ahead of the display: the swapchain gets that many images plus the one
// on screen (2 or 3), from the next swapchain on.
void ps4_metal_screen_set_hold_depth(int display_buffers) { g_hold_depth.store(std::clamp(display_buffers - 1, 1, 2)); }

void ps4_metal_screen_set_gamma(float gamma) {
    uint32_t bits;
    memcpy(&bits, &gamma, 4);
    g_gamma_bits.store(bits);
}

void ps4_metal_screen_destroy(void) {
    std::lock_guard<std::mutex> lock(g.mutex);
    if (g.device != VK_NULL_HANDLE) {
        WaitIdle();
        DestroyFrameResources();
        DestroySurface();
        DestroyOutputPass();
        vkDestroySemaphore(g.device, g.acquire_sem, nullptr);
        vkDestroyFence(g.device, g.fence, nullptr);
        vkDestroyCommandPool(g.device, g.pool, nullptr);
    }
    // The instance and device are the process's (ps4_vk_context.h): they stay.
    g.device = VK_NULL_HANDLE;
    g.instance = VK_NULL_HANDLE;
    g.acquire_sem = VK_NULL_HANDLE;
    g.fence = VK_NULL_HANDLE;
    g.pool = VK_NULL_HANDLE;
    g.window_generation = ~0u;
}

} // extern "C"

#endif // __ANDROID__
