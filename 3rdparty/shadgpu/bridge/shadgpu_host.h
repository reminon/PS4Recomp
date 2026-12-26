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
    // Signal a guest event queue event. Returns non-zero when the event existed.
    int (*trigger_event)(int64_t equeue, uint64_t ident, int16_t filter, void* data);
    // Directory used for shader and pipeline caches (null-terminated, writable).
    const char* cache_dir;
} ShadgpuHost;

void shadgpu_set_host(const ShadgpuHost* host);
// Hand over the presentation surface (ANativeWindow*) and its size. Must precede shadgpu_init.
void shadgpu_set_window(void* native_window, int width, int height);
// Registers the sceGnmDriver and sceVideoOut functions. Call once after the host is set.
void shadgpu_init(void);
// Resolve a registered function by NID (as in PS4 symbol names). Returns null when unknown.
void* shadgpu_resolve(const char* nid);

#ifdef __cplusplus
}
#endif
