// SPDX-License-Identifier: GPL-2.0-or-later
// The Android host shell. The APK is a NativeActivity whose library is the recompiled game
// (android.app.lib_name), so the system calls ANativeActivity_onCreate on the Java UI thread. That
// call returns at once: the work runs on a host thread, which
//   1. waits for the "All files access" permission (the game files are outside the app's storage),
//   2. finds the game directory, /sdcard/PS4Recomp/<game>/ (below),
//   3. sends stdout and stderr to ps4recomp.log in /sdcard/PS4Recomp/,
//   4. calls the program's main(), which starts the guest on a thread of its own and ends in
//      ps4_host_run_main_loop, the looper that serves the window and the input queue here.
//
// The game directory is the one named in /sdcard/PS4Recomp/game.txt when that file exists, else
// the one named like the app: an app whose package is org.ps4recomp.<name> (one APK per game, see
// scripts/build-android-apk.sh) uses /sdcard/PS4Recomp/<name>. Only a generic app (package
// org.ps4recomp.game) takes the first directory (by name) that holds guest_image.bin. A game with
// several executables (a launcher that starts them with sceSystemServiceLoadExec) is one app with a
// process per executable, org.ps4recomp.<name>:<executable>: the same folder, with
// guest_image.<executable>.bin.
// The game's files
// and guest_image.bin live there together. Saves and settings go to /sdcard/PS4Recomp/data
// (PS4RECOMP_DATA_DIR) unless the environment names another place. PS4_LOCALES carries the
// system language for the settings (ps4_settings_host.c).
//
// Quitting: destroying the activity is a user quit (ps4_host_quit_user), which lets a save in
// progress finish before the process ends.

#if defined(__ANDROID__)

#include "ps4_android_host.h"

#include <android/configuration.h>
#include <android/log.h>
#include <android/looper.h>
#include <android/native_activity.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ps4_android_ui.h"
#include "ps4_log.h"
#include "ps4_profile.h"
#include "recomp_runtime.h"

#define LOG_TAG "ps4recomp"
#define ROOT_DIR "/sdcard/PS4Recomp"
#define EXPORT __attribute__((visibility("default")))
#define POLL_MS 8
#define LOOPER_ID_INPUT 1

extern int main(int argc, char **argv);

static struct {
    ANativeActivity *activity;
    pthread_mutex_t mutex;
    ANativeWindow *window;
    uint32_t window_generation;
    AInputQueue *queue;
    ALooper *looper;
    Ps4AndroidInputHandler input_handler;
} g = {.mutex = PTHREAD_MUTEX_INITIALIZER};

static atomic_bool g_quit;
static atomic_bool g_loop_running;

// ---- Window and input -------------------------------------------------------------------------

ANativeWindow *ps4_android_window_acquire(void) {
    pthread_mutex_lock(&g.mutex);
    ANativeWindow *w = g.window;
    if (w) ANativeWindow_acquire(w);
    pthread_mutex_unlock(&g.mutex);
    return w;
}

uint32_t ps4_android_window_generation(void) {
    pthread_mutex_lock(&g.mutex);
    const uint32_t gen = g.window_generation;
    pthread_mutex_unlock(&g.mutex);
    return gen;
}

ANativeActivity *ps4_android_activity(void) {
    pthread_mutex_lock(&g.mutex);
    ANativeActivity *a = g.activity;
    pthread_mutex_unlock(&g.mutex);
    return a;
}

void ps4_android_set_input_handler(Ps4AndroidInputHandler handler) {
    pthread_mutex_lock(&g.mutex);
    g.input_handler = handler;
    pthread_mutex_unlock(&g.mutex);
}

static void on_window_created(ANativeActivity *activity, ANativeWindow *window) {
    (void)activity;
    pthread_mutex_lock(&g.mutex);
    if (g.window) ANativeWindow_release(g.window);
    g.window = window;
    ANativeWindow_acquire(window);
    g.window_generation++;
    pthread_mutex_unlock(&g.mutex);
}

static void on_window_destroyed(ANativeActivity *activity, ANativeWindow *window) {
    (void)activity;
    pthread_mutex_lock(&g.mutex);
    if (g.window == window) {
        ANativeWindow_release(window);
        g.window = NULL;
    }
    g.window_generation++;
    pthread_mutex_unlock(&g.mutex);
}

// The queue attaches to the looper of the host thread, which may not exist yet: the host thread
// attaches it when it has a looper (see attach_queue).
static void attach_queue(void) {
    pthread_mutex_lock(&g.mutex);
    if (g.queue && g.looper) AInputQueue_attachLooper(g.queue, g.looper, LOOPER_ID_INPUT, NULL, NULL);
    pthread_mutex_unlock(&g.mutex);
}

static void on_focus_changed(ANativeActivity *activity, int has_focus) {
    (void)activity;
    if (has_focus) ps4_android_immersive();
}

static void on_queue_created(ANativeActivity *activity, AInputQueue *queue) {
    (void)activity;
    pthread_mutex_lock(&g.mutex);
    g.queue = queue;
    ALooper *looper = g.looper;
    pthread_mutex_unlock(&g.mutex);
    if (looper) {
        attach_queue();
        ALooper_wake(looper);
    }
}

static void on_queue_destroyed(ANativeActivity *activity, AInputQueue *queue) {
    (void)activity;
    pthread_mutex_lock(&g.mutex);
    if (g.queue == queue) {
        if (g.looper) AInputQueue_detachLooper(queue);
        g.queue = NULL;
    }
    pthread_mutex_unlock(&g.mutex);
}

// Drains the events of the queue; each is finished as used or left to the system.
static void drain_input(void) {
    pthread_mutex_lock(&g.mutex);
    AInputQueue *queue = g.queue;
    Ps4AndroidInputHandler handler = g.input_handler;
    pthread_mutex_unlock(&g.mutex);
    if (!queue) return;
    AInputEvent *event = NULL;
    while (AInputQueue_getEvent(queue, &event) >= 0) {
        if (AInputQueue_preDispatchEvent(queue, event)) continue;
        const bool used = handler && handler(event);
        AInputQueue_finishEvent(queue, event, used ? 1 : 0);
    }
}

// ---- Activity lifecycle -----------------------------------------------------------------------

static void on_destroy(ANativeActivity *activity) {
    (void)activity;
    atomic_store(&g_quit, true);
    pthread_mutex_lock(&g.mutex);
    ALooper *looper = g.looper;
    pthread_mutex_unlock(&g.mutex);
    if (looper) ALooper_wake(looper);
    if (atomic_load(&g_loop_running)) ps4_host_quit_user(0);
}

// ---- Storage permission -----------------------------------------------------------------------

// Environment.isExternalStorageManager() (API 30+; the APK's minimum is 33). Returns false when
// the call fails.
static bool all_files_access_granted(JNIEnv *env) {
    jclass cls = (*env)->FindClass(env, "android/os/Environment");
    if (!cls) goto fail;
    jmethodID mid = (*env)->GetStaticMethodID(env, cls, "isExternalStorageManager", "()Z");
    if (!mid) goto fail;
    const jboolean ok = (*env)->CallStaticBooleanMethod(env, cls, mid);
    if ((*env)->ExceptionCheck(env)) goto fail;
    (*env)->DeleteLocalRef(env, cls);
    return ok == JNI_TRUE;
fail:
    (*env)->ExceptionClear(env);
    if (cls) (*env)->DeleteLocalRef(env, cls);
    return false;
}

// Opens the system page that grants this app "All files access":
// Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION for package:<this package>.
static void request_all_files_access(JNIEnv *env, jobject activity_obj, const char *package) {
    jclass intent_cls = (*env)->FindClass(env, "android/content/Intent");
    jclass uri_cls = (*env)->FindClass(env, "android/net/Uri");
    if (!intent_cls || !uri_cls) goto done;
    jmethodID parse = (*env)->GetStaticMethodID(env, uri_cls, "parse", "(Ljava/lang/String;)Landroid/net/Uri;");
    jmethodID ctor = (*env)->GetMethodID(env, intent_cls, "<init>", "(Ljava/lang/String;Landroid/net/Uri;)V");
    jclass act_cls = (*env)->GetObjectClass(env, activity_obj);
    jmethodID start = (*env)->GetMethodID(env, act_cls, "startActivity", "(Landroid/content/Intent;)V");
    if (!parse || !ctor || !start) goto done;
    char spec[300];
    snprintf(spec, sizeof(spec), "package:%s", package);
    jstring jspec = (*env)->NewStringUTF(env, spec);
    jstring jaction = (*env)->NewStringUTF(env, "android.settings.MANAGE_APP_ALL_FILES_ACCESS_PERMISSION");
    jobject uri = (*env)->CallStaticObjectMethod(env, uri_cls, parse, jspec);
    jobject intent = (*env)->NewObject(env, intent_cls, ctor, jaction, uri);
    if (intent) (*env)->CallVoidMethod(env, activity_obj, start, intent);
done:
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
}

static bool package_name(ANativeActivity *a, char *out, size_t n) {
    // The data path is /data/user/<id>/<package>/files or /sdcard/Android/data/<package>/files.
    const char *p = a->internalDataPath;
    if (!p) return false;
    const char *end = strrchr(p, '/');
    if (!end || end == p) return false;
    const char *start = end;
    while (start > p && start[-1] != '/') start--;
    const size_t len = (size_t)(end - start);
    if (len == 0 || len >= n) return false;
    memcpy(out, start, len);
    out[len] = '\0';
    return true;
}

// Waits until the app may read /sdcard/PS4Recomp, asking for it on the way. Polls the looper so the
// activity keeps its window and input queue while the settings page is open.
static bool wait_for_storage_access(ANativeActivity *a) {
    JNIEnv *env = NULL;
    if ((*a->vm)->AttachCurrentThread(a->vm, &env, NULL) != JNI_OK) return false;
    char package[256];
    bool asked = false;
    bool ok = false;
    while (!atomic_load(&g_quit)) {
        // Only the system's answer counts: the folder can be listed without the permission, while its
        // files and the log cannot be read or created.
        if (all_files_access_granted(env)) {
            ok = true;
            break;
        }
        if (!asked && package_name(a, package, sizeof(package))) {
            request_all_files_access(env, a->clazz, package);
            asked = true;
        }
        ALooper_pollOnce(500, NULL, NULL, NULL);
        drain_input();
    }
    (*a->vm)->DetachCurrentThread(a->vm);
    return ok;
}

// ---- Game directory ---------------------------------------------------------------------------

// The guest image of this app. The app of a second executable of the game (org.ps4recomp.<folder>.<exe>)
// shares the game folder with the first one, so its image is guest_image.<exe>.bin there.
static char g_image[300] = "guest_image.bin";

static bool has_image(const char *dir) {
    char p[1400];
    snprintf(p, sizeof(p), "%s/%s", dir, g_image);
    return access(p, R_OK) == 0;
}

static int cmp_names(const void *x, const void *y) { return strcmp(*(char *const *)x, *(char *const *)y); }

// The <name> of this app's package org.ps4recomp.<name>, read from the process name. Empty when
// the package is not of that form or is the generic org.ps4recomp.game.
static void package_game_name(char *out, size_t n) {
    static const char prefix[] = "org.ps4recomp.";
    char proc[256] = {0};
    out[0] = '\0';
    FILE *f = fopen("/proc/self/cmdline", "r");
    if (!f) return;
    size_t got = fread(proc, 1, sizeof(proc) - 1, f);
    fclose(f);
    proc[got] = '\0';
    if (strncmp(proc, prefix, sizeof(prefix) - 1) != 0) return;
    const char *name = proc + sizeof(prefix) - 1;
    // org.ps4recomp.<folder>[:<executable>]: a second executable of the same game (started by
    // sceSystemServiceLoadExec) runs in the process ":<executable>" of the same app and shares the folder.
    size_t len = strcspn(name, ".:");
    if (!len || strchr(name, '/') || (len == 4 && strncmp(name, "game", 4) == 0)) return;
    snprintf(out, n, "%.*s", (int)len, name);
    if (name[len] == ':' && name[len + 1]) {
        snprintf(g_image, sizeof g_image, "guest_image.%s.bin", name + len + 1);
    }
}

// Writes the game directory to out. False when there is none.
static bool find_game_dir(char *out, size_t n) {
    char choice[256] = {0};
    FILE *f = fopen(ROOT_DIR "/game.txt", "r");
    if (f) {
        if (fgets(choice, sizeof(choice), f)) choice[strcspn(choice, "\r\n")] = '\0';
        fclose(f);
    }
    char from_package[256];
    package_game_name(from_package, sizeof(from_package)); // also picks this app's image name
    if (!choice[0]) snprintf(choice, sizeof(choice), "%s", from_package);
    if (choice[0] && !strchr(choice, '/')) {
        snprintf(out, n, "%s/%s", ROOT_DIR, choice);
        if (has_image(out)) return true;
        fprintf(stderr, "[ps4-android] this app's game folder is %s, which has no guest_image.bin "
                "(copy the game's files and guest_image.bin there)\n", out);
        return false;
    }
    DIR *d = opendir(ROOT_DIR);
    if (!d) return false;
    char *names[256];
    int count = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && count < 256) {
        if (e->d_name[0] == '.') continue;
        char p[1100];
        snprintf(p, sizeof(p), "%s/%s", ROOT_DIR, e->d_name);
        if (has_image(p) && (names[count] = strdup(e->d_name)) != NULL) count++;
    }
    closedir(d);
    qsort(names, (size_t)count, sizeof(names[0]), cmp_names);
    bool found = count > 0;
    if (found) snprintf(out, n, "%s/%s", ROOT_DIR, names[0]);
    for (int i = 0; i < count; i++) free(names[i]);
    return found;
}

// ---- Log --------------------------------------------------------------------------------------

// Points stdout and stderr at ROOT_DIR/ps4recomp.log, line-buffered, so what the program wrote
// before a crash is in the file. Returns false when the file cannot be opened.
static bool start_log(void) {
    const int fd = open(ROOT_DIR "/ps4recomp.log", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "cannot open %s/ps4recomp.log: %s", ROOT_DIR, strerror(errno));
        return false;
    }
    // The runtime already replaced fd 1 and 2 by pipes when the library loaded (ps4_log.c): the hook
    // makes the file their sink and ends the asynchronous copy.
    ps4_log_redirect_to_fd(fd);
    close(fd);
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);
    return true;
}

// ---- Host thread ------------------------------------------------------------------------------

// The system language as a BCP 47 tag for PS4_LOCALES ("en-US").
static void set_locale_env(ANativeActivity *a) {
    AConfiguration *cfg = AConfiguration_new();
    AConfiguration_fromAssetManager(cfg, a->assetManager);
    char lang[3] = {0}, country[3] = {0};
    AConfiguration_getLanguage(cfg, lang);
    AConfiguration_getCountry(cfg, country);
    AConfiguration_delete(cfg);
    if (!lang[0]) return;
    char tag[16];
    if (country[0]) snprintf(tag, sizeof(tag), "%s-%s", lang, country);
    else snprintf(tag, sizeof(tag), "%s", lang);
    setenv("PS4_LOCALES", tag, 0);
}

// Debug switches: KEY=VALUE lines of ROOT_DIR/env.txt become environment variables (an app cannot
// be started with an environment on Android). Blank lines and lines starting with '#' are ignored.
// A variable that is already set keeps its value.
static void load_env_file(void) {
    FILE *f = fopen(ROOT_DIR "/env.txt", "r");
    if (!f) return;
    char line[512];
    int n = 0;
    while (fgets(line, sizeof(line), f)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        size_t len = strlen(s);
        while (len && (s[len - 1] == '\n' || s[len - 1] == '\r' || s[len - 1] == ' ' || s[len - 1] == '\t')) s[--len] = 0;
        char *eq = strchr(s, '=');
        if (!*s || *s == '#' || !eq || eq == s) continue;
        *eq = 0;
        if (setenv(s, eq + 1, 0) == 0) {
            fprintf(stderr, "[ps4-android] env.txt: %s=%s\n", s, eq + 1);
            n++;
        }
    }
    fclose(f);
    if (!n) fprintf(stderr, "[ps4-android] env.txt: no variables\n");
}

static void *host_thread(void *arg) {
    ANativeActivity *a = arg;
    ALooper *looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
    pthread_mutex_lock(&g.mutex);
    g.looper = looper;
    pthread_mutex_unlock(&g.mutex);
    attach_queue();

    if (!wait_for_storage_access(a)) return NULL;
    // The log starts before the game is looked for, so a missing game is written to it too.
    mkdir(ROOT_DIR, 0775);
    start_log();
    load_env_file();
    recomp_spin_throttle_configure(); // PS4_SPIN_SLEEP_NS / PS4_SPIN_PAUSE_STREAK from env.txt
    ps4_profile_start(); // PS4_PROFILE=<hz> in env.txt
    ps4_android_controls_start(); // the on-screen controls and the settings button
    fprintf(stderr, "[ps4-android] storage access granted, looking for a game in %s\n", ROOT_DIR);
    char game[1024];
    if (!find_game_dir(game, sizeof(game))) {
        fprintf(stderr, "[ps4-android] no game directory: put the game files and guest_image.bin in a folder of %s\n",
                ROOT_DIR);
        DIR *d = opendir(ROOT_DIR);
        if (!d) {
            fprintf(stderr, "[ps4-android] cannot open %s: %s\n", ROOT_DIR, strerror(errno));
        } else {
            struct dirent *e;
            int seen = 0;
            while ((e = readdir(d)) != NULL) {
                if (e->d_name[0] == '.') continue;
                char path[1100];
                snprintf(path, sizeof(path), "%s/%s", ROOT_DIR, e->d_name);
                fprintf(stderr, "[ps4-android]   %s: %s\n", path, has_image(path) ? "has guest_image.bin" : "no guest_image.bin");
                seen++;
            }
            closedir(d);
            if (!seen) fprintf(stderr, "[ps4-android]   %s is empty\n", ROOT_DIR);
        }
        return NULL;
    }
    setenv("PS4_APP_DIR", game, 1);
    setenv("PS4_GUEST_IMAGE", g_image, 1);
    setenv("PS4RECOMP_DATA_DIR", ROOT_DIR "/data", 0);
    mkdir(ROOT_DIR "/data", 0775);
    set_locale_env(a);
    fprintf(stderr, "[ps4-android] game directory %s\n", game);

    char *argv[] = {"/app0/eboot.bin", NULL};
    const int code = main(1, argv);
    exit(code);
}

// Serves the window and the input queue until the activity is destroyed. Runs on the host thread
// at the end of main(), after the guest has started.
void ps4_host_run_main_loop(void) {
    atomic_store(&g_loop_running, true);
    while (!atomic_load(&g_quit)) {
        ALooper_pollOnce(POLL_MS, NULL, NULL, NULL);
        drain_input();
    }
}

EXPORT void ANativeActivity_onCreate(ANativeActivity *activity, void *saved_state, size_t saved_size) {
    (void)saved_state;
    (void)saved_size;
    pthread_mutex_lock(&g.mutex);
    g.activity = activity;
    pthread_mutex_unlock(&g.mutex);
    activity->callbacks->onDestroy = on_destroy;
    activity->callbacks->onNativeWindowCreated = on_window_created;
    activity->callbacks->onNativeWindowDestroyed = on_window_destroyed;
    activity->callbacks->onWindowFocusChanged = on_focus_changed;
    activity->callbacks->onInputQueueCreated = on_queue_created;
    activity->callbacks->onInputQueueDestroyed = on_queue_destroyed;
    pthread_t t;
    if (pthread_create(&t, NULL, host_thread, activity) != 0) {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "cannot start the host thread: %s", strerror(errno));
        return;
    }
    pthread_detach(t);
}

#endif // __ANDROID__
