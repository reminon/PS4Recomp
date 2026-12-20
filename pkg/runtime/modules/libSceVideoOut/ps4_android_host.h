// SPDX-License-Identifier: GPL-2.0-or-later
// The Android host shell: the NativeActivity that runs the recompiled game. It owns the activity
// lifecycle, the application window and the input queue; the presenter and the input modules
// use the functions below. See ps4_android_host.c for the startup sequence.
#pragma once

#if defined(__ANDROID__)

#include <android/input.h>
#include <android/native_window.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The current application window with a reference taken (release it with
// ANativeWindow_release), or NULL while the activity has none (before the first frame of the
// activity, in the background). Any thread.
ANativeWindow *ps4_android_window_acquire(void);

// Changes each time the window is created or destroyed. A presenter that holds a surface compares
// it with the value it saw to learn that the window it draws to is gone. Any thread.
uint32_t ps4_android_window_generation(void);

// The NativeActivity (its JavaVM and the Activity object, for JNI calls). NULL before
// ANativeActivity_onCreate has run. Any thread.
struct ANativeActivity;
struct ANativeActivity *ps4_android_activity(void);

// Handles input events on the host thread. Returns true when the event was used; false leaves it
// to the system (the Back key, volume keys). Set once, before the first event is wanted; NULL
// removes it. Events that arrive without a handler are left to the system.
typedef bool (*Ps4AndroidInputHandler)(const AInputEvent *event);
void ps4_android_set_input_handler(Ps4AndroidInputHandler handler);

#ifdef __cplusplus
}
#endif

#endif // __ANDROID__
