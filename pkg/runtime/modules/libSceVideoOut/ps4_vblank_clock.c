// SPDX-License-Identifier: GPL-2.0-or-later
// Guest vblank timeline (see ps4_vblank_clock.h).
#include "ps4_vblank_clock.h"

#include "ps4_platform.h"

#include <pthread.h>
#include <stdatomic.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/thread_policy.h>
#endif

#if defined(__APPLE__)
// libsystem caches the timebase: no system call
static mach_timebase_info_data_t timebase(void) {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    return tb;
}

uint64_t ps4_vblank_now_ns(void) {
    const mach_timebase_info_data_t tb = timebase();
    return (uint64_t)((unsigned __int128)mach_absolute_time() * tb.numer / tb.denom);
}
#else
uint64_t ps4_vblank_now_ns(void) { return ps4_host_uptime_ns(); }
#endif

uint64_t ps4_vblank_epoch_ns(void) {
    static _Atomic uint64_t epoch;
    uint64_t e = atomic_load_explicit(&epoch, memory_order_acquire);
    if (e) return e;
    uint64_t expected = 0;
    const uint64_t now = ps4_vblank_now_ns();
    return atomic_compare_exchange_strong(&epoch, &expected, now) ? now : expected;
}

#if defined(__APPLE__)
void ps4_vblank_wait_until_ns(uint64_t t_ns) {
    const mach_timebase_info_data_t tb = timebase();
    // rounded up: once mach time reaches it, ps4_vblank_now_ns() >= t_ns
    const uint64_t deadline = (uint64_t)(((unsigned __int128)t_ns * tb.denom + tb.numer - 1) / tb.numer);
    // mach_wait_until returns early when the thread is interrupted: sleep again
    while (mach_absolute_time() < deadline) mach_wait_until(deadline);
}

bool ps4_vblank_thread_realtime(void) {
    const mach_timebase_info_data_t tb = timebase();
    const uint64_t period_ns = 1000000000ull / PS4_VBLANK_HZ;
    // the work between two ticks (a vblank post, a frame's present encoding) is far below this:
    // up to 4 ms of CPU within the first 8 ms after the wake-up, preemptible
    thread_time_constraint_policy_data_t p = {
        .period = (uint32_t)(period_ns * tb.denom / tb.numer),
        .computation = (uint32_t)(4000000ull * tb.denom / tb.numer),
        .constraint = (uint32_t)(8000000ull * tb.denom / tb.numer),
        .preemptible = 1,
    };
    return thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
                             (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT) == KERN_SUCCESS;
}
#else
void ps4_vblank_wait_until_ns(uint64_t t_ns) {
    const struct timespec ts = {.tv_sec = (time_t)(t_ns / 1000000000ull), .tv_nsec = (long)(t_ns % 1000000000ull)};
    // an absolute sleep on the clock ps4_vblank_now_ns reads; a signal ends it early: sleep again
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {
    }
}

// Linux has no time-constraint policy; the nearest thing an app may ask for is the top priority.
bool ps4_vblank_thread_realtime(void) { return ps4_thread_raise_priority() == 0; }
#endif
