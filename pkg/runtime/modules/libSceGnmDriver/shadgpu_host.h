// Host interface the PS4Recomp runtime implements for the shadgpu library.
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct ShadgpuHost {
    // Change protection of an identity-mapped guest range. perms: bit0 read, bit1 write, bit2 exec.
    void (*protect)(uint64_t addr, uint64_t size, int perms);
    // Fill [begin,end) pairs of mapped guest ranges. Returns the number of pairs.
    int (*usable_regions)(uint64_t* pairs, int max_pairs);
    // Guest event queues: whether the handle names a live queue; add or update an event; remove
    // one; trigger one with its new event data (for a user event its new udata). The last two
    // return non-zero when the event existed.
    int (*equeue_exists)(int32_t equeue);
    int (*equeue_add_event)(int32_t equeue, uint64_t ident, int16_t filter, uint16_t flags,
                            uint32_t fflags, int64_t data, uint64_t udata);
    int (*equeue_remove_event)(int32_t equeue, uint64_t ident, int16_t filter);
    int (*equeue_trigger_event)(int32_t equeue, uint64_t ident, int16_t filter, int64_t data);
    // Directory used for shader and pipeline caches (null-terminated, writable).
    const char* cache_dir;
    // The running title (from param.sfo and the process parameters). Strings may be empty.
    const char* title_id;
    const char* title;
    const char* app_ver;
    uint32_t sdk_ver;        // compiled SDK version
    uint32_t system_ver;     // SYSTEM_VER (raw firmware version)
    uint32_t psf_attributes; // ATTRIBUTE
    // vkGetInstanceProcAddr of a custom Vulkan driver, or null for the system one.
    void* vk_get_instance_proc_addr;
    // The guest memory: guest address A is at mem_base + A, for A below mem_size.
    const uint8_t* mem_base;
    uint64_t mem_size;
} ShadgpuHost;

void shadgpu_set_host(const ShadgpuHost* host);
// Hand over the presentation surface (ANativeWindow*) and its size. Must precede shadgpu_init.
void shadgpu_set_window(void* native_window, int width, int height);
// Registers the sceGnmDriver and sceVideoOut functions. Call once after the host is set.
void shadgpu_init(void);
// Offers a fault on a tracked guest page to the video core. fault_addr is the guest address,
// ucontext the signal context (used to tell reads from writes). Returns non-zero when handled.
int shadgpu_handle_fault(void* ucontext, void* fault_addr);
// The host is about to write [addr, addr + size) of guest memory itself, for example a file read
// into a guest buffer. Unprotects tracked pages and marks the range as changed by the CPU.
void shadgpu_guest_write(uint64_t addr, uint64_t size);
// Resolve a registered function by NID (as in PS4 symbol names). Returns null when unknown.
void* shadgpu_resolve(const char* nid);

#ifdef __cplusplus
}
#endif
