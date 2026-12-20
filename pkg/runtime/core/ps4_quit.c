// SPDX-License-Identifier: GPL-2.0-or-later
#include "ps4_quit.h"
#include "ps4_platform.h"

#if defined(__APPLE__)
#include <dispatch/dispatch.h>
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

bool ps4_quit_may_end(double waited, bool writing, double age) {
  if (waited >= PS4_QUIT_SAVE_CAP_S) return true;
  if (writing) return false;
  return !(age >= 0.0 && age < PS4_QUIT_SAVE_QUIET_S);
}

static void newest_file(const char *dir, int depth, const struct timespec *now, struct timespec *newest, bool *any) {
  DIR *d = opendir(dir);
  if (!d) return;
  struct dirent *e;
  while ((e = readdir(d)) != NULL) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    char path[PATH_MAX];
    const int n = snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
    struct stat st;
    if (n <= 0 || (size_t)n >= sizeof(path) || lstat(path, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      if (depth > 0) newest_file(path, depth - 1, now, newest, any);
    } else if (S_ISREG(st.st_mode)) {
      const struct timespec t = ps4_stat_mtime(&st);
      // a file from the future (copied with its time, a clock set back) would hide a fresh one
      if (t.tv_sec > now->tv_sec + 2) continue;
      if (!*any || t.tv_sec > newest->tv_sec || (t.tv_sec == newest->tv_sec && t.tv_nsec > newest->tv_nsec)) *newest = t;
      *any = true;
    }
  }
  closedir(d);
}

double ps4_quit_newest_file_age(const char *dir) {
  struct timespec newest = {0, 0}, now;
  bool any = false;
  if (!dir || !*dir) return -1.0;
  clock_gettime(CLOCK_REALTIME, &now);
  newest_file(dir, 6, &now, &newest, &any);
  if (!any) return -1.0;
  const double age = (double)(now.tv_sec - newest.tv_sec) + (double)(now.tv_nsec - newest.tv_nsec) / 1e9;
  return age < 0.0 ? 0.0 : age; // up to 2 s ahead: just written (a clock that was slewed)
}

static double mono_s(void) { return (double)ps4_host_uptime_ns() / 1e9; }

double ps4_quit_wait_for_saves(const ps4_quit_saves *saves) {
  const double t0 = mono_s();
  bool said = false;
  for (;;) {
    const double waited = mono_s() - t0;
    const bool writing = saves->writing();
    if (ps4_quit_may_end(waited, writing, saves->age())) {
      if (said) fprintf(stderr, "[quit] went on after %.1f s%s\n", waited, writing ? ": the save is still open" : "");
      return waited;
    }
    if (!said) fprintf(stderr, "[quit] waiting for the save to be written\n");
    said = true;
    usleep(50000);
  }
}

static void (*g_term_quit)(int code);

#if defined(__APPLE__)
static void term_noop(int sig) { (void)sig; }
#endif

static void *term_thread(void *arg) {
  (void)arg;
  g_term_quit(128 + SIGTERM);
  return NULL;
}

// What a SIGTERM does, one call at a time: the first asks the program to end on a thread of its own,
// a second ends it at once. several: more than one signal came as one event.
static void term_request(bool several) {
  static bool asked;
  const bool again = asked || several;
  if (again) {
    fprintf(stderr, "[quit] told to end a second time: ending at once\n");
    _exit(128 + SIGTERM);
  }
  asked = true;
  fprintf(stderr, "[quit] told to end (SIGTERM)\n");
  pthread_t t;
  if (pthread_create(&t, NULL, term_thread, NULL) != 0) _exit(128 + SIGTERM);
  pthread_detach(t);
}

#if defined(__APPLE__)
// On the source's queue, one call at a time.
static void term_event(void *source) {
  term_request(dispatch_source_get_data((dispatch_source_t)source) > 1);
}

static bool term_watch_start(void) {
  dispatch_source_t s = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0,
                                               dispatch_queue_create("ps4-quit", DISPATCH_QUEUE_SERIAL));
  if (!s) return false;
  dispatch_set_context(s, s);
  dispatch_source_set_event_handler_f(s, term_event);
  dispatch_resume(s);
  return true;
}
#else
// No dispatch sources here: the handler writes a byte to a pipe, which a thread of ours reads. The
// bytes that came together are one event.
static int g_term_pipe[2] = {-1, -1};

static void term_signal(int sig) {
  (void)sig;
  const int saved = errno;
  const char b = 1;
  if (write(g_term_pipe[1], &b, 1) < 0) { /* a full pipe already holds a pending signal */ }
  errno = saved;
}

static void *term_watch(void *arg) {
  (void)arg;
  ps4_thread_set_self_name("ps4-quit");
  for (;;) {
    char buf[16];
    const ssize_t n = read(g_term_pipe[0], buf, sizeof(buf));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return NULL;
    term_request(n > 1);
  }
}

static bool term_watch_start(void) {
  if (pipe(g_term_pipe) != 0) return false;
  fcntl(g_term_pipe[0], F_SETFD, FD_CLOEXEC);
  fcntl(g_term_pipe[1], F_SETFD, FD_CLOEXEC);
  fcntl(g_term_pipe[1], F_SETFL, O_NONBLOCK); // the handler must never block
  pthread_t t;
  if (pthread_create(&t, NULL, term_watch, NULL) != 0) return false;
  pthread_detach(t);
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = term_signal;
  sa.sa_flags = SA_RESTART;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGTERM, &sa, NULL);
  return true;
}
#endif

void ps4_quit_on_term(void (*quit)(int code)) {
  static bool installed;
  if (installed) return; // one watcher: a second one would see the first SIGTERM as the second
  installed = true;
  g_term_quit = quit;
  if (!term_watch_start()) return; // then SIGTERM ends the process as before
#if defined(__APPLE__)
  // The source sees the signal all the same. A handler that does nothing, not SIG_IGN: a handler is
  // reset to the default in a program this process starts, an ignored signal would stay ignored there.
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = term_noop;
  sa.sa_flags = SA_RESTART; // a guest thread in a system call (writing its save) is not interrupted
  sigemptyset(&sa.sa_mask);
  sigaction(SIGTERM, &sa, NULL);
#endif
}
