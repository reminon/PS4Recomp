// SPDX-License-Identifier: GPL-2.0-or-later
//
// Differences between the macOS and the Linux/Android host that many runtime files meet: thread
// names and ids, the monotonic clock, timed condition waits, file times, socket address lengths
// and signals. Each helper keeps the macOS behavior on macOS and uses the POSIX/bionic call
// elsewhere.
#ifndef PS4_PLATFORM_H
#define PS4_PLATFORM_H

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if defined(__ANDROID__) && __ANDROID_API__ < 33
#error "the runtime needs Android API 33: backtrace() (API 33) and pthread_cond_clockwait() (API 30)"
#endif
#if defined(__APPLE__)
#include <mach/mach_time.h>
#include <pthread/qos.h>
#else
#include <execinfo.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Monotonic nanoseconds that do not count time spent suspended.
static inline uint64_t ps4_host_uptime_ns(void) {
#if defined(__APPLE__)
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

// A free-running counter and its rate: mach_absolute_time ticks on macOS (the rate is the timebase),
// nanoseconds elsewhere.
static inline uint64_t ps4_host_ticks(void) {
#if defined(__APPLE__)
    return mach_absolute_time();
#else
    return ps4_host_uptime_ns();
#endif
}

static inline double ps4_host_ticks_per_us(void) {
#if defined(__APPLE__)
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    return 1000.0 * tb.denom / tb.numer;
#else
    return 1000.0;
#endif
}

// Raises the calling thread to the highest priority an app may use: the user-interactive QoS class
// on macOS, a nice value of -8 on Linux (the display priority Android gives its UI threads).
// Returns 0 or an errno value.
static inline int ps4_thread_raise_priority(void) {
#if defined(__APPLE__)
    return pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#else
    return setpriority(PRIO_PROCESS, (id_t)gettid(), -8) == 0 ? 0 : errno;
#endif
}

// Names the calling thread. Linux keeps 15 characters and refuses a longer name.
static inline void ps4_thread_set_self_name(const char *name) {
#if defined(__APPLE__)
    pthread_setname_np(name);
#else
    char buf[16];
    strncpy(buf, name, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    pthread_setname_np(pthread_self(), buf);
#endif
}

static inline void ps4_thread_get_name(pthread_t thread, char *buf, size_t len) {
    buf[0] = '\0';
    pthread_getname_np(thread, buf, len);
}

// The id the host shows for the calling thread (the one a debugger and logcat print).
static inline uint64_t ps4_host_thread_id(void) {
#if defined(__APPLE__)
    uint64_t tid = 0;
    pthread_threadid_np(NULL, &tid);
    return tid;
#else
    return (uint64_t)gettid();
#endif
}

static inline bool ps4_host_is_main_thread(void) {
#if defined(__APPLE__)
    return pthread_main_np() != 0;
#else
    return getpid() == gettid();
#endif
}

// Waits on cond for at most rel; the wait ends early on a signal or wakeup, as with
// pthread_cond_timedwait. Linux has no relative wait, so it waits on CLOCK_MONOTONIC, which any
// condition variable accepts through pthread_cond_clockwait.
static inline int ps4_cond_timedwait_rel(pthread_cond_t *cond, pthread_mutex_t *mutex, const struct timespec *rel) {
#if defined(__APPLE__)
    return pthread_cond_timedwait_relative_np(cond, mutex, rel);
#else
    struct timespec abs;
    clock_gettime(CLOCK_MONOTONIC, &abs);
    abs.tv_sec += rel->tv_sec;
    abs.tv_nsec += rel->tv_nsec;
    if (abs.tv_nsec >= 1000000000L) {
        abs.tv_sec += 1;
        abs.tv_nsec -= 1000000000L;
    }
    return pthread_cond_clockwait(cond, mutex, CLOCK_MONOTONIC, &abs);
#endif
}

// Host thread cancellation: the guest's own cancellation is done by the runtime, and the host
// calls only keep a thread from being cancelled while it holds a lock. bionic has no thread
// cancellation at all, so the state calls do nothing there.
#if defined(__ANDROID__)
#define PS4_CANCEL_ENABLE 0
#define PS4_CANCEL_DISABLE 1
static inline int ps4_setcancelstate(int state, int *old) {
    (void)state;
    if (old) *old = PS4_CANCEL_ENABLE;
    return 0;
}
#else
#define PS4_CANCEL_ENABLE PTHREAD_CANCEL_ENABLE
#define PS4_CANCEL_DISABLE PTHREAD_CANCEL_DISABLE
static inline int ps4_setcancelstate(int state, int *old) { return pthread_setcancelstate(state, old); }
#endif

// Last-modification time of a stat result.
static inline struct timespec ps4_stat_mtime(const struct stat *st) {
#if defined(__APPLE__)
    return st->st_mtimespec;
#else
    return st->st_mtim;
#endif
}

// BSD sockaddrs carry their length; Linux ones do not.
#if defined(__APPLE__)
#define PS4_SET_SIN_LEN(p, n) ((p)->sin_len = (uint8_t)(n))
#define PS4_SET_SIN6_LEN(p, n) ((p)->sin6_len = (uint8_t)(n))
#define PS4_SET_SUN_LEN(p, n) ((p)->sun_len = (uint8_t)(n))
#else
#define PS4_SET_SIN_LEN(p, n) ((void)(p), (void)(n))
#define PS4_SET_SIN6_LEN(p, n) ((void)(p), (void)(n))
#define PS4_SET_SUN_LEN(p, n) ((void)(p), (void)(n))
#endif

// A write to a socket whose peer is gone must fail with EPIPE, not kill the process: macOS has a
// socket option for it, Linux a flag of send().
#if defined(__APPLE__)
#define PS4_MSG_NOSIGNAL 0
static inline void ps4_socket_suppress_sigpipe(int fd) {
    const int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
}
#else
#define PS4_MSG_NOSIGNAL MSG_NOSIGNAL
static inline void ps4_socket_suppress_sigpipe(int fd) { (void)fd; }
#endif

// Darwin's SO_LINGER counts clock ticks and SO_LINGER_SEC is the option in seconds; Linux's
// SO_LINGER is in seconds.
#ifndef SO_LINGER_SEC
#define SO_LINGER_SEC SO_LINGER
#endif

#ifndef PTHREAD_RECURSIVE_MUTEX_INITIALIZER
#ifdef PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP
#define PTHREAD_RECURSIVE_MUTEX_INITIALIZER PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP
#endif
#endif

#ifdef __cplusplus
}
#endif

#endif
