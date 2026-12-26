// Implementations behind the shim headers, bridged to the PS4Recomp runtime.
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <sys/resource.h>

#include "shadgpu_host.h"
#include "common/elf_info.h"
#include "compat/guest_memory.h"
#include "common/path_util.h"
#include "common/thread.h"
#include "core/libraries/kernel/equeue.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/time.h"
#include "core/memory.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "core/signals.h"
#include "common/logging/log.h"
#include "video_core/renderdoc.h"

static ShadgpuHost g_host{};
namespace {
bool ReadGuestMemory(void*, u64 addr, void* dst, u64 size) {
    if (addr == 0 || addr >= g_host.mem_size || size > g_host.mem_size - addr) {
        return false;
    }
    std::memcpy(dst, g_host.mem_base + addr, size);
    return true;
}
} // namespace

void ShadgpuInstallGuestReader() {
    if (g_host.mem_base) {
        GcnShim::SetDefaultGuestMemory(&ReadGuestMemory, nullptr);
    }
}

void* ShadgpuCustomVkLoader() {
    return g_host.vk_get_instance_proc_addr;
}
extern "C" void shadgpu_set_host(const ShadgpuHost* host) {
    g_host = *host;
}

namespace Core {
void AddressSpace::Protect(VAddr virtual_addr, u64 size, MemoryPermission perms) {
    if (g_host.protect) {
        g_host.protect(virtual_addr, size, static_cast<int>(perms));
    }
}

boost::icl::interval_set<VAddr> AddressSpace::GetUsableRegions() {
    boost::icl::interval_set<VAddr> set;
    u64 pairs[256];
    const int n = g_host.usable_regions ? g_host.usable_regions(pairs, 128) : 0;
    for (int i = 0; i < n; i++) {
        set += boost::icl::interval<VAddr>::right_open(pairs[2 * i], pairs[2 * i + 1]);
    }
    return set;
}

void MemoryManager::SetRasterizer(Vulkan::Rasterizer* rasterizer_) {
    rasterizer = rasterizer_;
    // The runtime, not this class, maps guest memory, so the video core is told up front that every
    // usable guest range is GPU-visible (upstream does this per sceKernelMap* call).
    if (rasterizer) {
        for (const auto& range : impl.GetUsableRegions()) {
            rasterizer->MapMemory(range.lower(), range.upper() - range.lower());
        }
    }
}

u64 MemoryManager::ClampRangeSize(VAddr virtual_addr, u64 size) {
    const auto regions = impl.GetUsableRegions();
    const auto it = regions.find(virtual_addr);
    if (it == regions.end()) {
        return 0;
    }
    return std::min<u64>(size, it->upper() - virtual_addr);
}

void MemoryManager::CopySparseMemory(VAddr source, u8* dest, u64 size) {
    const u64 valid = ClampRangeSize(source, size);
    std::memcpy(dest, reinterpret_cast<const void*>(source), valid);
    if (valid < size) {
        std::memset(dest + valid, 0, size - valid);
    }
}

bool MemoryManager::TryWriteBacking(void* address, const void* data, u64 size) {
    if (ClampRangeSize(reinterpret_cast<VAddr>(address), size) != size) {
        return false;
    }
    std::memcpy(address, data, size);
    return true;
}

void MemoryManager::InvalidateMemory(VAddr, u64) {}
} // namespace Core

namespace Libraries::Kernel {
bool EqueueInternal::AddEvent(EqueueEvent& event) {
    if (!g_host.equeue_add_event) {
        return false;
    }
    const auto& ev = event.event;
    g_host.equeue_add_event(static_cast<int32_t>(m_handle), ev.ident, static_cast<s16>(ev.filter),
                            ev.flags, ev.fflags, static_cast<int64_t>(ev.data),
                            reinterpret_cast<u64>(ev.udata));
    std::scoped_lock lock{m_mutex};
    std::erase_if(m_events, [&](const EqueueEvent& e) { return e == event; });
    m_events.push_back(std::move(event));
    return true;
}
bool EqueueInternal::RemoveEvent(u64 id, s16 filter) {
    {
        std::scoped_lock lock{m_mutex};
        std::erase_if(m_events, [&](const EqueueEvent& e) {
            return e.event.ident == id && static_cast<s16>(e.event.filter) == filter;
        });
    }
    return g_host.equeue_remove_event &&
           g_host.equeue_remove_event(static_cast<int32_t>(m_handle), id, filter) != 0;
}
bool EqueueInternal::TriggerEvent(u64 ident, s16 filter, void* trigger_data) {
    if (!g_host.equeue_trigger_event) {
        return false;
    }
    // The event data as shadPS4's EqueueEvent computes it for each filter.
    int64_t data = 0;
    {
        std::scoped_lock lock{m_mutex};
        bool found = false;
        for (auto& event : m_events) {
            if (event.event.ident != ident || static_cast<s16>(event.event.filter) != filter) {
                continue;
            }
            found = true;
            if (filter == OrbisKernelEvent::Filter::VideoOut) {
                event.TriggerDisplay(trigger_data);
                data = static_cast<int64_t>(event.event.data);
            } else if (filter == OrbisKernelEvent::Filter::User) {
                event.TriggerUser(trigger_data);
                data = static_cast<int64_t>(reinterpret_cast<u64>(trigger_data));
            } else if (filter == OrbisKernelEvent::Filter::Timer ||
                       filter == OrbisKernelEvent::Filter::HrTimer) {
                event.TriggerTimer();
                data = static_cast<int64_t>(event.event.data);
            } else {
                event.Trigger(trigger_data);
                data = static_cast<int64_t>(event.event.data);
            }
        }
        if (!found) {
            return false;
        }
    }
    return g_host.equeue_trigger_event(static_cast<int32_t>(m_handle), ident, filter, data) != 0;
}

EqueueInternal* GetEqueue(OrbisKernelEqueue eq) {
    if (!g_host.equeue_exists || !g_host.equeue_exists(static_cast<int32_t>(eq))) {
        return nullptr;
    }
    static std::mutex mutex;
    static std::unordered_map<OrbisKernelEqueue, std::unique_ptr<EqueueInternal>> queues;
    std::scoped_lock lock{mutex};
    auto& q = queues[eq];
    if (!q) {
        q = std::make_unique<EqueueInternal>(eq, "guest");
    }
    return q.get();
}

u64 PS4_SYSV_ABI sceKernelGetEventData(const OrbisKernelEvent* ev) {
    return ev->data;
}

u64 PS4_SYSV_ABI sceKernelGetTscFrequency() {
    return 1'000'000'000ULL;
}
u64 PS4_SYSV_ABI sceKernelReadTsc() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<u64>(ts.tv_sec) * 1'000'000'000ULL + static_cast<u64>(ts.tv_nsec);
}
u64 PS4_SYSV_ABI sceKernelGetProcessTime() {
    return sceKernelReadTsc() / 1000;
}
s32 PS4_SYSV_ABI sceKernelIsNeoMode() {
    return 1;
}
s32 PS4_SYSV_ABI sceKernelGetCompiledSdkVersion(s32* ver) {
    *ver = static_cast<s32>(g_host.sdk_ver);
    return 0;
}
} // namespace Libraries::Kernel

namespace Common {
void SetCurrentThreadName(const char* name) {
    pthread_setname_np(pthread_self(), name);
}
void SetCurrentThreadRealtime(std::chrono::nanoseconds) {}

AccurateTimer::AccurateTimer(std::chrono::nanoseconds interval) : target_interval(interval) {}
void AccurateTimer::Start() {
    start_time = std::chrono::high_resolution_clock::now();
}
void AccurateTimer::End() {
    const auto now = std::chrono::high_resolution_clock::now();
    const auto spent = now - start_time;
    if (spent < target_interval) {
        const auto wait = target_interval - spent;
        std::this_thread::sleep_for(wait);
        total_wait += wait;
    }
}

namespace FS {
std::string PathToUTF8String(const std::filesystem::path& path) {
    return path.string();
}
const std::filesystem::path& GetUserPath(PathType) {
    static const std::filesystem::path dir = [] {
        std::filesystem::path p = g_host.cache_dir ? g_host.cache_dir : "/data/local/tmp";
        std::error_code ec;
        std::filesystem::create_directories(p, ec);
        return p;
    }();
    return dir;
}
std::string GetUserPathString(PathType type) {
    return GetUserPath(type).string();
}
} // namespace FS
} // namespace Common

namespace VideoCore {
void StartCapture() {}
void EndCapture() {}
namespace {
std::atomic<u32> g_game_only_requests{0};
}
void RequestScreenshot(ScreenshotRequest request) {
    if (request == ScreenshotRequest::GameOnly) {
        g_game_only_requests.fetch_add(1, std::memory_order_relaxed);
    }
}
u32 ConsumeGameOnlyScreenshotRequests() {
    return g_game_only_requests.exchange(0, std::memory_order_acq_rel);
}
u32 ConsumeWithOverlaysScreenshotRequests() {
    return 0;
}
} // namespace VideoCore


#include <memory>
#include <string>
#include <unordered_map>

#include "core/libraries/gnmdriver/gnmdriver.h"
#include "core/libraries/libs.h"
#include "core/libraries/videoout/video_out.h"
#include "sdl_window.h"

namespace {
std::unordered_map<std::string, void*>& SymbolTable() {
    static std::unordered_map<std::string, void*> table;
    return table;
}
std::unique_ptr<Frontend::WindowSDL> g_window_storage;
} // namespace

Frontend::WindowSDL* g_window = nullptr;

namespace Core::Loader {
void SymbolsResolver::AddSymbol(const char* nid, const char*, const char*, SymbolType, u64 address) {
    SymbolTable()[nid] = reinterpret_cast<void*>(address);
}
} // namespace Core::Loader

extern "C" void shadgpu_set_window(void* native_window, int width, int height) {
    g_window_storage = std::make_unique<Frontend::WindowSDL>(native_window, width, height);
    g_window = g_window_storage.get();
}

namespace Core {
// Friend of Common::ElfInfo: fills in the running title from the host.
class Emulator {
public:
    static void SetTitle(const ShadgpuHost& h) {
        auto& i = Common::ElfInfo::Instance();
        i.game_serial = h.title_id ? h.title_id : "";
        i.title = h.title ? h.title : "";
        i.app_ver = h.app_ver ? h.app_ver : "";
        i.raw_firmware_ver = h.system_ver;
        i.firmware_ver = h.system_ver & 0xFFF00000;
        i.sdk_ver = h.sdk_ver;
        i.psf_attributes.raw = h.psf_attributes;
        i.initialized = true;
    }
};
} // namespace Core

extern "C" void shadgpu_init(void) {
    Core::Emulator::SetTitle(g_host);
    ShadgpuInstallGuestReader();
    // The log back end and the assertion hooks are the translator's (compat/shim.cpp): lines go to
    // stderr. PS4_GPU_LOG picks the level (trace, debug, info, warning, error; default warning).
    Common::Log::Level level = Common::Log::Level::Warning;
    if (const char* v = std::getenv("PS4_GPU_LOG")) {
        if (!std::strcmp(v, "trace")) level = Common::Log::Level::Trace;
        else if (!std::strcmp(v, "debug")) level = Common::Log::Level::Debug;
        else if (!std::strcmp(v, "info")) level = Common::Log::Level::Info;
        else if (!std::strcmp(v, "error")) level = Common::Log::Level::Error;
    }
    Common::Log::g_class_levels.fill(level);
    Core::Loader::SymbolsResolver sym;
    Libraries::GnmDriver::RegisterLib(&sym);
    Libraries::VideoOut::RegisterLib(&sym);
}

extern "C" void* shadgpu_resolve(const char* nid) {
    const auto& table = SymbolTable();
    const auto it = table.find(nid);
    return it == table.end() ? nullptr : it->second;
}

// The host is about to write guest memory itself (a file read into a guest buffer). Such a write
// goes through the kernel, so it neither raises a fault on tracked pages (it fails with EFAULT
// instead) nor reaches the page tracking. Tell the video core now so it drops the protection and
// treats the range as modified by the CPU.
extern "C" void shadgpu_guest_write(uint64_t addr, uint64_t size) {
    Vulkan::Rasterizer* rasterizer = Core::Memory::Instance()->GetRasterizer();
    if (rasterizer == nullptr || size == 0) {
        return;
    }
    rasterizer->InvalidateMemory(addr, size, false);
}

extern "C" int shadgpu_handle_fault(void* ucontext, void* fault_addr) {
    return Core::Signals::Instance()->DispatchAccessViolation(ucontext, fault_addr) ? 1 : 0;
}
