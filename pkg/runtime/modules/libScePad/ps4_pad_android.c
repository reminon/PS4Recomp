// SPDX-License-Identifier: GPL-2.0-or-later
//
// libScePad on Android: the gamepads the system reports (Android input devices with the gamepad or
// joystick source: the built-in controls of a handheld, Bluetooth and USB pads) read as the
// console's pad. Plain C; the macOS counterpart is ps4_pad.m.
//
// Input: the NativeActivity's input queue (ps4_android_host.c) hands each key and motion event to
// pad_input on the host thread. A device's buttons and axes are kept raw, per Android device id;
// scePadReadState maps them (ps4_pad_map.c, the same mapping as on macOS: positional face buttons,
// calibrated sticks, analog triggers), and reads from the device used last.
//   - A / B / X / Y: Android names them by position for Xbox-style pads: A is the bottom button,
//     B right, X left, Y top, as GameController names them on an Xbox pad.
//   - START is OPTIONS; SELECT (the pad's "back" or "view" button) is the touch pad click.
//   - Triggers: AXIS_LTRIGGER/RTRIGGER, or AXIS_BRAKE/GAS; the digital L2/R2 keys also count.
//   - Sticks: AXIS_X/Y left, AXIS_Z/RZ right. The D-pad: AXIS_HAT_X/HAT_Y or the DPAD keys.
// Vibration goes to the pad's motors, or to the phone when the pad has none (Ps4Ui.rumble), only
// when the settings' vibration option is on (ps4_host_setting_vibration).
//
// Not here (macOS only): the keyboard-to-pad keys, the PS4_PAD_SCRIPT / PS4_PAD_AUTOPRESS debug
// scripts, the touch pad fingers of a DualShock 4 or DualSense (the pad's click is mapped, the
// fingers read as not touching) and the pad's motion sensors: the motion data is the resting pad of
// ps4_pad_motion.h (the same as macOS without a motion capable controller). The light bar has no
// hardware: the colour is accepted and kept.
#if defined(__ANDROID__)

#include <android/input.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ps4_android_host.h"
#include "ps4_android_ui.h"
#include "ps4_pad.h"
#include "ps4_pad_map.h"
#include "ps4_pad_motion.h"

#define MAX_PAD_HANDLES 4
#define MAX_DEVICES 8
#define ORBIS_PAD_PORT_TYPE_SPECIAL 2

_Static_assert(PS4_PADMAP_CROSS == ORBIS_PAD_BUTTON_CROSS && PS4_PADMAP_CIRCLE == ORBIS_PAD_BUTTON_CIRCLE &&
                   PS4_PADMAP_SQUARE == ORBIS_PAD_BUTTON_SQUARE && PS4_PADMAP_TRIANGLE == ORBIS_PAD_BUTTON_TRIANGLE &&
                   PS4_PADMAP_L1 == ORBIS_PAD_BUTTON_L1 && PS4_PADMAP_R1 == ORBIS_PAD_BUTTON_R1 &&
                   PS4_PADMAP_L2 == ORBIS_PAD_BUTTON_L2 && PS4_PADMAP_R2 == ORBIS_PAD_BUTTON_R2 &&
                   PS4_PADMAP_L3 == ORBIS_PAD_BUTTON_L3 && PS4_PADMAP_R3 == ORBIS_PAD_BUTTON_R3 &&
                   PS4_PADMAP_OPTIONS == ORBIS_PAD_BUTTON_OPTIONS && PS4_PADMAP_UP == ORBIS_PAD_BUTTON_UP &&
                   PS4_PADMAP_DOWN == ORBIS_PAD_BUTTON_DOWN && PS4_PADMAP_LEFT == ORBIS_PAD_BUTTON_LEFT &&
                   PS4_PADMAP_RIGHT == ORBIS_PAD_BUTTON_RIGHT && PS4_PADMAP_TOUCH_PAD == ORBIS_PAD_BUTTON_TOUCH_PAD,
               "ps4_pad_map.h button bits match ScePadButton");

typedef struct {
    int in_use;
    int32_t handle;
    int32_t userId;
    int32_t port_type;
    OrbisPadColor light;
    PadMotionState motion;
} PadHandleSlot;

// One Android input device that sent gamepad events.
typedef struct {
    int used;
    int32_t id;                  // AInputEvent_getDeviceId
    ps4_pad_gc_input in;         // the raw state, as GameController would give it
    ps4_pad_cal cal;
    ps4_pad_mapped mapped;       // the last mapped read, to tell a new use of the pad
    int have_mapped;
    uint64_t last_active;
    uint64_t seen;               // event counter at the last event, to evict the oldest device
} PadDevice;

static PadHandleSlot g_pad_slots[MAX_PAD_HANDLES];
static PadDevice g_dev[MAX_DEVICES];
static pthread_mutex_t g_pad_mutex = PTHREAD_MUTEX_INITIALIZER;
static int32_t g_next_pad_handle = 1;
static int g_pad_inited;
static uint64_t g_activity;       // grows with every new use of any device
static uint64_t g_events;
static int g_current = -1;        // index in g_dev of the device the reads come from
static ps4_pad_layout g_layout = PS4_PAD_LAYOUT_POSITION;
static ps4_pad_touch_tracker g_touch = {.next_id = 1};
static uint8_t g_rumble_want[2];  // large, small as the game last set them
static uint8_t g_rumble_sent[2];  // what was last sent to the motors
static int32_t g_rumble_device = -1;

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

// The resting pad: held still, gravity along the pad's y axis.
static PadMotionSample rest_sample(void) {
    PadMotionSample s;
    s.device = 0;
    s.pose = kPadQuatIdentity;
    s.rate = (PadVec){0, 0, 0};
    s.accel = pad_quat_rotate_inv(s.pose, (PadVec){0, 1, 0});
    return s;
}

static PadHandleSlot *find_slot(int32_t handle) {
    for (int i = 0; i < MAX_PAD_HANDLES; i++)
        if (g_pad_slots[i].in_use && g_pad_slots[i].handle == handle) return &g_pad_slots[i];
    return NULL;
}

// ---- Input events -----------------------------------------------------------------------------

static PadDevice *device_for(int32_t id) {
    PadDevice *free_slot = NULL, *oldest = &g_dev[0];
    for (int i = 0; i < MAX_DEVICES; i++) {
        if (g_dev[i].used && g_dev[i].id == id) return &g_dev[i];
        if (!g_dev[i].used && !free_slot) free_slot = &g_dev[i];
        if (g_dev[i].used && g_dev[i].seen < oldest->seen) oldest = &g_dev[i];
    }
    PadDevice *d = free_slot ? free_slot : oldest;
    memset(d, 0, sizeof(*d));
    d->used = 1;
    d->id = id;
    fprintf(stderr, "[pad] gamepad input device %d\n", id);
    return d;
}

static bool key_event(PadDevice *d, int32_t key, bool down) {
    ps4_pad_gc_input *in = &d->in;
    switch (key) {
    case AKEYCODE_BUTTON_A: in->a = down; return true;
    case AKEYCODE_BUTTON_B: in->b = down; return true;
    case AKEYCODE_BUTTON_X: in->x = down; return true;
    case AKEYCODE_BUTTON_Y: in->y = down; return true;
    case AKEYCODE_BUTTON_L1: in->l1 = down; return true;
    case AKEYCODE_BUTTON_R1: in->r1 = down; return true;
    case AKEYCODE_BUTTON_L2: in->l2_pressed = down; return true;
    case AKEYCODE_BUTTON_R2: in->r2_pressed = down; return true;
    case AKEYCODE_BUTTON_THUMBL: in->l3 = down; return true;
    case AKEYCODE_BUTTON_THUMBR: in->r3 = down; return true;
    case AKEYCODE_BUTTON_START: in->menu = down; return true;
    case AKEYCODE_BUTTON_SELECT: in->touch_click = down; return true;
    case AKEYCODE_DPAD_UP: in->up = down; return true;
    case AKEYCODE_DPAD_DOWN: in->down = down; return true;
    case AKEYCODE_DPAD_LEFT: in->left = down; return true;
    case AKEYCODE_DPAD_RIGHT: in->right = down; return true;
    default: return false;
    }
}

static float max2(float a, float b) { return a > b ? a : b; }

static void motion_event(PadDevice *d, const AInputEvent *e) {
    ps4_pad_gc_input *in = &d->in;
    const float hat_x = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_HAT_X, 0);
    const float hat_y = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_HAT_Y, 0);
    // The D-pad of a pad is either keys or the hat axes; the axes win while they are off centre,
    // and release what they pressed.
    in->left = hat_x < -0.5f;
    in->right = hat_x > 0.5f;
    in->up = hat_y < -0.5f;
    in->down = hat_y > 0.5f;
    in->lx = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_X, 0);
    in->ly = -AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_Y, 0); // Android y is down, ps4_pad_map's is up
    in->rx = AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_Z, 0);
    in->ry = -AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_RZ, 0);
    in->l2 = max2(AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_LTRIGGER, 0),
                  AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_BRAKE, 0));
    in->r2 = max2(AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_RTRIGGER, 0),
                  AMotionEvent_getAxisValue(e, AMOTION_EVENT_AXIS_GAS, 0));
}

// Runs on the host thread. True when the event was used.
static bool pad_input(const AInputEvent *e) {
    const int32_t type = AInputEvent_getType(e);
    const int32_t source = AInputEvent_getSource(e);
    bool used = false;
    if (type == AINPUT_EVENT_TYPE_KEY) {
        if (AKeyEvent_getKeyCode(e) == AKEYCODE_BACK) { // the Back key or gesture opens the settings menu
            if (AKeyEvent_getAction(e) == AKEY_EVENT_ACTION_UP) return ps4_android_menu_open();
            return ps4_android_menu_available();
        }
        if ((source & AINPUT_SOURCE_GAMEPAD) != AINPUT_SOURCE_GAMEPAD && (source & AINPUT_SOURCE_DPAD) != AINPUT_SOURCE_DPAD)
            return false;
        const int32_t action = AKeyEvent_getAction(e);
        if (action != AKEY_EVENT_ACTION_DOWN && action != AKEY_EVENT_ACTION_UP) return false;
        pthread_mutex_lock(&g_pad_mutex);
        PadDevice *d = device_for(AInputEvent_getDeviceId(e));
        used = key_event(d, AKeyEvent_getKeyCode(e), action == AKEY_EVENT_ACTION_DOWN);
        d->seen = ++g_events;
        pthread_mutex_unlock(&g_pad_mutex);
    } else if (type == AINPUT_EVENT_TYPE_MOTION) {
        if ((source & AINPUT_SOURCE_JOYSTICK) != AINPUT_SOURCE_JOYSTICK) return false;
        if ((AMotionEvent_getAction(e) & AMOTION_EVENT_ACTION_MASK) != AMOTION_EVENT_ACTION_MOVE) return false;
        pthread_mutex_lock(&g_pad_mutex);
        PadDevice *d = device_for(AInputEvent_getDeviceId(e));
        motion_event(d, e);
        d->seen = ++g_events;
        pthread_mutex_unlock(&g_pad_mutex);
        used = true;
    }
    return used;
}

// The on-screen controls (Ps4Ui, TouchControls.java) are one more gamepad, with this input device id.
// It is read like the others: the pad used last is the one the game sees.
#define VIRTUAL_DEVICE_ID (-100)
// Button bits of the touch controls, as TouchControls.java sends them.
enum {
    VB_CROSS = 1 << 0, VB_CIRCLE = 1 << 1, VB_SQUARE = 1 << 2, VB_TRIANGLE = 1 << 3, VB_L1 = 1 << 4, VB_R1 = 1 << 5,
    VB_L3 = 1 << 6, VB_R3 = 1 << 7, VB_OPTIONS = 1 << 8, VB_SHARE = 1 << 9, VB_UP = 1 << 10, VB_DOWN = 1 << 11,
    VB_LEFT = 1 << 12, VB_RIGHT = 1 << 13, VB_L2 = 1 << 14, VB_R2 = 1 << 15,
};

// The phone's own gyroscope and accelerometer (Motion.java), already in pad axes: rad/s and g. Used as the
// pad's motion while samples keep arriving (they stop when the player turns motion controls off).
static struct {
    PadVec rate, accel;
    uint64_t us;
} g_phone_motion;
#define PHONE_MOTION_FRESH_US 250000ull

void ps4_pad_android_motion(float wx, float wy, float wz, float ax, float ay, float az) {
    pthread_mutex_lock(&g_pad_mutex);
    g_phone_motion.rate = (PadVec){wx, wy, wz};
    g_phone_motion.accel = (PadVec){ax, ay, az};
    g_phone_motion.us = now_us();
    pthread_mutex_unlock(&g_pad_mutex);
}

// Debug: how many times the on-screen Share button was pressed. The renderer's PS4_VK_DEBUG_ON_SHARE option traces
// the frame after a press, so a frame that shows a fault can be captured when it happens.
static volatile uint32_t g_share_presses;
uint32_t ps4_pad_debug_share_count(void) {
    return g_share_presses;
}

void ps4_pad_android_virtual(int buttons, float lx, float ly, float rx, float ry, float l2, float r2) {
    static bool share_down;
    if ((buttons & VB_SHARE) && !share_down) g_share_presses++;
    share_down = (buttons & VB_SHARE) != 0;
    pthread_mutex_lock(&g_pad_mutex);
    PadDevice *d = device_for(VIRTUAL_DEVICE_ID);
    ps4_pad_gc_input *in = &d->in;
    in->a = (buttons & VB_CROSS) != 0;
    in->b = (buttons & VB_CIRCLE) != 0;
    in->x = (buttons & VB_SQUARE) != 0;
    in->y = (buttons & VB_TRIANGLE) != 0;
    in->l1 = (buttons & VB_L1) != 0;
    in->r1 = (buttons & VB_R1) != 0;
    in->l3 = (buttons & VB_L3) != 0;
    in->r3 = (buttons & VB_R3) != 0;
    in->menu = (buttons & VB_OPTIONS) != 0;
    in->touch_click = (buttons & VB_SHARE) != 0;
    in->up = (buttons & VB_UP) != 0;
    in->down = (buttons & VB_DOWN) != 0;
    in->left = (buttons & VB_LEFT) != 0;
    in->right = (buttons & VB_RIGHT) != 0;
    in->l2 = l2;
    in->r2 = r2;
    in->l2_pressed = (buttons & VB_L2) != 0;
    in->r2_pressed = (buttons & VB_R2) != 0;
    in->lx = lx; // y is up, as ps4_pad_map wants it
    in->ly = ly;
    in->rx = rx;
    in->ry = ry;
    d->seen = ++g_events;
    pthread_mutex_unlock(&g_pad_mutex);
}

// ---- Reading ----------------------------------------------------------------------------------

// Maps every device, notes which one was just used, and picks the one the reads come from.
// Returns its mapped state in *out (false: no gamepad has sent anything). Call with g_pad_mutex held.
static bool read_devices(ps4_pad_mapped *out, int32_t *device_id) {
    uint64_t last_active[MAX_DEVICES];
    for (int i = 0; i < MAX_DEVICES; i++) {
        PadDevice *d = &g_dev[i];
        last_active[i] = 0;
        if (!d->used) continue;
        ps4_pad_mapped m;
        ps4_pad_map(PS4_PAD_KIND_GENERIC, g_layout, &d->in, &d->cal, &m);
        if (ps4_pad_fresh_use(d->have_mapped ? &d->mapped : NULL, &m)) d->last_active = ++g_activity;
        d->mapped = m;
        d->have_mapped = 1;
        last_active[i] = d->last_active;
    }
    const int sel = ps4_pad_select(last_active, MAX_DEVICES, g_current);
    if (sel < 0 || !g_dev[sel].used) return false;
    g_current = sel;
    *out = g_dev[sel].mapped;
    *device_id = g_dev[sel].id;
    return true;
}

// ---- Vibration --------------------------------------------------------------------------------

static void rumble_apply(uint8_t large, uint8_t small, int32_t device) {
    if (!ps4_host_setting_vibration()) large = small = 0;
    if (large == g_rumble_sent[0] && small == g_rumble_sent[1] && (device == g_rumble_device || (!large && !small)))
        return;
    g_rumble_sent[0] = large;
    g_rumble_sent[1] = small;
    g_rumble_device = device;
    if (!ps4_android_rumble(device, large, small) && (large || small)) {
        static int logged;
        if (!logged++) fprintf(stderr, "[pad] vibration is not available (no activity or dialog layer)\n");
    }
}

static void rumble_set(uint8_t large, uint8_t small) {
    g_rumble_want[0] = large;
    g_rumble_want[1] = small;
    ps4_pad_mapped m;
    int32_t device = -1;
    if (!read_devices(&m, &device)) device = -1;
    rumble_apply(large, small, device);
}

// ---- Console API ------------------------------------------------------------------------------

int32_t scePadInit(void) {
    pthread_mutex_lock(&g_pad_mutex);
    if (!g_pad_inited) {
        g_pad_inited = 1;
        memset(g_pad_slots, 0, sizeof(g_pad_slots));
        g_layout = ps4_pad_layout_from_string(getenv("PS4_PAD_LAYOUT"));
        ps4_android_set_input_handler(pad_input);
    }
    pthread_mutex_unlock(&g_pad_mutex);
    return 0;
}

int32_t scePadOpen(int32_t userID, int32_t type, int32_t index, void *param) {
    (void)index;
    (void)param;
    scePadInit();
    pthread_mutex_lock(&g_pad_mutex);
    PadHandleSlot *slot = NULL;
    for (int i = 0; i < MAX_PAD_HANDLES; i++) {
        if (!g_pad_slots[i].in_use) {
            slot = &g_pad_slots[i];
            break;
        }
    }
    if (!slot) {
        pthread_mutex_unlock(&g_pad_mutex);
        return -ENOMEM;
    }
    memset(slot, 0, sizeof(*slot));
    slot->handle = g_next_pad_handle++;
    slot->userId = userID;
    slot->port_type = type;
    slot->in_use = 1;
    // A new handle starts with the motion sensor on, and tilt correction and deadband off.
    slot->motion.on = 1;
    const uint64_t t = now_us();
    PadMotionSample rest = rest_sample();
    pad_motion_reset(&slot->motion, &rest, t);
    const int32_t handle = slot->handle;
    pthread_mutex_unlock(&g_pad_mutex);
    return handle;
}

int32_t scePadClose(int32_t handle) {
    if (handle <= 0) return -EINVAL;
    pthread_mutex_lock(&g_pad_mutex);
    for (int i = 0; i < MAX_PAD_HANDLES; i++) {
        if (g_pad_slots[i].in_use && g_pad_slots[i].handle == handle) {
            g_pad_slots[i].in_use = 0;
            int standard_open = 0;
            for (int k = 0; k < MAX_PAD_HANDLES; k++)
                standard_open |= g_pad_slots[k].in_use && g_pad_slots[k].port_type != ORBIS_PAD_PORT_TYPE_SPECIAL;
            if (!standard_open) rumble_set(0, 0); // nobody left to stop the motors
            pthread_mutex_unlock(&g_pad_mutex);
            return 0;
        }
    }
    pthread_mutex_unlock(&g_pad_mutex);
    return -EINVAL;
}

int32_t scePadReadState(int32_t handle, OrbisPadData *data) {
    if (!data) return -EINVAL;
    pthread_mutex_lock(&g_pad_mutex);
    PadHandleSlot *slot = find_slot(handle);
    if (!slot) {
        pthread_mutex_unlock(&g_pad_mutex);
        return -EINVAL;
    }
    memset(data, 0, sizeof(OrbisPadData));
    // Opening a special port must not mirror the standard controller into that port.
    if (slot->port_type == ORBIS_PAD_PORT_TYPE_SPECIAL) {
        data->quat = (vec_float4){0, 0, 0, 1};
        pthread_mutex_unlock(&g_pad_mutex);
        return 0;
    }

    ps4_pad_mapped pm;
    int32_t device = -1;
    uint32_t buttons = 0;
    uint8_t l2 = 0, r2 = 0, lx = 128, ly = 128, rx = 128, ry = 128;
    if (read_devices(&pm, &device)) {
        buttons = pm.buttons;
        l2 = pm.l2;
        r2 = pm.r2;
        lx = pm.lx;
        ly = pm.ly;
        rx = pm.rx;
        ry = pm.ry;
    }
    // The motors follow the pad in use: when it changes, the game's last setting moves with it.
    rumble_apply(g_rumble_want[0], g_rumble_want[1], device);

    const uint64_t t = now_us();
    PadMotionSample motion = rest_sample();
    if (g_phone_motion.us && t - g_phone_motion.us < PHONE_MOTION_FRESH_US) {
        motion.device = 1;
        motion.rate = g_phone_motion.rate;
        motion.accel = g_phone_motion.accel;
    }
    PadMotionOut mo;
    pad_motion_update(&slot->motion, &motion, t, &mo);
    data->quat = (vec_float4){mo.quat[0], mo.quat[1], mo.quat[2], mo.quat[3]};
    data->acell = (vec_float3){mo.accel[0], mo.accel[1], mo.accel[2]};
    data->vel = (vec_float3){mo.vel[0], mo.vel[1], mo.vel[2]};

    data->buttons = buttons;
    data->leftStick.x = lx;
    data->leftStick.y = ly;
    data->rightStick.x = rx;
    data->rightStick.y = ry;
    data->analogButtons.l2 = l2;
    data->analogButtons.r2 = r2;
    data->connected = 1;
    data->count = 1;
    data->timestamp = t;
    ps4_pad_touch_input touch_in = {{0, 0}, {0, 0}, false, (buttons & ORBIS_PAD_BUTTON_TOUCH_PAD) != 0};
    ps4_pad_touch_update(&g_touch, &touch_in, t, &data->touch);
    pthread_mutex_unlock(&g_pad_mutex);
    return 0;
}

int32_t scePadRead(int32_t handle, OrbisPadData *data, int32_t count) {
    if (!data || count <= 0) return -EINVAL;
    int32_t ret = scePadReadState(handle, data);
    return ret != 0 ? ret : 1;
}

int32_t scePadGetHandle(int32_t userID, int32_t type, int32_t index) {
    pthread_mutex_lock(&g_pad_mutex);
    for (int i = 0; i < MAX_PAD_HANDLES; i++) {
        if (g_pad_slots[i].in_use && g_pad_slots[i].userId == userID) {
            const int32_t h = g_pad_slots[i].handle;
            pthread_mutex_unlock(&g_pad_mutex);
            return h;
        }
    }
    pthread_mutex_unlock(&g_pad_mutex);
    return scePadOpen(userID, type, index, NULL);
}

typedef enum { PAD_MOTION_SENSOR, PAD_MOTION_TILT, PAD_MOTION_DEADBAND } PadMotionSetting;

static int32_t pad_set_motion_state(int32_t handle, PadMotionSetting what, int32_t bEnable) {
    pthread_mutex_lock(&g_pad_mutex);
    PadHandleSlot *slot = find_slot(handle);
    if (!slot) {
        pthread_mutex_unlock(&g_pad_mutex);
        return ORBIS_PAD_ERROR_INVALID_HANDLE;
    }
    PadMotionState *m = &slot->motion;
    const int on = bEnable != 0;
    int *field = what == PAD_MOTION_SENSOR ? &m->on : what == PAD_MOTION_TILT ? &m->tilt : &m->deadband;
    if (*field != on && what == PAD_MOTION_SENSOR && on) {
        PadMotionSample s = rest_sample();
        pad_motion_reset(m, &s, now_us());
    }
    *field = on;
    pthread_mutex_unlock(&g_pad_mutex);
    return 0;
}

int32_t scePadSetMotionSensorState(int32_t handle, int32_t bEnable) {
    return pad_set_motion_state(handle, PAD_MOTION_SENSOR, bEnable);
}

int32_t scePadSetTiltCorrectionState(int32_t handle, int32_t bEnable) {
    return pad_set_motion_state(handle, PAD_MOTION_TILT, bEnable);
}

int32_t scePadSetAngularVelocityDeadbandState(int32_t handle, int32_t bEnable) {
    return pad_set_motion_state(handle, PAD_MOTION_DEADBAND, bEnable);
}

int32_t scePadResetLightBar(int32_t handle) {
    pthread_mutex_lock(&g_pad_mutex);
    PadHandleSlot *slot = find_slot(handle);
    if (slot) memset(&slot->light, 0, sizeof(slot->light));
    pthread_mutex_unlock(&g_pad_mutex);
    return slot ? 0 : ORBIS_PAD_ERROR_INVALID_HANDLE;
}

int32_t scePadResetOrientation(int32_t handle) {
    pthread_mutex_lock(&g_pad_mutex);
    PadHandleSlot *slot = find_slot(handle);
    if (!slot) {
        pthread_mutex_unlock(&g_pad_mutex);
        return ORBIS_PAD_ERROR_INVALID_HANDLE;
    }
    PadMotionSample s = rest_sample();
    if (slot->motion.on) s.accel = slot->motion.last_accel;
    pad_motion_reset(&slot->motion, &s, now_us());
    pthread_mutex_unlock(&g_pad_mutex);
    return 0;
}

int32_t scePadSetLightBar(int32_t handle, const OrbisPadColor *pParam) {
    pthread_mutex_lock(&g_pad_mutex);
    PadHandleSlot *slot = find_slot(handle);
    int32_t ret = 0;
    if (!slot) ret = ORBIS_PAD_ERROR_INVALID_HANDLE;
    else if (!pParam) ret = ORBIS_PAD_ERROR_INVALID_ARG;
    else slot->light = *pParam;
    pthread_mutex_unlock(&g_pad_mutex);
    return ret;
}

int32_t scePadSetVibration(int32_t handle, const OrbisPadVibrationParam *pParam) {
    pthread_mutex_lock(&g_pad_mutex);
    const PadHandleSlot *slot = find_slot(handle);
    int32_t ret = 0;
    if (!slot) ret = ORBIS_PAD_ERROR_INVALID_HANDLE;
    else if (!pParam) ret = ORBIS_PAD_ERROR_INVALID_ARG;
    else if (slot->port_type != ORBIS_PAD_PORT_TYPE_SPECIAL) rumble_set(pParam->largeMotor, pParam->smallMotor);
    pthread_mutex_unlock(&g_pad_mutex);
    return ret;
}

int32_t scePadDeviceClassGetExtendedInformation(int32_t handle, void *pExtInfo) {
    (void)handle;
    if (pExtInfo) memset(pExtInfo, 0, 64);
    return 0;
}

int32_t scePadDeviceClassParseData(int32_t handle, const OrbisPadData *pData, void *pDeviceClassData) {
    (void)handle;
    (void)pData;
    if (pDeviceClassData) memset(pDeviceClassData, 0, 64);
    return 0;
}

int32_t scePadEnableSpecificDeviceClass(int32_t deviceClass) {
    (void)deviceClass;
    return 0;
}

// A standard port has a local DualShock 4. The touch pad values are those of ps4_pad_touch.h; the
// dead zones the ones shadPS4 reports (src/core/libraries/pad/pad.cpp, GPL-2.0-or-later).
int32_t scePadGetControllerInformation(int32_t handle, OrbisPadControllerInformation *info) {
    if (!info) return ORBIS_PAD_ERROR_INVALID_ARG;
    pthread_mutex_lock(&g_pad_mutex);
    const PadHandleSlot *slot = find_slot(handle);
    const int found = slot != NULL;
    const int connected = found && slot->port_type != ORBIS_PAD_PORT_TYPE_SPECIAL;
    pthread_mutex_unlock(&g_pad_mutex);
    if (!found) return ORBIS_PAD_ERROR_INVALID_HANDLE;
    memset(info, 0, sizeof(*info));
    info->touchPadPixelDensity = PS4_PAD_TOUCH_DENSITY;
    info->touchPadResolutionX = PS4_PAD_TOUCH_RES_X;
    info->touchPadResolutionY = PS4_PAD_TOUCH_RES_Y;
    info->deadZoneLeft = 1;
    info->deadZoneRight = 1;
    info->connectionType = ORBIS_PAD_CONNECTION_TYPE_LOCAL;
    info->connectedCount = connected; // matches OrbisPadData.count
    info->connected = connected;
    info->deviceClass = ORBIS_PAD_DEVICE_CLASS_STANDARD;
    return 0;
}

int32_t scePadOpenExt(int32_t userId, int32_t type, int32_t index, const void *param) {
    (void)param;
    return scePadOpen(userId, type, index, NULL);
}

static int pad_handle_exists(int32_t handle) {
    pthread_mutex_lock(&g_pad_mutex);
    const int found = find_slot(handle) != NULL;
    pthread_mutex_unlock(&g_pad_mutex);
    return found;
}

int32_t scePadOutputReport(int32_t handle, uint8_t reportId, void *buffer, size_t size) {
    if (handle <= 0 || !pad_handle_exists(handle)) return ORBIS_PAD_ERROR_INVALID_HANDLE;
    if (!buffer || size == 0) return ORBIS_PAD_ERROR_INVALID_ARG;
    (void)reportId;
    return 0;
}

int32_t scePadGetExtControllerInformation(int32_t handle, OrbisPadExtendedControllerInformation *info) {
    if (!info) return ORBIS_PAD_ERROR_INVALID_ARG;
    memset(info, 0, sizeof(*info));
    return scePadGetControllerInformation(handle, &info->base);
}

int32_t scePadGetFeatureReport(int32_t handle, uint8_t reportId, void *buffer, size_t size) {
    if (handle <= 0 || !pad_handle_exists(handle)) return ORBIS_PAD_ERROR_INVALID_HANDLE;
    if (!buffer || size == 0) return ORBIS_PAD_ERROR_INVALID_ARG;
    memset(buffer, 0, size);
    (void)reportId;
    return 0;
}

int32_t sceKernelGetOpenPsId(void *psId) {
    if (!psId) return -EINVAL;
    static const uint8_t default_psid[16] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
                                             0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10};
    memcpy(psId, default_psid, sizeof(default_psid));
    return 0;
}

// ---- Guest ABI shims --------------------------------------------------------------------------

#define GUEST_PTR(type, addr) ((addr) ? (type)(ctx->mem_base + (addr)) : NULL)

void shim_scePadInit(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadInit();
    SHIM_RETURN();
}

void shim_scePadOpen(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadOpen((int32_t)ctx->rdi, (int32_t)ctx->rsi, (int32_t)ctx->rdx,
                                             GUEST_PTR(void *, ctx->rcx));
    SHIM_RETURN();
}

void shim_scePadClose(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadClose((int32_t)ctx->rdi);
    SHIM_RETURN();
}

void shim_scePadReadState(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadReadState((int32_t)ctx->rdi, GUEST_PTR(OrbisPadData *, ctx->rsi));
    SHIM_RETURN();
}

void shim_scePadRead(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadRead((int32_t)ctx->rdi, GUEST_PTR(OrbisPadData *, ctx->rsi), (int32_t)ctx->rdx);
    SHIM_RETURN();
}

void shim_scePadGetHandle(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadGetHandle((int32_t)ctx->rdi, (int32_t)ctx->rsi, (int32_t)ctx->rdx);
    SHIM_RETURN();
}

void shim_scePadSetMotionSensorState(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadSetMotionSensorState((int32_t)ctx->rdi, (int32_t)ctx->rsi);
    SHIM_RETURN();
}

void shim_scePadSetTiltCorrectionState(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadSetTiltCorrectionState((int32_t)ctx->rdi, (int32_t)ctx->rsi);
    SHIM_RETURN();
}

void shim_scePadSetAngularVelocityDeadbandState(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadSetAngularVelocityDeadbandState((int32_t)ctx->rdi, (int32_t)ctx->rsi);
    SHIM_RETURN();
}

void shim_scePadResetLightBar(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadResetLightBar((int32_t)ctx->rdi);
    SHIM_RETURN();
}

void shim_scePadResetOrientation(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadResetOrientation((int32_t)ctx->rdi);
    SHIM_RETURN();
}

void shim_scePadSetLightBar(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadSetLightBar((int32_t)ctx->rdi, GUEST_PTR(const OrbisPadColor *, ctx->rsi));
    SHIM_RETURN();
}

void shim_scePadSetVibration(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadSetVibration((int32_t)ctx->rdi,
                                                     GUEST_PTR(const OrbisPadVibrationParam *, ctx->rsi));
    SHIM_RETURN();
}

void shim_scePadDeviceClassGetExtendedInformation(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadDeviceClassGetExtendedInformation((int32_t)ctx->rdi, GUEST_PTR(void *, ctx->rsi));
    SHIM_RETURN();
}

void shim_scePadDeviceClassParseData(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadDeviceClassParseData((int32_t)ctx->rdi,
                                                             GUEST_PTR(const OrbisPadData *, ctx->rsi),
                                                             GUEST_PTR(void *, ctx->rdx));
    SHIM_RETURN();
}

void shim_scePadEnableSpecificDeviceClass(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadEnableSpecificDeviceClass((int32_t)ctx->rdi);
    SHIM_RETURN();
}

void shim_scePadGetControllerInformation(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadGetControllerInformation(
        (int32_t)ctx->rdi, GUEST_PTR(OrbisPadControllerInformation *, ctx->rsi));
    SHIM_RETURN();
}

void shim_scePadOpenExt(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadOpenExt((int32_t)ctx->rdi, (int32_t)ctx->rsi, (int32_t)ctx->rdx,
                                                GUEST_PTR(const void *, ctx->rcx));
    SHIM_RETURN();
}

void shim_scePadOutputReport(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadOutputReport((int32_t)ctx->rdi, (uint8_t)ctx->rsi,
                                                     GUEST_PTR(void *, ctx->rdx), (size_t)ctx->rcx);
    SHIM_RETURN();
}

void shim_scePadGetExtControllerInformation(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadGetExtControllerInformation(
        (int32_t)ctx->rdi, GUEST_PTR(OrbisPadExtendedControllerInformation *, ctx->rsi));
    SHIM_RETURN();
}

void shim_scePadGetFeatureReport(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)scePadGetFeatureReport((int32_t)ctx->rdi, (uint8_t)ctx->rsi,
                                                         GUEST_PTR(void *, ctx->rdx), (size_t)ctx->rcx);
    SHIM_RETURN();
}

void shim_sceKernelGetOpenPsId(GuestContext *ctx) {
    ctx->rax = (uint64_t)(int64_t)sceKernelGetOpenPsId(GUEST_PTR(void *, ctx->rdi));
    SHIM_RETURN();
}

#endif // __ANDROID__
