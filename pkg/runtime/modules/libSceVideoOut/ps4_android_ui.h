// SPDX-License-Identifier: GPL-2.0-or-later
// Helpers of the Android dialog layer (ps4_android_ui.c) that other Android host code uses.
#pragma once

#if defined(__ANDROID__)

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// True when the app holds the runtime permission (for example "android.permission.CAMERA"). When it
// does not, the system's permission request is shown and false is returned without waiting for
// the answer; ask again later. False too when there is no activity or dialog layer.
bool ps4_android_permission(const char *permission);

// Vibrates the motors of the gamepad with this Android input device id: large motor and small
// motor strength 0..255, both 0 stops. A pad without motors (and device_id < 0) vibrates the phone
// with the stronger of the two. False when there is no activity or dialog layer.
bool ps4_android_rumble(int device_id, int large, int small);
// The on-screen controls and the settings menu (TouchControls.java, GameMenu.java). The controls
// start once, with the game; false when the dialog layer is missing.
bool ps4_android_controls_start(void);
// Opens the settings menu. False when there is none (the system then handles the Back key).
bool ps4_android_menu_open(void);
bool ps4_android_menu_available(void);
// sceSystemServiceLoadExec: starts the app that holds the executable `path` (a guest path such as
// /app0/Journey/journey.elf) and ends this one. 0 when it was started; -1 when there is no such app
// (the player is told which one to build and install) or no dialog layer.
int ps4_android_load_exec(const char *path);
// The on-screen controls' pad state (button bits as in ps4_pad_android.c, sticks -1..1 with y up,
// triggers 0..1). Defined by the pad module.
void ps4_pad_android_virtual(int buttons, float lx, float ly, float rx, float ry, float l2, float r2);
// The phone's gyroscope (rad/s) and accelerometer (g) in pad axes, as Motion.java sends them. Defined by the pad module.
void ps4_pad_android_motion(float wx, float wy, float wz, float ax, float ay, float az);
// Hides the system bars (navigation and status) over the game window; called again on every focus gain.
void ps4_android_immersive(void);

#ifdef __cplusplus
}
#endif

#endif // __ANDROID__
