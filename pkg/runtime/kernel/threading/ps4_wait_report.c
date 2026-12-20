// SPDX-License-Identifier: GPL-2.0-or-later

#include "ps4_wait_report.h"
#include "recomp_runtime.h"
#include "ps4_threading.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct WaitRec {
  char name[64];
  _Atomic(const char *) api; // the wait in progress, NULL when none
  _Atomic uint64_t obj;
  _Atomic uint64_t since_ns;    // start of the wait in progress
  _Atomic uint64_t end_ns;      // end of the latest wait
  _Atomic uint64_t count;       // waits begun
  _Atomic(const char *) last_api;
  _Atomic uint64_t last_obj;
  struct WaitRec *next;
} WaitRec;

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static int g_period_s;
static pthread_mutex_t g_recs_lock = PTHREAD_MUTEX_INITIALIZER;
static WaitRec *g_recs;
static _Thread_local WaitRec *g_rec;
static uint64_t g_start_ns;

static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void *reporter_main(void *arg) {
  (void)arg;
  for (;;) {
    sleep((unsigned)g_period_s);
    const uint64_t now = now_ns();
    fprintf(stderr, "[wait-report] +%.0f s\n", (double)(now - g_start_ns) / 1e9);
    pthread_mutex_lock(&g_recs_lock);
    for (const WaitRec *r = g_recs; r; r = r->next) {
      const char *api = atomic_load(&r->api);
      const uint64_t waits = atomic_load(&r->count);
      if (api) {
        fprintf(stderr, "[wait-report]   %-30s in %s 0x%llx for %.1f s (%llu waits)\n", r->name, api,
                (unsigned long long)atomic_load(&r->obj), (double)(now - atomic_load(&r->since_ns)) / 1e9,
                (unsigned long long)waits);
      } else {
        const char *last = atomic_load(&r->last_api);
        fprintf(stderr, "[wait-report]   %-30s not waiting, last wait ended %.1f s ago (%s 0x%llx, %llu waits)\n",
                r->name, (double)(now - atomic_load(&r->end_ns)) / 1e9, last ? last : "-",
                (unsigned long long)atomic_load(&r->last_obj), (unsigned long long)waits);
      }
    }
    pthread_mutex_unlock(&g_recs_lock);
  }
  return NULL;
}

static void init_once(void) {
  const char *e = getenv("PS4_WAIT_REPORT");
  g_period_s = e ? atoi(e) : 0;
  if (g_period_s <= 0) {
    g_period_s = 0;
    return;
  }
  g_start_ns = now_ns();
  pthread_t th;
  if (pthread_create(&th, NULL, reporter_main, NULL) == 0) pthread_detach(th);
}

void ps4_wait_begin(const char *api, uint64_t obj) {
  pthread_once(&g_once, init_once);
  if (!g_period_s) return;
  WaitRec *r = g_rec;
  if (!r) {
    r = calloc(1, sizeof(*r));
    if (!r) return;
    const char *name = recomp_get_current_thread_name();
    snprintf(r->name, sizeof(r->name), "%s", name && *name ? name : "unnamed");
    atomic_store(&r->end_ns, now_ns());
    pthread_mutex_lock(&g_recs_lock);
    r->next = g_recs;
    g_recs = r;
    pthread_mutex_unlock(&g_recs_lock);
    g_rec = r;
  }
  atomic_store(&r->obj, obj);
  atomic_store(&r->since_ns, now_ns());
  atomic_fetch_add(&r->count, 1);
  atomic_store(&r->api, api);
}

void ps4_wait_end(void) {
  WaitRec *r = g_rec;
  if (!r) return;
  atomic_store(&r->last_api, atomic_load(&r->api));
  atomic_store(&r->last_obj, atomic_load(&r->obj));
  atomic_store(&r->end_ns, now_ns());
  atomic_store(&r->api, NULL);
}
