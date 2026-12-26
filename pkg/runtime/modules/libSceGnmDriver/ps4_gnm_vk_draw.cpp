// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PS4Recomp - Vulkan rendering backend: draws, resources and presentation (Android).
 *
 * The draw path follows the contract of the Metal renderer (ps4_gnm_draw.mm): the Liverpool register
 * file is decoded with the shared decoders (ps4_gnm_resources_core.cpp), the VS and PS are recompiled
 * to SPIR-V (gcn_recompiler) and specialized to the sharps the draw binds, and everything a draw reads
 * from guest memory is bound as a copy:
 *
 *   - Guest memory is not shared with the GPU (Adreno has no host-pointer import), so a draw copies the
 *     guest ranges it uses (vertex, index and constant buffers, flattened user data) into an upload
 *     arena that belongs to the open command buffer, and the shader sees the copy at offset 0 = the V#
 *     base, as with Metal's no-copy buffers.
 *   - Textures are detiled on the CPU into a VkImage; an entry is recreated when a strided sample of the
 *     guest bytes changes. A T# that names the address of a render target the renderer owns samples
 *     that target instead.
 *   - Render targets are VkImages in layout GENERAL, kept per guest address; the display buffer that
 *     is flipped is read back and shown through the CPU presenter (PresentImpl).
 *
 * The SPIR-V of the recompiler is patched before it is used (PatchSpirv): the push constant block
 * (288 bytes, more than the 128 bytes Adreno guarantees) becomes a storage buffer at a binding of its
 * own, and the fragment stage moves to descriptor set 1 so the two stages' binding numbers cannot meet.
 *
 * RectList draws get a generated geometry shader (ps4_gnm_vk_rect.h) that adds the 4th vertex of each rectangle.
 *
 * Not done yet (each is counted and logged as a skip reason, see PrintDrawStats): per-vertex pixel shader parameters,
 * tessellation and geometry shaders, shader storage writes (buffers and images), shaders that read
 * guest memory through run-time V#s, indirect draws (the CP converts those to direct ones), compute.
 */
#if defined(__ANDROID__) || defined(PS4_GNM_VK_TEST)

#include <string.h>

#include "ps4_gnm_vk_rect.h"

#include <algorithm>
#include <chrono>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "gcn_recompiler.h"
#include "ps4_gnm_mtl_shim.h"
#include "ps4_gnm_resources.h"
#include "ps4_gnm_surface.h"
#include "ps4_gnm_vk.h"
#include "ps4_gnm_buffer_fill.h"
#include "ps4_gnm_vk_clear.h"
#include "ps4_gnm_vk_formats.h"
#include "ps4_metal_screen.h"

#define DLOG(...) fprintf(stderr, "[gnm-vk] " __VA_ARGS__)

extern "C" void ps4_gnm_print_sync_stats(void);

namespace ps4draw {
extern std::atomic<uint64_t> g_vk_skipped_work; // ps4_gnm_vk.cpp
namespace vkr {
namespace {

using ps4gnm::BufferDesc;
using ps4gnm::ImageDesc;
using ps4gnm::RenderState;
using ps4gnm::SamplerDesc;

constexpr uint32_t kPushBinding = 200;      // default of Shader::push_binding
constexpr VkDeviceSize kAlign = 256;        // arena offsets (storage buffer offset alignment <= 256)
constexpr VkDeviceSize kChunk = 32u << 20;  // arena chunk size
constexpr uint64_t kMaxBufferCopy = 64u << 20;
constexpr uint64_t kMaxTextureBytes = 256u << 20;

// ---- Skip reasons ---------------------------------------------------------------------------------
enum Skip : int {
    kSkipRect, kSkipPrim, kSkipStages, kSkipVs, kSkipPs, kSkipVertexParams, kSkipGuestMem, kSkipStorage, kSkipVertexFmt,
    kSkipDivisor, kSkipPipeline, kSkipBind, kSkipTarget, kSkipDrawCount, kSkipArena, kSkipCount
};
const char* const kSkipName[kSkipCount] = {"rect-list", "primitive", "shader-stages", "vs-unavailable", "ps-unavailable",
                                           "vertex-params", "guest-memory-shader", "storage-write", "vertex-format",
                                           "instance-divisor", "pipeline-failed", "bind-failed", "no-target",
                                           "implausible-count", "arena"};

struct Chunk {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    uint8_t* map = nullptr;
    VkDeviceSize size = 0, used = 0;
};

// What belongs to the command buffer being recorded; released when its submission completes.
struct Frame {
    uint64_t value = 0;
    std::vector<Chunk> chunks;
    std::vector<VkDescriptorPool> pools;
    std::vector<std::function<void()>> dtors;
};

struct Shader {
    gcn_shader* sh = nullptr;
    gcn_shader_info info{};
    uint64_t code_addr = 0;
    uint64_t signature = 0;
    VkShaderModule mod = VK_NULL_HANDLE;
    std::string entry = "main";
    bool has_push = false;
    uint32_t push_binding = kPushBinding; // the push block's binding: just above the shader's other bindings
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    std::vector<gcn_vertex_attrib> attrs;
    std::vector<gcn_buffer_binding> bufs;
    std::vector<gcn_image_binding> imgs;
    std::vector<gcn_sampler_binding> smps;
    bool usable = false;
    const char* why = "";
    // RectList: the geometry shader that makes the 4th vertex of each rectangle (built on first use, see RectGeometry).
    VkShaderModule rect_gs = VK_NULL_HANDLE;
    bool rect_tried = false;
    std::string rect_why;
};

struct Tex {
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    uint32_t levels = 1, layers = 1;
    uint64_t hash = 0;
    uint64_t hash_frame = 0; // the presented-frame count at which the guest bytes were last hashed
    uint64_t quick = 0;      // the cheap sample of the guest bytes at the last check
    uint64_t full_frame = 0; // the presented-frame count of the last full sample hash
    uint64_t last_use = 0;
    uint64_t bytes = 0;
    uint64_t dec_epoch = 0;          // the GPU-written targets under this texture when it was made (see DecodedEpoch)
    uint64_t seen_epoch = ~0ull;     // D.storage_epoch when dec_epoch was last checked
    uint64_t exact = 0;       // debug (PS4_VK_TEX_CHECK): hash of every guest byte of the texture when it was uploaded
    uint64_t exact_frame = 0; // the presented frame of that upload
    uint64_t made_frame = 0;  // the presented frame it was made at
    uint32_t dec_mask = 0;    // levels that were copied from GPU-written storage images when it was made
    std::map<uint64_t, VkImageView> views;
};

struct Target {
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    uint32_t w = 0, h = 0;
    uint32_t samples = 1;
    uint64_t addr = 0;
    bool depth = false;
    bool storage = false; // also a storage image (a compute shader writes it)
    uint32_t layers = 1;  // array layers (6 per cube) of a storage image a compute shader writes, or the depth of a volume
    bool volume = false;  // a 3D image (a compute shader writes a volume texture)
    // The GPU never writes the guest memory behind a target, so a change of that memory since the target was last drawn
    // into means the guest reused it (a texture streamed over a transient target): the image is stale for sampling.
    uint64_t base_hash = 0;    // QuickHash of the guest bytes behind the target when it was last drawn into
    uint64_t base_frame = 0;   // the presented-frame count of that hash
    uint64_t stale_frame = 0;  // the presented-frame count at which `stale` was computed
    bool stale = false;
    // A compute shader wrote this storage image (a game that decodes textures on the GPU writes block-compressed data as
    // uint texels). The guest memory behind it stays unwritten, so a texture of that memory is made from this image.
    bool gpu_wrote = false;
    uint64_t write_epoch = 0;  // D.storage_epoch of the last compute dispatch that bound it as a storage image
    uint64_t last_use = 0;
    std::map<uint64_t, VkImageView> sampled_views;
    // An 8-bit RGBA/BGRA target is created with both its UNORM and its sRGB format as view formats: the guest writes and
    // reads the same bytes through either (the format only says whether the shader sees the sRGB curve), so one image
    // serves both and keeps its contents when the guest switches. att_views holds the attachment views of the other format.
    bool mutable_fmt = false;
    std::map<VkFormat, VkImageView> att_views;
    // A depth target with a stencil plane: where the guest keeps that plane, and an R8 copy of it for the shaders that
    // sample it as a texture (a mask the scene's stencil writes made), refreshed when the target was drawn into since.
    uint64_t stencil_addr = 0;
    uint64_t touched = 0;              // D.depth_epoch at the last draw or clear that used this depth target
    uint64_t sten_stamp = ~0ull;       // `touched` when the copy was made
    VkImage sten_img = VK_NULL_HANDLE;
    VkDeviceMemory sten_mem = VK_NULL_HANDLE;
};

struct DrawState {
    bool inited = false, ok = false;
    ps4vk::Context* vk = nullptr;
    GuestContext* g = nullptr;
    gcn_profile profile{};
    Frame frame;
    std::unordered_map<uint64_t, std::vector<std::unique_ptr<Shader>>> shaders;
    std::unordered_map<uint64_t, std::unique_ptr<Tex>> texes;
    std::unordered_map<uint64_t, std::unique_ptr<Target>> colors, depths;
    std::unordered_map<std::string, VkPipeline> pipes;
    std::map<std::pair<VkDescriptorSetLayout, VkDescriptorSetLayout>, VkPipelineLayout> playouts;
    std::unordered_map<std::string, VkSampler> samplers;
    std::map<int, VkImage> dummy_img;
    std::map<int, VkDeviceMemory> dummy_mem;
    std::map<int, VkImageView> dummy_view;
    VkSampler default_sampler = VK_NULL_HANDLE;
    Chunk dummy_buf;
    // the open render pass (dynamic rendering) of the open command buffer
    // Fast clear (CMASK): the guest clears a colour target by filling its CMASK memory; the clear is taken by the next
    // draw into the target (as ps4_gnm_draw.mm does), which clears the image to CB_COLOR*_CLEAR_WORD first.
    // HTILE of the depth targets drawn into: HTILE address -> where that depth target is and what a cleared HTILE means for it.
    struct HtileRef { uint64_t z = 0; float depth = 1.0f; uint32_t stencil = 0; };
    std::unordered_map<uint64_t, HtileRef> htiles;
    std::unordered_map<uint64_t, bool> meta; // CMASK address of a target drawn into -> a clear is pending
    uint64_t htile_clears = 0, fills_emulated = 0, fill_clears = 0, meta_fills = 0, meta_armed = 0, meta_taken = 0, depth_clears = 0, depth_epoch = 0;
    bool pass_open = false;
    VkCommandBuffer pass_cmd = VK_NULL_HANDLE;
    std::string pass_key;
    Target* pass_colors[8] = {};
    Target* pass_depth = nullptr;
    bool written_since_barrier = false;
    uint64_t draws = 0, drawn = 0, tex_uploads = 0, passes = 0;
    uint64_t pass_key_changes = 0, pass_reopens = 0, pass_feedback_ends = 0;
    uint64_t compute_runs = 0, compute_words_back = 0;
    uint64_t storage_epoch = 0; // counts compute bindings of storage images
    uint64_t skipped[kSkipCount] = {};
    uint64_t tick = 0;
    uint64_t presented = 1; // presented frames, plus one
    std::map<uint64_t, uint64_t> target_draws;
    uint64_t resolves = 0;
    std::atomic<bool> any_logged{false};
};
DrawState D;

// ---- Helpers --------------------------------------------------------------------------------------

// Time spent inside the draw path, split by part; printed with the draw stats.
enum ProfPart { kProfDraw, kProfHash, kProfCopy, kProfFlat, kProfShader, kProfBind, kProfPipe, kProfSampled, kProfHead, kProfPre, kProfIndex, kProfVertex, kProfPass, kProfRecord, kProfIdxRead, kProfIdxExpand, kProfIdxCopy, kProfSetAlloc, kProfSetPool, kProfSetUpdate, kProfSamplerGet, kProfPush, kProfParts };
const char* const kProfName[kProfParts] = {"whole draw call", "texture change hash", "guest buffer copy", "flat buffer build",
                                           "shader lookup", "descriptor binding (all of it)", "pipeline lookup", "texture view lookup",
                                           "start of draw (state decode, targets)", "stage setup before indices", "index buffers",
                                           "vertex buffers", "render pass begin", "rest (state and draw commands)", "index: reading guest indices",
                                           "index: expanding quads/fans", "index: copying them to the arena", "descriptor set allocation (whole)",
                                           "descriptor pool creation", "descriptor set update", "sampler lookup", "push block copy"};
struct Prof {
    uint64_t ns[kProfParts] = {}, calls[kProfParts] = {}, bytes[kProfParts] = {};
};
Prof g_prof;
// Splits the rest of a draw call into parts: to() charges the time since the last mark to a part, skip() drops it,
// and what is left at the end goes to "rest".
struct Lap {
    std::chrono::steady_clock::time_point t = std::chrono::steady_clock::now();
    void add(ProfPart p) {
        const auto n = std::chrono::steady_clock::now();
        g_prof.ns[p] += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(n - t).count();
        ++g_prof.calls[p];
        t = n;
    }
    void skip() { t = std::chrono::steady_clock::now(); }
    ~Lap() { add(kProfRecord); }
};
struct ProfScope {
    ProfPart p;
    uint64_t b;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    ProfScope(ProfPart part, uint64_t bytes = 0) : p(part), b(bytes) {}
    ~ProfScope() {
        g_prof.ns[p] += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        ++g_prof.calls[p];
        g_prof.bytes[p] += b;
    }
};

uint64_t Fnv(const void* p, size_t n, uint64_t h = 1469598103934665603ull) {
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}
template <class T> uint64_t FnvT(const T& v, uint64_t h = 1469598103934665603ull) { return Fnv(&v, sizeof(v), h); }

bool ReadGuest(void*, uint64_t a, void* dst, uint64_t n) {
    GuestContext* g = D.g;
    if (!g || !g->mem_base || a >= g->mem_size || n > g->mem_size - a) return false;
    memcpy(dst, g->mem_base + a, (size_t)n);
    return true;
}
bool GuestRangeOk(uint64_t a, uint64_t n) { return D.g && a < D.g->mem_size && n <= D.g->mem_size - a; }

void NoteSkip(Skip s, const char* what, uint64_t addr = 0) {
    D.skipped[s]++;
    static uint32_t logged[kSkipCount];
    if (logged[s]++ < 3)
        DLOG("draw skipped (%s): %s 0x%llx%s\n", kSkipName[s], what, (unsigned long long)addr,
             logged[s] == 3 ? " (no more of this reason logged)" : "");
}

uint64_t g_alloc_bytes = 0, g_alloc_failed = 0;
bool AllocMemory(const VkMemoryRequirements& rq, VkMemoryPropertyFlags want, VkMemoryPropertyFlags fallback,
                 VkDeviceMemory* out) {
    uint32_t type;
    if (!ps4vk::FindMemoryType(*D.vk, rq.memoryTypeBits, want, &type) &&
        !ps4vk::FindMemoryType(*D.vk, rq.memoryTypeBits, fallback, &type))
        return false;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = rq.size;
    ai.memoryTypeIndex = type;
    const VkResult r = vkAllocateMemory(D.vk->device, &ai, nullptr, out);
    if (r == VK_SUCCESS) {
        g_alloc_bytes += rq.size;
        return true;
    }
    ++g_alloc_failed;
    if (g_alloc_failed <= 8) DLOG("device memory allocation of %llu bytes failed: VkResult %d\n", (unsigned long long)rq.size, (int)r);
    return false;
}

bool MakeHostBuffer(VkDeviceSize size, VkBufferUsageFlags usage, Chunk* c) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(D.vk->device, &bi, nullptr, &c->buf) != VK_SUCCESS) return false;
    VkMemoryRequirements rq;
    vkGetBufferMemoryRequirements(D.vk->device, c->buf, &rq);
    const VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    if (!AllocMemory(rq, hv | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, hv, &c->mem) ||
        vkBindBufferMemory(D.vk->device, c->buf, c->mem, 0) != VK_SUCCESS ||
        vkMapMemory(D.vk->device, c->mem, 0, VK_WHOLE_SIZE, 0, (void**)&c->map) != VK_SUCCESS) {
        vkDestroyBuffer(D.vk->device, c->buf, nullptr);
        if (c->mem) vkFreeMemory(D.vk->device, c->mem, nullptr);
        *c = Chunk{};
        return false;
    }
    c->size = size;
    c->used = 0;
    return true;
}
void FreeChunk(Chunk& c) {
    if (c.map) vkUnmapMemory(D.vk->device, c.mem);
    if (c.buf) vkDestroyBuffer(D.vk->device, c.buf, nullptr);
    if (c.mem) vkFreeMemory(D.vk->device, c.mem, nullptr);
    c = Chunk{};
}
// Arena chunks are recycled: a fresh 32 MiB host-visible allocation costs milliseconds, and every submission would
// otherwise make one. A chunk goes back to the pool once the GPU work that used it has completed (on the completion thread).
std::mutex g_chunk_pool_mu;
std::vector<Chunk> g_chunk_pool;
constexpr size_t kChunkPoolMax = 8;
bool TakeChunk(VkDeviceSize n, Chunk* c) {
    std::lock_guard<std::mutex> lock(g_chunk_pool_mu);
    if (g_chunk_pool.empty() || n > g_chunk_pool.back().size) return false;
    *c = g_chunk_pool.back();
    g_chunk_pool.pop_back();
    c->used = 0;
    return true;
}
void ReleaseChunk(Chunk& c) {
    {
        std::lock_guard<std::mutex> lock(g_chunk_pool_mu);
        if (c.size == kChunk && g_chunk_pool.size() < kChunkPoolMax) {
            c.used = 0;
            g_chunk_pool.push_back(c);
            c = Chunk{};
            return;
        }
    }
    FreeChunk(c);
}

// The frame of the open command buffer: when that has been submitted since, its resources go to
// the completion of its submission and a new frame starts.
// Descriptor pools of finished frames, reset and kept for the next frames: creating one takes about 1.7 ms on Adreno, and a
// draw-heavy frame sequence made one per few draws (it was ~90% of the time of a draw call). Filled by the completion thread.
std::mutex g_pool_mu;
std::vector<VkDescriptorPool> g_free_pools;
constexpr size_t kMaxFreePools = 16;

void RecyclePool(VkDescriptorPool p) {
    vkResetDescriptorPool(D.vk->device, p, 0);
    {
        std::lock_guard<std::mutex> l(g_pool_mu);
        if (g_free_pools.size() < kMaxFreePools) {
            g_free_pools.push_back(p);
            return;
        }
    }
    vkDestroyDescriptorPool(D.vk->device, p, nullptr);
}

Frame& CurFrame() {
    Cmd();
    const uint64_t v = OpenValue();
    if (D.frame.value != v) {
        if (D.frame.value != 0 && (!D.frame.chunks.empty() || !D.frame.pools.empty() || !D.frame.dtors.empty())) {
            auto fr = std::make_shared<Frame>(std::move(D.frame));
            ps4draw::AfterGpu([fr] {
                for (auto& f : fr->dtors) f();
                for (auto& p : fr->pools) RecyclePool(p);
                for (auto& c : fr->chunks) ReleaseChunk(c);
            });
        }
        D.frame = Frame{};
        D.frame.value = v;
    }
    return D.frame;
}

void Defer(std::function<void()> fn) { CurFrame().dtors.push_back(std::move(fn)); }

// Upload memory: n bytes aligned to kAlign inside the frame's chunks.
bool ArenaAlloc(VkDeviceSize n, VkBuffer* buf, VkDeviceSize* off, uint8_t** ptr) {
    Frame& f = CurFrame();
    n = (std::max<VkDeviceSize>(n, 16) + kAlign - 1) & ~(kAlign - 1);
    for (auto it = f.chunks.rbegin(); it != f.chunks.rend() && it != f.chunks.rbegin() + 2; ++it) {
        if (it->size - it->used >= n) {
            *buf = it->buf;
            *off = it->used;
            *ptr = it->map + it->used;
            it->used += n;
            return true;
        }
    }
    Chunk c;
    const VkBufferUsageFlags use = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                   VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                   VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (!TakeChunk(n, &c) && !MakeHostBuffer(std::max(kChunk, n), use, &c)) return false;
    c.used = n;
    *buf = c.buf;
    *off = 0;
    *ptr = c.map;
    f.chunks.push_back(c);
    return true;
}

struct Slice {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceSize off = 0, size = 0;
    uint8_t* host = nullptr; // the slice's bytes on the CPU side
};

// Copies guest [addr, addr + n) (clamped to guest memory, zero padded to `pad`) into the arena.
bool CopyGuest(uint64_t addr, uint64_t n, uint64_t pad, Slice* out) {
    n = std::min<uint64_t>(n, kMaxBufferCopy);
    ProfScope prof(kProfCopy, n);
    uint8_t* p;
    const uint64_t total = std::max(n, pad);
    if (!ArenaAlloc(total, &out->buf, &out->off, &p)) return false;
    out->host = p;
    uint64_t have = 0;
    if (D.g && addr < D.g->mem_size) have = std::min<uint64_t>(n, D.g->mem_size - addr);
    if (have) memcpy(p, D.g->mem_base + addr, (size_t)have);
    if (total > have) memset(p + have, 0, (size_t)(total - have));
    out->size = std::max<uint64_t>(total, 16);
    return true;
}
bool CopyBytes(const void* src, uint64_t n, Slice* out) {
    uint8_t* p;
    if (!ArenaAlloc(n, &out->buf, &out->off, &p)) return false;
    memcpy(p, src, (size_t)n);
    out->size = std::max<uint64_t>(n, 16);
    return true;
}

void Barrier(VkCommandBuffer cmd) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                         nullptr, 0, nullptr);
}
void ImgBarrier(VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect, uint32_t levels, uint32_t layers,
                VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {aspect, 0, levels, 0, layers};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
}

// Why render passes end (debug statistics): the callers name the reason, 0 is the submit of the command buffer.
constexpr int kEndReasons = 13;
const char* const kEndName[kEndReasons] = {"command buffer submit", "dummy image creation", "stencil copy", "texture upload", "target (re)creation",
                                           "compute dispatch", "debug capture", "resolve", "depth clear", "sampling a target written in the pass",
                                           "fast clear", "other target set", "present or readback"};
uint64_t g_end_why[kEndReasons] = {};
void EndPass(VkCommandBuffer cmd, int why = 0) {
    if (!D.pass_open) return;
    g_end_why[why >= 0 && why < kEndReasons ? why : 0]++;
    D.vk->cmd_end_rendering(cmd);
    D.pass_open = false;
    D.pass_key.clear();
    Barrier(cmd);
}

VkImageAspectFlags AspectOf(VkFormat f) {
    if (!IsDepthFormat(f)) return VK_IMAGE_ASPECT_COLOR_BIT;
    return VK_IMAGE_ASPECT_DEPTH_BIT | (HasStencil(f) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
}

bool FormatOk(VkFormat f, VkFormatFeatureFlags need) {
    VkFormatProperties p;
    vkGetPhysicalDeviceFormatProperties(D.vk->phys, f, &p);
    return (p.optimalTilingFeatures & need) == need;
}

// ---- SPIR-V patching --------------------------------------------------------------------------------

// The push constant block becomes a storage buffer at (set, push_binding); every descriptor set
// decoration becomes `set`. Returns false if the module is not a valid SPIR-V stream.
bool PatchSpirv(std::vector<uint32_t>& w, uint32_t set, uint32_t push_binding, bool* has_push, std::string* entry) {
    if (w.size() < 6 || w[0] != 0x07230203u) return false;
    constexpr uint32_t kOpEntryPoint = 15, kOpTypePointer = 32, kOpVariable = 59, kOpDecorate = 71, kOpMemberDecorate = 72;
    constexpr uint32_t kDescriptorSet = 34, kPushConstant = 9, kStorageBuffer = 12;
    uint32_t push_var = 0;
    size_t insert_at = 0;
    *has_push = false;
    for (size_t i = 5; i < w.size();) {
        const uint32_t op = w[i] & 0xFFFF, n = w[i] >> 16;
        if (n == 0 || i + n > w.size()) return false;
        if (op == kOpEntryPoint && n >= 4 && entry->empty()) {
            const char* name = (const char*)&w[i + 3];
            *entry = std::string(name, strnlen(name, (n - 3) * 4));
        } else if (op == kOpTypePointer && n >= 4 && w[i + 2] == kPushConstant) {
            w[i + 2] = kStorageBuffer;
        } else if (op == kOpVariable && n >= 4 && w[i + 3] == kPushConstant) {
            w[i + 3] = kStorageBuffer;
            push_var = w[i + 2];
            *has_push = true;
        } else if (op == kOpDecorate && n >= 4 && w[i + 2] == kDescriptorSet) {
            w[i + 3] = set;
        }
        if (op == kOpDecorate || op == kOpMemberDecorate) insert_at = i + n;
        i += n;
    }
    if (*has_push) {
        const uint32_t ins[8] = {(4u << 16) | kOpDecorate, push_var, kDescriptorSet, set,
                                 (4u << 16) | kOpDecorate, push_var, 33u /*Binding*/, push_binding};
        if (!insert_at) return false;
        w.insert(w.begin() + (ptrdiff_t)insert_at, ins, ins + 8);
    }
    return true;
}

// ---- Shaders ----------------------------------------------------------------------------------------

uint64_t CodeSignature(uint64_t code_addr) {
    uint32_t head[2];
    if (!ReadGuest(nullptr, code_addr, head, sizeof(head))) return 0;
    if (head[0] == 0xBEEB03FFu) {
        uint32_t size = 0;
        uint64_t hash = 0;
        if (gcn_find_binary_info(ReadGuest, nullptr, code_addr, &size, &hash) && hash) return hash ^ ((uint64_t)size << 32);
    }
    uint8_t prefix[64];
    if (!ReadGuest(nullptr, code_addr, prefix, sizeof(prefix))) return 0;
    return Fnv(prefix, sizeof(prefix));
}

bool BuildStageLayout(Shader& s, VkShaderStageFlags stage) {
    std::vector<VkDescriptorSetLayoutBinding> b;
    for (const auto& x : s.bufs)
        b.push_back({x.spirv_binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, stage, nullptr});
    for (const auto& x : s.imgs)
        b.push_back({x.spirv_binding, x.is_storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                     std::max(1u, x.num_bindings), stage, nullptr});
    for (const auto& x : s.smps) b.push_back({x.spirv_binding, VK_DESCRIPTOR_TYPE_SAMPLER, 1, stage, nullptr});
    if (s.has_push) b.push_back({s.push_binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, stage, nullptr});
    VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    ci.bindingCount = (uint32_t)b.size();
    ci.pBindings = b.data();
    return vkCreateDescriptorSetLayout(D.vk->device, &ci, nullptr, &s.dsl) == VK_SUCCESS;
}

Shader* MakeShader(gcn_shader* sh, gcn_hw_stage hw, uint64_t code_addr, uint64_t sig) {
    auto s = std::make_unique<Shader>();
    s->sh = sh;
    s->code_addr = code_addr;
    s->signature = sig;
    gcn_shader_get_info(sh, &s->info);
    for (uint32_t i = 0; i < s->info.num_buffers; ++i) {
        gcn_buffer_binding b;
        if (gcn_shader_get_buffer(sh, i, &b)) s->bufs.push_back(b);
    }
    for (uint32_t i = 0; i < s->info.num_images; ++i) {
        gcn_image_binding b;
        if (gcn_shader_get_image(sh, i, &b)) s->imgs.push_back(b);
    }
    for (uint32_t i = 0; i < s->info.num_samplers; ++i) {
        gcn_sampler_binding b;
        if (gcn_shader_get_sampler(sh, i, &b)) s->smps.push_back(b);
    }
    for (uint32_t i = 0; i < s->info.num_vertex_attribs; ++i) {
        gcn_vertex_attrib a;
        if (gcn_shader_get_vertex_attrib(sh, i, &a)) s->attrs.push_back(a);
    }
    size_t nw = 0;
    const uint32_t* sp = gcn_shader_spirv(sh, &nw);
    if (s->bufs.size() != s->info.num_buffers || s->imgs.size() != s->info.num_images ||
        s->smps.size() != s->info.num_samplers || s->attrs.size() != s->info.num_vertex_attribs) {
        s->why = "resource table incomplete";
    } else if (!sp || !nw) {
        s->why = "no SPIR-V";
    } else if (s->info.translation_failed) {
        s->why = "translation failed";
    } else {
        std::vector<uint32_t> w(sp, sp + nw);
        s->entry.clear();
        // Some drivers (Adreno) size a descriptor set by its highest binding number, so the push block takes the first free one.
        uint32_t next = 0;
        for (const auto& x : s->bufs) next = std::max(next, x.spirv_binding + 1);
        for (const auto& x : s->imgs) next = std::max(next, x.spirv_binding + std::max(1u, x.num_bindings));
        for (const auto& x : s->smps) next = std::max(next, x.spirv_binding + 1);
        s->push_binding = next;
        if (!PatchSpirv(w, hw == GCN_HW_PS ? 1u : 0u, s->push_binding, &s->has_push, &s->entry)) {
            s->why = "invalid SPIR-V";
        } else {
            VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            mi.codeSize = w.size() * 4;
            mi.pCode = w.data();
            if (vkCreateShaderModule(D.vk->device, &mi, nullptr, &s->mod) != VK_SUCCESS)
                s->why = "vkCreateShaderModule failed";
            else if (!BuildStageLayout(*s, hw == GCN_HW_PS   ? VK_SHADER_STAGE_FRAGMENT_BIT
                                         : hw == GCN_HW_CS ? VK_SHADER_STAGE_COMPUTE_BIT
                                                           : VK_SHADER_STAGE_VERTEX_BIT))
                s->why = "descriptor set layout failed";
            else
                s->usable = true;
        }
    }
    return s.release();
}

// The geometry shader that completes each rectangle of a RectList draw (ps4_gnm_vk_rect.h), made from the vertex shader's SPIR-V.
VkShaderModule RectGeometry(Shader* vs) {
    if (vs->rect_tried) return vs->rect_gs;
    vs->rect_tried = true;
    size_t nw = 0;
    const uint32_t* sp = gcn_shader_spirv(vs->sh, &nw);
    std::vector<uint32_t> gs;
    std::string why;
    if (!sp || !nw) {
        vs->rect_why = "RectList draw: no vertex SPIR-V";
        return VK_NULL_HANDLE;
    }
    ps4rect::RectGeometryBuilder b;
    if (!b.Build(sp, nw, &gs, &why)) {
        vs->rect_why = "RectList draw: " + why;
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = gs.size() * 4;
    mi.pCode = gs.data();
    if (vkCreateShaderModule(D.vk->device, &mi, nullptr, &vs->rect_gs) != VK_SUCCESS) {
        vs->rect_why = "RectList draw: the geometry shader was rejected";
        vs->rect_gs = VK_NULL_HANDLE;
    } else {
        DLOG("RectList geometry shader built for vertex shader 0x%llx (%zu words)\n", (unsigned long long)vs->code_addr, gs.size());
    }
    return vs->rect_gs;
}

Shader* GetShader(gcn_hw_stage hw, gcn_sw_stage sw, const gcn_runtime_info& rt, uint64_t code_addr, const uint32_t ud[16]) {
    if (!code_addr || code_addr >= D.g->mem_size) return nullptr;
    const uint64_t sig = CodeSignature(code_addr);
    const uint64_t key = Fnv(&sig, sizeof(sig), code_addr ^ ((uint64_t)hw << 58));
    auto& vec = D.shaders[key];
    if (!vec.empty()) {
        const uint32_t n = (uint32_t)std::min<size_t>(vec.size(), 64);
        const gcn_shader* list[64];
        for (uint32_t i = 0; i < n; ++i) list[i] = vec[i]->sh;
        const int hit = gcn_shader_find_compatible(list, n, ud, &rt, ReadGuest, nullptr);
        if (hit >= 0) return vec[(size_t)hit].get();
        if (vec.size() >= 48) return nullptr;
    }
    gcn_compile_desc desc{};
    desc.hw_stage = hw;
    desc.sw_stage = sw;
    desc.code_addr = code_addr;
    memcpy(desc.user_data, ud, sizeof(desc.user_data));
    desc.runtime = &rt;
    desc.profile = &D.profile;
    desc.read_guest = ReadGuest;
    desc.flags = 0;
    gcn_shader* sh = nullptr;
    char err[512] = {};
    const gcn_status st = gcn_compile(&desc, &sh, err, sizeof(err));
    if (st != GCN_OK && st != GCN_ERR_MSL) {
        static int logged;
        if (logged++ < 8) DLOG("shader 0x%llx (hw %u) failed to translate: %s\n", (unsigned long long)code_addr, (unsigned)hw, err);
        return nullptr;
    }
    Shader* s = MakeShader(sh, hw, code_addr, sig);
    // MakeShader returns an unowned pointer: own it now
    vec.emplace_back(s);
    static int logged;
    if (logged++ < 64) {
        uint32_t max_binding = s->push_binding, descs = 1;
        for (const auto& x : s->bufs) max_binding = std::max(max_binding, x.spirv_binding), ++descs;
        for (const auto& x : s->imgs)
            max_binding = std::max(max_binding, x.spirv_binding + std::max(1u, x.num_bindings) - 1), descs += std::max(1u, x.num_bindings);
        for (const auto& x : s->smps) max_binding = std::max(max_binding, x.spirv_binding), ++descs;
        DLOG("shader 0x%llx hw %u: %u buffers %u images %u samplers %u attributes, %s%s (highest binding %u, %u descriptors)\n",
             (unsigned long long)code_addr, (unsigned)hw, s->info.num_buffers, s->info.num_images, s->info.num_samplers,
             s->info.num_vertex_attribs, s->usable ? "ok" : "UNUSABLE: ", s->usable ? "" : s->why, max_binding, descs);
    }
    return s;
}

// ---- Descriptor pools --------------------------------------------------------------------------------

// Pool statistics (the draw stats log): where the pools came from, and how the allocations that made a new pool failed.
uint64_t g_pools_created = 0, g_pools_reused = 0, g_pools_for_empty_frame = 0, g_pools_for_failure = 0, g_sets_allocated = 0;

// A pool for the frame: a recycled one, or a new one.
bool AcquirePool(Frame& f) {
    {
        std::lock_guard<std::mutex> l(g_pool_mu);
        if (!g_free_pools.empty()) {
            f.pools.push_back(g_free_pools.back());
            g_free_pools.pop_back();
            ++g_pools_reused;
            return true;
        }
    }
    const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4096},
                                          {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 4096},
                                          {VK_DESCRIPTOR_TYPE_SAMPLER, 2048},
                                          {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 64}};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = 512;
    pi.poolSizeCount = 4;
    pi.pPoolSizes = sizes;
    VkDescriptorPool p;
    ProfScope prof(kProfSetPool);
    if (vkCreateDescriptorPool(D.vk->device, &pi, nullptr, &p) != VK_SUCCESS) return false;
    f.pools.push_back(p);
    ++g_pools_created;
    return true;
}

VkDescriptorSet AllocSet(VkDescriptorSetLayout dsl) {
    Frame& f = CurFrame();
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (f.pools.empty()) {
            ++g_pools_for_empty_frame;
            if (!AcquirePool(f)) return VK_NULL_HANDLE;
        } else if (attempt == 1) {
            ++g_pools_for_failure;
            if (!AcquirePool(f)) return VK_NULL_HANDLE;
        }
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = f.pools.back();
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &dsl;
        VkDescriptorSet s;
        const VkResult r = vkAllocateDescriptorSets(D.vk->device, &ai, &s);
        if (r == VK_SUCCESS) {
            ++g_sets_allocated;
            return s;
        }
        static int logged;
        if (logged++ < 8)
            DLOG("descriptor set allocation failed: VkResult %d (pools of this frame %zu, sets allocated so far %llu)\n", (int)r,
                 f.pools.size(), (unsigned long long)g_sets_allocated);
    }
    return VK_NULL_HANDLE;
}

// ---- Dummy resources ------------------------------------------------------------------------------------

VkImageViewType ViewTypeOf(uint32_t amd_type, bool is_array) {
    switch (amd_type) {
    case 8: return VK_IMAGE_VIEW_TYPE_1D;
    case 12: return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    case 10: return VK_IMAGE_VIEW_TYPE_3D;
    // The recompiler declares every cube T# in SPIR-V as an arrayed 2D image (the shader computes the face and the in-face
    // coordinates itself, as GCN does, and passes the face as the layer), so the view must be a 2D array of the 6 faces (6 per cube
    // of an array). A VK_IMAGE_VIEW_TYPE_CUBE view bound to that declaration is invalid and the GPU reads the layer coordinate as
    // a cube direction. shadPS4 creates no cube views either.
    case 11: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case 13: case 15: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    default: return is_array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    }
}

bool CreateImage(VkImageType type, VkFormat fmt, VkExtent3D ext, uint32_t levels, uint32_t layers, VkImageUsageFlags usage,
                 VkImageCreateFlags flags, VkImage* img, VkDeviceMemory* mem, uint32_t samples = 1,
                 const VkFormat* view_fmts = nullptr, uint32_t n_view_fmts = 0) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    VkImageFormatListCreateInfo fl{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    if (view_fmts && n_view_fmts) {
        fl.viewFormatCount = n_view_fmts;
        fl.pViewFormats = view_fmts;
        ci.pNext = &fl;
    }
    ci.flags = flags;
    ci.imageType = type;
    ci.format = fmt;
    ci.extent = ext;
    ci.mipLevels = levels;
    ci.arrayLayers = layers;
    ci.samples = (VkSampleCountFlagBits)samples;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(D.vk->device, &ci, nullptr, img) != VK_SUCCESS) return false;
    VkMemoryRequirements rq;
    vkGetImageMemoryRequirements(D.vk->device, *img, &rq);
    if (!AllocMemory(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, mem) ||
        vkBindImageMemory(D.vk->device, *img, *mem, 0) != VK_SUCCESS) {
        vkDestroyImage(D.vk->device, *img, nullptr);
        *img = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

VkImageView MakeView(VkImage img, VkFormat fmt, VkImageViewType vt, uint32_t base_level, uint32_t levels, uint32_t base_layer,
                     uint32_t layers, VkComponentMapping cm, VkImageAspectFlags aspect) {
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img;
    vi.viewType = vt;
    vi.format = fmt;
    vi.components = cm;
    vi.subresourceRange = {aspect, base_level, levels, base_layer, layers};
    VkImageView v = VK_NULL_HANDLE;
    return vkCreateImageView(D.vk->device, &vi, nullptr, &v) == VK_SUCCESS ? v : VK_NULL_HANDLE;
}

// The 8-bit RGBA/BGRA formats come as a UNORM and an sRGB twin over the same bytes (see Target::mutable_fmt).
bool IsTwinFormat(VkFormat f) {
    return f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB;
}
VkFormat UnormTwin(VkFormat f) {
    return f == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM : f == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : f;
}
VkFormat SrgbTwin(VkFormat f) {
    return f == VK_FORMAT_R8G8B8A8_UNORM ? VK_FORMAT_R8G8B8A8_SRGB : f == VK_FORMAT_B8G8R8A8_UNORM ? VK_FORMAT_B8G8R8A8_SRGB : f;
}
bool IsSrgbFormat(VkFormat f) { return f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_SRGB; }
bool IsBgraFormat(VkFormat f) { return f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB; }
// The format of the same channel order as `like` with the transfer function of `curve`.
VkFormat TwinLike(VkFormat like, VkFormat curve) {
    const VkFormat u = IsBgraFormat(like) ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
    return IsSrgbFormat(curve) ? SrgbTwin(u) : u;
}
// The attachment view of a target in the format a draw names (its own, or the other transfer function of the same bytes).
VkImageView TargetViewIn(Target* t, VkFormat f) {
    if (f == t->fmt || !t->mutable_fmt || UnormTwin(f) != UnormTwin(t->fmt)) return t->view;
    auto it = t->att_views.find(f);
    if (it == t->att_views.end()) it = t->att_views.emplace(f, MakeView(t->img, f, VK_IMAGE_VIEW_TYPE_2D, 0, 1, 0, 1, {}, VK_IMAGE_ASPECT_COLOR_BIT)).first;
    return it->second ? it->second : t->view;
}

// A 1x1 (or 1x1x6) black texture of the view type, for a T# that names nothing usable.
VkImageView DummyView(VkImageViewType vt) {
    auto it = D.dummy_view.find((int)vt);
    if (it != D.dummy_view.end()) return it->second;
    const bool cube = vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    const bool d3 = vt == VK_IMAGE_VIEW_TYPE_3D;
    const bool d1 = vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    // an arrayed 2D dummy has the 6 layers a cube T# is sampled with (the face is the layer)
    const uint32_t layers = (cube || vt == VK_IMAGE_VIEW_TYPE_2D_ARRAY) ? 6 : 1;
    VkImage img;
    VkDeviceMemory mem;
    if (!CreateImage(d3 ? VK_IMAGE_TYPE_3D : d1 ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {1, 1, 1}, 1,
                     layers, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                     layers == 6 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0, &img, &mem))
        return VK_NULL_HANDLE;
    VkCommandBuffer cmd = Cmd();
    EndPass(cmd, 1);
    ImgBarrier(cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, 1, layers, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    VkClearColorValue z{};
    const VkImageSubresourceRange rg{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
    vkCmdClearColorImage(cmd, img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg);
    Barrier(cmd);
    VkImageView v = MakeView(img, VK_FORMAT_R8G8B8A8_UNORM, vt, 0, 1, 0, layers, {}, VK_IMAGE_ASPECT_COLOR_BIT);
    D.dummy_img[(int)vt] = img;
    D.dummy_mem[(int)vt] = mem;
    D.dummy_view[(int)vt] = v;
    return v;
}

// ---- Textures ------------------------------------------------------------------------------------------

// A hash of every guest byte (eight at a time). The sampling hashes below are cheap but can miss a change that touches only
// a few texels; a small texture is cheap enough to hash completely, so it is.
uint64_t ExactHash(uint64_t addr, uint64_t bytes) {
    if (!GuestRangeOk(addr, 1)) return 0;
    bytes = std::min<uint64_t>(bytes, D.g->mem_size - addr);
    const uint8_t* p = D.g->mem_base + addr;
    constexpr uint64_t K = 0x9e3779b97f4a7c15ull;
    // four independent lanes: one multiply per word would otherwise limit the speed to the latency of that multiply
    uint64_t h[4] = {K ^ bytes, K * 3 ^ bytes, K * 5 ^ bytes, K * 7 ^ bytes};
    uint64_t i = 0;
    for (; i + 32 <= bytes; i += 32) {
        uint64_t v[4];
        memcpy(v, p + i, 32);
        for (int l = 0; l < 4; ++l) {
            h[l] = (h[l] ^ v[l]) * K;
            h[l] ^= h[l] >> 32;
        }
    }
    uint64_t r = h[0] ^ (h[1] * 3) ^ (h[2] * 5) ^ (h[3] * 7);
    for (; i < bytes; ++i) r = (r ^ p[i]) * 0x100000001b3ull;
    return r;
}
// Textures up to this size are hashed completely once per presented frame. The game writes mutable ones (lighting probes, small maps in
// linear memory) from the CPU, and the sampling hash took such rewrites as unchanged.
// PS4_VK_EXACT_MAX=<bytes> raises the limit (a test: a texture whose change the sampling hash misses is then found).
const uint64_t kExactHashBytes = getenv("PS4_VK_EXACT_MAX") ? (uint64_t)strtoull(getenv("PS4_VK_EXACT_MAX"), nullptr, 0) : 65536;
uint64_t g_tex_checked = 0, g_tex_stale = 0;

uint64_t SampleHash(uint64_t addr, uint64_t bytes) {
    ProfScope prof(kProfHash, bytes);
    if (!GuestRangeOk(addr, 1)) return 0;
    bytes = std::min<uint64_t>(bytes, D.g->mem_size - addr);
    const uint8_t* p = D.g->mem_base + addr;
    uint64_t h = Fnv(&bytes, sizeof(bytes));
    const uint64_t head = std::min<uint64_t>(bytes, 4096);
    h = Fnv(p, (size_t)head, h);
    if (bytes > 8192) h = Fnv(p + bytes - 4096, 4096, h);
    for (uint64_t o = 4096; o + 8 <= bytes - std::min<uint64_t>(bytes, 4096); o += 192) h = (h ^ *(const uint64_t*)(p + o)) * 1099511628211ull;
    return h;
}

// A cheap check of a texture's guest bytes: the first and last page and 128 cache lines spread over the rest. A
// texture that is rewritten (re-streamed into the same address) differs here; the full sample hash above still
// runs every kFullHashEvery frames and whenever this one changes, so a small partial update is seen within that.
constexpr uint64_t kFullHashEvery = 8;

uint64_t QuickHash(uint64_t addr, uint64_t bytes) {
    ProfScope prof(kProfHash, 0);
    if (!GuestRangeOk(addr, 1)) return 0;
    bytes = std::min<uint64_t>(bytes, D.g->mem_size - addr);
    const uint8_t* p = D.g->mem_base + addr;
    uint64_t h = Fnv(&bytes, sizeof(bytes));
    const uint64_t edge = std::min<uint64_t>(bytes, 4096);
    h = Fnv(p, (size_t)edge, h);
    if (bytes > 8192) {
        h = Fnv(p + bytes - 4096, 4096, h);
        const uint64_t span = bytes - 8192;
        const uint64_t step = std::max<uint64_t>(64, (span / 128) & ~63ull);
        for (uint64_t o = 4096; o + 16 <= bytes - 4096; o += step) h = Fnv(p + o, 16, h);
    }
    return h;
}

uint32_t TargetBytesPerPixel(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8_SRGB: return 1;
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8_SRGB:
    case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16_SNORM:
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_A1R5G5B5_UNORM_PACK16: return 2;
    case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R32G32_SFLOAT: case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32_SINT: return 8;
    case VK_FORMAT_R32G32B32A32_SFLOAT: case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT: return 16;
    default: return 4;
    }
}

// Called when a target is drawn into: what is in guest memory behind it now is the baseline the sampling check compares with.
void RefreshTargetBase(Target* t) {
    if (t->depth || t->base_frame == D.presented) return;
    t->base_hash = QuickHash(t->addr, (uint64_t)t->w * t->h * TargetBytesPerPixel(t->fmt));
    t->base_frame = D.presented;
    t->stale = false;
    t->stale_frame = D.presented;
}

// True when the guest wrote the memory behind the target since it was last drawn into (checked once per presented frame).
bool TargetStale(Target* t) {
    if (t->depth) return false;
    if (t->stale_frame != D.presented) {
        t->stale = QuickHash(t->addr, (uint64_t)t->w * t->h * TargetBytesPerPixel(t->fmt)) != t->base_hash;
        t->stale_frame = D.presented;
        if (t->stale) {
            static int logged;
            if (logged++ < 12)
                DLOG("target 0x%llx %ux%u fmt %d: guest memory changed since it was drawn into, sampled as a texture\n",
                     (unsigned long long)t->addr, t->w, t->h, (int)t->fmt);
        }
    }
    return t->stale;
}

Target* FindColorTarget(uint64_t addr) {
    auto it = D.colors.find(addr);
    return it == D.colors.end() ? nullptr : it->second.get();
}

Target* FindDepthTarget(uint64_t addr) {
    auto it = D.depths.find(addr);
    return it == D.depths.end() ? nullptr : it->second.get();
}

// The stencil plane of a depth target as a sampled R8 image (a title reads the stencil its scene wrote: a sky or object mask).
VkImageView StencilView(Target* d, VkImageViewType vt, const ImageDesc& img) {
    if (!d->sten_img) {
        if (!CreateImage(VK_IMAGE_TYPE_2D, VK_FORMAT_R8_UNORM, {d->w, d->h, 1}, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                         0, &d->sten_img, &d->sten_mem))
            return VK_NULL_HANDLE;
        VkCommandBuffer cmd = Cmd();
        EndPass(cmd, 2);
        ImgBarrier(cmd, d->sten_img, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    }
    if (d->sten_stamp != d->touched) {
        VkBuffer buf;
        VkDeviceSize off;
        uint8_t* host;
        if (!ArenaAlloc((VkDeviceSize)d->w * d->h, &buf, &off, &host)) return VK_NULL_HANDLE;
        VkCommandBuffer cmd = Cmd();
        EndPass(cmd, 2);
        Barrier(cmd);
        VkBufferImageCopy rg{};
        rg.bufferOffset = off;
        rg.imageSubresource = {VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1};
        rg.imageExtent = {d->w, d->h, 1};
        vkCmdCopyImageToBuffer(cmd, d->img, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &rg);
        Barrier(cmd);
        rg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        vkCmdCopyBufferToImage(cmd, buf, d->sten_img, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
        Barrier(cmd);
        d->sten_stamp = d->touched;
    }
    const uint64_t key = ((uint64_t)vt << 32) ^ Fnv(&img.view_swizzle, sizeof(img.view_swizzle)) ^ (1ull << 61);
    auto it = d->sampled_views.find(key);
    if (it == d->sampled_views.end()) {
        VkComponentMapping cm{VkFromCompSwizzle(img.view_swizzle.r), VkFromCompSwizzle(img.view_swizzle.g),
                              VkFromCompSwizzle(img.view_swizzle.b), VkFromCompSwizzle(img.view_swizzle.a)};
        it = d->sampled_views.emplace(key, MakeView(d->sten_img, VK_FORMAT_R8_UNORM, vt, 0, 1, 0, 1, cm, VK_IMAGE_ASPECT_COLOR_BIT)).first;
    }
    return it->second;
}

// The image view a T# of the draw samples, or null. `view_type` is the type the shader was built for.
// Debug (PS4_VK_TRACE_TARGET): what the last T# resolved to, logged for every image a draw of the traced frame samples.
struct SvInfo {
    const char* why = "";
    uint64_t addr = 0;
    uint32_t w = 0, h = 0, type = 0, tile = 0;
    int vkfmt = 0;
} g_sv;
bool g_trace_bind = false;
uint64_t g_const_target = 0; // while binding the stages of a draw whose guest buffers are logged (the light draws, once per window)

#ifdef __ANDROID__
extern "C" uint32_t ps4_pad_debug_share_count(void);
#endif
// Debug: the presented frame the trace and the target dump are for. PS4_VK_DUMP_FRAME names one; with PS4_VK_DEBUG_ON_SHARE set
// (Android), the frame after the first press of the on-screen Share button is used instead.
long DebugFrame() {
    static const long env = getenv("PS4_VK_DUMP_FRAME") ? atol(getenv("PS4_VK_DUMP_FRAME")) : 0;
    static long armed = 0;
#ifdef __ANDROID__
    static const bool on_share = getenv("PS4_VK_DEBUG_ON_SHARE") != nullptr;
    if (on_share && !armed && ps4_pad_debug_share_count()) {
        armed = (long)D.presented + 1;
        DLOG("debug capture armed: tracing presented frame %ld\n", armed);
    }
    if (on_share) return armed;
#endif
    return env;
}
// True while the presented frame is one of the PS4_VK_DUMP_COUNT (default 1) frames starting at DebugFrame().
bool DebugFrameNow() {
    static const long count = getenv("PS4_VK_DUMP_COUNT") ? std::max(1l, atol(getenv("PS4_VK_DUMP_COUNT"))) : 1;
    const long f = DebugFrame();
    return f > 0 && (long)D.presented >= f && (long)D.presented < f + count;
}
// Debug (traced frame only): an occlusion query around each draw says how many fragments survived rasterisation, the
// depth and stencil tests and the shader's discards; 0 with a nonzero vertex count means the geometry or a discard removed it all.
VkQueryPool g_occ = VK_NULL_HANDLE;
uint32_t g_occ_n = 0;
int32_t g_occ_cur = -1;      // query index recorded for the draw being built, -1 none
int32_t g_occ_last = -1;     // query index of the last recorded draw
constexpr uint32_t kOccMax = 2048;

VkImageView SampledViewImpl(const gcn_image_binding& b, const uint32_t tsharp[8], bool* uses_target, Target** which);
VkImageView SampledView(const gcn_image_binding& b, const uint32_t tsharp[8], bool* uses_target, Target** which = nullptr) {
    g_sv = SvInfo{};
    g_sv.why = "dummy: T# not decodable or address 0";
    VkImageView v = SampledViewImpl(b, tsharp, uses_target, which);
    if (g_trace_bind || g_const_target)
        DLOG("  bind image %d: 0x%llx %ux%u type %u tile %u fmt %d -> %s\n", (int)b.spirv_binding, (unsigned long long)g_sv.addr, g_sv.w, g_sv.h,
             g_sv.type, g_sv.tile, g_sv.vkfmt, g_sv.why);
    return v;
}


// Bytes of one texel of the formats a compute shader writes block data through (0: not one of them).
uint32_t StorageTexelBytes(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SFLOAT:
            return 8;
        case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
        default: return 0;
    }
}

// The GPU-written storage images under [addr, addr + bytes): a texture made over them depends on what they hold, which the
// guest memory does not (the shader's stores never reach it), so their write epochs go into the texture's identity.
// The storage targets a compute shader wrote, by address (an index: a game decodes thousands of textures this way, and every
// texture asks which of those targets lie over its memory).
std::map<uint64_t, Target*> g_decoded;
uint64_t g_decoded_max_bytes = 0;
uint64_t g_zero_textures = 0;

uint64_t DecodedEpoch(uint64_t addr, uint64_t bytes) {
    uint64_t ep = 0;
    auto it = g_decoded.lower_bound(addr + bytes);
    while (it != g_decoded.begin()) {
        --it;
        const Target* t = it->second;
        if (t->addr + g_decoded_max_bytes <= addr) break;
        if (t->gpu_wrote && t->addr + 16ull * t->w * t->h > addr) ep += t->write_epoch * 0x9E3779B97F4A7C15ull + 1;
    }
    return ep;
}

// The storage image holding one level of a block-compressed texture as uint texels (one texel per block), or null.
Target* DecodedLevel(uint64_t addr, uint32_t blocks_w, uint32_t blocks_h, uint32_t block_bytes) {
    auto it = D.colors.find(addr);
    if (it == D.colors.end()) return nullptr;
    Target* t = it->second.get();
    if (!t->gpu_wrote || !t->storage || t->depth || t->volume || t->layers != 1 || t->samples != 1 || t->w != blocks_w || t->h != blocks_h ||
        StorageTexelBytes(t->fmt) != block_bytes)
        return nullptr;
    return t;
}

VkImageView SampledViewImpl(const gcn_image_binding& b, const uint32_t tsharp[8], bool* uses_target, Target** which) {
    const VkImageViewType vt = ViewTypeOf(b.view_type, b.is_array);
    *uses_target = false;
    ImageDesc img;
    if (!ps4gnm::DecodeImage(tsharp, 8, &img) || !img.valid || img.address == 0) return DummyView(vt);
    ps4gnm::SelectMipLevel(&img);
    g_sv.addr = img.address, g_sv.w = img.width, g_sv.h = img.height, g_sv.type = (uint32_t)img.type, g_sv.tile = (uint32_t)img.tile_mode;
    g_sv.vkfmt = (int)VkFromMtlPixelFormat(img.pixel.mtl_format);
    g_sv.why = "dummy: not matched";

    // A render target of this renderer at that address.
    if (Target* t = FindColorTarget(img.address); t && !TargetStale(t)) {
        static int logged_tg;
        if (logged_tg++ < 12)
            DLOG("sampling 0x%llx %ux%u type %u samples %u fmt %d: target is %ux%u x%u fmt %d\n", (unsigned long long)img.address, img.width,
                 img.height, (unsigned)img.type, img.num_samples, (int)VkFromMtlPixelFormat(img.pixel.mtl_format), t->w, t->h, t->samples,
                 (int)t->fmt);
        // A layered target (written by a compute shader) is read as the kind of image it is: 2D array, cube or volume.
        bool kind_ok = (img.type == ps4gnm::ImageType::Color2D || img.type == ps4gnm::ImageType::Color2DMsaa) && t->layers == 1;
        if (t->layers > 1) {
            using IT = ps4gnm::ImageType;
            if (t->volume) kind_ok = img.type == IT::Color3D && img.depth == t->layers;
            else kind_ok = (img.type == IT::Cube || img.type == IT::Color2DArray) && img.num_layers == t->layers;
        }
        if (t->w == img.width && t->h == img.height && kind_ok && img.num_samples == t->samples) {
            const VkFormat fmt = VkFromMtlPixelFormat(img.pixel.mtl_format);
            // The T# reads the bytes the target holds. A target in the other red/blue order than the T# (RGBA8 read,
            // BGRA8 written) is viewed in its own channel order with red and blue exchanged, and with the T#'s transfer
            // function (sRGB or not) when the target is a mutable-format one.
            VkFormat vfmt = t->fmt;
            bool swapped = false, same = fmt == t->fmt;
            if (IsTwinFormat(fmt) && IsTwinFormat(t->fmt)) {
                const VkFormat want = TwinLike(t->fmt, fmt);
                if (want == t->fmt || t->mutable_fmt) {
                    vfmt = want;
                    swapped = IsBgraFormat(fmt) != IsBgraFormat(t->fmt);
                    same = true;
                }
            }
            const uint64_t key = ((uint64_t)vt << 32) ^ Fnv(&img.view_swizzle, sizeof(img.view_swizzle)) ^ ((uint64_t)swapped << 60) ^
                                 ((uint64_t)vfmt << 40);
            auto it = t->sampled_views.find(key);
            if (it == t->sampled_views.end() && same) {
                auto comp = [&](ps4gnm::CompSwizzle sw, VkComponentSwizzle self) {
                    VkComponentSwizzle r = VkFromCompSwizzle(sw);
                    if (r == VK_COMPONENT_SWIZZLE_IDENTITY) r = self;
                    if (swapped) {
                        if (r == VK_COMPONENT_SWIZZLE_R) r = VK_COMPONENT_SWIZZLE_B;
                        else if (r == VK_COMPONENT_SWIZZLE_B) r = VK_COMPONENT_SWIZZLE_R;
                    }
                    return r;
                };
                VkComponentMapping cm{comp(img.view_swizzle.r, VK_COMPONENT_SWIZZLE_R), comp(img.view_swizzle.g, VK_COMPONENT_SWIZZLE_G),
                                      comp(img.view_swizzle.b, VK_COMPONENT_SWIZZLE_B), comp(img.view_swizzle.a, VK_COMPONENT_SWIZZLE_A)};
                VkImageView v = MakeView(t->img, vfmt, vt, 0, 1, 0, t->volume ? 1 : t->layers, cm, VK_IMAGE_ASPECT_COLOR_BIT);
                it = t->sampled_views.emplace(key, v).first;
                static int logged_v;
                if (logged_v++ < 6)
                    DLOG("view of target 0x%llx (%s order, %u samples) for the shader: %s\n", (unsigned long long)t->addr,
                         swapped ? "red/blue swapped" : "same", t->samples, v ? "created" : "FAILED");
            }
            if (it != t->sampled_views.end() && it->second) {
                t->last_use = D.tick;
                *uses_target = true;
                if (which) *which = t;
                g_sv.why = "render target";
                return it->second;
            }
        }
    }

    // A depth buffer of this renderer at that address (fog, soft particles, depth of field read the depth the
    // scene wrote): its depth aspect, as a sampled image. The guest memory behind it holds nothing the GPU wrote.
    if (Target* d = FindDepthTarget(img.address)) {
        static int logged_d;
        if (logged_d++ < 8)
            DLOG("sampling 0x%llx %ux%u type %u samples %u: depth target is %ux%u x%u fmt %d\n", (unsigned long long)img.address, img.width,
                 img.height, (unsigned)img.type, img.num_samples, d->w, d->h, d->samples, (int)d->fmt);
        if (d->w == img.width && d->h == img.height && d->samples == img.num_samples &&
            (img.type == ps4gnm::ImageType::Color2D || img.type == ps4gnm::ImageType::Color2DMsaa) &&
            (vt == VK_IMAGE_VIEW_TYPE_2D || vt == VK_IMAGE_VIEW_TYPE_2D_ARRAY)) {
            const uint64_t key = ((uint64_t)vt << 32) ^ Fnv(&img.view_swizzle, sizeof(img.view_swizzle)) ^ (1ull << 62);
            auto it = d->sampled_views.find(key);
            if (it == d->sampled_views.end()) {
                VkComponentMapping cm{VkFromCompSwizzle(img.view_swizzle.r), VkFromCompSwizzle(img.view_swizzle.g),
                                      VkFromCompSwizzle(img.view_swizzle.b), VkFromCompSwizzle(img.view_swizzle.a)};
                it = d->sampled_views.emplace(key, MakeView(d->img, d->fmt, vt, 0, 1, 0, 1, cm, VK_IMAGE_ASPECT_DEPTH_BIT)).first;
            }
            if (it->second) {
                d->last_use = D.tick;
                *uses_target = true;
                if (which) *which = d;
                g_sv.why = "depth target";
                return it->second;
            }
        }
    }

    // The stencil plane of a depth buffer of this renderer.
    for (auto& kv : D.depths) {
        Target* d = kv.second.get();
        if (d->stencil_addr && d->stencil_addr == img.address && HasStencil(d->fmt) && d->samples == 1 && d->w == img.width &&
            d->h == img.height && (vt == VK_IMAGE_VIEW_TYPE_2D || vt == VK_IMAGE_VIEW_TYPE_2D_ARRAY)) {
            if (VkImageView v = StencilView(d, vt, img)) {
                d->last_use = D.tick;
                g_sv.why = "stencil plane of a depth target";
                return v;
            }
        }
    }

    const VkFormat fmt = VkFromMtlPixelFormat(img.pixel.mtl_format);
    if (fmt == VK_FORMAT_UNDEFINED || img.num_samples != 1 ||
        !FormatOk(fmt, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) {
        g_sv.why = "dummy: format or sample count not supported";
        return DummyView(vt);
    }
    const ps4gnm::SurfaceDesc sd = img.ToSurfaceDesc();
    ps4gnm::SurfaceLayout lay;
    if (!ps4gnm::ComputeSurfaceLayout(sd, &lay) || lay.total_size == 0 || lay.total_size > kMaxTextureBytes ||
        !GuestRangeOk(img.address, 1)) {
        g_sv.why = "dummy: surface layout or size not supported";
        return DummyView(vt);
    }
    const uint32_t levels = std::min<uint32_t>(lay.num_mips, std::max(1u, img.num_levels));
    const uint32_t layers = std::max(1u, img.num_layers);
    const bool cube = img.type == ps4gnm::ImageType::Cube;
    const bool d3 = img.type == ps4gnm::ImageType::Color3D;
    const bool d1 = img.type == ps4gnm::ImageType::Color1D || img.type == ps4gnm::ImageType::Color1DArray;
    // the view the shader wants must be one the image can give
    const bool ok_view = d3 ? vt == VK_IMAGE_VIEW_TYPE_3D
                        : cube ? (vt == VK_IMAGE_VIEW_TYPE_CUBE || vt == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY || vt == VK_IMAGE_VIEW_TYPE_2D_ARRAY)
                        : d1 ? (vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY || vt == VK_IMAGE_VIEW_TYPE_2D ||
                                vt == VK_IMAGE_VIEW_TYPE_2D_ARRAY)
                             : (vt == VK_IMAGE_VIEW_TYPE_2D || vt == VK_IMAGE_VIEW_TYPE_2D_ARRAY);
    if (!ok_view) {
        g_sv.why = "dummy: view type does not fit the image";
        return DummyView(vt);
    }
    g_sv.why = "texture from guest memory";

    // Debug (traced frame only): write what the shader will sample - the detiled mip 0 of every layer, once per address - as
    // PPMs (RGBA8 shows colour, R8 shows grey; other formats are not written) so a wrong texture is visible by eye.
    if (g_trace_bind && !d3 && !d1) {
        const uint32_t bpe = (fmt == VK_FORMAT_R8G8B8A8_UNORM || fmt == VK_FORMAT_R8G8B8A8_SRGB || fmt == VK_FORMAT_B8G8R8A8_UNORM ||
                              fmt == VK_FORMAT_B8G8R8A8_SRGB) ? 4 : fmt == VK_FORMAT_R8_UNORM ? 1 : 0;
        static std::unordered_set<uint64_t> dumped;
        if (bpe && dumped.insert(((uint64_t)img.address << 8) ^ (uint64_t)fmt).second && dumped.size() <= 160) {
            std::vector<uint8_t> lin((size_t)lay.total_size);
            const size_t avail = (size_t)std::min<uint64_t>(D.g->mem_size - img.address, lay.total_size);
            ps4gnm::DetileSurface(sd, lay, D.g->mem_base + img.address, avail, lin.data(), lin.size(), 0, 1, false);
            const char* dir = getenv("PS4_VK_DUMP_DIR");
            const uint32_t w = img.width, h = img.height;
            const uint32_t step = std::max(1u, w / 512);
            const size_t slice = (size_t)lay.mips[0].pitch * lay.mips[0].height * bpe;
            for (uint32_t l = 0; l < std::min(layers, 6u); ++l) {
                if (lay.mips[0].offset + (l + 1) * slice > lin.size()) break;
                char path[512];
                snprintf(path, sizeof path, "%s/tex_%llx_%ux%u_f%d_l%u.ppm", dir ? dir : "/sdcard/PS4Recomp", (unsigned long long)img.address, w, h,
                         (int)fmt, l);
                if (FILE* f = fopen(path, "wb")) {
                    fprintf(f, "P6\n%u %u\n255\n", w / step, h / step);
                    const bool bgr = fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB;
                    for (uint32_t y = 0; y < h / step; ++y)
                        for (uint32_t x = 0; x < w / step; ++x) {
                            const uint8_t* px = lin.data() + lay.mips[0].offset + l * slice + ((size_t)y * step * lay.mips[0].pitch + (size_t)x * step) * bpe;
                            const uint8_t o[3] = {bpe == 1 ? px[0] : px[bgr ? 2 : 0], bpe == 1 ? px[0] : px[1], bpe == 1 ? px[0] : px[bgr ? 0 : 2]};
                            fwrite(o, 1, 3, f);
                        }
                    fclose(f);
                }
            }
            DLOG("  wrote tex_%llx (%ux%u fmt %d, %u layers) for the traced frame\n", (unsigned long long)img.address, w, h, (int)fmt, layers);
        }
    }

    uint64_t key = FnvT(img.address);
    key = FnvT(img.width, key);
    key = FnvT(img.height, key);
    key = FnvT(img.depth, key);
    key = FnvT(fmt, key);
    key = FnvT(levels, key);
    key = FnvT(layers, key);
    key = FnvT((uint32_t)img.type, key);
    key = FnvT((uint32_t)img.tile_mode, key);
    key = FnvT(img.pitch, key);
    auto& slot = D.texes[key];
    // A texture's guest bytes are checked for changes once per presented frame, not at every draw that samples it:
    // the game does not rewrite a texture between two draws of one frame.
    // Past that, a texture whose cheap sample is unchanged is taken as unchanged until the next full check.
    uint64_t hash, quick = 0;
    bool have_quick = false;
    if (lay.total_size <= kExactHashBytes) {
        // once per presented frame: the rewrites seen so far happen between frames, and dozens of draws bind the same texture
        if (slot && slot->hash_frame == D.presented) {
            hash = slot->hash;
        } else {
            hash = ExactHash(img.address, lay.total_size);
            if (slot) slot->full_frame = D.presented;
        }
    } else if (slot && slot->hash_frame == D.presented) {
        hash = slot->hash;
    } else if (slot) {
        quick = QuickHash(img.address, lay.total_size);
        have_quick = true;
        if (quick == slot->quick && D.presented - slot->full_frame < kFullHashEvery) {
            hash = slot->hash;
        } else {
            hash = SampleHash(img.address, lay.total_size);
            slot->full_frame = D.presented;
        }
        slot->quick = quick;
    } else {
        hash = SampleHash(img.address, lay.total_size);
    }
    if (slot) slot->hash_frame = D.presented;
    uint64_t dec = slot ? slot->dec_epoch : 0;
    if (!slot || slot->seen_epoch != D.storage_epoch) dec = DecodedEpoch(img.address, lay.total_size);
    if (slot) slot->seen_epoch = D.storage_epoch;
    if (slot && (slot->hash != hash || slot->dec_epoch != dec)) {
        // contents changed: a new image; the old one stays for the work already recorded
        Tex* old = slot.release();
        Defer([old] {
            for (auto& v : old->views) vkDestroyImageView(D.vk->device, v.second, nullptr);
            vkDestroyImage(D.vk->device, old->img, nullptr);
            vkFreeMemory(D.vk->device, old->mem, nullptr);
            delete old;
        });
    }
    if (!slot) {
        auto t = std::make_unique<Tex>();
        t->fmt = fmt;
        t->levels = levels;
        t->layers = layers;
        t->hash = hash;
        t->dec_epoch = dec;
        t->seen_epoch = D.storage_epoch;
        t->hash_frame = D.presented;
        t->full_frame = D.presented;
        t->made_frame = D.presented;
        t->quick = have_quick ? quick : QuickHash(img.address, lay.total_size);
        t->bytes = lay.total_size;
        const VkExtent3D ext{img.width, img.height, d3 ? img.depth : 1};
        const uint32_t arr = d3 ? 1 : layers;
        // a 1D texture the shader declares as a 2D image (the translator does) is a 2D image one texel high
        const bool as_1d = d1 && (vt == VK_IMAGE_VIEW_TYPE_1D || vt == VK_IMAGE_VIEW_TYPE_1D_ARRAY);
        if (!CreateImage(d3 ? VK_IMAGE_TYPE_3D : as_1d ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D, fmt, ext, levels, arr,
                         VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                         cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0, &t->img, &t->mem)) {
            D.texes.erase(key);
            return DummyView(vt);
        }
        // detile into the arena's staging memory and copy
        std::vector<uint8_t> lin((size_t)lay.total_size);
        const size_t avail = (size_t)std::min<uint64_t>(D.g->mem_size - img.address, lay.total_size);
        ps4gnm::DetileSurface(sd, lay, D.g->mem_base + img.address, avail, lin.data(), lin.size(), 0, levels, false);
        Slice st;
        if (!CopyBytes(lin.data(), lin.size(), &st)) {
            vkDestroyImage(D.vk->device, t->img, nullptr);
            vkFreeMemory(D.vk->device, t->mem, nullptr);
            D.texes.erase(key);
            NoteSkip(kSkipArena, "texture staging");
            return DummyView(vt);
        }
        VkCommandBuffer cmd = Cmd();
        EndPass(cmd, 3);
        const VkImageAspectFlags asp = AspectOf(fmt);
        ImgBarrier(cmd, t->img, asp, levels, arr, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        std::vector<VkBufferImageCopy> regions;
        const uint32_t bw = img.pixel.block_width ? img.pixel.block_width : 1, bh = img.pixel.block_height ? img.pixel.block_height : 1;
        // A game that decodes its textures on the GPU leaves the block data in storage images, not in guest memory: those
        // levels are copied from the image (same bytes per block and per uint texel), the others from guest memory.
        std::vector<Target*> dec_src(levels, nullptr);
        if (img.pixel.compressed && !d3 && !d1 && !cube && layers == 1)
            for (uint32_t m = 0; m < levels; ++m)
                dec_src[m] = DecodedLevel(img.address + lay.mips[m].offset, (std::max(1u, img.width >> m) + bw - 1) / bw,
                                          (std::max(1u, img.height >> m) + bh - 1) / bh, img.pixel.bytes_per_block);
        for (uint32_t m = 0; m < levels; ++m) {
            if (dec_src[m]) continue;
            VkBufferImageCopy r{};
            r.bufferOffset = st.off + lay.mips[m].offset;
            r.bufferRowLength = lay.mips[m].pitch * bw;
            r.bufferImageHeight = lay.mips[m].height * bh;
            r.imageSubresource = {asp & ~VK_IMAGE_ASPECT_STENCIL_BIT, m, 0, arr};
            r.imageExtent = {std::max(1u, img.width >> m), std::max(1u, img.height >> m), d3 ? std::max(1u, img.depth >> m) : 1};
            regions.push_back(r);
        }
        {
            // a texture made from guest memory that holds nothing yet (and no GPU-decoded level): black until the game fills it
            bool any_dec = false;
            for (Target* d : dec_src) any_dec = any_dec || d;
            bool zero = !any_dec;
            for (size_t i = 0; zero && i + 8 <= lin.size(); i += 8) {
                uint64_t w;
                memcpy(&w, lin.data() + i, 8);
                zero = w == 0;
            }
            if (zero) {
                if (++g_zero_textures <= 24)
                    DLOG("texture 0x%llx %ux%u fmt %d made from guest memory that is all zero\n", (unsigned long long)img.address, img.width,
                         img.height, (int)fmt);
            }
        }
        if (!regions.empty())
            vkCmdCopyBufferToImage(cmd, st.buf, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, (uint32_t)regions.size(), regions.data());
        for (uint32_t m = 0; m < levels && m < 32; ++m)
            if (dec_src[m]) t->dec_mask |= 1u << m;
        uint32_t from_gpu = 0;
        for (uint32_t m = 0; m < levels; ++m) {
            if (!dec_src[m]) continue;
            if (!from_gpu++) Barrier(cmd); // the shader's stores before the copy reads them
            VkImageCopy c{};
            c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, m, 0, 1};
            c.extent = {dec_src[m]->w, dec_src[m]->h, 1}; // in texels of the source: one per block of the texture
            vkCmdCopyImage(cmd, dec_src[m]->img, VK_IMAGE_LAYOUT_GENERAL, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        }
        if (from_gpu) {
            static int logged_dec;
            if (logged_dec++ < 20)
                DLOG("texture 0x%llx %ux%u fmt %d: %u of %u levels copied from the storage images a compute shader wrote\n",
                     (unsigned long long)img.address, img.width, img.height, (int)fmt, from_gpu, levels);
        }
        ImgBarrier(cmd, t->img, asp, levels, arr, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
        {
            uint64_t nzb = 0;
            for (size_t i = 0; i < lin.size(); ++i) nzb += lin[i] != 0;
            static int logged_up;
            if (logged_up++ < 40)
                DLOG("texture 0x%llx %ux%ux%u fmt %d levels %u layers %u tile %u: %llu of %zu detiled bytes non-zero\n",
                     (unsigned long long)img.address, img.width, img.height, img.depth, (int)fmt, levels, layers, (unsigned)img.tile_mode,
                     (unsigned long long)nzb, lin.size());
        }
        D.tex_uploads++;
        {
            static const bool check = getenv("PS4_VK_TEX_CHECK") != nullptr;
            if (check && lay.total_size <= 65536) {
                t->exact = ExactHash(img.address, lay.total_size);
                t->exact_frame = D.presented;
            }
        }
        slot = std::move(t);
    }
    Tex* t = slot.get();
    t->last_use = D.tick;
    if (g_const_target && img.pixel.compressed && !d3 && !d1 && !cube && layers == 1) {
        // Debug (the light and G-buffer draws, once per 120 presents): which levels of this texture come from GPU decodes, and
        // which have guest bytes, now and when it was made
        const uint32_t bw = img.pixel.block_width ? img.pixel.block_width : 1, bh = img.pixel.block_height ? img.pixel.block_height : 1;
        uint32_t dec_now = 0, guest_nz = 0;
        for (uint32_t m = 0; m < levels && m < 32; ++m) {
            if (DecodedLevel(img.address + lay.mips[m].offset, (std::max(1u, img.width >> m) + bw - 1) / bw,
                             (std::max(1u, img.height >> m) + bh - 1) / bh, img.pixel.bytes_per_block))
                dec_now |= 1u << m;
            const uint64_t a = img.address + lay.mips[m].offset;
            const uint64_t n = std::min<uint64_t>((uint64_t)lay.mips[m].pitch * lay.mips[m].height * img.pixel.bytes_per_block, D.g->mem_size - std::min(a, D.g->mem_size));
            bool nz = false;
            for (uint64_t i = 0; !nz && i + 8 <= n; i += 8) {
                uint64_t w;
                memcpy(&w, D.g->mem_base + a + i, 8);
                nz = w != 0;
            }
            if (nz) guest_nz |= 1u << m;
        }
        uint64_t span_nz = 0, span_first = ~0ull, span_last = 0;
        {
            const uint64_t span = std::min<uint64_t>(lay.total_size, D.g->mem_size - std::min(img.address, D.g->mem_size));
            for (uint64_t i = 0; i + 8 <= span; i += 8) {
                uint64_t w;
                memcpy(&w, D.g->mem_base + img.address + i, 8);
                if (w) {
                    span_nz++;
                    span_first = std::min(span_first, i);
                    span_last = i;
                }
            }
        }
        char offs[200];
        int on = 0;
        offs[0] = 0;
        for (uint32_t m = 0; m < levels && m < 12 && on < 170; ++m)
            on += snprintf(offs + on, sizeof offs - on, " +0x%llx", (unsigned long long)lay.mips[m].offset);
        DLOG("  probe texture 0x%llx: of its %llu bytes, %llu words are non-zero in guest memory (first at +0x%llx, last at +0x%llx); level offsets%s\n",
             (unsigned long long)img.address, (unsigned long long)lay.total_size, (unsigned long long)span_nz,
             span_nz ? (unsigned long long)span_first : 0ull, (unsigned long long)span_last, offs);
        DLOG("  probe texture 0x%llx %ux%u fmt %d levels %u: made at frame %llu with GPU-decoded levels 0x%x, GPU-decoded now 0x%x, "
             "guest bytes non-zero in levels 0x%x\n", (unsigned long long)img.address, img.width, img.height, (int)fmt, levels,
             (unsigned long long)t->made_frame, t->dec_mask, dec_now, guest_nz);
    }
    {
        static const bool check = getenv("PS4_VK_TEX_CHECK") != nullptr;
        if (check && t->exact) {
            ++g_tex_checked;
            if (ExactHash(img.address, lay.total_size) != t->exact) {
                ++g_tex_stale;
                static int logged_stale;
                if (logged_stale++ < 300)
                    DLOG("STALE texture 0x%llx %ux%u fmt %d layers %u: the guest bytes differ from the copy uploaded %llu frames ago (draw #%llu, frame %llu)\n",
                         (unsigned long long)img.address, img.width, img.height, (int)fmt, layers,
                         (unsigned long long)(D.presented - t->exact_frame), (unsigned long long)D.drawn + 1, (unsigned long long)D.presented);
            }
        }
    }
    // The levels the descriptor names: BASE_LEVEL..LAST_LEVEL of the guest image. A streaming game keeps the small levels of a texture
    // resident first and points the descriptor at them; level 0 of such a texture holds no data yet, so a view of all levels
    // sampled garbage (white) instead of the resident ones.
    const uint32_t view_base = std::min<uint32_t>(img.base_level, t->levels - 1);
    const uint32_t view_levels = std::max(1u, std::min<uint32_t>(img.NumViewLevels(), t->levels - view_base));
    const uint64_t vkey = (((uint64_t)vt << 40) ^ Fnv(&img.view_swizzle, sizeof(img.view_swizzle)) ^ ((uint64_t)b.is_depth << 60)) ^
                          ((uint64_t)view_base << 48) ^ ((uint64_t)view_levels << 52);
    auto it = t->views.find(vkey);
    if (it == t->views.end()) {
        VkComponentMapping cm{VkFromCompSwizzle(img.view_swizzle.r), VkFromCompSwizzle(img.view_swizzle.g),
                              VkFromCompSwizzle(img.view_swizzle.b), VkFromCompSwizzle(img.view_swizzle.a)};
        const VkImageAspectFlags asp = AspectOf(fmt) & ~VK_IMAGE_ASPECT_STENCIL_BIT;
        const uint32_t vl = (vt == VK_IMAGE_VIEW_TYPE_3D || vt == VK_IMAGE_VIEW_TYPE_2D || vt == VK_IMAGE_VIEW_TYPE_1D) &&
                                    !(vt == VK_IMAGE_VIEW_TYPE_2D && layers > 1 && cube)
                                ? 1
                                : t->layers;
        if (view_base) {
            static int logged_base;
            if (logged_base++ < 30)
                DLOG("texture view of 0x%llx %ux%u fmt %d starts at level %u (%u of %u levels)\n", (unsigned long long)img.address, img.width,
                     img.height, (int)fmt, view_base, view_levels, t->levels);
        }
        VkImageView v = MakeView(t->img, fmt, vt, view_base, view_levels, 0, d3 ? 1 : (vt == VK_IMAGE_VIEW_TYPE_CUBE ? 6 : vl), cm, asp);
        it = t->views.emplace(vkey, v).first;
    }
    return it->second ? it->second : DummyView(vt);
}

// ---- Samplers --------------------------------------------------------------------------------------------

VkSampler GetSampler(const uint32_t ss[4], bool have, bool depth) {
    SamplerDesc sd;
    if (have) ps4gnm::DecodeSampler(ss, &sd);
    std::string key((const char*)ss, have ? 16 : 0);
    key.push_back(have);
    key.push_back(depth);
    auto it = D.samplers.find(key);
    if (it != D.samplers.end()) return it->second;
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    const bool mirror_ok = false; // samplerMirrorClampToEdge is not enabled
    if (have) {
        si.magFilter = sd.mtl_mag_filter == MTLSamplerMinMagFilterLinear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        si.minFilter = sd.mtl_min_filter == MTLSamplerMinMagFilterLinear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        si.mipmapMode = sd.mtl_mip_filter == MTLSamplerMipFilterLinear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.addressModeU = VkFromMtlAddress(sd.mtl_address_s, mirror_ok);
        si.addressModeV = VkFromMtlAddress(sd.mtl_address_t, mirror_ok);
        si.addressModeW = VkFromMtlAddress(sd.mtl_address_r, mirror_ok);
        si.mipLodBias = sd.lod_bias;
        if (sd.max_anisotropy > 1.f && D.vk->features.samplerAnisotropy) {
            si.anisotropyEnable = VK_TRUE;
            si.maxAnisotropy = std::min(sd.max_anisotropy, D.vk->props.limits.maxSamplerAnisotropy);
        }
        si.compareEnable = depth ? VK_TRUE : VK_FALSE;
        si.compareOp = VkFromMtlCompare(sd.mtl_compare);
        si.minLod = sd.min_lod;
        si.maxLod = sd.mtl_mip_filter == MTLSamplerMipFilterNotMipmapped ? sd.min_lod : std::max(sd.min_lod, sd.max_lod);
        si.borderColor = sd.mtl_border_color == MTLSamplerBorderColorOpaqueBlack ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK
                         : sd.mtl_border_color == MTLSamplerBorderColorOpaqueWhite ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                                                                                   : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        si.unnormalizedCoordinates = VK_FALSE;
    } else {
        si.magFilter = si.minFilter = VK_FILTER_LINEAR;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.maxLod = 16.f;
        si.compareEnable = depth ? VK_TRUE : VK_FALSE;
        si.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    }
    VkSampler s = VK_NULL_HANDLE;
    vkCreateSampler(D.vk->device, &si, nullptr, &s);
    D.samplers[key] = s;
    return s;
}

// ---- Render targets --------------------------------------------------------------------------------------

Target* GetTarget(std::unordered_map<uint64_t, std::unique_ptr<Target>>& map, uint64_t addr, VkFormat fmt, uint32_t w, uint32_t h,
                  bool depth, uint32_t samples = 1, bool storage = false, uint32_t layers = 1, bool volume = false) {
    if (!w || !h || fmt == VK_FORMAT_UNDEFINED) return nullptr;
    if (storage && (depth || !FormatOk(fmt, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))) return nullptr;
    if (!storage) layers = 1, volume = false;
    if (layers < 1) layers = 1;
    {
        // the sample count the device can do for this kind of attachment (and sample from a shader)
        const VkSampleCountFlags ok = (depth ? D.vk->props.limits.framebufferDepthSampleCounts
                                             : D.vk->props.limits.framebufferColorSampleCounts) &
                                      (depth ? D.vk->props.limits.sampledImageDepthSampleCounts
                                             : D.vk->props.limits.sampledImageColorSampleCounts);
        if (samples < 1) samples = 1;
        if (samples > 1 && !(ok & samples)) {
            static int logged;
            if (logged++ < 4) DLOG("%u-sample targets are not supported by the device: using 1 sample\n", samples);
            samples = 1;
        }
    }
    auto& slot = map[addr];
    // A mutable-format target is also the one of the twin format (same bytes, other transfer function).
    const bool twin_ok = slot && slot->mutable_fmt && !depth && UnormTwin(slot->fmt) == UnormTwin(fmt);
    if (slot && ((slot->fmt != fmt && !twin_ok) || slot->w != w || slot->h != h || slot->samples != samples || (storage && !slot->storage) || slot->layers != layers || slot->volume != volume)) {
        Target* old = slot.release();
        if (auto di = g_decoded.find(old->addr); di != g_decoded.end() && di->second == old) g_decoded.erase(di);
        if (D.pass_open) EndPass(Cmd(), 4);
        for (auto& c : D.pass_colors) if (c == old) c = nullptr;
        if (D.pass_depth == old) D.pass_depth = nullptr;
        Defer([old] {
            for (auto& v : old->sampled_views) vkDestroyImageView(D.vk->device, v.second, nullptr);
            for (auto& v : old->att_views) vkDestroyImageView(D.vk->device, v.second, nullptr);
            vkDestroyImageView(D.vk->device, old->view, nullptr);
            vkDestroyImage(D.vk->device, old->img, nullptr);
            vkFreeMemory(D.vk->device, old->mem, nullptr);
            if (old->sten_img) vkDestroyImage(D.vk->device, old->sten_img, nullptr);
            if (old->sten_mem) vkFreeMemory(D.vk->device, old->sten_mem, nullptr);
            delete old;
        });
    }
    if (slot) {
        RefreshTargetBase(slot.get());
        return slot.get();
    }
    const VkImageUsageFlags use = (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
                                  VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                  (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
    auto t = std::make_unique<Target>();
    // An 8-bit RGBA/BGRA colour target (not a storage one) can be viewed in the twin format of its bytes.
    static const bool no_twin = getenv("PS4_VK_NO_TWIN_FORMATS") != nullptr;
    const bool mut = !no_twin && !depth && !storage && IsTwinFormat(fmt) && FormatOk(UnormTwin(fmt), VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) &&
                     FormatOk(SrgbTwin(UnormTwin(fmt)), VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT);
    const VkFormat twins[2] = {UnormTwin(fmt), SrgbTwin(UnormTwin(fmt))};
    if (!CreateImage(volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, fmt, {w, h, volume ? layers : 1}, 1, volume ? 1 : layers, use,
                     mut ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0, &t->img, &t->mem, samples,
                     mut ? twins : nullptr, mut ? 2 : 0)) {
        map.erase(addr);
        return nullptr;
    }
    t->mutable_fmt = mut;
    t->fmt = fmt;
    t->w = w;
    t->h = h;
    t->samples = samples;
    t->addr = addr;
    t->depth = depth;
    t->storage = storage;
    t->layers = layers;
    t->volume = volume;
    t->view = MakeView(t->img, fmt, volume ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D, 0, 1, 0, 1, {}, AspectOf(fmt));
    VkCommandBuffer cmd = Cmd();
    EndPass(cmd, 4);
    const VkImageAspectFlags asp = AspectOf(fmt);
    const uint32_t array_layers = volume ? 1 : layers;
    ImgBarrier(cmd, t->img, asp, 1, array_layers, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
    const VkImageSubresourceRange rg{asp, 0, 1, 0, array_layers};
    if (depth) {
        VkClearDepthStencilValue z{1.f, 0};
        vkCmdClearDepthStencilImage(cmd, t->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg);
    } else {
        VkClearColorValue z{};
        vkCmdClearColorImage(cmd, t->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg);
    }
    Barrier(cmd);
    slot = std::move(t);
    RefreshTargetBase(slot.get());
    return slot.get();
}


// ---- Pipelines ---------------------------------------------------------------------------------------------

// A VkPipelineCache kept in a file: compiling a pipeline costs the driver milliseconds, a game makes hundreds of them with every
// new scene (P.T.: about 2 s of stalls per scene change), and the driver can hand the compiled result back when it is asked
// for the same pipeline again, also in the next run. PS4_VK_PIPELINE_CACHE=<file> names the file ("0" turns the cache off);
// on Android the default is vk_pipeline_cache.bin in /sdcard/PS4Recomp. The driver checks the header of what it is given (vendor,
// device, driver version) and drops data that is not its own, so a file from another phone or driver is harmless.
VkPipelineCache g_pcache = VK_NULL_HANDLE;
std::string g_pcache_path;
uint32_t g_pcache_unsaved = 0;
std::chrono::steady_clock::time_point g_pcache_saved = std::chrono::steady_clock::now();
uint64_t g_pipes_made = 0, g_pipe_make_ns = 0, g_pipe_cache_bytes = 0;

VkPipelineCache PipelineCache() {
    static bool tried = false;
    if (tried) return g_pcache;
    tried = true;
    const char* env = getenv("PS4_VK_PIPELINE_CACHE");
    if (env && !strcmp(env, "0")) return g_pcache;
    if (env && *env) g_pcache_path = env;
#ifdef __ANDROID__
    else g_pcache_path = "/sdcard/PS4Recomp/vk_pipeline_cache.bin";
#endif
    std::vector<char> data;
    if (!g_pcache_path.empty()) {
        if (FILE* f = fopen(g_pcache_path.c_str(), "rb")) {
            fseek(f, 0, SEEK_END);
            const long n = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (n > 0) {
                data.resize((size_t)n);
                if (fread(data.data(), 1, data.size(), f) != data.size()) data.clear();
            }
            fclose(f);
        }
    }
    VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    ci.initialDataSize = data.size();
    ci.pInitialData = data.empty() ? nullptr : data.data();
    if (vkCreatePipelineCache(D.vk->device, &ci, nullptr, &g_pcache) != VK_SUCCESS) {
        g_pcache = VK_NULL_HANDLE;
        DLOG("pipeline cache: could not be created\n");
        return g_pcache;
    }
    size_t kept = 0;
    vkGetPipelineCacheData(D.vk->device, g_pcache, &kept, nullptr);
    g_pipe_cache_bytes = kept;
    DLOG("pipeline cache: %s, read %zu bytes from '%s', the driver kept %zu\n", g_pcache ? "created" : "none", data.size(),
         g_pcache_path.c_str(), kept);
    return g_pcache;
}

// Writes the cache to its file: after a few new pipelines, at most every 15 s (force: now, at shutdown). Through a temporary
// file and a rename, so that a run that dies in the middle of the write leaves the old file whole.
void SavePipelineCache(bool force) {
    if (!g_pcache || g_pcache_path.empty() || !g_pcache_unsaved) return;
    const auto now = std::chrono::steady_clock::now();
    if (!force && (g_pcache_unsaved < 8 || now - g_pcache_saved < std::chrono::seconds(15))) return;
    g_pcache_saved = now;
    size_t n = 0;
    if (vkGetPipelineCacheData(D.vk->device, g_pcache, &n, nullptr) != VK_SUCCESS || !n) return;
    std::vector<char> d(n);
    if (vkGetPipelineCacheData(D.vk->device, g_pcache, &n, d.data()) < VK_SUCCESS) return;
    const std::string tmp = g_pcache_path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) {
        static int logged;
        if (logged++ < 3) DLOG("pipeline cache: cannot write '%s'\n", tmp.c_str());
        return;
    }
    const bool ok = fwrite(d.data(), 1, n, f) == n;
    fclose(f);
    if (ok && rename(tmp.c_str(), g_pcache_path.c_str()) == 0) {
        g_pcache_unsaved = 0;
        g_pipe_cache_bytes = n;
    }
}

VkDescriptorSetLayout EmptyLayout() {
    static VkDescriptorSetLayout l = VK_NULL_HANDLE;
    if (!l) {
        VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        vkCreateDescriptorSetLayout(D.vk->device, &ci, nullptr, &l);
    }
    return l;
}

VkPipelineLayout GetPipelineLayout(VkDescriptorSetLayout vs, VkDescriptorSetLayout ps) {
    auto key = std::make_pair(vs, ps);
    auto it = D.playouts.find(key);
    if (it != D.playouts.end()) return it->second;
    VkDescriptorSetLayout sets[2] = {vs, ps};
    VkPipelineLayoutCreateInfo pi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pi.setLayoutCount = 2;
    pi.pSetLayouts = sets;
    VkPipelineLayout l = VK_NULL_HANDLE;
    vkCreatePipelineLayout(D.vk->device, &pi, nullptr, &l);
    D.playouts[key] = l;
    return l;
}

struct VtxAttr {
    uint32_t location, binding;
    VkFormat fmt;
    uint32_t stride;
    bool instance;
};

struct PipeDesc {
    Shader *vs = nullptr, *ps = nullptr;
    VkPrimitiveTopology topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    std::vector<VtxAttr> attrs;
    VkFormat color[8] = {};
    VkFormat depth = VK_FORMAT_UNDEFINED;
    uint32_t samples = 1;
    const RenderState* rs = nullptr;
    VkShaderModule rect_gs = VK_NULL_HANDLE; // RectList: geometry shader stage between the vertex and the fragment shader
};

template <class T> void Put(std::string& k, const T& v) { k.append((const char*)&v, sizeof(v)); }

VkPipeline GetPipeline(const PipeDesc& pd, VkPipelineLayout layout) {
    const RenderState& rs = *pd.rs;
    std::string key;
    Put(key, pd.vs);
    Put(key, pd.ps);
    Put(key, pd.topo);
    Put(key, pd.rect_gs);
    for (const auto& a : pd.attrs) {
        Put(key, a.location);
        Put(key, a.binding);
        Put(key, a.fmt);
        Put(key, a.stride);
        Put(key, a.instance);
    }
    for (int i = 0; i < 8; ++i) {
        Put(key, pd.color[i]);
        const auto& b = rs.blend[i];
        Put(key, b.enable);
        Put(key, b.src_rgb);
        Put(key, b.dst_rgb);
        Put(key, b.op_rgb);
        Put(key, b.src_alpha);
        Put(key, b.dst_alpha);
        Put(key, b.op_alpha);
        Put(key, b.write_mask);
    }
    Put(key, pd.depth);
    Put(key, pd.samples);
    const auto& ds = rs.ds;
    Put(key, ds.depth_test);
    Put(key, ds.depth_write);
    Put(key, ds.depth_compare);
    Put(key, ds.stencil_test);
    for (const auto* f : {&ds.front, &ds.back}) {
        Put(key, f->compare);
        Put(key, f->fail);
        Put(key, f->depth_fail);
        Put(key, f->pass);
    }
    Put(key, rs.raster.cull_mode);
    Put(key, rs.raster.winding);
    Put(key, (bool)(!rs.raster.clip_disabled && rs.viewports[0].height < 0));
    Put(key, rs.raster.fill_mode);
    Put(key, rs.raster.depth_clip);
    Put(key, rs.raster.depth_bias);
    Put(key, rs.raster.rasterizer_discard);
    auto it = D.pipes.find(key);
    if (it != D.pipes.end()) return it->second;

    VkPipelineShaderStageCreateInfo stages[3] = {};
    uint32_t ns = 0;
    stages[ns] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stages[ns].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[ns].module = pd.vs->mod;
    stages[ns].pName = pd.vs->entry.c_str();
    ns++;
    if (pd.rect_gs) {
        stages[ns] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        stages[ns].stage = VK_SHADER_STAGE_GEOMETRY_BIT;
        stages[ns].module = pd.rect_gs;
        stages[ns].pName = "main";
        ns++;
    }
    if (pd.ps) {
        stages[ns] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        stages[ns].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[ns].module = pd.ps->mod;
        stages[ns].pName = pd.ps->entry.c_str();
        ns++;
    }
    std::vector<VkVertexInputBindingDescription> binds;
    std::vector<VkVertexInputAttributeDescription> attrs;
    for (const auto& a : pd.attrs) {
        binds.push_back({a.binding, a.stride, a.instance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX});
        attrs.push_back({a.location, a.binding, a.fmt, 0});
    }
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = (uint32_t)binds.size();
    vi.pVertexBindingDescriptions = binds.data();
    vi.vertexAttributeDescriptionCount = (uint32_t)attrs.size();
    vi.pVertexAttributeDescriptions = attrs.data();
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = pd.topo;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rz{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rz.depthClampEnable = !rs.raster.depth_clip && D.vk->features.depthClamp ? VK_TRUE : VK_FALSE;
    rz.rasterizerDiscardEnable = rs.raster.rasterizer_discard ? VK_TRUE : VK_FALSE;
    rz.polygonMode = rs.raster.fill_mode == MTLTriangleFillModeLines && D.vk->features.fillModeNonSolid ? VK_POLYGON_MODE_LINE
                                                                                                       : VK_POLYGON_MODE_FILL;
    rz.cullMode = rs.raster.cull_mode == MTLCullModeFront ? VK_CULL_MODE_FRONT_BIT
                  : rs.raster.cull_mode == MTLCullModeBack ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    if (pd.rect_gs) rz.cullMode = VK_CULL_MODE_NONE; // a rectangle is never culled
    // The decoder gives the winding Metal needs: Metal's viewport cannot have a negative height, so for a guest viewport with a
    // positive y scale (a negative height here) it exchanges the sense of the face (outside the clip-disabled screen-space case).
    // This renderer's viewport is negated instead (see DrawImpl) and puts every vertex exactly where the guest's does, so the guest's
    // own FACE bit applies unchanged in Vulkan's framebuffer coordinates: undo that exchange. Draws whose guest viewport has a
    // negative y scale were culled the wrong way round before (P.T.'s whole fullscreen post chain, drawn with back-face culling,
    // rasterised 0 fragments).
    const ps4gnm::Viewport& vp0 = rs.viewports[0];
    const bool metal_swapped = !rs.raster.clip_disabled && vp0.height < 0;
    const bool guest_cw = (rs.raster.winding == MTLWindingClockwise) != metal_swapped;
    rz.frontFace = guest_cw ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    if (!metal_swapped && rz.cullMode != VK_CULL_MODE_NONE) {
        // Draws on the path whose face sense changed (negative y scale, or clip disabled) while culling: logged per new pipeline.
        static int changed_logged = 0;
        if (changed_logged++ < 32)
            fprintf(stderr, "[gnm-vk] cull on the changed path: new pipeline, clip_disabled %d, cull %s, topo %d\n",
                    (int)rs.raster.clip_disabled,
                    rz.cullMode == VK_CULL_MODE_BACK_BIT ? "back" : "front", (int)pd.topo);
    }
    rz.depthBiasEnable = rs.raster.depth_bias ? VK_TRUE : VK_FALSE;
    rz.lineWidth = 1.f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = (VkSampleCountFlagBits)pd.samples;
    VkPipelineDepthStencilStateCreateInfo dsi{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dsi.depthTestEnable = ds.depth_test ? VK_TRUE : VK_FALSE;
    dsi.depthWriteEnable = ds.depth_test && ds.depth_write ? VK_TRUE : VK_FALSE;
    dsi.depthCompareOp = VkFromMtlCompare(ds.depth_compare);
    dsi.stencilTestEnable = ds.stencil_test ? VK_TRUE : VK_FALSE;
    auto face = [](const ps4gnm::StencilFace& f) {
        VkStencilOpState s{};
        s.failOp = VkFromMtlStencilOp(f.fail);
        s.depthFailOp = VkFromMtlStencilOp(f.depth_fail);
        s.passOp = VkFromMtlStencilOp(f.pass);
        s.compareOp = VkFromMtlCompare(f.compare);
        return s;
    };
    dsi.front = face(ds.front);
    dsi.back = face(ds.back);
    dsi.maxDepthBounds = 1.f;
    VkPipelineColorBlendAttachmentState cba[8] = {};
    uint32_t nc = 0;
    for (uint32_t i = 0; i < 8; ++i) {
        if (pd.color[i] != VK_FORMAT_UNDEFINED) nc = i + 1;
        const auto& b = rs.blend[i];
        cba[i].blendEnable = b.enable && !b.unsupported ? VK_TRUE : VK_FALSE;
        cba[i].srcColorBlendFactor = VkFromMtlBlendFactor(b.src_rgb);
        cba[i].dstColorBlendFactor = VkFromMtlBlendFactor(b.dst_rgb);
        cba[i].colorBlendOp = VkFromMtlBlendOp(b.op_rgb);
        cba[i].srcAlphaBlendFactor = VkFromMtlBlendFactor(b.src_alpha);
        cba[i].dstAlphaBlendFactor = VkFromMtlBlendFactor(b.dst_alpha);
        cba[i].alphaBlendOp = VkFromMtlBlendOp(b.op_alpha);
        cba[i].colorWriteMask = VkFromMtlWriteMask(b.write_mask);
        if (!D.vk->features.dualSrcBlend && cba[i].blendEnable &&
            (cba[i].srcColorBlendFactor >= VK_BLEND_FACTOR_SRC1_COLOR || cba[i].dstColorBlendFactor >= VK_BLEND_FACTOR_SRC1_COLOR ||
             cba[i].srcAlphaBlendFactor >= VK_BLEND_FACTOR_SRC1_COLOR || cba[i].dstAlphaBlendFactor >= VK_BLEND_FACTOR_SRC1_COLOR))
            cba[i].blendEnable = VK_FALSE;
    }
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = nc;
    cb.pAttachments = cba;
    const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                                  VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
                                  VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    VkPipelineDynamicStateCreateInfo dys{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dys.dynamicStateCount = sizeof(dyn) / sizeof(dyn[0]);
    dys.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfoKHR ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR};
    ri.colorAttachmentCount = nc;
    ri.pColorAttachmentFormats = pd.color;
    ri.depthAttachmentFormat = IsDepthFormat(pd.depth) ? pd.depth : VK_FORMAT_UNDEFINED;
    ri.stencilAttachmentFormat = HasStencil(pd.depth) ? pd.depth : VK_FORMAT_UNDEFINED;
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gi.pNext = &ri;
    gi.stageCount = ns;
    gi.pStages = stages;
    gi.pVertexInputState = &vi;
    gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp;
    gi.pRasterizationState = &rz;
    gi.pMultisampleState = &ms;
    gi.pDepthStencilState = &dsi;
    gi.pColorBlendState = &cb;
    gi.pDynamicState = &dys;
    gi.layout = layout;
    VkPipeline p = VK_NULL_HANDLE;
    const auto t_make = std::chrono::steady_clock::now();
    const VkResult r = vkCreateGraphicsPipelines(D.vk->device, PipelineCache(), 1, &gi, nullptr, &p);
    g_pipe_make_ns += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t_make).count();
    g_pipes_made++;
    g_pcache_unsaved++;
    SavePipelineCache(false);
    if (r != VK_SUCCESS) {
        static int logged;
        if (logged++ < 8) DLOG("vkCreateGraphicsPipelines failed: VkResult %d\n", (int)r);
        p = VK_NULL_HANDLE;
    }
    {
        // What the first pipelines of a run are made of: the blend and depth state per colour target.
        static int logged_p;
        if (logged_p++ < 120) {
            std::string desc;
            char tmp[160];
            for (uint32_t i = 0; i < nc; ++i) {
                snprintf(tmp, sizeof(tmp), " [rt%u fmt %d blend %d%s src %u/%u dst %u/%u op %u/%u mask 0x%x]", i, (int)pd.color[i],
                         (int)cba[i].blendEnable, rs.blend[i].unsupported ? " UNSUPPORTED" : "", (unsigned)rs.blend[i].src_rgb,
                         (unsigned)rs.blend[i].src_alpha, (unsigned)rs.blend[i].dst_rgb, (unsigned)rs.blend[i].dst_alpha,
                         (unsigned)rs.blend[i].op_rgb, (unsigned)rs.blend[i].op_alpha, (unsigned)rs.blend[i].write_mask);
                desc += tmp;
            }
            DLOG("pipeline %s: topo %d depth fmt %d test %d write %d cmp %u%s%s\n", p ? "ok" : "FAILED", (int)pd.topo, (int)pd.depth,
                 (int)ds.depth_test, (int)ds.depth_write, (unsigned)ds.depth_compare, desc.c_str(), "");
        }
    }
    D.pipes[key] = p;
    return p;
}

// ---- Binding a stage's resources -------------------------------------------------------------------------------

constexpr uint32_t kMaxSampledTargets = 16;

// A guest buffer a compute shader writes: the shader works on a copy, and what it changed goes back to guest memory.
struct WriteBack {
    uint64_t guest = 0;
    uint64_t bytes = 0;
    uint8_t* host = nullptr;
    std::vector<uint8_t> before;
};

// The snapshots of written buffers are recycled: a fresh vector of some megabytes per dispatch costs page faults and clearing.
std::vector<std::vector<uint8_t>> g_before_pool;
void TakeBeforeBuffer(std::vector<uint8_t>* v) {
    if (g_before_pool.empty()) return;
    *v = std::move(g_before_pool.back());
    g_before_pool.pop_back();
}
void GiveBackBeforeBuffer(std::vector<uint8_t>* v) {
    if (g_before_pool.size() < 8 && v->capacity() <= (16u << 20)) g_before_pool.push_back(std::move(*v));
}

struct StageOut {
    std::vector<WriteBack> write_back;
    VkDescriptorSet set = VK_NULL_HANDLE;
    bool samples_target = false;
    Target* sampled[kMaxSampledTargets] = {}; // the render targets this stage samples
    uint32_t n_sampled = 0;
};

gcn_push_data MakePush(const uint32_t* regs) {
    gcn_push_data p{};
    auto f = [&](uint32_t r) { float v; memcpy(&v, &regs[r], 4); return v; };
    const uint32_t vte = regs[0xA206];
    p.xscale = (vte & 1) ? f(0xA10F) : 1.f;
    p.xoffset = (vte & 2) ? f(0xA110) : 0.f;
    p.yscale = (vte & 4) ? f(0xA111) : 1.f;
    p.yoffset = (vte & 8) ? f(0xA112) : 0.f;
    const uint32_t mm = regs[0xA281];
    const float lo = float(mm & 0xffff) / 8.f, hi = float(mm >> 16) / 8.f;
    p.point_size = std::min(std::max(float(regs[0xA280] >> 16) / 8.f, lo), hi);
    p.object_id = regs[0xC248];
    return p;
}

// Writes the descriptor set of one stage. false: the draw cannot be made (reason noted).
bool BindStage(Shader* s, const uint32_t ud[16], const uint32_t* regs, StageOut* out, bool compute = false) {
    std::vector<uint32_t> flat(std::max<uint32_t>(s->info.flatbuf_size_dw, 16));
    {
        ProfScope prof(kProfFlat);
        gcn_shader_build_flatbuf(s->sh, ud, ReadGuest, nullptr, flat.data(), flat.size());
    }
    gcn_push_data push = MakePush(regs);

    std::vector<VkDescriptorBufferInfo> binfo;
    std::vector<VkDescriptorImageInfo> iinfo;
    binfo.reserve(s->bufs.size() + 1);
    size_t total_imgs = 0;
    for (const auto& im : s->imgs) total_imgs += std::max(1u, im.num_bindings);
    iinfo.reserve(total_imgs + s->smps.size());
    std::vector<VkWriteDescriptorSet> writes;
    writes.reserve(s->bufs.size() + s->imgs.size() + s->smps.size() + 1);

    {
        ProfScope prof(kProfSetAlloc);
        out->set = AllocSet(s->dsl);
    }
    if (!out->set) {
        NoteSkip(kSkipBind, "descriptor set", s->code_addr);
        return false;
    }
    auto add_buf = [&](uint32_t binding, const Slice& sl) {
        binfo.push_back({sl.buf, sl.off, sl.size});
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = out->set;
        w.dstBinding = binding;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &binfo.back();
        writes.push_back(w);
    };
    for (uint32_t i = 0; i < s->bufs.size(); ++i) {
        const gcn_buffer_binding& b = s->bufs[i];
        Slice sl;
        uint32_t size_bytes = 0;
        bool ok = true;
        switch (b.type) {
        case GCN_BUFFER_FLATBUF:
            ok = CopyBytes(flat.data(), flat.size() * 4, &sl);
            size_bytes = (uint32_t)(flat.size() * 4);
            break;
        case GCN_BUFFER_GUEST: {
            uint32_t v[4] = {};
            const bool valid = gcn_shader_fetch_buffer_sharp(s->sh, i, flat.data(), s->code_addr, v);
            BufferDesc bd;
            if (valid && ps4gnm::DecodeBuffer(v, &bd) && bd.valid && bd.size) {
                size_bytes = bd.size;
                ok = CopyGuest(bd.address, bd.size, 16, &sl);
                if (ok && (g_trace_bind || g_const_target) && !compute) {
                    // Debug (traced frame): the first 16 dwords of every guest buffer the draw reads, as floats.
                    const float* f = (const float*)sl.host;
                    const uint32_t n = std::min<uint32_t>(bd.size, g_const_target ? 128 : 64) / 4;
                    char txt[900];
                    int o = snprintf(txt, sizeof txt, "  %sbuffer %u: 0x%llx size %u:", g_const_target ? "light draw constants, " : "", i, (unsigned long long)bd.address, bd.size);
                    for (uint32_t k = 0; k < n && o < (int)sizeof txt - 16; ++k) o += snprintf(txt + o, sizeof txt - o, " %.3g", f[k]);
                    DLOG("%s\n", txt);
                }
                if (ok && b.is_written && compute && D.g && bd.address < D.g->mem_size) {
                    WriteBack wb;
                    wb.guest = bd.address;
                    wb.bytes = std::min<uint64_t>({(uint64_t)bd.size, (uint64_t)kMaxBufferCopy, D.g->mem_size - bd.address});
                    if (bd.address >= 0xb0000000ull && bd.address < 0xc0000000ull) {
                        static int logged_wbh;
                        if (logged_wbh++ < 60)
                            DLOG("compute shader 0x%llx writes guest buffer 0x%llx, %u bytes\n", (unsigned long long)s->code_addr,
                                 (unsigned long long)bd.address, bd.size);
                    }
                    wb.host = sl.host;
                    TakeBeforeBuffer(&wb.before);
                    wb.before.assign(sl.host, sl.host + wb.bytes);
                    out->write_back.push_back(std::move(wb));
                }
            } else {
                ok = CopyBytes(nullptr == nullptr ? (const void*)"\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0" : nullptr, 16, &sl);
            }
            if (b.is_written && !compute) NoteSkip(kSkipStorage, "buffer write ignored (draw continues)", s->code_addr), D.skipped[kSkipStorage]--;
            break;
        }
        case GCN_BUFFER_CLIP_PLANES: {
            float planes[24];
            memcpy(planes, &regs[0xA16F], sizeof(planes));
            ok = CopyBytes(planes, sizeof(planes), &sl);
            size_bytes = sizeof(planes);
            break;
        }
        case GCN_BUFFER_GDS:
            ok = CopyBytes(Gds(), 0x10000, &sl);
            size_bytes = 0x10000;
            break;
        default:
            NoteSkip(kSkipGuestMem, "buffer kind not supported in draws", s->code_addr);
            return false;
        }
        if (!ok) {
            NoteSkip(kSkipArena, "buffer", s->code_addr);
            return false;
        }
        if (b.buffer_slot < GCN_MAX_BUFFERS) push.buf_sizes[b.buffer_slot] = size_bytes;
        add_buf(b.spirv_binding, sl);
    }
    for (uint32_t i = 0; i < s->imgs.size(); ++i) {
        const gcn_image_binding& b = s->imgs[i];
        if (b.is_storage && !compute) {
            NoteSkip(kSkipStorage, "storage image", s->code_addr);
            return false;
        }
        uint32_t ts[8] = {};
        VkImageView v;
        bool tgt = false;
        Target* which = nullptr;
        if (b.is_storage) {
            // A compute shader's output image: a render-target-like image at the T#'s address, so that the draws
            // that sample that address read what the shader wrote.
            // 2D, 2D array, cube (6 layers per cube, declared as an arrayed 2D image by the recompiler) and 3D images are
            // supported; the view covers every layer.
            ImageDesc img;
            if (!gcn_shader_fetch_image_sharp(s->sh, i, flat.data(), ts) || !ps4gnm::DecodeImage(ts, 8, &img) || !img.valid ||
                img.address == 0 || img.num_samples != 1) {
                NoteSkip(kSkipStorage, "storage image: no valid T#", s->code_addr);
                return false;
            }
            {
                // Debug: the storage images the compute shaders write, as the T# describes them (before one level is picked)
                static int logged_si, logged_hi;
                static std::unordered_set<uint64_t> seen_si;
                const bool hi = img.address >= 0xb0000000ull && img.address < 0xc0000000ull;
                if ((hi ? logged_hi < 150 : logged_si < 20) && seen_si.insert(img.address ^ ((uint64_t)img.num_levels << 56) ^ ((uint64_t)img.base_level << 52)).second) {
                    (hi ? logged_hi : logged_si)++;
                    DLOG("compute storage image %d: 0x%llx %ux%u type %u tile %u levels %u (base %u last %u) layers %u pitch %u fmt %d, shader 0x%llx\n",
                         (int)b.spirv_binding, (unsigned long long)img.address, img.width, img.height, (unsigned)img.type, (unsigned)img.tile_mode,
                         img.num_levels, img.base_level, img.last_level, img.num_layers, img.pitch,
                         (int)VkFromMtlPixelFormat(img.pixel.mtl_format), (unsigned long long)s->code_addr);
                }
            }
            ps4gnm::SelectMipLevel(&img);
            using IT = ps4gnm::ImageType;
            const bool vol = img.type == IT::Color3D;
            uint32_t layers = 1;
            if (vol) layers = std::max(1u, img.depth);
            else if (img.type == IT::Cube || img.type == IT::Color2DArray) layers = std::max(1u, img.num_layers);
            else if (img.type != IT::Color2D) {
                NoteSkip(kSkipStorage, "storage image kind", (uint64_t)img.type);
                return false;
            }
            const VkFormat sfmt = VkFromMtlPixelFormat(img.pixel.mtl_format);
            Target* t = GetTarget(D.colors, img.address, sfmt, img.width, img.height, false, 1, true, layers, vol);
            if (!t) {
                NoteSkip(kSkipStorage, "storage image target", s->code_addr);
                return false;
            }
            t->last_use = D.tick;
            t->gpu_wrote = true;
            g_decoded[t->addr] = t;
            g_decoded_max_bytes = std::max<uint64_t>(g_decoded_max_bytes, 16ull * t->w * t->h);
            t->write_epoch = ++D.storage_epoch;
            VkImageView sv = t->view;
            if (t->layers > 1 && !t->volume) {
                const uint64_t key = (1ull << 63) | ((uint64_t)ViewTypeOf(b.view_type, b.is_array) << 32);
                auto it = t->sampled_views.find(key);
                if (it == t->sampled_views.end())
                    it = t->sampled_views.emplace(key, MakeView(t->img, t->fmt, ViewTypeOf(b.view_type, b.is_array), 0, 1, 0, t->layers, {},
                                                               VK_IMAGE_ASPECT_COLOR_BIT)).first;
                sv = it->second;
            }
            if (!sv) {
                NoteSkip(kSkipStorage, "storage image view", s->code_addr);
                return false;
            }
            const uint32_t nb = std::max(1u, b.num_bindings);
            const size_t first = iinfo.size();
            for (uint32_t k = 0; k < nb; ++k) iinfo.push_back({VK_NULL_HANDLE, sv, VK_IMAGE_LAYOUT_GENERAL});
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = out->set;
            w.dstBinding = b.spirv_binding;
            w.descriptorCount = nb;
            w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            w.pImageInfo = &iinfo[first];
            writes.push_back(w);
            continue;
        }
        if (gcn_shader_fetch_image_sharp(s->sh, i, flat.data(), ts))
            {
                ProfScope prof(kProfSampled);
                v = SampledView(b, ts, &tgt, &which);
            }
        else
            v = DummyView(ViewTypeOf(b.view_type, b.is_array));
        if (!v) {
            NoteSkip(kSkipBind, "image view", s->code_addr);
            return false;
        }
        out->samples_target |= tgt;
        if (tgt && which && out->n_sampled < kMaxSampledTargets) out->sampled[out->n_sampled++] = which;
        const uint32_t n = std::max(1u, b.num_bindings);
        const size_t first = iinfo.size();
        for (uint32_t k = 0; k < n; ++k) iinfo.push_back({VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL});
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = out->set;
        w.dstBinding = b.spirv_binding;
        w.descriptorCount = n;
        w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        w.pImageInfo = &iinfo[first];
        writes.push_back(w);
    }
    for (uint32_t i = 0; i < s->smps.size(); ++i) {
        const gcn_sampler_binding& b = s->smps[i];
        uint32_t ss[4] = {};
        const bool have = gcn_shader_fetch_sampler_sharp(s->sh, i, flat.data(), ss);
        VkSampler smp;
        {
            ProfScope prof(kProfSamplerGet);
            smp = GetSampler(ss, have, b.is_depth);
        }
        iinfo.push_back({smp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED});
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = out->set;
        w.dstBinding = b.spirv_binding;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        w.pImageInfo = &iinfo.back();
        writes.push_back(w);
    }
    if (s->has_push) {
        Slice sl;
        ProfScope prof(kProfPush);
        if (!CopyBytes(&push, sizeof(push), &sl)) return false;
        add_buf(s->push_binding, sl);
    }
    {
        ProfScope prof(kProfSetUpdate);
        vkUpdateDescriptorSets(D.vk->device, (uint32_t)writes.size(), writes.data(), 0, nullptr);
    }
    return true;
}

// ---- Draw -----------------------------------------------------------------------------------------------------

bool SetupDraw(GuestContext* ctx) {
    if (D.inited) return D.ok;
    D.inited = true;
    D.vk = Vk();
    D.g = ctx;
    if (!D.vk || !D.vk->dynamic_rendering) {
        DLOG("draws disabled: %s\n", D.vk ? "the device has no dynamic rendering" : "no Vulkan device");
        return false;
    }
    gcn_profile_default_metal(&D.profile);
    D.profile.supports_expanded_vertex_params = false;
    D.profile.needs_sampler_lod_bias = false;
    gcn_set_image_address_check([](void*, uint64_t a) { return a >= 0x10000 && a < D.g->mem_size; }, nullptr);
    const VkDeviceSize one = 256;
    (void)one;
    D.ok = true;
    DLOG("draw path on: %s\n", D.vk->props.deviceName);
    return true;
}

std::vector<uint32_t> ExpandIndices(const std::vector<uint32_t>& src, ps4gnm::PrimitiveType p, VkPrimitiveTopology* topo, bool* ok) {
    std::vector<uint32_t> o;
    *ok = true;
    using P = ps4gnm::PrimitiveType;
    if (p == P::QuadList) {
        *topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        for (size_t q = 0; q + 4 <= src.size(); q += 4) {
            const uint32_t a = src[q], b = src[q + 1], c = src[q + 2], d = src[q + 3];
            o.insert(o.end(), {a, b, c, a, c, d});
        }
    } else if (p == P::TriangleFan || p == P::Polygon) {
        *topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        for (size_t i = 1; i + 1 < src.size(); ++i) o.insert(o.end(), {src[0], src[i], src[i + 1]});
    } else if (p == P::RectList) {
        *topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        o.assign(src.begin(), src.begin() + (ptrdiff_t)(src.size() / 3 * 3));
    } else if (p == P::LineLoop) {
        *topo = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
        o = src;
        if (!src.empty()) o.push_back(src[0]);
    } else {
        *ok = false;
    }
    return o;
}

} // namespace

void OnBeforeSubmit(VkCommandBuffer cmd) {
    if (D.pass_open && D.vk) {
        g_end_why[0]++;
        D.vk->cmd_end_rendering(cmd);
        D.pass_open = false;
        D.pass_key.clear();
    }
}

// Translates the compute program of a dispatch that is being skipped and logs what it reads and writes, so that
// the compute passes that matter can be implemented in the order they matter.
void DescribeDispatch(GuestContext* ctx, const uint32_t* regs) {
    if (!SetupDraw(ctx)) return;
    gcn_runtime_info rt{};
    uint64_t addr = 0;
    uint32_t ud[16] = {};
    if (!gcn_runtime_info_from_regs(regs, 0x10000, GCN_HW_CS, GCN_SW_COMPUTE, &D.profile, &rt) ||
        !gcn_stage_from_regs(regs, 0x10000, GCN_HW_CS, &addr, ud)) {
        DLOG("compute program: registers not readable\n");
        return;
    }
    Shader* sh = GetShader(GCN_HW_CS, GCN_SW_COMPUTE, rt, addr, ud);
    if (!sh) {
        DLOG("compute program 0x%llx did not translate\n", (unsigned long long)addr);
        return;
    }
    DLOG("compute program 0x%llx: group %ux%ux%u, LDS %u bytes, %zu buffers, %zu images, %zu samplers, user data %08x %08x %08x %08x, %s%s\n",
         (unsigned long long)addr, rt.cs.workgroup_size[0], rt.cs.workgroup_size[1], rt.cs.workgroup_size[2], rt.cs.shared_memory_size,
         sh->bufs.size(), sh->imgs.size(), sh->smps.size(), ud[0], ud[1], ud[2], ud[3], sh->usable ? "translated" : "not usable: ", sh->usable ? "" : sh->why);
    for (const auto& b : sh->bufs)
        DLOG("  buffer slot %u type %u read %d written %d formatted %d\n", b.buffer_slot, b.type, (int)b.is_read, (int)b.is_written,
             (int)b.is_formatted);
    for (const auto& i : sh->imgs)
        DLOG("  image binding %u view type %u storage %d depth %d atomic %d\n", i.spirv_binding, i.view_type, (int)i.is_storage, (int)i.is_depth,
             (int)i.is_atomic);
}

VkPipeline GetComputePipeline(Shader* cs, VkPipelineLayout layout) {
    static std::unordered_map<Shader*, VkPipeline> cache;
    auto it = cache.find(cs);
    if (it != cache.end()) return it->second;
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = cs->mod;
    ci.stage.pName = cs->entry.c_str();
    ci.layout = layout;
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateComputePipelines(D.vk->device, PipelineCache(), 1, &ci, nullptr, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    g_pcache_unsaved++;
    cache[cs] = p;
    return p;
}

// A compute dispatch of the graphics queue: reads sampled images and constant buffers, writes a storage image
// (which the draws after it sample). false: not implemented for this program (the caller notes the skip).
// The guest filled [addr, addr + size) (a CP DMA fill, or a compute shader that only stores): when that is the CMASK of a target
// the renderer draws into, the target's next draw clears it.
// A fill that covers a whole colour target the renderer keeps on the GPU is that target being cleared (a game that clears its
// scene buffers with a compute shader or a DMA fill): the GPU image gets the same clear, in order with the draws around it.
// word0 and word1 are the first 8 bytes of what the guest wrote.
static void ClearTargetByFill(uint64_t addr, uint64_t size, uint32_t word0, uint32_t word1) {
    // The HTILE of a depth target: the guest filling it is the depth buffer being cleared (a fast clear), whatever the draws
    // that follow do with depth tests.
    if (auto hit = D.htiles.find(addr); hit != D.htiles.end()) {
        auto dit = D.depths.find(hit->second.z);
        Target* d = dit == D.depths.end() ? nullptr : dit->second.get();
        if (d && d->img && d->samples >= 1) {
            VkCommandBuffer cmd = Cmd();
            if (cmd) {
                EndPass(cmd, 10);
                const VkImageSubresourceRange rg{AspectOf(d->fmt), 0, 1, 0, 1};
                VkClearDepthStencilValue z{hit->second.depth, hit->second.stencil};
                vkCmdClearDepthStencilImage(cmd, d->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg);
                Barrier(cmd);
                d->touched = ++D.depth_epoch;
                D.htile_clears++;
            }
        }
        return;
    }
    auto it = D.colors.find(addr);
    if (it == D.colors.end()) return;
    Target* t = it->second.get();
    if (!t || t->depth || t->samples != 1 || t->layers != 1 || t->volume || !t->img) return;
    const uint32_t bpp = TargetBytesPerPixel(t->fmt);
    if (!bpp || size < (uint64_t)t->w * t->h * bpp) return;
    VkClearColorValue cv{};
    if (!ps4vkclear::ClearColorFor(t->fmt, word0, word1, &cv)) return;
    VkCommandBuffer cmd = Cmd();
    if (!cmd) return;
    EndPass(cmd, 10);
    const VkImageSubresourceRange rg{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, t->img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &rg);
    Barrier(cmd);
    D.fill_clears++;
    static int logged;
    if (logged++ < 12)
        DLOG("guest fill over target 0x%llx %ux%u (VkFormat %d): cleared to words 0x%08x 0x%08x\n", (unsigned long long)addr, t->w, t->h,
             (int)t->fmt, word0, word1);
}

void NoteGuestFill(uint64_t addr, uint64_t size, uint32_t word0, uint32_t word1) {
    D.meta_fills++;
    auto it = D.meta.find(addr);
    static int logged;
    if (logged++ < 24)
        DLOG("guest fill 0x%llx, %llu bytes: %s\n", (unsigned long long)addr, (unsigned long long)size,
             it != D.meta.end() ? "a CMASK, fast clear armed" : "not a known CMASK");
    ClearTargetByFill(addr, size, word0, word1);
    if (it == D.meta.end()) return;
    it->second = true;
    D.meta_armed++;
}

// ---- compute fills (a game clears its render targets and CMASK with a compute shader) -------------------------------------------
// Such a dispatch costs a GPU round trip (the result goes back to guest memory before the CP goes on) and copies of megabytes,
// for a result the renderer only needs as "this memory was cleared to that value". The first dispatch of a fill runs as any
// compute dispatch and its result is checked to be one 16-byte pattern repeated over the whole buffer; the same fill later (same
// shader, same constants, same size) onto a render target or a CMASK is not run at all: the target is cleared on the GPU.
struct FillSig {
    uint64_t key = 0;
    uint64_t dst = 0, bytes = 0;
};
struct FillPattern {
    uint32_t w[4];
};
std::unordered_map<uint64_t, FillPattern> g_fill_cache;

bool FillSignature(Shader* cs, const uint32_t ud[16], uint32_t x, uint32_t y, uint32_t z, FillSig* sig) {
    if (!cs->imgs.empty() || cs->bufs.size() > 8) return false;
    std::vector<uint32_t> flat(std::max<uint32_t>(cs->info.flatbuf_size_dw, 16));
    gcn_shader_build_flatbuf(cs->sh, ud, ReadGuest, nullptr, flat.data(), flat.size());
    uint64_t h = FnvT(cs->code_addr);
    const uint32_t dims[3] = {x, y, z};
    h = Fnv(dims, sizeof dims, h);
    uint32_t stored = 0, reads = 0;
    uint32_t wv[4] = {};
    for (uint32_t i = 0; i < cs->bufs.size(); ++i) {
        const gcn_buffer_binding& b = cs->bufs[i];
        if (b.type == GCN_BUFFER_FLATBUF) continue;
        if (b.type != GCN_BUFFER_GUEST) return false;
        uint32_t v[4] = {};
        BufferDesc bd;
        if (!gcn_shader_fetch_buffer_sharp(cs->sh, i, flat.data(), cs->code_addr, v) || !ps4gnm::DecodeBuffer(v, &bd) || !bd.valid ||
            !bd.size)
            return false;
        if (b.is_written) {
            if (++stored > 1) return false;
            memcpy(wv, v, sizeof wv);
            sig->dst = bd.address;
            sig->bytes = bd.size;
        } else {
            if ((++reads > 1 && cs->info.has_bitwise_xor) || bd.size > ps4gnm::kMaxFillValueBytes || !GuestRangeOk(bd.address, bd.size))
                return false;
            h = Fnv(&bd.size, sizeof bd.size, h);
            h = Fnv(D.g->mem_base + bd.address, bd.size, h);
        }
    }
    if (stored != 1) return false;
    // the constants the shader gets in registers, without the words that name the destination
    for (uint32_t& w : flat)
        if (w == wv[0] || w == wv[1]) w = 0;
    h = Fnv(flat.data(), flat.size() * 4, h);
    h = Fnv(&sig->bytes, sizeof sig->bytes, h);
    sig->key = h;
    return true;
}

bool DispatchImpl(GuestContext* ctx, const uint32_t* regs, uint32_t x, uint32_t y, uint32_t z) {
    if (!SetupDraw(ctx) || !x || !y || !z) return false;
    gcn_runtime_info rt{};
    uint64_t addr = 0;
    uint32_t ud[16] = {};
    if (!gcn_runtime_info_from_regs(regs, 0x10000, GCN_HW_CS, GCN_SW_COMPUTE, &D.profile, &rt) ||
        !gcn_stage_from_regs(regs, 0x10000, GCN_HW_CS, &addr, ud))
        return false;
    Shader* cs = GetShader(GCN_HW_CS, GCN_SW_COMPUTE, rt, addr, ud);
    if (!cs || !cs->usable) return false;
    // What this path does not do yet: LDS spilled to a buffer, loads and stores through addresses the shader computes.
    if (cs->info.uses_guest_memory) return false;
    for (const auto& b : cs->bufs)
        if (b.type == GCN_BUFFER_SHARED_MEMORY || b.type == GCN_BUFFER_FAULT_BUFFER) return false;
    FillSig fsig;
    // Off unless PS4_VK_FILL_EMU=1: it saved no time on P.T. and may skip compute work that only looks like a fill.
    static const bool fill_emu = getenv("PS4_VK_FILL_EMU") != nullptr;
    const bool fill_cand = fill_emu && FillSignature(cs, ud, x, y, z, &fsig);
    if (fill_cand && (D.colors.count(fsig.dst) || D.meta.count(fsig.dst) || D.htiles.count(fsig.dst))) {
        auto fit = g_fill_cache.find(fsig.key);
        if (fit != g_fill_cache.end()) {
            NoteGuestFill(fsig.dst, fsig.bytes, fit->second.w[0], fit->second.w[1]);
            // The guest memory gets what the shader would have stored: other shaders read these buffers (a game that
            // accumulates into a buffer it clears every frame), and a texture made over it sees the same bytes.
            const uint64_t n = std::min<uint64_t>({fsig.bytes, kMaxBufferCopy, D.g->mem_size - fsig.dst}) & ~15ull;
            uint8_t* dst = D.g->mem_base + fsig.dst;
            for (uint64_t o = 0; o < n; o += 16) memcpy(dst + o, fit->second.w, 16);
            D.fills_emulated++;
            return true;
        }
    }
    D.tick = D.draws;
    StageOut so;
    if (!BindStage(cs, ud, regs, &so, true)) return false;
    VkCommandBuffer cmd = Cmd();
    EndPass(cmd, 5);
    VkPipelineLayout layout = GetPipelineLayout(cs->dsl, EmptyLayout());
    VkPipeline pipe = layout ? GetComputePipeline(cs, layout) : VK_NULL_HANDLE;
    if (!pipe) return false;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &so.set, 0, nullptr);
    vkCmdDispatch(cmd, x, y, z);
    Barrier(cmd);
    D.written_since_barrier = false;
    if (!so.write_back.empty()) {
        // The guest reads what the shader wrote (the draws copy their buffers from guest memory as they are
        // recorded), so the work runs to its end now and the words that changed go back.
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        ps4draw::Flush(true);
        uint64_t changed = 0;
        // a shader that only stores into a guest buffer is a fill; one over a CMASK is a fast clear
        if (ps4gnm::IsBufferFill(cs->bufs, !cs->imgs.empty(), cs->info.has_bitwise_xor,
                                 [](const auto& b) { return b.type == GCN_BUFFER_GUEST; }, [](uint32_t) { return 0u; }))
            for (const WriteBack& wb : so.write_back) {
                uint32_t w[2] = {};
                memcpy(w, wb.host, std::min<uint64_t>(wb.bytes, 8));
                NoteGuestFill(wb.guest, wb.bytes, w[0], w[1]);
            }
        if (fill_cand && so.write_back.size() == 1 && so.write_back[0].bytes >= 16 && so.write_back[0].bytes % 16 == 0 &&
            so.write_back[0].bytes == std::min<uint64_t>(fsig.bytes, kMaxBufferCopy)) {
            // learn the fill: one 16-byte pattern repeated over the whole buffer
            const WriteBack& wb = so.write_back[0];
            bool uniform = true;
            for (uint64_t o = 16; o < wb.bytes && uniform; o += 16) uniform = memcmp(wb.host + o, wb.host, 16) == 0;
            if (uniform) {
                if (g_fill_cache.size() > 4096) g_fill_cache.clear();
                FillPattern fp;
                memcpy(fp.w, wb.host, 16);
                g_fill_cache[fsig.key] = fp;
            }
        }
        for (WriteBack& wb : so.write_back) {
            uint8_t* dst = D.g->mem_base + wb.guest;
            const uint8_t* before = wb.before.data();
            // Most buffers come back unchanged: skip equal 256-byte blocks with one vectorised compare and look at words
            // only inside the blocks that differ.
            for (uint64_t o = 0; o + 4 <= wb.bytes;) {
                const uint64_t blk = std::min<uint64_t>(256, wb.bytes - o);
                if (memcmp(wb.host + o, before + o, (size_t)blk) == 0) {
                    o += blk;
                    continue;
                }
                const uint64_t end = o + (blk & ~3ull);
                for (; o < end; o += 4) {
                    if (memcmp(wb.host + o, before + o, 4) != 0) {
                        memcpy(dst + o, wb.host + o, 4);
                        ++changed;
                    }
                }
                o = end + (blk & 3u);
            }
            GiveBackBeforeBuffer(&wb.before);
        }
        D.compute_runs++;
        D.compute_words_back += changed;
        static int logged_wb;
        if (logged_wb++ < 6) {
            DLOG("compute program 0x%llx: %llu words written back to %zu guest buffers\n", (unsigned long long)addr, (unsigned long long)changed,
                 so.write_back.size());
            for (const WriteBack& wb : so.write_back)
                DLOG("  written guest buffer 0x%llx, %llu bytes\n", (unsigned long long)wb.guest, (unsigned long long)wb.bytes);
        }
    }
    static int logged;
    if (logged++ < 4) DLOG("compute program 0x%llx dispatched %ux%ux%u groups\n", (unsigned long long)addr, x, y, z);
    return true;
}

namespace {

// ---- Occlusion queries (ZPASS_DONE) -------------------------------------------------------------------------------
// The game begins and ends occlusion queries with ZPASS_DONE events (a query's count is the DB's running ZPASS counter at
// its end minus at its begin) and culls what a query reports as not visible. While a query is open, every draw that
// counts (DB_COUNT_CONTROL bit 0, ZPASS_INCREMENT_DISABLE, clear) runs inside a Vulkan occlusion query taken from a ring
// of queries; the queries counted between two events belong to the later event, which after the GPU adds their samples to
// the running count and writes it to the guest (backend 0's slot; the others get 0 with the valid bit).
struct OcclRing {
    VkQueryPool pool = VK_NULL_HANDLE;
    bool tried = false;
    static constexpr uint32_t kN = 16384;
    uint32_t head = 0;                 // next query to hand out (CP thread)
    std::atomic<uint32_t> tail{0};     // oldest query still in use (set by the fence actions, in order)
    uint32_t interval_start = 0;       // first query since the last event
    uint32_t interval_n = 0;
    bool counting = false;             // a query is open
    std::vector<std::pair<uint64_t, uint64_t>> open; // begin address, present index at its begin
    uint64_t events = 0, counted_draws = 0, dropped_draws = 0;
    uint64_t total = 0;                // the running count (fence actions only)
    bool precise = false;
};
OcclRing g_oc;

bool OcclEnsure() {
    if (g_oc.pool != VK_NULL_HANDLE) return true;
    if (g_oc.tried || !D.vk || !D.vk->device) return false;
    g_oc.tried = true;
    if (!D.vk->host_query_reset) {
        DLOG("occlusion queries: the device cannot reset query pools from the host; queries report 0 samples\n");
        return false;
    }
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_OCCLUSION;
    qi.queryCount = OcclRing::kN;
    if (vkCreateQueryPool(D.vk->device, &qi, nullptr, &g_oc.pool) != VK_SUCCESS) {
        g_oc.pool = VK_NULL_HANDLE;
        DLOG("occlusion queries: query pool creation failed; queries report 0 samples\n");
        return false;
    }
    vkResetQueryPool(D.vk->device, g_oc.pool, 0, OcclRing::kN);
    g_oc.precise = D.vk->features.occlusionQueryPrecise == VK_TRUE;
    DLOG("occlusion queries: %u-query ring, precise %d\n", OcclRing::kN, (int)g_oc.precise);
    return true;
}

// A query for the draw about to be recorded, or -1 (no query open, the draw does not count, or the ring is full).
int32_t OcclTake(uint32_t count_control) {
    if (!g_oc.counting || (count_control & 1) || g_oc.pool == VK_NULL_HANDLE) return -1;
    if (g_oc.head - g_oc.tail.load(std::memory_order_acquire) >= OcclRing::kN) {
        if (!g_oc.dropped_draws++) DLOG("occlusion queries: the ring is full, draws are not counted (logged once)\n");
        return -1;
    }
    const uint32_t q = g_oc.head++ % OcclRing::kN;
    if (g_oc.interval_n == 0) g_oc.interval_start = q;
    g_oc.interval_n++;
    g_oc.counted_draws++;
    return (int32_t)q;
}

} // namespace

void ZpassDoneImpl(GuestContext* ctx, uint64_t addr, uint32_t backends) {
    auto zero = [ctx, addr, backends](uint64_t value) {
        if (!ctx || !ctx->mem_base || addr == 0 || addr >= ctx->mem_size || (uint64_t)backends * 16 > ctx->mem_size - addr) return;
        uint64_t* r = (uint64_t*)(ctx->mem_base + addr);
        constexpr uint64_t kValid = 0x8000000000000000ull;
        r[0] = (value & ~kValid) | kValid;
        for (uint32_t i = 1; i < backends; ++i) r[i * 2] = kValid;
    };
    if (!D.ok || !OcclEnsure()) {
        // no draws are rendered: the samples counted are 0, with the valid bit, after the work before the event
        AfterGpu([=] { zero(0); });
        return;
    }
    OcclRing& o = g_oc;
    o.events++;
    // queries never ended stop counting after two presents
    const uint64_t now = D.presented;
    size_t kept = 0;
    for (size_t i = 0; i < o.open.size(); ++i)
        if (now <= o.open[i].second + 2) o.open[kept++] = o.open[i];
    o.open.resize(kept);
    // an end (the begin address + 8 of an open query), or a begin
    bool ended = false;
    for (size_t i = o.open.size(); i-- > 0;) {
        if (o.open[i].first == addr - 8) {
            o.open.erase(o.open.begin() + (std::ptrdiff_t)i);
            ended = true;
            break;
        }
    }
    if (!ended) o.open.emplace_back(addr, now);
    const uint32_t first = o.interval_start, n = o.interval_n;
    o.interval_n = 0;
    o.counting = !o.open.empty();
    VkDevice dev = D.vk->device;
    VkQueryPool pool = o.pool;
    AfterGpu([=] {
        OcclRing& r = g_oc;
        uint64_t sum = 0;
        uint32_t done = 0;
        while (done < n) {
            const uint32_t q = (first + done) % OcclRing::kN;
            const uint32_t chunk = std::min(n - done, OcclRing::kN - q);
            std::vector<uint64_t> v(chunk, 0);
            // the GPU is past the work that wrote them; an unavailable result counts 0
            vkGetQueryPoolResults(dev, pool, q, chunk, chunk * 8, v.data(), 8, VK_QUERY_RESULT_64_BIT);
            for (uint64_t x : v) sum += x;
            vkResetQueryPool(dev, pool, q, chunk);
            done += chunk;
        }
        if (n) r.tail.fetch_add(n, std::memory_order_release);
        r.total += sum;
        zero(r.total);
    });
}

// A CP DMA_DATA copy of guest memory from `src` to `dst`, n bytes, has been done on the CPU. What a compute shader decoded
// into storage images under the source range exists only on the GPU, so the copy moved nothing of it: the images are copied
// on the GPU to the matching addresses under the destination (a game that grows a streamed texture copies the mips it
// already has into the new allocation this way). Returns the number of images copied.
uint32_t DmaDecodedTargets(uint64_t src, uint64_t dst, uint64_t n) {
    static uint64_t calls = 0, hits = 0, images = 0;
    ++calls;
    if (!D.ok || !D.vk || g_decoded.empty() || src == dst) return 0;
    std::vector<Target*> srcs;
    for (auto it = g_decoded.lower_bound(src); it != g_decoded.end() && it->first < src + n; ++it) {
        Target* t = it->second;
        if (!t->gpu_wrote || !t->storage || t->depth || t->volume || t->layers != 1 || t->samples != 1) continue;
        const uint64_t bytes = (uint64_t)StorageTexelBytes(t->fmt) * t->w * t->h;
        if (!bytes || t->addr + bytes > src + n) continue;
        srcs.push_back(t);
    }
    if (srcs.empty()) return 0;
    ++hits;
    uint32_t done = 0;
    for (Target* t : srcs) {
        const uint64_t na = dst + (t->addr - src);
        Target* d = GetTarget(D.colors, na, t->fmt, t->w, t->h, false, 1, true, 1, false);
        if (!d || d == t) continue;
        VkCommandBuffer cmd = Cmd();
        if (!cmd) continue;
        EndPass(cmd, 14);
        Barrier(cmd);
        VkImageCopy c{};
        c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.extent = {t->w, t->h, 1};
        vkCmdCopyImage(cmd, t->img, VK_IMAGE_LAYOUT_GENERAL, d->img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        Barrier(cmd);
        d->gpu_wrote = true;
        d->last_use = D.tick;
        g_decoded[d->addr] = d;
        g_decoded_max_bytes = std::max<uint64_t>(g_decoded_max_bytes, 16ull * d->w * d->h);
        d->write_epoch = ++D.storage_epoch;
        ++done;
        ++images;
    }
    static int logged;
    if (logged++ < 20)
        DLOG("DMA copy of 0x%llx..+%llu to 0x%llx moved %u GPU-decoded images (%llu copies with decoded images of %llu DMA copies, %llu images in all)\n",
             (unsigned long long)src, (unsigned long long)n, (unsigned long long)dst, done, (unsigned long long)hits, (unsigned long long)calls,
             (unsigned long long)images);
    return done;
}

void TraceDraw(Target* t, Target* depth, uint64_t n, const char* info);
bool DrawImpl(GuestContext* ctx, const uint32_t* regs, const DrawArgs& args) {
    {
        static const uint64_t ta = getenv("PS4_VK_TRACE_TARGET") ? strtoull(getenv("PS4_VK_TRACE_TARGET"), nullptr, 16) : 0;
        g_trace_bind = ta && DebugFrameNow();
        if (g_trace_bind) DLOG("bindings of draw #%llu:\n", (unsigned long long)D.drawn + 1);
        g_occ_cur = -1;
        g_const_target = 0;
        if (g_trace_bind && g_occ_n < kOccMax) {
            if (g_occ == VK_NULL_HANDLE) {
                VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
                qi.queryType = VK_QUERY_TYPE_OCCLUSION;
                qi.queryCount = kOccMax;
                if (vkCreateQueryPool(D.vk->device, &qi, nullptr, &g_occ) != VK_SUCCESS) g_occ = VK_NULL_HANDLE;
            }
            if (g_occ != VK_NULL_HANDLE) {
                VkCommandBuffer qc = Cmd();
                if (qc) {
                    EndPass(qc, 6);
                    vkCmdResetQueryPool(qc, g_occ, g_occ_n, 1);
                    g_occ_cur = (int32_t)g_occ_n;
                }
            }
        }
    }
    ProfScope prof_draw(kProfDraw);
    Lap lap;
    if (!SetupDraw(ctx)) return true;
    if (args.indirect_addr != 0) return false;
    D.draws++;
    D.tick = D.draws;
    RenderState rs;
    ps4gnm::DecodeRenderState(regs, &rs);
    uint32_t cbx[8], dbx;
    GetExtents(cbx, &dbx);
    for (int i = 0; i < 8; ++i) {
        rs.color[i].extent_width = cbx[i] & 0xFFFF;
        rs.color[i].extent_height = cbx[i] >> 16;
    }
    rs.depth.extent_width = dbx & 0xFFFF;
    rs.depth.extent_height = dbx >> 16;
    using P = ps4gnm::PrimitiveType;

    if (rs.color_mode == 2 || rs.color_mode == 5) return true; // fast-clear elimination, FMASK decompress: nothing to do
    if (rs.color_mode == 3) {
        // Resolve: color target 0 is copied into color target 1 (same format, one sample each; the
        // game renders into an offscreen target and resolves it into the buffer it flips).
        const auto& sc0 = rs.color[0];
        const auto& dc0 = rs.color[1];
        if (!sc0.bound || !dc0.bound) return true;
        auto ext = [&](const ps4gnm::ColorTarget& c, uint32_t* w, uint32_t* h) {
            *w = c.extent_width ? c.extent_width : c.pitch;
            *h = c.extent_height ? c.extent_height : c.height;
        };
        uint32_t sw, sh, dw, dh;
        ext(sc0, &sw, &sh);
        ext(dc0, &dw, &dh);
        Target* src = GetTarget(D.colors, sc0.address, VkFromMtlPixelFormat(sc0.mtl_format), sw, sh, false, sc0.num_samples);
        Target* dst = GetTarget(D.colors, dc0.address, VkFromMtlPixelFormat(dc0.mtl_format), dw, dh, false, dc0.num_samples);
        VkCommandBuffer cmd = Cmd();
        if (!src || !dst || !cmd || src->fmt != dst->fmt) {
            NoteSkip(kSkipTarget, "resolve between incompatible targets", sc0.address);
            return true;
        }
        EndPass(cmd, 7);
        if (src->samples != dst->samples && dst->samples != 1) {
            NoteSkip(kSkipTarget, "resolve into a multisampled target", dc0.address);
            return true;
        }
        if (src->samples > 1) {
            VkImageResolve rr{};
            rr.srcSubresource = rr.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            rr.extent = {std::min(src->w, dst->w), std::min(src->h, dst->h), 1};
            vkCmdResolveImage(cmd, src->img, VK_IMAGE_LAYOUT_GENERAL, dst->img, VK_IMAGE_LAYOUT_GENERAL, 1, &rr);
        } else {
            VkImageCopy rg{};
            rg.srcSubresource = rg.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            rg.extent = {std::min(src->w, dst->w), std::min(src->h, dst->h), 1};
            vkCmdCopyImage(cmd, src->img, VK_IMAGE_LAYOUT_GENERAL, dst->img, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
        }
        Barrier(cmd);
        D.resolves++;
        D.target_draws[dst->addr] += 0;
        return true;
    }
    if (rs.color_mode == 0 && (regs[0xA000] & 0x60) != 0 && !rs.ds.depth_test && !rs.ds.stencil_test && rs.depth.bound &&
        regs[0x2C08] == 0 && (regs[0x2C09] & 0xFF) == 0)
        return true; // depth decompress
    if (rs.raster.prim == P::None || args.count == 0) return true;
    if (args.count > (16u << 20) || args.num_instances > (1u << 20)) {
        NoteSkip(kSkipDrawCount, "count", args.count);
        return true;
    }
    if (regs[0xA2D5] & 0x3Fu) {
        NoteSkip(kSkipStages, "VGT_SHADER_STAGES_EN", regs[0xA2D5]);
        return true;
    }
    if (rs.raster.cull_front_and_back) return true;

    // ---- targets
    Target* colors[8] = {};
    VkFormat cfmt[8] = {};
    uint32_t ncolor = 0, area_w = ~0u, area_h = ~0u;
    for (uint32_t i = 0; i < 8; ++i) {
        const auto& c = rs.color[i];
        if (!c.bound) continue;
        const VkFormat f = VkFromMtlPixelFormat(c.mtl_format);
        const uint32_t w = c.extent_width ? c.extent_width : c.pitch, h = c.extent_height ? c.extent_height : c.height;
        colors[i] = GetTarget(D.colors, c.address, f, w, h, false, c.num_samples);
        if (!colors[i]) continue;
        cfmt[i] = f;
        ncolor++;
        area_w = std::min(area_w, w);
        area_h = std::min(area_h, h);
    }
    Target* depth = nullptr;
    VkFormat dfmt = VK_FORMAT_UNDEFINED;
    if (rs.depth.bound) {
        dfmt = VkFromMtlPixelFormat(rs.depth.mtl_format);
        if (dfmt == VK_FORMAT_D32_SFLOAT_S8_UINT && !FormatOk(dfmt, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
            dfmt = VK_FORMAT_D24_UNORM_S8_UINT;
        const uint32_t w = rs.depth.extent_width ? rs.depth.extent_width : rs.depth.pitch;
        const uint32_t h = rs.depth.extent_height ? rs.depth.extent_height : rs.depth.height;
        const uint64_t a = rs.depth.z_write_address ? rs.depth.z_write_address : rs.depth.z_read_address;
        uint32_t dsamples = rs.depth.num_samples;
        for (uint32_t i = 0; i < 8; ++i)
            if (colors[i]) { dsamples = colors[i]->samples; break; }
        depth = GetTarget(D.depths, a, dfmt, w, h, true, dsamples);
        if (depth && rs.depth.htile_enable && rs.depth.htile_address) {
            DrawState::HtileRef& hr = D.htiles[rs.depth.htile_address];
            hr.z = depth->addr;
            hr.depth = rs.depth.depth_clear;
            hr.stencil = rs.depth.stencil_clear;
        }
        if (depth && rs.depth.StencilValid()) depth->stencil_addr = rs.depth.stencil_write_address ? rs.depth.stencil_write_address : rs.depth.stencil_read_address;
        if (depth) {
            area_w = std::min(area_w, w);
            area_h = std::min(area_h, h);
        } else {
            dfmt = VK_FORMAT_UNDEFINED;
        }
    }
    if (!ncolor && !depth) {
        NoteSkip(kSkipTarget, "no render target", rs.color[0].address);
        return true;
    }
    VkCommandBuffer cmd = Cmd();
    if (!cmd) return true;

    // ---- Depth/stencil clear: DB_RENDER_CONTROL's clear bits turn a draw into a clear of the depth buffer, whatever the
    // primitive (a title clears with a RectList or with its first ordinary draw of the pass). The aspect whose bit is set is
    // cleared to DB_DEPTH_CLEAR / DB_STENCIL_CLEAR; an ordinary draw then goes on with depth writes off (the guest decode
    // already clears depth_write for it), as on the Mac backend.
    if (depth) {
        VkImageAspectFlags clear_aspects = 0;
        if (rs.depth.depth_clear_enable && (rs.raster.prim == P::RectList || rs.ds.depth_test)) clear_aspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if (rs.depth.stencil_clear_enable && HasStencil(depth->fmt)) clear_aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
        if (clear_aspects) {
            EndPass(cmd, 8);
            const VkImageSubresourceRange rg{clear_aspects & AspectOf(depth->fmt), 0, 1, 0, 1};
            VkClearDepthStencilValue z{rs.depth.depth_clear, rs.depth.stencil_clear};
            vkCmdClearDepthStencilImage(cmd, depth->img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &rg);
            Barrier(cmd);
            D.depth_clears++;
            depth->touched = ++D.depth_epoch;
        }
    }
    const bool rect = rs.raster.prim == P::RectList;
    if (rect) {
        if (depth && (rs.depth.depth_clear_enable || rs.depth.stencil_clear_enable)) return true;
        if (!D.vk->features.geometryShader) {
            NoteSkip(kSkipRect, "RectList draw: the device has no geometry shaders", regs[0x2C0C]);
            return true;
        }
    }

    // ---- shaders
    gcn_runtime_info vs_rt{}, ps_rt{};
    gcn_runtime_info_from_regs(regs, 0x10000, GCN_HW_VS, GCN_SW_VERTEX, &D.profile, &vs_rt);
    vs_rt.vs_sw.tess_emulated_primitive = false;
    uint64_t vs_addr = 0, ps_addr = 0;
    uint32_t vs_ud[16], ps_ud[16];
    gcn_stage_from_regs(regs, 0x10000, GCN_HW_VS, &vs_addr, vs_ud);
    gcn_stage_from_regs(regs, 0x10000, GCN_HW_PS, &ps_addr, ps_ud);
    lap.add(kProfHead);
    Shader* vs;
    {
        ProfScope prof(kProfShader);
        vs = GetShader(GCN_HW_VS, GCN_SW_VERTEX, vs_rt, vs_addr, vs_ud);
    }
    if (!vs || !vs->usable) {
        NoteSkip(kSkipVs, vs ? vs->why : "unavailable", vs_addr);
        return true;
    }
    Shader* ps = nullptr;
    if (ps_addr) {
        gcn_runtime_info_from_regs(regs, 0x10000, GCN_HW_PS, GCN_SW_FRAGMENT, &D.profile, &ps_rt);
        for (int i = 0; i < 8; ++i) {
            if (!ps_rt.fs.color_buffers[i].data_format) continue;
            for (int k = 0; k < 4; ++k) ps_rt.fs.color_buffers[i].swizzle[k] = (uint8_t)rs.color[i].export_swizzle[(uint32_t)k];
        }
        if (!rs.ds.depth_test && !rs.ds.stencil_test) ps_rt.fs.mrtz_mask &= ~1u;
        ProfScope prof(kProfShader);
        ps = GetShader(GCN_HW_PS, GCN_SW_FRAGMENT, ps_rt, ps_addr, ps_ud);
        if (!ps || !ps->usable) {
            NoteSkip(kSkipPs, ps ? ps->why : "unavailable", ps_addr);
            return true;
        }
        if (ps->info.vertex_param_locations || ps->info.barycentric_inputs) {
            NoteSkip(kSkipVertexParams, "pixel shader reads per-vertex parameters", ps_addr);
            return true;
        }
    }
    if (vs->info.uses_guest_memory || (ps && ps->info.uses_guest_memory)) {
        NoteSkip(kSkipGuestMem, "shader reads guest memory through run-time V#s", vs_addr);
        return true;
    }

    // ---- indices and vertex range
    const bool indexed = args.indexed;
    const uint32_t isz = args.index_type == 1 ? 4 : 2;
    lap.add(kProfPre);
    std::vector<uint32_t> src;
    uint32_t max_index = args.count ? args.count - 1 : 0;
    Slice ibuf;
    bool have_ibuf = false;
    VkIndexType itype = VK_INDEX_TYPE_UINT32;
    uint32_t draw_count = args.count;
    VkPrimitiveTopology topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    if (!rs.raster.needs_emulation) {
        switch (rs.raster.mtl_primitive) {
        case MTLPrimitiveTypePoint: topo = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
        case MTLPrimitiveTypeLine: topo = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
        case MTLPrimitiveTypeLineStrip: topo = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
        case MTLPrimitiveTypeTriangleStrip: topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
        default: topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
        }
    }
    const uint64_t ibase = args.index_base + (uint64_t)args.index_offset * isz;
    if (indexed || rs.raster.needs_emulation) {
        if (indexed) {
            if (!GuestRangeOk(ibase, (uint64_t)args.count * isz)) {
                NoteSkip(kSkipBind, "index buffer", ibase);
                return true;
            }
            ProfScope prof(kProfIdxRead);
            const uint8_t* ip = D.g->mem_base + ibase;
            src.resize(args.count);
            uint32_t mx = 0;
            for (uint32_t i = 0; i < args.count; ++i) {
                const uint32_t v = isz == 4 ? ((const uint32_t*)ip)[i] : ((const uint16_t*)ip)[i];
                src[i] = v;
                if (v != (isz == 4 ? 0xFFFFFFFFu : 0xFFFFu)) mx = std::max(mx, v);
            }
            max_index = mx;
        } else {
            src.resize(args.count);
            for (uint32_t i = 0; i < args.count; ++i) src[i] = i;
        }
    }
    std::vector<uint32_t> expanded;
    bool direct_index = indexed && !rs.raster.needs_emulation;
    if (rs.raster.needs_emulation) {
        bool ok;
        {
            ProfScope prof(kProfIdxExpand);
            expanded = ExpandIndices(src, rs.raster.prim, &topo, &ok);
        }
        if (!ok) {
            NoteSkip(kSkipPrim, ps4gnm::NameOf(rs.raster.prim), (uint64_t)rs.raster.prim);
            return true;
        }
        if (expanded.empty()) return true;
        {
            ProfScope prof(kProfIdxCopy);
            have_ibuf = CopyBytes(expanded.data(), expanded.size() * 4, &ibuf);
        }
        itype = VK_INDEX_TYPE_UINT32;
        draw_count = (uint32_t)expanded.size();
        direct_index = true;
    } else if (indexed) {
        have_ibuf = CopyGuest(ibase, (uint64_t)args.count * isz, 16, &ibuf);
        itype = isz == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
    }
    if (direct_index && !have_ibuf) {
        NoteSkip(kSkipArena, "index buffer");
        return true;
    }

    lap.add(kProfIndex);
    // ---- vertex input
    const uint32_t voff = vs->info.vertex_offset_sgpr >= 0 && vs->info.vertex_offset_sgpr < 16 ? vs_ud[vs->info.vertex_offset_sgpr] : 0;
    const uint32_t ioff = vs->info.instance_offset_sgpr >= 0 && vs->info.instance_offset_sgpr < 16 ? vs_ud[vs->info.instance_offset_sgpr] : 0;
    PipeDesc pd;
    std::vector<VkBuffer> vbufs;
    std::vector<VkDeviceSize> voffs;
    for (uint32_t i = 0; i < vs->attrs.size(); ++i) {
        const gcn_vertex_attrib& a = vs->attrs[i];
        uint32_t v[4] = {};
        gcn_shader_fetch_vertex_attrib_sharp(vs->sh, i, vs_ud, ReadGuest, nullptr, v);
        BufferDesc bd;
        ps4gnm::DecodeBuffer(v, &bd);
        const ps4gnm::VertexFormatInfo vf = ps4gnm::GetVertexFormat(bd.raw_dfmt, bd.raw_nfmt);
        const VkFormat vfmt = VkFromMtlVertexFormat(vf.mtl_vertex_format);
        if (vfmt == VK_FORMAT_UNDEFINED) {
            NoteSkip(kSkipVertexFmt, "vertex format", ((uint64_t)bd.raw_dfmt << 8) | bd.raw_nfmt);
            return true;
        }
        const bool inst = a.step_rate != 0;
        if (inst && a.divisor > 1) {
            NoteSkip(kSkipDivisor, "instance step divisor", a.divisor);
            return true;
        }
        const uint64_t start = bd.address + a.inst_offset;
        uint64_t need = vf.size_bytes;
        const uint64_t count = inst ? (uint64_t)args.num_instances + ioff : (uint64_t)max_index + 1 + voff;
        need = std::max<uint64_t>(need, count * bd.stride);
        Slice sl;
        if (!CopyGuest(start, need, 16, &sl)) {
            NoteSkip(kSkipArena, "vertex buffer");
            return true;
        }
        vbufs.push_back(sl.buf);
        voffs.push_back(sl.off);
        pd.attrs.push_back({a.location, i, vfmt, bd.stride, inst});
    }

    lap.add(kProfVertex);
    // ---- resources of the stages
    StageOut vso, pso;
    {
        ProfScope prof(kProfBind);
        {
            // Once per 120 presents (when the stats are printed): the guest buffers of the first draws into each light buffer
            static uint64_t window = ~0ull;
            static int left[3];
            if (D.presented % 120 == 3 && D.presented != window) { window = D.presented; left[0] = left[1] = 3, left[2] = 8; }
            g_const_target = 0;
            if (D.presented == window) {
                const uint64_t a = rs.color[0].address;
                const int k = a == 0x134700000ull ? 0 : a == 0x134f00000ull ? 1 : (a == 0x135700000ull || a == 0x135f00000ull || a == 0x136700000ull || a == 0x136f00000ull) ? 2 : -1;
                if (k >= 0 && left[k] > 0) {
                    left[k]--;
                    g_const_target = a;
                    DLOG("frame %llu, draw into light or G-buffer target 0x%llx (vs 0x%llx ps 0x%llx):\n", (unsigned long long)D.presented,
                         (unsigned long long)a, (unsigned long long)vs->code_addr, ps ? (unsigned long long)ps->code_addr : 0ull);
                }
            }
        }
        if (!BindStage(vs, vs_ud, regs, &vso)) return true;
        if (ps && !BindStage(ps, ps_ud, regs, &pso)) return true;
        g_const_target = 0;
    }
    lap.skip();
    // A pass has to end only when the draw samples one of the targets it renders into: what was written by earlier
    // passes was made visible by the barrier that ended them, and a target the open pass does not write is not
    // being written now.
    if (D.pass_open && (vso.samples_target || pso.samples_target)) {
        bool own = false;
        for (const StageOut* so : {&vso, &pso})
            for (uint32_t k = 0; k < so->n_sampled; ++k) {
                if (so->sampled[k] == depth) own = true;
                for (uint32_t i = 0; i < 8; ++i)
                    if (colors[i] && so->sampled[k] == colors[i]) own = true;
            }
        if (own && D.written_since_barrier) {
            D.pass_feedback_ends++;
            EndPass(cmd, 9);
            D.written_since_barrier = false;
        }
    }

    pd.vs = vs;
    pd.ps = ps;
    pd.topo = topo;
    if (rect) {
        pd.rect_gs = RectGeometry(vs);
        if (!pd.rect_gs) {
            NoteSkip(kSkipRect, vs->rect_why.c_str(), vs_addr);
            return true;
        }
    }
    pd.rs = &rs;
    for (int i = 0; i < 8; ++i) pd.color[i] = cfmt[i];
    pd.depth = dfmt;
    pd.samples = 1;
    for (uint32_t i = 0; i < 8; ++i)
        if (colors[i]) { pd.samples = colors[i]->samples; break; }
    if (pd.samples == 1 && depth) pd.samples = depth->samples;
    VkPipelineLayout layout = GetPipelineLayout(vs->dsl, ps ? ps->dsl : EmptyLayout());
    VkPipeline pipe;
    {
        ProfScope prof(kProfPipe);
        pipe = GetPipeline(pd, layout);
    }
    if (!pipe) {
        NoteSkip(kSkipPipeline, "pipeline", vs_addr);
        return true;
    }

    lap.skip();
    // ---- fast clear: the targets whose CMASK the guest filled since their last draw start from their clear colour
    for (uint32_t i = 0; i < 8; ++i) {
        const auto& c = rs.color[i];
        if (!colors[i] || !c.fast_clear || !c.cmask_address || c.base_slice != 0) continue;
        auto mit = D.meta.emplace(c.cmask_address, false).first;
        if (!mit->second) continue;
        mit->second = false;
        VkClearColorValue cv{};
        if (!ps4vkclear::ClearColorFor(colors[i]->fmt, c.clear_word0, c.clear_word1, &cv)) {
            if (c.clear_word0 || c.clear_word1) {
                static int warned;
                if (warned++ < 4) DLOG("fast clear of target 0x%llx: no clear colour decoding for VkFormat %d\n",
                                       (unsigned long long)c.address, (int)colors[i]->fmt);
                continue;
            }
        }
        EndPass(cmd, 10);
        const VkImageSubresourceRange rg{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cmd, colors[i]->img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &rg);
        Barrier(cmd);
        D.meta_taken++;
        static int logged_take;
        if (logged_take++ < 12)
            DLOG("fast clear taken: target 0x%llx (VkFormat %d) cleared to words 0x%08x 0x%08x\n", (unsigned long long)c.address,
                 (int)colors[i]->fmt, c.clear_word0, c.clear_word1);
    }
    // ---- render pass
    std::string pkey;
    for (uint32_t i = 0; i < 8; ++i) {
        Put(pkey, colors[i]);
        Put(pkey, cfmt[i]);
    }
    Put(pkey, depth);
    if (!D.pass_open || D.pass_key != pkey) {
        if (D.pass_open) D.pass_key_changes++;
        else D.pass_reopens++;
        EndPass(cmd, 11);
        VkRenderingAttachmentInfoKHR ca[8] = {};
        uint32_t nc = 0;
        for (uint32_t i = 0; i < 8; ++i) {
            if (colors[i]) nc = i + 1;
        }
        for (uint32_t i = 0; i < nc; ++i) {
            ca[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR;
            if (colors[i]) {
                ca[i].imageView = TargetViewIn(colors[i], cfmt[i]);
                ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            }
        }
        VkRenderingAttachmentInfoKHR da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR};
        if (depth) {
            da.imageView = depth->view;
            da.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        }
        VkRenderingInfoKHR ri{VK_STRUCTURE_TYPE_RENDERING_INFO_KHR};
        ri.renderArea = {{0, 0}, {area_w, area_h}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = nc;
        ri.pColorAttachments = ca;
        ri.pDepthAttachment = depth ? &da : nullptr;
        ri.pStencilAttachment = depth && HasStencil(depth->fmt) ? &da : nullptr;
        D.vk->cmd_begin_rendering(cmd, &ri);
        D.pass_open = true;
        D.pass_key = pkey;
        D.passes++;
    }
    lap.add(kProfPass);

    // ---- state and draw
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    const ps4gnm::Viewport& vp = rs.viewports[0];
    // The renderer's viewport is Metal's: y_fb = origin_y + height * (1 - ndc_y) / 2 (the height is negative when
    // the guest flips). Vulkan has y_fb = y + h * (1 + ndc_y) / 2, so y = origin_y + height and h = -height; that
    // is exact for both signs and keeps the viewport where the guest put it.
    VkViewport v{};
    v.x = (float)vp.origin_x;
    v.width = vp.width != 0 ? (float)vp.width : (float)area_w;
    const float mh = vp.height != 0 ? (float)vp.height : (float)area_h;
    v.y = (float)vp.origin_y + mh;
    v.height = -mh;
    v.minDepth = (float)vp.znear;
    v.maxDepth = (float)vp.zfar;
    vkCmdSetViewport(cmd, 0, 1, &v);
    VkRect2D sc{{0, 0}, {area_w, area_h}};
    if (!rs.scissor_empty && rs.scissor.width && rs.scissor.height) {
        const uint32_t x = std::min(rs.scissor.x, area_w), y = std::min(rs.scissor.y, area_h);
        sc = {{(int32_t)x, (int32_t)y}, {std::min(rs.scissor.width, area_w - x), std::min(rs.scissor.height, area_h - y)}};
    }
    vkCmdSetScissor(cmd, 0, 1, &sc);
    vkCmdSetBlendConstants(cmd, rs.blend_constants);
    vkCmdSetDepthBias(cmd, rs.raster.bias_constant, rs.raster.bias_clamp, rs.raster.bias_slope);
    vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_BIT, rs.ds.front.read_mask);
    vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_BACK_BIT, rs.ds.back.read_mask);
    vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_BIT, rs.ds.front.write_mask);
    vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_BACK_BIT, rs.ds.back.write_mask);
    vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_BIT, rs.ds.front.reference);
    vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_BACK_BIT, rs.ds.back.reference);
    VkDescriptorSet sets[2] = {vso.set, pso.set};
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, ps && pso.set ? 2 : 1, sets, 0, nullptr);
    if (!vbufs.empty()) vkCmdBindVertexBuffers(cmd, 0, (uint32_t)vbufs.size(), vbufs.data(), voffs.data());
    if (g_occ_cur >= 0) vkCmdBeginQuery(cmd, g_occ, (uint32_t)g_occ_cur, 0);
    const int32_t oc_q = g_occ_cur >= 0 ? -1 : OcclTake(regs[0xA001]);
    if (oc_q >= 0) vkCmdBeginQuery(cmd, g_oc.pool, (uint32_t)oc_q, g_oc.precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    if (direct_index) {
        vkCmdBindIndexBuffer(cmd, ibuf.buf, ibuf.off, itype);
        vkCmdDrawIndexed(cmd, draw_count, args.num_instances, 0, (int32_t)voff, ioff);
    } else {
        vkCmdDraw(cmd, draw_count, args.num_instances, voff, ioff);
    }
    if (oc_q >= 0) vkCmdEndQuery(cmd, g_oc.pool, (uint32_t)oc_q);
    g_occ_last = -1;
    if (g_occ_cur >= 0) {
        vkCmdEndQuery(cmd, g_occ, (uint32_t)g_occ_cur);
        g_occ_last = g_occ_cur;
        g_occ_n++;
        g_occ_cur = -1;
    }
    D.drawn++;
    D.written_since_barrier = true;
    if (depth) depth->touched = ++D.depth_epoch;
    for (uint32_t i = 0; i < 8; ++i)
        if (colors[i]) D.target_draws[colors[i]->addr]++;
    if (D.drawn <= 80 || D.drawn % 1500 == 0) {
        DLOG("draw #%llu: target 0x%llx %ux%u (area %ux%u) vp %.0f,%.0f %.0fx%.0f z %.2f-%.2f scissor %d,%d %ux%u prim %d topo %d %s count %u x%u "
             "vs 0x%llx ps 0x%llx color mask 0x%x blend %d depth %d/%d pass %s\n",
             (unsigned long long)D.drawn, (unsigned long long)rs.color[0].address, colors[0] ? colors[0]->w : 0, colors[0] ? colors[0]->h : 0,
             area_w, area_h, vp.origin_x, vp.origin_y, vp.width, vp.height, vp.znear, vp.zfar, sc.offset.x, sc.offset.y, sc.extent.width,
             sc.extent.height, (int)rs.raster.prim, (int)topo, direct_index ? "indexed" : "arrays", draw_count, args.num_instances,
             (unsigned long long)vs_addr, (unsigned long long)ps_addr, (unsigned)rs.blend[0].write_mask, (int)rs.blend[0].enable,
             (int)rs.ds.depth_test, (int)rs.ds.depth_write, D.pass_open ? "open" : "closed");
        const auto& c0 = rs.color[0];
        DLOG("  target 0x%llx: fast_clear %d compression %d dcc %d cmask 0x%llx fmask 0x%llx clear words 0x%08x 0x%08x base slice %u\n",
             (unsigned long long)c0.address, (int)c0.fast_clear, (int)c0.compression, (int)c0.dcc, (unsigned long long)c0.cmask_address,
             (unsigned long long)c0.fmask_address, c0.clear_word0, c0.clear_word1, (unsigned)c0.base_slice);
    }
    {
        static const uint64_t trace_addr = getenv("PS4_VK_TRACE_TARGET") ? strtoull(getenv("PS4_VK_TRACE_TARGET"), nullptr, 16) : 0;
        if (trace_addr && DebugFrameNow() && colors[0] && colors[0]->addr == trace_addr) {
            char info[700];
            snprintf(info, sizeof info,
                     "vs 0x%llx ps 0x%llx %s count %u x%u vp %.0f,%.0f %.0fx%.0f z %.2f-%.2f scissor %d,%d %ux%u blend %d mask 0x%x depth %d/%d cmp %u clear %d/%d htile %d 0x%llx cull %d stencil %d cmp %u pass %u ref %u wmask 0x%x valid %d cullmode %u winding %u discard %d clip %d",
                     (unsigned long long)vs_addr, (unsigned long long)ps_addr, direct_index ? "indexed" : "arrays", draw_count,
                     args.num_instances, vp.origin_x, vp.origin_y, vp.width, vp.height, vp.znear, vp.zfar, sc.offset.x, sc.offset.y,
                     sc.extent.width, sc.extent.height, (int)rs.blend[0].enable, (unsigned)rs.blend[0].write_mask, (int)rs.ds.depth_test,
                     (int)rs.ds.depth_write, (unsigned)rs.ds.depth_compare, (int)rs.depth.depth_clear_enable, (int)rs.depth.stencil_clear_enable,
                     (int)rs.depth.htile_enable, (unsigned long long)rs.depth.htile_address, (int)rs.raster.cull_front_and_back,
                     (int)rs.ds.stencil_test, (unsigned)rs.ds.front.compare, (unsigned)rs.ds.front.pass, (unsigned)rs.ds.front.reference,
                     (unsigned)rs.ds.front.write_mask, (int)rs.depth.StencilValid(), (unsigned)rs.raster.cull_mode, (unsigned)rs.raster.winding,
                     (int)rs.raster.rasterizer_discard, (int)rs.raster.depth_clip);
            TraceDraw(colors[0], depth, D.drawn, info);
        }
    }
    return true;
}

// ---- Presentation ---------------------------------------------------------------------------------------------------

namespace {
ps4gnm::RowFmt RowFmtOf(VkFormat f, bool* srgb) {
    *srgb = false;
    switch (f) {
    case VK_FORMAT_R8G8B8A8_SRGB: *srgb = true; return ps4gnm::RowFmt::RGBA8;
    case VK_FORMAT_R8G8B8A8_UNORM: return ps4gnm::RowFmt::RGBA8;
    case VK_FORMAT_B8G8R8A8_SRGB: *srgb = true; return ps4gnm::RowFmt::BGRA8;
    case VK_FORMAT_B8G8R8A8_UNORM: return ps4gnm::RowFmt::BGRA8;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return ps4gnm::RowFmt::RGB10A2;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return ps4gnm::RowFmt::RGBA16F;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return ps4gnm::RowFmt::RG11B10F;
    default: return ps4gnm::RowFmt::Unknown;
    }
}
Chunk g_readback;
} // namespace

uint32_t DumpBytesPerPixel(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_UNORM: return 1;
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_R16G16_SFLOAT: return 4;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return 8;
    case VK_FORMAT_R16_SFLOAT: return 2;
    default: return 0;
    }
}

void DecodeTexel(VkFormat fmt, const uint8_t* p, float* v) {
    v[0] = v[1] = v[2] = 0;
    v[3] = 1;
    switch (fmt) {
    case VK_FORMAT_R8_UNORM: v[0] = p[0] / 255.f; break;
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB:
        for (int i = 0; i < 4; ++i) v[i] = p[i] / 255.f;
        break;
    case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
        v[0] = p[2] / 255.f; v[1] = p[1] / 255.f; v[2] = p[0] / 255.f; v[3] = p[3] / 255.f;
        break;
    case VK_FORMAT_R16_SFLOAT: v[0] = ps4vkclear::Half(p[0] | (p[1] << 8)); break;
    case VK_FORMAT_R16G16_SFLOAT:
        v[0] = ps4vkclear::Half(p[0] | (p[1] << 8)); v[1] = ps4vkclear::Half(p[2] | (p[3] << 8));
        break;
    case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_D32_SFLOAT: case VK_FORMAT_D32_SFLOAT_S8_UINT: {
        uint32_t u;
        memcpy(&u, p, 4);
        v[0] = ps4vkclear::AsFloat(u);
        break;
    }
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: {
        uint32_t u;
        memcpy(&u, p, 4);
        v[0] = ps4vkclear::UFloat(u & 2047, 6); v[1] = ps4vkclear::UFloat((u >> 11) & 2047, 6); v[2] = ps4vkclear::UFloat(u >> 22, 5);
        break;
    }
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: {
        uint32_t u;
        memcpy(&u, p, 4);
        v[0] = (u & 1023) / 1023.f; v[1] = ((u >> 10) & 1023) / 1023.f; v[2] = ((u >> 20) & 1023) / 1023.f; v[3] = (u >> 30) / 3.f;
        break;
    }
    default:
        for (int i = 0; i < 4; ++i) v[i] = ps4vkclear::Half(p[2 * i] | (p[2 * i + 1] << 8));
        break;
    }
}

// Debug: PS4_VK_TRACE_TARGET=<hex address> with PS4_VK_DUMP_FRAME=<n>: after every draw into that target during the n-th
// presented frame, logs the draw (shaders, counts, viewport, scissor, blend) and, when the target's picture changed, writes
// it as an eighth-size PPM (trace_<draw>.ppm). The first file that shows something wrong names the draw that caused it.
void TraceDraw(Target* t, Target* depth, uint64_t n, const char* info) {
    static std::vector<uint8_t> last;
    static int files;
    const uint32_t bpp = DumpBytesPerPixel(t->fmt);
    if (!bpp || t->samples != 1) return;
    VkCommandBuffer cmd = Cmd();
    EndPass(cmd, 6);
    Barrier(cmd);
    VkBuffer buf;
    VkDeviceSize off;
    uint8_t* host;
    if (!ArenaAlloc((VkDeviceSize)t->w * t->h * bpp, &buf, &off, &host)) return;
    VkBufferImageCopy rg{};
    rg.bufferOffset = off;
    rg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    rg.imageExtent = {t->w, t->h, 1};
    vkCmdCopyImageToBuffer(cmd, t->img, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &rg);
    VkBuffer dbuf = VK_NULL_HANDLE;
    VkDeviceSize doff = 0;
    uint8_t* dhost = nullptr;
    const bool dump_depth = depth && (depth->fmt == VK_FORMAT_D32_SFLOAT || depth->fmt == VK_FORMAT_D32_SFLOAT_S8_UINT) && depth->samples == 1 &&
                            ArenaAlloc((VkDeviceSize)depth->w * depth->h * 4, &dbuf, &doff, &dhost);
    if (dump_depth) {
        VkBufferImageCopy dg{};
        dg.bufferOffset = doff;
        dg.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
        dg.imageExtent = {depth->w, depth->h, 1};
        vkCmdCopyImageToBuffer(cmd, depth->img, VK_IMAGE_LAYOUT_GENERAL, dbuf, 1, &dg);
    }
    VkBuffer sbuf = VK_NULL_HANDLE;
    VkDeviceSize soff = 0;
    uint8_t* shost = nullptr;
    const bool dump_sten = depth && HasStencil(depth->fmt) && depth->samples == 1 &&
                           ArenaAlloc((VkDeviceSize)depth->w * depth->h, &sbuf, &soff, &shost);
    if (dump_sten) {
        VkBufferImageCopy sg{};
        sg.bufferOffset = soff;
        sg.imageSubresource = {VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1};
        sg.imageExtent = {depth->w, depth->h, 1};
        vkCmdCopyImageToBuffer(cmd, depth->img, VK_IMAGE_LAYOUT_GENERAL, sbuf, 1, &sg);
    }
    Barrier(cmd);
    ps4draw::Flush(true);
    char dstat[240] = "";
    if (dump_depth) {
        const float* z = (const float*)dhost;
        const size_t cnt = (size_t)depth->w * depth->h;
        double mn = 1e30, mx = -1e30, sum = 0;
        size_t at1 = 0;
        for (size_t i = 0; i < cnt; i += 7) {
            mn = std::min(mn, (double)z[i]);
            mx = std::max(mx, (double)z[i]);
            sum += z[i];
            at1 += z[i] >= 0.9999f;
        }
        const size_t k = (cnt + 6) / 7;
        snprintf(dstat, sizeof dstat, " | depth 0x%llx min %.4f max %.4f mean %.4f at-far %.1f%%", (unsigned long long)depth->addr, mn, mx, sum / k,
                 100.0 * at1 / k);
    }
    if (dump_sten) {
        const size_t cnt = (size_t)depth->w * depth->h;
        unsigned mn = 255, mx = 0;
        size_t nz = 0, k = 0;
        for (size_t i = 0; i < cnt; i += 7, ++k) {
            mn = std::min<unsigned>(mn, shost[i]);
            mx = std::max<unsigned>(mx, shost[i]);
            nz += shost[i] != 0;
        }
        const size_t l = strlen(dstat);
        snprintf(dstat + l, sizeof dstat - l, " | stencil min %u max %u nonzero %.1f%%", mn, mx, 100.0 * nz / k);
    }
    const uint32_t qw = std::max(1u, t->w / 8), qh = std::max(1u, t->h / 8);
    std::vector<uint8_t> img((size_t)qw * qh * 3);
    for (uint32_t y = 0; y < qh; ++y)
        for (uint32_t x = 0; x < qw; ++x) {
            float v[4];
            DecodeTexel(t->fmt, host + ((size_t)(y * 8) * t->w + x * 8) * bpp, v);
            for (int c = 0; c < 3; ++c) img[((size_t)y * qw + x) * 3 + c] = (uint8_t)(std::min(1.f, std::max(0.f, v[c])) * 255.f + 0.5f);
        }
    const bool changed = img != last;
    // How much this draw altered the target, at full float precision on the same eighth-size grid: texels changed, the
    // largest change and the new mean. A blended glow pass that adds nothing shows as 0 changed.
    static std::vector<float> prevv;
    std::vector<float> curv((size_t)qw * qh * 3);
    double mean[3] = {0, 0, 0};
    for (uint32_t y = 0; y < qh; ++y)
        for (uint32_t x = 0; x < qw; ++x) {
            float v[4];
            DecodeTexel(t->fmt, host + ((size_t)(y * 8) * t->w + x * 8) * bpp, v);
            for (int c = 0; c < 3; ++c) {
                curv[((size_t)y * qw + x) * 3 + c] = v[c];
                mean[c] += v[c];
            }
        }
    size_t nchg = 0;
    float maxd = 0;
    if (prevv.size() == curv.size())
        for (size_t i = 0; i < curv.size(); i += 3) {
            float d = std::max(std::fabs(curv[i] - prevv[i]), std::max(std::fabs(curv[i + 1] - prevv[i + 1]), std::fabs(curv[i + 2] - prevv[i + 2])));
            if (d > 1e-4f) ++nchg;
            maxd = std::max(maxd, d);
        }
    char cstat[220];
    const double npx = (double)qw * qh;
    char qstat[64] = "";
    if (g_occ != VK_NULL_HANDLE && g_occ_last >= 0) {
        uint64_t qv = 0;
        if (vkGetQueryPoolResults(D.vk->device, g_occ, (uint32_t)g_occ_last, 1, sizeof qv, &qv, sizeof qv,
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS)
            snprintf(qstat, sizeof qstat, ", fragments passed %llu", (unsigned long long)qv);
    }
    snprintf(cstat, sizeof cstat, " | target mean %.3f %.3f %.3f, changed texels %zu of %zu (max change %.4f)%s", mean[0] / npx, mean[1] / npx,
             mean[2] / npx, nchg, (size_t)npx, maxd, qstat);
    prevv = std::move(curv);
    DLOG("trace draw #%llu: %s%s%s%s\n", (unsigned long long)n, info, dstat, cstat, changed ? " [target changed]" : "");
    if (!changed || files >= 150) return;
    last = img;
    const char* dir = getenv("PS4_VK_DUMP_DIR");
    char path[512];
    snprintf(path, sizeof path, "%s/trace_%05llu.ppm", dir ? dir : "/sdcard/PS4Recomp", (unsigned long long)n);
    if (FILE* f = fopen(path, "wb")) {
        fprintf(f, "P6\n%u %u\n255\n", qw, qh);
        fwrite(img.data(), 1, img.size(), f);
        fclose(f);
        files++;
    }
}

// Debug: PS4_VK_DUMP_FRAME=<n> in env.txt writes every colour target the renderer knows, at the n-th presented frame, to
// PS4_VK_DUMP_DIR (default /sdcard/PS4Recomp) as a quarter-size PPM, and logs each target's per-channel minimum, maximum and
// mean (the values as the format stores them, so floats above 1 show). It is how an intermediate pass that goes wrong is found.
// Mean of the small half-float colour targets (the game's luminance chain), read back for the stats: they show whether the
// scene brightness the game adapts to drifts.
float HalfToFloat(uint16_t h) {
    const uint32_t e = (h >> 10) & 31, m = h & 1023;
    float f;
    if (e == 0) f = std::ldexp((float)m, -24);
    else if (e == 31) f = m ? NAN : INFINITY;
    else f = std::ldexp((float)(m + 1024), (int)e - 25);
    return (h & 0x8000) ? -f : f;
}

float UFloat(uint32_t v, int mant) {
    const uint32_t e = (v >> mant) & 31, m = v & ((1u << mant) - 1);
    if (e == 0) return std::ldexp((float)m, -14 - mant);
    if (e == 31) return m ? NAN : INFINITY;
    return std::ldexp(1.0f + (float)m / (float)(1u << mant), (int)e - 15);
}

void LogSmallTargets() {
    for (auto& kv : D.colors) {
        Target* t = kv.second.get();
        if (!t || t->samples != 1 || t->layers != 1 || t->volume) continue;
        const bool half4 = t->fmt == VK_FORMAT_R16G16B16A16_SFLOAT, rg11 = t->fmt == VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        const bool u8 = (t->fmt == VK_FORMAT_B8G8R8A8_UNORM || t->fmt == VK_FORMAT_R8G8B8A8_UNORM) && t->w >= 1920;
        if (!(half4 && (t->w <= 256 || t->w == 960)) && !(rg11 && t->w >= 960) && !u8) continue;
        const uint32_t bpp = half4 ? 8 : 4;
        const VkDeviceSize bytes = (VkDeviceSize)t->w * t->h * bpp;
        if (g_readback.size < bytes) {
            FreeChunk(g_readback);
            if (!MakeHostBuffer(bytes + (bytes >> 2), VK_BUFFER_USAGE_TRANSFER_DST_BIT, &g_readback)) return;
        }
        VkCommandBuffer cmd = Cmd();
        if (!cmd) return;
        EndPass(cmd, 12);
        Barrier(cmd);
        VkBufferImageCopy r{};
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.imageExtent = {t->w, t->h, 1};
        vkCmdCopyImageToBuffer(cmd, t->img, VK_IMAGE_LAYOUT_GENERAL, g_readback.buf, 1, &r);
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        D.written_since_barrier = false;
        ps4draw::Flush(true);
        const uint32_t step_x = std::max(1u, t->w / 256), step_y = std::max(1u, t->h / 256);
        double sum[4] = {};
        uint64_t nan = 0, inf = 0, n = 0, lit = 0;
        for (uint32_t y = 0; y < t->h; y += step_y)
            for (uint32_t x = 0; x < t->w; x += step_x) {
                float v[4] = {0, 0, 0, 0};
                const size_t px = (size_t)y * t->w + x;
                if (half4) {
                    const uint16_t* h = (const uint16_t*)g_readback.map + px * 4;
                    for (int c = 0; c < 4; ++c) v[c] = HalfToFloat(h[c]);
                } else if (u8) {
                    const uint8_t* b = g_readback.map + px * 4;
                    for (int c = 0; c < 4; ++c) v[c] = b[c] / 255.0f;
                } else {
                    uint32_t w;
                    memcpy(&w, g_readback.map + px * 4, 4);
                    v[0] = UFloat(w & 0x7ff, 6);
                    v[1] = UFloat((w >> 11) & 0x7ff, 6);
                    v[2] = UFloat((w >> 22) & 0x3ff, 5);
                }
                ++n;
                bool any = false;
                for (int c = 0; c < 4; ++c) {
                    if (std::isnan(v[c])) ++nan;
                    else if (std::isinf(v[c])) ++inf;
                    else {
                        sum[c] += v[c];
                        any = any || (c < 3 && v[c] > 0.001f);
                    }
                }
                lit += any;
            }
        DLOG("  target 0x%llx %ux%u fmt %d: mean %.4f %.4f %.4f %.4f, %.1f%% of pixels not black, %llu NaN, %llu Inf\n", (unsigned long long)kv.first,
             t->w, t->h, (int)t->fmt, sum[0] / n, sum[1] / n, sum[2] / n, sum[3] / n, 100.0 * lit / n, (unsigned long long)nan,
             (unsigned long long)inf);
    }
    DLOG("  textures made from guest memory that was all zero so far: %llu\n", (unsigned long long)g_zero_textures);
    DLOG("  device memory for images and buffers allocated so far: %.1f MB, %llu allocations failed; %zu colour targets, %zu depth targets, %zu textures\n",
         g_alloc_bytes / 1048576.0, (unsigned long long)g_alloc_failed, D.colors.size(), D.depths.size(), D.texes.size());
}

void DumpTargets() {
    struct One {
        Target* t;
        VkBuffer buf;
        VkDeviceSize off;
        uint8_t* host;
        uint32_t bpp;
        VkImageAspectFlags aspect;
    };
    std::vector<One> list;
    VkCommandBuffer cmd = Cmd();
    EndPass(cmd, 6);
    Barrier(cmd);
    std::vector<std::pair<uint64_t, Target*>> all;
    for (auto& kv : D.colors) all.emplace_back(kv.first, kv.second.get());
    for (auto& kv : D.depths) all.emplace_back(kv.first, kv.second.get());
    for (auto& kv2 : all) {
        Target* t = kv2.second;
        const struct { uint64_t first; } kv{kv2.first};
        uint32_t bpp = 0;
        VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        switch (t->fmt) {
        case VK_FORMAT_R8_UNORM: bpp = 1; break;
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
        case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_A2B10G10R10_UNORM_PACK32: bpp = 4; break;
        case VK_FORMAT_R16G16B16A16_SFLOAT: bpp = 8; break;
        case VK_FORMAT_R16_SFLOAT: bpp = 2; break;
        case VK_FORMAT_D32_SFLOAT: case VK_FORMAT_D32_SFLOAT_S8_UINT: bpp = 4; aspect = VK_IMAGE_ASPECT_DEPTH_BIT; break;
        default: break;
        }
        if (!bpp || t->samples != 1) {
            DLOG("dump: target 0x%llx %ux%u VkFormat %d not dumped\n", (unsigned long long)kv.first, t->w, t->h, (int)t->fmt);
            continue;
        }
        One o{t, VK_NULL_HANDLE, 0, nullptr, bpp, aspect};
        if (!ArenaAlloc((VkDeviceSize)t->w * t->h * bpp, &o.buf, &o.off, &o.host)) {
            DLOG("dump: no arena space for target 0x%llx %ux%u\n", (unsigned long long)kv.first, t->w, t->h);
            continue;
        }
        VkBufferImageCopy rg{};
        rg.bufferOffset = o.off;
        rg.imageSubresource = {aspect, 0, 0, 1};
        rg.imageExtent = {t->w, t->h, 1};
        vkCmdCopyImageToBuffer(cmd, t->img, VK_IMAGE_LAYOUT_GENERAL, o.buf, 1, &rg);
        list.push_back(o);
    }
    Barrier(cmd);
    ps4draw::Flush(true);
    const char* dir = getenv("PS4_VK_DUMP_DIR");
    for (const One& o : list) {
        const Target* t = o.t;
        double mn[4] = {1e30, 1e30, 1e30, 1e30}, mx[4] = {-1e30, -1e30, -1e30, -1e30}, sum[4] = {};
        const bool is_depth = o.aspect == VK_IMAGE_ASPECT_DEPTH_BIT;
        const bool hdr = t->fmt == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || t->fmt == VK_FORMAT_R16G16B16A16_SFLOAT ||
                         t->fmt == VK_FORMAT_R16G16_SFLOAT || t->fmt == VK_FORMAT_R16_SFLOAT || t->fmt == VK_FORMAT_R32_SFLOAT;
        const uint32_t nch = o.bpp == 1 || o.bpp == 2 || is_depth || t->fmt == VK_FORMAT_R32_SFLOAT ? 1
                             : t->fmt == VK_FORMAT_R16G16_SFLOAT                                    ? 2
                             : t->fmt == VK_FORMAT_B10G11R11_UFLOAT_PACK32                          ? 3
                                                                                                    : 4;
        uint64_t nonfinite = 0;
        const uint32_t qw = std::max(1u, t->w / 4), qh = std::max(1u, t->h / 4);
        std::vector<uint8_t> img((size_t)qw * qh * 3);
        auto texel = [&](uint32_t x, uint32_t y, float* v) {
            DecodeTexel(t->fmt, o.host + ((size_t)y * t->w + x) * o.bpp, v);
        };
        for (uint32_t y = 0; y < t->h; y += 4)
            for (uint32_t x = 0; x < t->w; x += 4) {
                float v[4];
                texel(x, y, v);
                for (uint32_t c = 0; c < nch; ++c) {
                    if (!std::isfinite(v[c])) {
                        nonfinite++;
                        v[c] = 0;
                    }
                    mn[c] = std::min<double>(mn[c], v[c]);
                    mx[c] = std::max<double>(mx[c], v[c]);
                    sum[c] += v[c];
                }
                const uint32_t qx = x / 4, qy = y / 4;
                if (qx < qw && qy < qh)
                    for (int c = 0; c < 3; ++c) {
                        float f = nch == 1 ? v[0] : v[c];
                        if (hdr) f = 1.f - expf(-std::max(0.f, f)); // a float target's values above 1 stay visible
                        img[((size_t)qy * qw + qx) * 3 + c] = (uint8_t)(std::min(1.f, std::max(0.f, f)) * 255.f + 0.5f);
                    }
            }
        const double n = (double)((t->w + 3) / 4) * ((t->h + 3) / 4);
        DLOG("dump: target 0x%llx %ux%u VkFormat %d: min %.3g %.3g %.3g %.3g  max %.3g %.3g %.3g %.3g  mean %.3g %.3g %.3g %.3g\n",
             (unsigned long long)t->addr, t->w, t->h, (int)t->fmt, mn[0], nch > 1 ? mn[1] : 0, nch > 2 ? mn[2] : 0, nch > 3 ? mn[3] : 0,
             mx[0], nch > 1 ? mx[1] : 0, nch > 2 ? mx[2] : 0, nch > 3 ? mx[3] : 0, sum[0] / n, nch > 1 ? sum[1] / n : 0,
             nch > 2 ? sum[2] / n : 0, nch > 3 ? sum[3] / n : 0);
        if (nonfinite) DLOG("dump: target 0x%llx has %llu NaN or infinite values (counted as 0 above)\n", (unsigned long long)t->addr,
                            (unsigned long long)nonfinite);
        char path[512];
        snprintf(path, sizeof path, "%s/dump_f%llu_%llx_%ux%u_fmt%d.ppm", dir ? dir : "/sdcard/PS4Recomp", (unsigned long long)D.presented,
                 (unsigned long long)t->addr, t->w, t->h, (int)t->fmt);
        if (FILE* f = fopen(path, "wb")) {
            fprintf(f, "P6\n%u %u\n255\n", qw, qh);
            fwrite(img.data(), 1, img.size(), f);
            fclose(f);
        } else {
            DLOG("dump: cannot write %s\n", path);
        }
    }
}

bool PresentImpl(GuestContext* ctx, uint64_t addr, uint32_t width, uint32_t height, uint32_t pitch, uint32_t tiling_mode,
                 uint32_t pixel_format, std::function<void()> on_done) {
    (void)ctx;
    (void)pitch;
    (void)tiling_mode;
    if (!D.ok) return false;
    ++D.presented;
    const long dump_frame = DebugFrame();
    if (dump_frame > 0 && (long)D.presented == dump_frame) DumpTargets();
    static const uint64_t trace_addr = getenv("PS4_VK_TRACE_TARGET") ? strtoull(getenv("PS4_VK_TRACE_TARGET"), nullptr, 16) : 0;
    if (trace_addr && dump_frame > 0 && (long)D.presented == dump_frame)
        if (Target* tt = FindColorTarget(trace_addr)) TraceDraw(tt, nullptr, D.drawn, "state at the present before the traced frame");
    Target* t = FindColorTarget(addr);
    static int logged;
    if (logged++ < 6) {
        DLOG("present 0x%llx %ux%u: %s (%zu color targets known:", (unsigned long long)addr, width, height,
             t ? "matches a render target" : "NO render target at that address", D.colors.size());
        int n = 0;
        for (auto& kv : D.colors) {
            if (n++ >= 6) break;
            fprintf(stderr, " 0x%llx %ux%u fmt %d", (unsigned long long)kv.first, kv.second->w, kv.second->h, (int)kv.second->fmt);
        }
        fprintf(stderr, ")\n");
    }
    bool srgb = false;
    const ps4gnm::RowFmt rf = t ? RowFmtOf(t->fmt, &srgb) : ps4gnm::RowFmt::Unknown;
    if (!t || rf == ps4gnm::RowFmt::Unknown || t->samples != 1) return false;
    const uint32_t w = std::min(width, t->w), h = std::min(height, t->h);
    static const bool cpu_present = getenv("PS4_GNM_VK_CPU_PRESENT") != nullptr;
    if (!cpu_present && (srgb || (!ps4gnm::IsLinearVideoOut(pixel_format) &&
                                  (t->fmt == VK_FORMAT_B8G8R8A8_UNORM || t->fmt == VK_FORMAT_R8G8B8A8_UNORM)))) {
        // GPU presentation: the finished target goes into the swapchain (a blit, or the output pass when the output gamma is
        // not 1), no pixels go through the CPU. An sRGB target's bytes are the display's as they are.
        VkCommandBuffer cmd = Cmd();
        EndPass(cmd, 12);
        Barrier(cmd);
        D.written_since_barrier = false;
        const auto t_flush = std::chrono::steady_clock::now();
        ps4draw::Flush(true);
        const auto t_present = std::chrono::steady_clock::now();
        const int pr = ps4_metal_screen_present_vk_image((uint64_t)t->img, (int)w, (int)h, (int)t->fmt);
        const auto t_done = std::chrono::steady_clock::now();
        if (pr != -2) {
            if (on_done) on_done();
            static uint64_t gframes;
            static double flush_ms, present_ms;
            static std::chrono::steady_clock::time_point window_start;
            using Ms = std::chrono::duration<double, std::milli>;
            if (gframes == 0) window_start = t_flush;
            flush_ms += Ms(t_present - t_flush).count();
            present_ms += Ms(t_done - t_present).count();
            ++gframes;
            if (gframes % 120 == 0) {
                const double wall_ms = Ms(t_done - window_start).count();
                DLOG("present timing, last 120 frames: %.1f ms per frame (%.1f fps); waiting for the GPU %.2f ms, "
                     "blit + display pacing %.2f ms, everything else %.2f ms\n",
                     wall_ms / 120, 120000.0 / wall_ms, flush_ms / 120, present_ms / 120,
                     (wall_ms - flush_ms - present_ms) / 120);
                flush_ms = present_ms = 0;
                window_start = t_done;
                LogSmallTargets();
                PrintDrawStats();
            }
            return true;
        }
        // not possible now (no output pass on this device): the CPU path below presents this frame
    }
    const uint32_t bpe = ps4gnm::RowFmtBytes(rf);
    const VkDeviceSize bytes = (VkDeviceSize)t->w * t->h * bpe;
    if (g_readback.size < bytes) {
        FreeChunk(g_readback);
        if (!MakeHostBuffer(bytes + (bytes >> 2), VK_BUFFER_USAGE_TRANSFER_DST_BIT, &g_readback)) return false;
    }
    VkCommandBuffer cmd = Cmd();
    EndPass(cmd, 12);
    VkBufferImageCopy r{};
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {t->w, t->h, 1};
    vkCmdCopyImageToBuffer(cmd, t->img, VK_IMAGE_LAYOUT_GENERAL, g_readback.buf, 1, &r);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    D.written_since_barrier = false;
    ps4draw::Flush(true);
    std::vector<uint8_t> bgra((size_t)w * h * 4);
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* row = bgra.data() + (size_t)y * w * 4;
        ps4gnm::ConvertRow(rf, g_readback.map + (size_t)y * t->w * bpe, row, w);
        if (!srgb) ps4gnm::EncodeLinearVideoOut(pixel_format, row, w);
    }
    {
        static uint64_t n;
        static bool last_black = true;
        ++n;
        uint64_t nz = 0;
        uint8_t mx = 0;
        for (size_t i = 0; i < bgra.size(); i += 4) {
            const uint8_t m = std::max({bgra[i], bgra[i + 1], bgra[i + 2]});
            nz += m != 0;
            mx = std::max(mx, m);
        }
        // Logged for the first presents, every 240th, and whenever the picture turns black or stops being black.
        if (n <= 4 || n % 240 == 0 || (nz == 0) != last_black) {
            last_black = nz == 0;
            DLOG("present #%llu: %llu of %u pixels not black (brightest channel %u), target format %d, %llu draws drawn so far\n",
                 (unsigned long long)n, (unsigned long long)nz, w * h, (unsigned)mx, (int)t->fmt, (unsigned long long)D.drawn);
            // the other color targets, to see where the picture is made
            int shown = 0;
            for (auto& kv : D.colors) {
                Target* o = kv.second.get();
                bool osrgb = false;
                const ps4gnm::RowFmt orf = RowFmtOf(o->fmt, &osrgb);
                if (o == t || orf == ps4gnm::RowFmt::Unknown || shown++ >= 6) continue;
                const uint32_t obpe = ps4gnm::RowFmtBytes(orf);
                const VkDeviceSize obytes = (VkDeviceSize)o->w * o->h * obpe;
                if (g_readback.size < obytes) {
                    FreeChunk(g_readback);
                    if (!MakeHostBuffer(obytes + (obytes >> 2), VK_BUFFER_USAGE_TRANSFER_DST_BIT, &g_readback)) break;
                }
                VkCommandBuffer c2 = Cmd();
                EndPass(c2, 6);
                VkImage rd = o->img;
                VkImage tmp = VK_NULL_HANDLE;
                VkDeviceMemory tmpmem = VK_NULL_HANDLE;
                if (o->samples > 1) {
                    // a multisampled target is resolved into a temporary image first
                    if (!CreateImage(VK_IMAGE_TYPE_2D, o->fmt, {o->w, o->h, 1}, 1, 1,
                                     VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, 0, &tmp, &tmpmem))
                        continue;
                    ImgBarrier(c2, tmp, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
                    VkImageResolve rr{};
                    rr.srcSubresource = rr.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    rr.extent = {o->w, o->h, 1};
                    vkCmdResolveImage(c2, o->img, VK_IMAGE_LAYOUT_GENERAL, tmp, VK_IMAGE_LAYOUT_GENERAL, 1, &rr);
                    Barrier(c2);
                    rd = tmp;
                }
                VkBufferImageCopy r2{};
                r2.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                r2.imageExtent = {o->w, o->h, 1};
                vkCmdCopyImageToBuffer(c2, rd, VK_IMAGE_LAYOUT_GENERAL, g_readback.buf, 1, &r2);
                VkMemoryBarrier mb2{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                mb2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                mb2.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
                vkCmdPipelineBarrier(c2, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb2, 0, nullptr, 0, nullptr);
                ps4draw::Flush(true);
                std::vector<uint8_t> px((size_t)o->w * 4);
                uint64_t onz = 0;
                uint8_t omx = 0;
                for (uint32_t y = 0; y < o->h; ++y) {
                    ps4gnm::ConvertRow(orf, g_readback.map + (size_t)y * o->w * obpe, px.data(), o->w);
                    for (size_t i = 0; i < px.size(); i += 4) {
                        const uint8_t m = std::max({px[i], px[i + 1], px[i + 2]});
                        onz += m != 0;
                        omx = std::max(omx, m);
                    }
                }
                if (tmp) {
                    vkDestroyImage(D.vk->device, tmp, nullptr);
                    vkFreeMemory(D.vk->device, tmpmem, nullptr);
                }
                DLOG("  target 0x%llx %ux%u fmt %d x%u samples: %llu pixels not black (brightest %u)\n", (unsigned long long)o->addr, o->w, o->h,
                     (int)o->fmt, o->samples, (unsigned long long)onz, (unsigned)omx);
            }
        }
    }
    ps4_metal_screen_present_frame(bgra.data(), (size_t)w * 4, (int)w, (int)h);
    if (on_done) on_done();
    static uint64_t frames;
    if (++frames % 120 == 1) PrintDrawStats();
    return true;
}

void PrintDrawStats() {
    ps4_gnm_print_sync_stats();
    DLOG("draw stats: %llu draws, %llu drawn, %llu resolves, %llu passes, %llu texture uploads; skipped:", (unsigned long long)D.draws,
         (unsigned long long)D.drawn, (unsigned long long)D.resolves, (unsigned long long)D.passes, (unsigned long long)D.tex_uploads);
    bool any = false;
    for (int i = 0; i < kSkipCount; ++i)
        if (D.skipped[i]) {
            fprintf(stderr, " %s=%llu", kSkipName[i], (unsigned long long)D.skipped[i]);
            any = true;
        }
    fprintf(stderr, "%s; unimplemented work skipped so far: %llu\n", any ? "" : " none",
            (unsigned long long)g_vk_skipped_work.load());
    DLOG("  fast clears: %llu guest fills seen, %llu armed a CMASK, %llu targets cleared\n", (unsigned long long)D.meta_fills,
         (unsigned long long)D.meta_armed, (unsigned long long)D.meta_taken);
    DLOG("  guest fills that cleared a whole render target on the GPU: %llu\n", (unsigned long long)D.fill_clears);
    DLOG("  depth buffers cleared by a guest fill of their HTILE: %llu\n", (unsigned long long)D.htile_clears);
    DLOG("  compute fills of a render target or CMASK done without running the shader: %llu\n", (unsigned long long)D.fills_emulated);
    DLOG("  depth/stencil clears by DB_RENDER_CONTROL: %llu\n", (unsigned long long)D.depth_clears);
    if (g_tex_checked) DLOG("  exact texture check: %llu binds of small textures checked, %llu stale\n", (unsigned long long)g_tex_checked, (unsigned long long)g_tex_stale);
    DLOG("  compute dispatches run: %llu, words written back to guest memory: %llu\n", (unsigned long long)D.compute_runs,
         (unsigned long long)D.compute_words_back);
    DLOG("  render passes begun: %llu after another target set, %llu with none open (%llu ended by sampling a target written in the pass)\n",
         (unsigned long long)D.pass_key_changes, (unsigned long long)D.pass_reopens, (unsigned long long)D.pass_feedback_ends);
    DLOG("  descriptor pools: %llu created, %llu recycled; a pool was needed %llu times for a frame without one and %llu times because an allocation failed; %llu sets allocated\n",
         (unsigned long long)g_pools_created, (unsigned long long)g_pools_reused, (unsigned long long)g_pools_for_empty_frame,
         (unsigned long long)g_pools_for_failure, (unsigned long long)g_sets_allocated);
    for (int i = 0; i < kEndReasons; ++i)
        if (g_end_why[i]) DLOG("  render passes ended by %s: %llu\n", kEndName[i], (unsigned long long)g_end_why[i]);
    DLOG("  pipelines: %llu made in %.1f ms (cache file %llu bytes)\n", (unsigned long long)g_pipes_made, g_pipe_make_ns / 1e6,
         (unsigned long long)g_pipe_cache_bytes);
    for (int i = 0; i < kProfParts; ++i)
        if (g_prof.calls[i])
            DLOG("  draw time, %s: %.1f ms total over %llu calls (%.1f us each), %.1f MB\n", kProfName[i], g_prof.ns[i] / 1e6,
                 (unsigned long long)g_prof.calls[i], g_prof.ns[i] / 1e3 / g_prof.calls[i], g_prof.bytes[i] / 1048576.0);
    DLOG("  occlusion queries: %llu ZPASS_DONE events, %llu draws counted, %llu not counted (ring full), %zu open, running count %llu\n",
         (unsigned long long)g_oc.events, (unsigned long long)g_oc.counted_draws, (unsigned long long)g_oc.dropped_draws, g_oc.open.size(),
         (unsigned long long)g_oc.total);
    for (auto& kv : D.target_draws) DLOG("  draws into target 0x%llx: %llu\n", (unsigned long long)kv.first, (unsigned long long)kv.second);
}

void ShutdownDraw() {
    if (!D.vk || !D.vk->device) return;
    vkDeviceWaitIdle(D.vk->device);
    SavePipelineCache(true);
    // Resources are left to the process exit: the device outlives this module.
    D.inited = false;
}

} // namespace vkr
} // namespace ps4draw

#endif
