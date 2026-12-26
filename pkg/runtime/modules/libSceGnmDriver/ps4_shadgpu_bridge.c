// SPDX-License-Identifier: GPL-2.0-or-later
//
// Runtime side of the shadgpu bridge (see ps4_shadgpu.h and 3rdparty/shadgpu/bridge). The library
// is optional: its entry points are weak, so a build without it links and ps4_shadgpu_active()
// is 0.
#include "ps4_shadgpu.h"

#if defined(__ANDROID__)

#include "ps4_equeue.h"
#include "ps4_sfo.h"
#include "ps4_kernel_sys.h"
#include "recomp_runtime.h"
#include "ps4_android_host.h"

#include <android/native_window.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "shadgpu_host.h"

extern void shadgpu_set_host(const ShadgpuHost *host) __attribute__((weak));
extern void shadgpu_set_window(void *native_window, int width, int height) __attribute__((weak));
extern void shadgpu_init(void) __attribute__((weak));
extern void *shadgpu_resolve(const char *nid) __attribute__((weak));
extern int shadgpu_handle_fault(void *ucontext, void *fault_addr) __attribute__((weak));

// Set by recomp_init_runtime when guest memory is a shared mapping with an identity view.
extern int g_guest_identity_view;

static GuestContext *g_ctx;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static int g_active;

static void host_protect(uint64_t addr, uint64_t size, int perms) {
    int prot = 0;
    if (perms & 1) prot |= PROT_READ;
    if (perms & 2) prot |= PROT_WRITE;
    if (perms & 4) prot |= PROT_EXEC;
    // The guest's own view carries the tracking; shadgpu reads and writes the identity view.
    if (addr < g_ctx->mem_size && size <= g_ctx->mem_size - addr)
        mprotect(g_ctx->mem_base + addr, size, prot);
}

static int host_usable_regions(uint64_t *pairs, int max_pairs) {
    if (max_pairs < 1) return 0;
    pairs[0] = 0x10000;
    pairs[1] = g_ctx->mem_size;
    return 1;
}

static int host_equeue_exists(int32_t eq) { return ps4_equeue_exists(eq); }

static int host_equeue_add_event(int32_t eq, uint64_t ident, int16_t filter, uint16_t flags,
                                 uint32_t fflags, int64_t data, uint64_t udata) {
    return ps4_equeue_add_event(eq, ident, filter, flags, fflags, data, udata);
}

static int host_equeue_remove_event(int32_t eq, uint64_t ident, int16_t filter) {
    return ps4_equeue_remove_event(eq, ident, filter);
}

static int host_equeue_trigger_event(int32_t eq, uint64_t ident, int16_t filter, int64_t data) {
    return ps4_equeue_trigger_event(eq, ident, filter, data);
}

static void start_once(void) {
    const char *gpu = getenv("PS4_GPU");
    if (!gpu || strcmp(gpu, "shadgpu") != 0) return;
    if (!shadgpu_init || !shadgpu_set_host || !shadgpu_set_window || !shadgpu_resolve) {
        fprintf(stderr, "[shadgpu] PS4_GPU=shadgpu, but this build does not link the library\n");
        return;
    }
    if (!g_guest_identity_view || !g_ctx) {
        fprintf(stderr, "[shadgpu] guest memory has no identity view; keeping the built-in renderer\n");
        return;
    }
    // The presenter needs the surface at start; the activity may not have one yet.
    ANativeWindow *window = NULL;
    for (int i = 0; i < 600 && !(window = ps4_android_window_acquire()); i++) {
        struct timespec ts = {0, 50 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    if (!window) {
        fprintf(stderr, "[shadgpu] no window after 30 s; keeping the built-in renderer\n");
        return;
    }
    static ShadgpuHost host;
    static char title_id[64], title[256], app_ver[32];
    Ps4SfoContext sfo = {0};
    if (ps4_sfo_find_and_load(&sfo)) {
        int32_t v = 0;
        ps4_sfo_get_string(&sfo, "TITLE_ID", title_id, sizeof(title_id));
        ps4_sfo_get_string(&sfo, "TITLE", title, sizeof(title));
        ps4_sfo_get_string(&sfo, "APP_VER", app_ver, sizeof(app_ver));
        if (ps4_sfo_get_int(&sfo, "SYSTEM_VER", &v)) host.system_ver = (uint32_t)v;
        if (ps4_sfo_get_int(&sfo, "ATTRIBUTE", &v)) host.psf_attributes = (uint32_t)v;
        ps4_sfo_free(&sfo);
    }
    host.title_id = title_id;
    host.title = title;
    host.app_ver = app_ver;
    host.sdk_ver = ps4_compiled_sdk_version(g_ctx);
    host.protect = host_protect;
    host.usable_regions = host_usable_regions;
    host.equeue_exists = host_equeue_exists;
    host.equeue_add_event = host_equeue_add_event;
    host.equeue_remove_event = host_equeue_remove_event;
    host.equeue_trigger_event = host_equeue_trigger_event;
    host.cache_dir = "/storage/emulated/0/PS4Recomp/shadgpu";
    shadgpu_set_host(&host);
    shadgpu_set_window(window, ANativeWindow_getWidth(window), ANativeWindow_getHeight(window));
    shadgpu_init();
    g_active = 1;
    fprintf(stderr, "[shadgpu] active\n");
}

int ps4_shadgpu_active(void) { return g_active; }

typedef uint64_t (*ShadgpuFn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                              uint64_t, double, double, double, double, double, double, double,
                              double, uint64_t, uint64_t, uint64_t, uint64_t);

int ps4_shadgpu_forward(GuestContext *ctx, const char *nid) {
    if (!shadgpu_resolve) return 0;
    if (!g_ctx) g_ctx = ctx->process_ctx ? ctx->process_ctx : ctx;
    pthread_once(&g_once, start_once);
    if (!g_active) return 0;
    ShadgpuFn fn = (ShadgpuFn)shadgpu_resolve(nid);
    if (!fn) return 0;

    // Stack arguments sit above the return address.
    uint64_t st[6] = {0};
    if (ctx->rsp && ctx->rsp + 8 + sizeof(st) < ctx->mem_size)
        memcpy(st, ctx->mem_base + ctx->rsp + 8, sizeof(st));
    double xd[8];
    for (int i = 0; i < 8; i++) memcpy(&xd[i], &ctx->xmm[i], sizeof(double));

    ctx->rax = fn(ctx->rdi, ctx->rsi, ctx->rdx, ctx->rcx, ctx->r8, ctx->r9, st[0], st[1], xd[0],
                  xd[1], xd[2], xd[3], xd[4], xd[5], xd[6], xd[7], st[2], st[3], st[4], st[5]);
    return 1;
}

int ps4_shadgpu_fault(void *ucontext, void *fault_addr) {
    if (!g_active || !shadgpu_handle_fault || !g_ctx) return 0;
    uint64_t a = (uint64_t)(uintptr_t)fault_addr;
    uint64_t base = (uint64_t)(uintptr_t)g_ctx->mem_base;
    if (a >= base && a < base + g_ctx->mem_size) a -= base;
    else if (a >= g_ctx->mem_size) return 0;
    return shadgpu_handle_fault(ucontext, (void *)(uintptr_t)a);
}

#else // !__ANDROID__: shadgpu is an Android-only video core.

int ps4_shadgpu_active(void) { return 0; }
int ps4_shadgpu_forward(GuestContext *ctx, const char *nid) {
    (void)ctx;
    (void)nid;
    return 0;
}
int ps4_shadgpu_fault(void *ucontext, void *fault_addr) {
    (void)ucontext;
    (void)fault_addr;
    return 0;
}

#endif
