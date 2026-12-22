// Sampling profiler of the whole process; see ps4_profile.h.
#include "ps4_profile.h"

#if defined(__ANDROID__) && defined(__aarch64__)

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <errno.h>
#include <link.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>

#define RING_BITS 18
#define RING_SIZE (1u << RING_BITS)

typedef struct {
    uint64_t pc;
    int32_t tid;
} Sample;

static Sample g_ring[RING_SIZE];
static _Atomic uint32_t g_head;

static void on_prof(int sig, siginfo_t *si, void *uc) {
    (void)sig;
    (void)si;
    const ucontext_t *u = uc;
    const uint32_t i = atomic_fetch_add_explicit(&g_head, 1, memory_order_relaxed) & (RING_SIZE - 1);
    g_ring[i].pc = (uint64_t)u->uc_mcontext.pc;
    g_ring[i].tid = (int32_t)syscall(SYS_gettid);
}

typedef struct {
    uint64_t lo, hi, base;
    char name[160];
} Module;

typedef struct {
    Module m[4096];
    int n;
} ModuleList;

static int collect_module(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    ModuleList *ml = data;
    for (int i = 0; i < info->dlpi_phnum && ml->n < 4096; i++) {
        const ElfW(Phdr) *p = &info->dlpi_phdr[i];
        if (p->p_type != PT_LOAD || !(p->p_flags & PF_X)) continue;
        Module *m = &ml->m[ml->n++];
        m->base = (uint64_t)info->dlpi_addr;
        m->lo = m->base + p->p_vaddr;
        m->hi = m->lo + p->p_memsz;
        const char *nm = info->dlpi_name && info->dlpi_name[0] ? info->dlpi_name : "(main)";
        const char *slash = strrchr(nm, '/');
        snprintf(m->name, sizeof(m->name), "%s", slash ? slash + 1 : nm);
    }
    return 0;
}

static const Module *find_module(const ModuleList *ml, uint64_t pc) {
    for (int i = 0; i < ml->n; i++)
        if (pc >= ml->m[i].lo && pc < ml->m[i].hi) return &ml->m[i];
    return NULL;
}

typedef struct {
    uint64_t key; // module index << 48 | offset >> 4
    int32_t tid;  // buckets are kept per thread
    uint32_t count;
} Bucket;

static int by_count_desc(const void *a, const void *b) {
    const uint32_t x = ((const Bucket *)a)->count, y = ((const Bucket *)b)->count;
    return x < y ? 1 : x > y ? -1 : 0;
}

typedef struct {
    int32_t tid;
    uint32_t count;
    char comm[20];
} ThreadCount;

static void thread_comm(int tid, char *out, size_t n) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
    FILE *f = fopen(path, "r");
    out[0] = 0;
    if (f) {
        if (fgets(out, (int)n, f)) out[strcspn(out, "\n")] = 0;
        fclose(f);
    }
    if (!out[0]) snprintf(out, n, "?");
}

static void report(uint32_t from, uint32_t to, int window_s) {
    const uint32_t total = to - from;
    if (!total) return;
    ModuleList *ml = calloc(1, sizeof(*ml));
    dl_iterate_phdr(collect_module, ml);
    Bucket *bk = calloc(total, sizeof(Bucket));
    uint32_t *mod_count = calloc(ml->n + 1, sizeof(uint32_t));
    ThreadCount tc[64];
    int ntc = 0;
    int nb = 0;
    for (uint32_t s = from; s != to; s++) {
        const Sample *sm = &g_ring[s & (RING_SIZE - 1)];
        const Module *m = find_module(ml, sm->pc);
        const int mi = m ? (int)(m - ml->m) : ml->n;
        mod_count[mi]++;
        int t = 0;
        while (t < ntc && tc[t].tid != sm->tid) t++;
        if (t == ntc && ntc < 64) {
            tc[ntc].tid = sm->tid;
            tc[ntc].count = 0;
            thread_comm(sm->tid, tc[ntc].comm, sizeof(tc[ntc].comm));
            ntc++;
        }
        if (t < ntc) tc[t].count++;
        if (!m) continue;
        const uint64_t key = ((uint64_t)mi << 48) | ((sm->pc - m->base) >> 4);
        int k = 0;
        while (k < nb && (bk[k].key != key || bk[k].tid != sm->tid)) k++;
        if (k == nb) {
            bk[nb].key = key;
            bk[nb].tid = sm->tid;
            bk[nb].count = 0;
            nb++;
        }
        bk[k].count++;
    }
    fprintf(stderr, "[ps4-prof] window %d s: %u samples\n", window_s, total);
    for (int i = 0; i < ml->n + 1; i++) {
        if (!mod_count[i]) continue;
        fprintf(stderr, "[ps4-prof] module %-28s %5.1f%%\n", i < ml->n ? ml->m[i].name : "(unmapped)",
                100.0 * mod_count[i] / total);
    }
    for (int i = 0; i < ntc; i++)
        fprintf(stderr, "[ps4-prof] thread %-6d %-16s %5.1f%%\n", tc[i].tid, tc[i].comm, 100.0 * tc[i].count / total);
    qsort(bk, nb, sizeof(Bucket), by_count_desc);
    const int top = nb < 600 ? nb : 600;
    for (int i = 0; i < top; i++) {
        const int mi = (int)(bk[i].key >> 48);
        const uint64_t off = (bk[i].key & 0xffffffffffffull) << 4;
        // Exported symbols of system libraries (libc's memcpy, ...) are named here; the game's own
        // functions are named afterwards by scripts/symbolize-profile.py.
        Dl_info di;
        const char *sym = dladdr((void *)(ml->m[mi].base + off), &di) && di.dli_sname ? di.dli_sname : "";
        fprintf(stderr, "[ps4-prof] hot %s+0x%llx %u t%d %s\n", ml->m[mi].name, (unsigned long long)off,
                bk[i].count, bk[i].tid, sym);
    }
    fprintf(stderr, "[ps4-prof] end of window\n");
    free(bk);
    free(mod_count);
    free(ml);
}

static void *reporter(void *arg) {
    const int secs = (int)(intptr_t)arg;
    uint32_t tail = atomic_load(&g_head);
    for (;;) {
        sleep((unsigned)secs);
        const uint32_t head = atomic_load(&g_head);
        uint32_t from = tail;
        if (head - from > RING_SIZE) from = head - RING_SIZE; // older samples were overwritten
        report(from, head, secs);
        tail = head;
    }
    return NULL;
}

void ps4_profile_start(void) {
    const char *hz_s = getenv("PS4_PROFILE");
    const int hz = hz_s ? atoi(hz_s) : 0;
    if (hz <= 0) return;
    const char *secs_s = getenv("PS4_PROFILE_SECS");
    int secs = secs_s ? atoi(secs_s) : 15;
    if (secs < 1) secs = 15;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_prof;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGPROF, &sa, NULL) != 0) {
        fprintf(stderr, "[ps4-prof] sigaction failed: %s\n", strerror(errno));
        return;
    }
    pthread_t th;
    if (pthread_create(&th, NULL, reporter, (void *)(intptr_t)secs) != 0) {
        fprintf(stderr, "[ps4-prof] reporter thread failed\n");
        return;
    }
    pthread_detach(th);
    struct itimerval it;
    it.it_interval.tv_sec = 0;
    it.it_interval.tv_usec = 1000000 / (hz > 1000 ? 1000 : hz);
    it.it_value = it.it_interval;
    if (setitimer(ITIMER_PROF, &it, NULL) != 0) {
        fprintf(stderr, "[ps4-prof] setitimer failed: %s\n", strerror(errno));
        return;
    }
    fprintf(stderr, "[ps4-prof] sampling at %d Hz, a report every %d s\n", hz, secs);
}

#else

void ps4_profile_start(void) {}

#endif
