// SPDX-License-Identifier: GPL-2.0-or-later
//
// Runtime side of the shadgpu bridge (see ps4_shadgpu.h and 3rdparty/shadgpu/bridge). The library
// is optional: its entry points are weak, so a build without it links and ps4_shadgpu_active()
// is 0.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ps4_shadgpu.h"

#if defined(__ANDROID__)

#include "ps4_equeue.h"
#include "ps4_sfo.h"
#include "ps4_kernel_sys.h"
#include "recomp_runtime.h"
#include "ps4_android_host.h"

#include <android/native_activity.h>
#include <android/native_window.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <libgen.h>
#include <sys/stat.h>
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
extern void shadgpu_guest_write(uint64_t addr, uint64_t size) __attribute__((weak));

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

// ---- Custom Vulkan driver (a Turnip build), loaded with libadrenotools. The sparse buffers the video
// core needs are missing from the system Adreno driver. Put the driver's .so (and its meta.json, if
// it came with one) in /sdcard/PS4Recomp/driver/. Without it the system driver is used.
extern void *adrenotools_open_libvulkan(int dlopen_mode, int feature_flags, const char *tmp_lib_dir,
                                        const char *hook_lib_dir, const char *custom_driver_dir,
                                        const char *custom_driver_name, const char *file_redirect_dir,
                                        void **user_mapping_handle) __attribute__((weak));
#define ADRENOTOOLS_DRIVER_CUSTOM_FLAG 1
#define DRIVER_SRC_DIR "/storage/emulated/0/PS4Recomp/driver"

static int copy_file_if_changed(const char *from, const char *to) {
    struct stat a, b;
    if (stat(from, &a) != 0) return -1;
    if (stat(to, &b) == 0 && a.st_size == b.st_size && b.st_mtime >= a.st_mtime) return 0;
    int in = open(from, O_RDONLY);
    if (in < 0) return -1;
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        close(in);
        return -1;
    }
    char buf[1 << 16];
    ssize_t n;
    int rc = 0;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        if (write(out, buf, (size_t)n) != n) {
            rc = -1;
            break;
        }
    }
    if (n < 0) rc = -1;
    close(in);
    close(out);
    return rc;
}

static void start_once_marker(void) {}

static void *load_custom_vulkan(void) {
    if (!adrenotools_open_libvulkan) return NULL;
    DIR *d = opendir(DRIVER_SRC_DIR);
    if (!d) return NULL;
    char name[256] = "";
    // meta.json of an AdrenoTools driver package names the library.
    char meta[512];
    snprintf(meta, sizeof(meta), "%s/meta.json", DRIVER_SRC_DIR);
    FILE *f = fopen(meta, "r");
    if (f) {
        char txt[4096];
        size_t n = fread(txt, 1, sizeof(txt) - 1, f);
        fclose(f);
        txt[n] = 0;
        const char *p = strstr(txt, "\"libraryName\"");
        if (p && (p = strchr(p + 13, ':')) && (p = strchr(p, '"'))) {
            const char *e = strchr(p + 1, '"');
            if (e && (size_t)(e - p - 1) < sizeof(name)) {
                memcpy(name, p + 1, (size_t)(e - p - 1));
                name[e - p - 1] = 0;
            }
        }
    }
    if (!name[0]) {
        struct dirent *e;
        while ((e = readdir(d))) {
            size_t l = strlen(e->d_name);
            if (l > 3 && strcmp(e->d_name + l - 3, ".so") == 0 && l < sizeof(name)) {
                strcpy(name, e->d_name);
                break;
            }
        }
    }
    closedir(d);
    if (!name[0]) return NULL;

    ANativeActivity *act = ps4_android_activity();
    if (!act || !act->internalDataPath) return NULL;
    char dst_dir[512], tmp_dir[512], from[768], to[768];
    snprintf(dst_dir, sizeof(dst_dir), "%s/driver/", act->internalDataPath);
    snprintf(tmp_dir, sizeof(tmp_dir), "%s/tmp/", act->internalDataPath);
    char base[512];
    snprintf(base, sizeof(base), "%s/driver", act->internalDataPath);
    mkdir(base, 0700);
    mkdir(tmp_dir, 0700);
    snprintf(from, sizeof(from), "%s/%s", DRIVER_SRC_DIR, name);
    snprintf(to, sizeof(to), "%s%s", dst_dir, name);
    if (copy_file_if_changed(from, to) != 0) {
        fprintf(stderr, "[shadgpu] custom driver %s: cannot copy it into the app\n", from);
        return NULL;
    }
    // The hook libraries sit next to this library once the APK extracts its native libraries.
    Dl_info info;
    char hook_dir[512] = "";
    if (dladdr((void *)start_once_marker, &info) && info.dli_fname) {
        snprintf(hook_dir, sizeof(hook_dir), "%s", info.dli_fname);
        char *slash = strrchr(hook_dir, '/');
        if (slash) slash[1] = 0;
    }
    void *h = adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM_FLAG, tmp_dir, hook_dir,
                                         dst_dir, name, NULL, NULL);
    if (!h) {
        fprintf(stderr, "[shadgpu] custom driver %s did not load (hook libraries in %s)\n", name, hook_dir);
        return NULL;
    }
    void *gipa = dlsym(h, "vkGetInstanceProcAddr");
    fprintf(stderr, "[shadgpu] custom Vulkan driver %s %s\n", name, gipa ? "loaded" : "has no vkGetInstanceProcAddr");
    return gipa;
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
    host.vk_get_instance_proc_addr = load_custom_vulkan();
    host.mem_base = (const uint8_t *)g_ctx->mem_base;
    host.mem_size = g_ctx->mem_size;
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

void ps4_shadgpu_guest_write(const void *host_ptr, size_t size) {
    if (!g_active || !shadgpu_guest_write || !g_ctx || size == 0) return;
    const uint64_t p = (uint64_t)(uintptr_t)host_ptr;
    const uint64_t base = (uint64_t)(uintptr_t)g_ctx->mem_base;
    if (p < base || p - base >= g_ctx->mem_size) return;
    shadgpu_guest_write(p - base, size);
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
void ps4_shadgpu_guest_write(const void *host_ptr, size_t size) {
    (void)host_ptr;
    (void)size;
}

#endif
