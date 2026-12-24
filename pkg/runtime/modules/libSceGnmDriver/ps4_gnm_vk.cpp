// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PS4Recomp - Vulkan rendering backend for the GNM command processor (Android).
 *
 * The same ps4draw:: interface as the Metal renderer (ps4_gnm_draw.h); ps4_gnm_cp.cpp walks the
 * PM4 streams and calls into it. This file holds the core every part of the renderer shares:
 *
 *   - the command buffer the GPU work is recorded into (vkr::Cmd) and its submission (Flush);
 *   - one timeline semaphore that counts submissions: submission N is complete when the semaphore
 *     reaches N. Actions that wait for the GPU (AfterGpu: fences, labels, interrupts, flip
 *     completion) are tagged with the value of the work encoded before them and run, in order,
 *     when the semaphore reaches it: on the calling thread when nothing is in flight, otherwise on
 *     the completion thread;
 *   - occlusion query events, the flip-wait counters, the GDS and the register defaults' users.
 *
 * Draws, dispatches, GPU copies and GPU presentation are not here yet: until they are, Draw and
 * Dispatch count the work as skipped (and log it once), GpuDma returns false (its documented "the
 * caller drains and copies on the CPU") and Present returns false (the caller presents the
 * display buffer on the CPU through ps4_android_screen.cpp).
 *
 * Environment: PS4_GNM_VK=0 disables the renderer (Init returns false).
 */
#if defined(__ANDROID__) || defined(PS4_GNM_VK_TEST)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "ps4_gnm_completion_fence.h"
#include "ps4_gnm_draw.h"
#include "ps4_gnm_vk.h"

#define VKLOG(...) fprintf(stderr, "[gnm-vk] " __VA_ARGS__)

namespace ps4draw {
// How often unimplemented work (compute dispatches and the like) was skipped; shown with the draw stats.
std::atomic<uint64_t> g_vk_skipped_work{0};

namespace {

constexpr uint64_t kWaitSliceNs = 50'000'000ull;       // one vkWaitSemaphores call of the completion thread
constexpr uint64_t kHangNs = 30'000'000'000ull;        // a synchronous wait that gives up (GPU hang)

struct Action {
    uint64_t need; // the timeline value that completes the work this action follows
    std::function<void()> fn;
};

struct Renderer {
    // ---- written by Init (CP thread, before the completion thread starts), read after
    std::atomic<bool> enabled{false};
    bool init_tried = false;
    GuestContext* gctx = nullptr;
    ps4vk::Context* vk = nullptr;
    VkSemaphore timeline = VK_NULL_HANDLE; // the value of the last completed submission
    VkSemaphore gate = VK_NULL_HANDLE;     // DebugStallGpu: the submission waits for value 1
    VkCommandPool pool = VK_NULL_HANDLE;

    // ---- under mu
    std::mutex mu;
    std::condition_variable cv;
    uint64_t submitted = 0;
    VkCommandBuffer open_cmd = VK_NULL_HANDLE;
    std::vector<VkCommandBuffer> in_flight_cmds; // submitted, freed when their value completes
    std::vector<std::pair<uint64_t, VkCommandBuffer>> cmd_values;
    std::vector<VkCommandBuffer> reapable; // completed command buffers, freed by the recording thread (see FreeReapable)
    std::deque<Action> actions;
    bool runner_active = false; // an action is running (one at a time, in order)
    bool stalled = false;       // the next submission waits for `gate`
    bool stop = false;
    bool hung = false;
    std::thread completion;

    // ---- CP thread only
    int cp_ring = -1;
    uint32_t cb_extent[8] = {};
    uint32_t db_extent = 0;
    uint64_t submit_idx = 0;
    std::atomic<uint64_t> n_skipped_draws{0}, n_skipped_dispatches{0};

    FlipWaitCounters flip_waits;
    ps4gnm::CompletionFenceState fence_state;
};

Renderer R;
thread_local bool t_in_action = false;

alignas(64) uint8_t g_gds[64 * 1024];

uint64_t Completed() {
    uint64_t v = 0;
    vkGetSemaphoreCounterValue(R.vk->device, R.timeline, &v);
    return v;
}

// Runs the actions whose work has completed, in order, one at a time. Another thread that is
// running an action picks up the rest.
void RunDue() {
    std::unique_lock<std::mutex> lk(R.mu);
    if (R.runner_active) return;
    for (;;) {
        if (R.actions.empty() || R.actions.front().need > Completed()) break;
        Action a = std::move(R.actions.front());
        R.actions.pop_front();
        R.runner_active = true;
        lk.unlock();
        t_in_action = true;
        a.fn();
        t_in_action = false;
        lk.lock();
        R.runner_active = false;
    }
    R.cv.notify_all();
}

// Moves the command buffers of completed submissions to the list that FreeReapable frees (under mu). The completion thread
// must not free them itself: the command pool is externally synchronized with every vkCmd* recorded into a buffer of that pool,
// and the recording thread records without holding mu, so a free from this thread raced with the recording (a crash inside
// the driver's vkFreeCommandBuffers on Adreno after a long run).
void ReapCmds(uint64_t done) {
    size_t kept = 0;
    for (auto& cv : R.cmd_values) {
        if (cv.first <= done)
            R.reapable.push_back(cv.second);
        else
            R.cmd_values[kept++] = cv;
    }
    R.cmd_values.resize(kept);
}

// Frees the completed command buffers (under mu). Called by the thread that records, between two command buffers, and at
// shutdown once no thread records.
void FreeReapable() {
    for (VkCommandBuffer c : R.reapable) vkFreeCommandBuffers(R.vk->device, R.pool, 1, &c);
    R.reapable.clear();
}

void CompletionLoop() {
    std::unique_lock<std::mutex> lk(R.mu);
    while (!R.stop) {
        const uint64_t done = Completed();
        ReapCmds(done);
        if (!R.actions.empty() && R.actions.front().need <= done && !R.runner_active) {
            lk.unlock();
            RunDue();
            lk.lock();
            continue;
        }
        if (R.submitted > done) {
            const uint64_t target = R.submitted;
            lk.unlock();
            VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
            wi.semaphoreCount = 1;
            wi.pSemaphores = &R.timeline;
            wi.pValues = &target;
            vkWaitSemaphores(R.vk->device, &wi, kWaitSliceNs);
            lk.lock();
        } else {
            R.cv.wait(lk);
        }
    }
}

// Ends and submits the open command buffer (under mu). Returns the value it completes, or the
// last submitted value when there was nothing open.
uint64_t SubmitOpenLocked() {
    if (R.open_cmd == VK_NULL_HANDLE && !R.stalled) return R.submitted;
    VkCommandBuffer cmd = R.open_cmd;
    R.open_cmd = VK_NULL_HANDLE;
    if (cmd != VK_NULL_HANDLE) vkr::OnBeforeSubmit(cmd); // closes the open render pass
    if (cmd != VK_NULL_HANDLE && vkEndCommandBuffer(cmd) != VK_SUCCESS) {
        VKLOG("vkEndCommandBuffer failed\n");
        vkFreeCommandBuffers(R.vk->device, R.pool, 1, &cmd);
        cmd = VK_NULL_HANDLE;
    }
    const uint64_t value = ++R.submitted;
    uint64_t wait_value = 1;
    VkTimelineSemaphoreSubmitInfo ts{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    ts.signalSemaphoreValueCount = 1;
    ts.pSignalSemaphoreValues = &value;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.pNext = &ts;
    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    if (R.stalled) {
        ts.waitSemaphoreValueCount = 1;
        ts.pWaitSemaphoreValues = &wait_value;
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &R.gate;
        si.pWaitDstStageMask = &wait_stage;
        R.stalled = false;
    }
    si.commandBufferCount = cmd != VK_NULL_HANDLE ? 1 : 0;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &R.timeline;
    VkResult r;
    {
        std::lock_guard<std::mutex> ql(R.vk->queue_mu);
        r = vkQueueSubmit(R.vk->queue, 1, &si, VK_NULL_HANDLE);
    }
    if (r != VK_SUCCESS) {
        // The work did not run: its value is signalled from the host so the actions behind it
        // still run (the guest must not hang on a fence the GPU will never write).
        VKLOG("vkQueueSubmit failed: VkResult %d (device lost = %d)\n", (int)r, (int)(r == VK_ERROR_DEVICE_LOST));
        VkSemaphoreSignalInfo sg{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
        sg.semaphore = R.timeline;
        sg.value = value;
        vkSignalSemaphore(R.vk->device, &sg);
        R.hung = r == VK_ERROR_DEVICE_LOST;
    }
    if (cmd != VK_NULL_HANDLE) R.cmd_values.emplace_back(value, cmd);
    R.cv.notify_all();
    return value;
}

// Opens the gate of a stalled submission (value 1, once).
void ReleaseGate() {
    uint64_t v = 0;
    vkGetSemaphoreCounterValue(R.vk->device, R.gate, &v);
    if (v >= 1) return;
    VkSemaphoreSignalInfo sg{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
    sg.semaphore = R.gate;
    sg.value = 1;
    vkSignalSemaphore(R.vk->device, &sg);
}

void NoteSkipOnce(std::atomic<bool>& logged, const char* what) {
    ++g_vk_skipped_work;
    if (!logged.exchange(true))
        VKLOG("%s is not implemented in the Vulkan renderer yet: the work is skipped (logged once)\n", what);
}

} // namespace

namespace vkr {

VkCommandBuffer Cmd() {
    if (!R.enabled.load(std::memory_order_acquire)) return VK_NULL_HANDLE;
    std::lock_guard<std::mutex> lk(R.mu);
    if (R.open_cmd != VK_NULL_HANDLE) return R.open_cmd;
    FreeReapable();
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = R.pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(R.vk->device, &ai, &cmd) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) {
        vkFreeCommandBuffers(R.vk->device, R.pool, 1, &cmd);
        return VK_NULL_HANDLE;
    }
    R.open_cmd = cmd;
    return cmd;
}

uint64_t OpenValue() {
    std::lock_guard<std::mutex> lk(R.mu);
    return R.submitted + 1;
}
ps4vk::Context* Vk() { return R.enabled.load(std::memory_order_acquire) ? R.vk : nullptr; }
GuestContext* Gctx() { return R.gctx; }
void GetExtents(uint32_t cb[8], uint32_t* db) {
    memcpy(cb, R.cb_extent, sizeof(R.cb_extent));
    *db = R.db_extent;
}
void CountSkippedDraw() { R.n_skipped_draws.fetch_add(1, std::memory_order_relaxed); }

} // namespace vkr

// ---- Lifetime ---------------------------------------------------------------------------------

bool Init(GuestContext* ctx) {
    if (R.init_tried) return R.enabled.load();
    R.init_tried = true;
    const char* off = getenv("PS4_GNM_VK");
    if (off && off[0] == '0') {
        VKLOG("disabled by PS4_GNM_VK=0\n");
        return false;
    }
    R.vk = ps4vk::Get();
    if (!R.vk) return false;
    R.gctx = ctx;
    VkSemaphoreTypeCreateInfo tci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    tci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    tci.initialValue = 0;
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    sci.pNext = &tci;
    VkDevice dev = R.vk->device;
    if (vkCreateSemaphore(dev, &sci, nullptr, &R.timeline) != VK_SUCCESS ||
        vkCreateSemaphore(dev, &sci, nullptr, &R.gate) != VK_SUCCESS) {
        VKLOG("timeline semaphore creation failed\n");
        return false;
    }
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = R.vk->queue_family;
    if (vkCreateCommandPool(dev, &pci, nullptr, &R.pool) != VK_SUCCESS) {
        VKLOG("command pool creation failed\n");
        return false;
    }
    R.stop = false;
    R.completion = std::thread(CompletionLoop);
    R.enabled.store(true, std::memory_order_release);
    return true;
}

bool Enabled() { return R.enabled.load(std::memory_order_acquire); }

void Shutdown() {
    if (R.enabled.load()) vkr::PrintDrawStats();
    if (!R.enabled.exchange(false)) return;
    {
        std::lock_guard<std::mutex> lk(R.mu);
        SubmitOpenLocked();
    }
    ReleaseGate(); // a stalled GPU must not end the wait below by timing out
    uint64_t target;
    {
        std::lock_guard<std::mutex> lk(R.mu);
        target = R.submitted;
    }
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &R.timeline;
    wi.pValues = &target;
    vkWaitSemaphores(R.vk->device, &wi, kHangNs);
    RunDue();
    {
        std::lock_guard<std::mutex> lk(R.mu);
        R.stop = true;
        R.cv.notify_all();
    }
    R.completion.join();
    {
        std::lock_guard<std::mutex> lk(R.mu);
        ReapCmds(~0ull);
        FreeReapable();
        // Whatever is left waits for work that never completed: it runs now rather than never.
        std::deque<Action> rest;
        rest.swap(R.actions);
        for (Action& a : rest) a.fn();
    }
    vkDestroyCommandPool(R.vk->device, R.pool, nullptr);
    vkDestroySemaphore(R.vk->device, R.gate, nullptr);
    vkDestroySemaphore(R.vk->device, R.timeline, nullptr);
    R.pool = VK_NULL_HANDLE;
    R.gate = R.timeline = VK_NULL_HANDLE;
    R.init_tried = false;
}

// ---- Fences, labels and flushes -----------------------------------------------------------------

void AfterGpu(std::function<void()> fn, int queue) {
    (void)queue; // one hardware queue: every GNM queue's work is ordered by submission
    if (!R.enabled.load(std::memory_order_acquire)) {
        fn();
        return;
    }
    bool inline_run = false;
    {
        std::lock_guard<std::mutex> lk(R.mu);
        const uint64_t need = R.submitted + (R.open_cmd != VK_NULL_HANDLE || R.stalled ? 1 : 0);
        if (R.hung) {
            inline_run = true;
        } else if (R.actions.empty() && !R.runner_active && need <= Completed()) {
            inline_run = true;
            R.runner_active = true;
        } else {
            R.actions.push_back({need, std::move(fn)});
            R.cv.notify_all();
            return;
        }
    }
    fn();
    std::lock_guard<std::mutex> lk(R.mu);
    if (!R.hung) R.runner_active = false;
    R.cv.notify_all();
    (void)inline_run;
}

void AfterGpu(std::function<void()> fn) { AfterGpu(std::move(fn), kQueueGfx); }

void AfterGpuLabel(uint64_t addr, uint64_t value, const char* packet, int queue, std::function<void()> fn) {
    (void)addr;
    (void)value;
    (void)packet;
    AfterGpu(std::move(fn), queue);
}

void Flush(bool wait) {
    uint64_t target;
    {
        std::lock_guard<std::mutex> lk(R.mu);
        if (!R.enabled.load()) return;
        target = SubmitOpenLocked();
    }
    if (!wait) return;
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &R.timeline;
    wi.pValues = &target;
    const VkResult r = vkWaitSemaphores(R.vk->device, &wi, kHangNs);
    if (r != VK_SUCCESS) {
        VKLOG("the GPU did not finish submission %llu in %llu s: giving up on it (VkResult %d)\n",
              (unsigned long long)target, (unsigned long long)(kHangNs / 1'000'000'000ull), (int)r);
        std::lock_guard<std::mutex> lk(R.mu);
        R.hung = true;
        // Release everything waiting so the guest does not hang behind the GPU.
        VkSemaphoreSignalInfo sg{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
        sg.semaphore = R.timeline;
        sg.value = R.submitted;
        vkSignalSemaphore(R.vk->device, &sg);
    }
    // Actions of the work waited for run now, on this thread. One that another thread is running
    // is not waited for: it may need locks this caller holds.
    RunDue();
}

void FlushCompute() { Flush(false); }

bool HasPendingWork() {
    std::lock_guard<std::mutex> lk(R.mu);
    return R.open_cmd != VK_NULL_HANDLE;
}

bool AsyncComputeOn() { return false; }
void JoinQueues(int, bool, int) {} // one queue: nothing to join
void SetCpComputeRing(int ring) { R.cp_ring = ring; }
void ComputeBarrier(int) {}
void GmCpSync(int) {}
void WaitKernelCompiles() {}
void CaptureAtQuit() {}

void NoteGpuFence() { R.fence_state.NoteSubmitFence(); }
void NoteGpuCompletionLabel() { R.fence_state.NoteCompletionLabel(); }

void OnSubmit() { R.submit_idx++; }

void SetExtentHints(const uint32_t cb[8], uint32_t db) {
    memcpy(R.cb_extent, cb, sizeof(R.cb_extent));
    R.db_extent = db;
}

FlipWaitCounters& FlipWaits() { return R.flip_waits; }

// ---- Debug hooks ----------------------------------------------------------------------------------

void DebugStallGpu() {
    if (!R.enabled.load()) return;
    std::lock_guard<std::mutex> lk(R.mu);
    R.stalled = true; // an empty submission that waits for the gate follows at the next Flush
}

void DebugReleaseGpu() {
    if (!R.enabled.load()) return;
    {
        std::lock_guard<std::mutex> lk(R.mu);
        R.stalled = false;
    }
    ReleaseGate();
}

// ---- Guest memory --------------------------------------------------------------------------------

void NotifyGuestWrite(uint64_t addr, uint64_t size, bool is_fill, uint32_t fill_value, bool) {
    // The renderer keeps no copy of guest memory, so only a fill matters: it may be a CMASK clear (a fast clear).
    if (is_fill) vkr::NoteGuestFill(addr, size, fill_value, fill_value);
}

uint8_t* Gds() { return g_gds; }

// A CP DMA_DATA copy (or a 32-bit fill) between guest memory and GDS, done at once on the CPU in packet order. Nothing makes it
// wait for the GPU: the draws and dispatches recorded before it have already taken their guest bytes, compute results reach
// guest memory before the dispatch returns, and nothing else the GPU does writes guest memory behind the CP's back. (Draining
// the GPU for each of the tens of thousands of these a second left the CPU idle most of every frame.)
bool GpuDma(bool src_gds, bool src_fill, uint64_t src, uint32_t fill_value, bool dst_gds, uint64_t dst, uint32_t n, int) {
    GuestContext* ctx = R.gctx;
    if (!ctx || !ctx->mem_base || n == 0) return false;
    uint8_t* d;
    if (dst_gds) {
        if (dst + n > 0x10000) return false;
        d = g_gds + dst;
    } else {
        if (dst == 0 || dst >= ctx->mem_size || n > ctx->mem_size - dst) return false;
        d = ctx->mem_base + dst;
    }
    if (src_fill) {
        if (!dst_gds && n == 8 && ((uintptr_t)d & 7u) == 0) {
            __atomic_store_n((uint64_t*)d, (uint64_t)fill_value | ((uint64_t)fill_value << 32), __ATOMIC_RELEASE);
        } else if (!dst_gds && n == 4 && ((uintptr_t)d & 3u) == 0) {
            __atomic_store_n((uint32_t*)d, fill_value, __ATOMIC_RELEASE);
        } else {
            for (uint32_t i = 0; i + 4 <= n; i += 4) memcpy(d + i, &fill_value, 4);
        }
        if (!dst_gds) NotifyGuestWrite(dst, n, true, fill_value, true);
        return true;
    }
    const uint8_t* sp;
    if (src_gds) {
        if (src + n > 0x10000) return false;
        sp = g_gds + src;
    } else {
        if (src == 0 || src + n > ctx->mem_size) return false;
        sp = ctx->mem_base + src;
    }
    if (!dst_gds && n == 8 && ((uintptr_t)d & 7u) == 0) {
        uint64_t v = 0;
        memcpy(&v, sp, 8);
        __atomic_store_n((uint64_t*)d, v, __ATOMIC_RELEASE);
    } else if (!dst_gds && n == 4 && ((uintptr_t)d & 3u) == 0) {
        uint32_t v = 0;
        memcpy(&v, sp, 4);
        __atomic_store_n((uint32_t*)d, v, __ATOMIC_RELEASE);
    } else {
        memmove(d, sp, n);
    }
    if (!dst_gds) NotifyGuestWrite(dst, n, false, 0, true);
    return true;
}

// ---- Presentation ---------------------------------------------------------------------------------

bool Present(GuestContext* ctx, uint64_t addr, uint32_t w, uint32_t h, uint32_t pitch, uint32_t tiling,
             uint32_t pixfmt, std::function<void()> on_done, uint64_t) {
    // false: no render target of this renderer is that display buffer; the caller presents on the CPU
    return R.enabled.load(std::memory_order_acquire) &&
           vkr::PresentImpl(ctx, addr, w, h, pitch, tiling, pixfmt, std::move(on_done));
}

// ---- Work -----------------------------------------------------------------------------------------

bool Draw(GuestContext* ctx, const uint32_t* regs, const DrawArgs& args) {
    if (!R.enabled.load(std::memory_order_acquire)) return args.indirect_addr == 0;
    // An indirect draw is refused: the CP reads its arguments on the CPU and draws directly.
    return vkr::DrawImpl(ctx, regs, args);
}

void Dispatch(GuestContext* ctx, const uint32_t* regs, uint32_t x, uint32_t y, uint32_t z, uint64_t indirect, const char* name, int queue) {
    // The dispatches that the draw path can run are run, from the graphics ring and from the asynchronous compute
    // rings alike: the CP executes every ring in submission order on one thread and suspends a ring at a wait on
    // another queue's label, so a ring's dispatch is recorded after the work it waited for, like a draw. The rest
    // (indirect dispatches, programs the translator cannot handle) is skipped and said so.
    static const bool graphics_only = getenv("PS4_VK_NO_ASYNC_COMPUTE") != nullptr;
    if (R.enabled.load(std::memory_order_acquire) && indirect == 0 && (queue == 0 || !graphics_only) && regs && vkr::DispatchImpl(ctx, regs, x, y, z)) return;
    static std::atomic<bool> logged{false};
    NoteSkipOnce(logged, "Dispatch");
    // Which compute programs the game runs, so that the ones that matter can be implemented: each distinct program
    // address is named once, with its first group counts and its thread group size (COMPUTE_PGM_LO/HI, NUM_THREAD).
    if (regs) {
        const uint64_t pgm = (((uint64_t)regs[0x2e0d] << 32) | regs[0x2e0c]) << 8;
        static uint64_t seen[16];
        static std::atomic<int> nseen{0};
        const int n = std::min(nseen.load(), 16);
        bool known = false;
        for (int i = 0; i < n; ++i)
            if (seen[i] == pgm) known = true;
        if (!known && nseen.load() < 16) {
            seen[nseen.load()] = pgm;
            vkr::DescribeDispatch(ctx, regs);
            nseen.fetch_add(1);
            VKLOG("skipped dispatch: program 0x%llx queue %s%s groups %ux%ux%u (indirect 0x%llx) threads %ux%ux%u\n", (unsigned long long)pgm,
                  name ? name : "?", queue == 1 ? " (compute ring)" : "", x, y, z, (unsigned long long)indirect, regs[0x2e07] & 0xffff,
                  regs[0x2e08] & 0xffff, regs[0x2e09] & 0xffff);
        }
    }
    R.n_skipped_dispatches.fetch_add(1, std::memory_order_relaxed);
}

// EVENT_WRITE ZPASS_DONE: with no draws rendered the samples counted are 0: every backend's slot
// gets a 0 count with the valid bit, after the work before it.
void ZpassDone(uint64_t addr, uint32_t backends) {
    GuestContext* ctx = R.gctx;
    AfterGpu([ctx, addr, backends] {
        if (!ctx || !ctx->mem_base || addr == 0 || addr >= ctx->mem_size ||
            (uint64_t)backends * 16 > ctx->mem_size - addr)
            return;
        uint64_t* r = (uint64_t*)(ctx->mem_base + addr);
        for (uint32_t i = 0; i < backends; ++i) r[i * 2] = 0x8000000000000000ull;
    });
}

} // namespace ps4draw

#endif
