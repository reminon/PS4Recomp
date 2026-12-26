// SPDX-License-Identifier: GPL-2.0-or-later
// Internal interface of the Vulkan Gnm renderer between its parts: ps4_gnm_vk.cpp (the core: the open
// command buffer, submission, completion actions) and ps4_gnm_vk_draw.cpp (draws, resources,
// presentation).
#pragma once

#if defined(__ANDROID__) || defined(PS4_GNM_VK_TEST)

#include "ps4_gnm_draw.h"
#include "ps4_vk_context.h"

namespace ps4draw {
namespace vkr {

// The open command buffer, recording; begun on first use. Null without a renderer. Everything
// recorded into it belongs to the next timeline value: Flush(false) submits it, and AfterGpu
// actions issued while it is open wait for that value. Call with the GNM processing lock held (the
// CP thread), as every ps4draw entry point.
VkCommandBuffer Cmd();

// The timeline value the open command buffer completes (valid after Cmd()).
uint64_t OpenValue();
ps4vk::Context* Vk();
GuestContext* Gctx();
// The extents the CP last hinted (SetExtentHints).
void GetExtents(uint32_t cb[8], uint32_t* db);
void CountSkippedDraw();
// Called with the lock held just before the open command buffer is ended: closes the render pass.
void OnBeforeSubmit(VkCommandBuffer cmd);

// ps4_gnm_vk_draw.cpp
bool DrawImpl(GuestContext* ctx, const uint32_t* regs, const DrawArgs& args);
uint32_t DmaDecodedTargets(uint64_t src, uint64_t dst, uint64_t n);
void ZpassDoneImpl(GuestContext* ctx, uint64_t addr, uint32_t backends);
void DescribeDispatch(GuestContext* ctx, const uint32_t* regs);
void NoteGuestFill(uint64_t addr, uint64_t size, uint32_t word0 = 0, uint32_t word1 = 0);
bool DispatchImpl(GuestContext* ctx, const uint32_t* regs, uint32_t x, uint32_t y, uint32_t z);
bool PresentImpl(GuestContext* ctx, uint64_t addr, uint32_t width, uint32_t height, uint32_t pitch,
                 uint32_t tiling_mode, uint32_t pixel_format, std::function<void()> on_done);
void ShutdownDraw();
// Occlusion samples counted by the draws since the last call (always 0 until draws are counted).
// The notes of the draw path for the periodic perf line.
void PrintDrawStats();

} // namespace vkr
} // namespace ps4draw

#endif
