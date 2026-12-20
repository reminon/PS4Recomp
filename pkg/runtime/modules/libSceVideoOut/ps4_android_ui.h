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
// Hides the system bars (navigation and status) over the game window; called again on every focus gain.
void ps4_android_immersive(void);

#ifdef __cplusplus
}
#endif

#endif // __ANDROID__
