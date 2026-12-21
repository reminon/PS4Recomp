// SPDX-License-Identifier: GPL-2.0-or-later
// The console dialogs on Android: MsgDialog, ErrorDialog, Ime, ImeDialog, the invitation, profile,
// store (NpCommerce) and game data dialogs, and the store icon. The windows are AlertDialogs built by
// ps4recomp.Ps4Ui (android/ps4recomp/Ps4Ui.java), shown over the game window while the game keeps
// running; this file passes the dialog views to it through JNI and turns the player's button
// presses and text edits into the library's finish and edit calls.
//
// When ps4recomp.Ps4Ui is not in the application's dex files, or the activity is not there yet,
// every show returns false: the libraries then take their documented path for a console without a
// window (a dialog without one is answered the way the console's focused button would be).

#if defined(__ANDROID__)

#include <android/log.h>
#include <android/native_activity.h>
#include <jni.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ps4_android_host.h"
#include "ps4_android_ui.h"
#include "ps4_error_dialog.h"
#include "ps4_game_custom_data_dialog.h"
#include "ps4_ime.h"
#include "ps4_ime_dialog.h"
#include "ps4_ime_dialog_ui.h"
#include "ps4_ime_ui.h"
#include "ps4_invitation_dialog.h"
#include "ps4_msg_dialog.h"
#include "ps4_np_commerce.h"
#include "ps4_np_profile_dialog.h"
#include "recomp_runtime.h"

#define LOG_TAG "ps4recomp"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

enum {
    KIND_MSG = 1,
    KIND_ERROR,
    KIND_IME,
    KIND_IME_DIALOG,
    KIND_INVITATION,
    KIND_PROFILE,
    KIND_COMMERCE,
    KIND_GCDD,
};

static const char kNoService[] = "no online service is available (PlayStation Network is not emulated).";

// ---- JNI plumbing -----------------------------------------------------------------------------

static struct {
    JavaVM *vm;
    jobject activity;
    jclass cls;
    jmethodID panel, progress, text, set_text, set_caret, dismiss, icon, permission, rumble, immersive, controls, menu, load_exec;
    bool ready;
} g_ui;

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static pthread_key_t g_detach_key;

// A thread that attached itself must detach before it exits, or the runtime aborts.
static void detach_thread(void *vm) {
    (*(JavaVM *)vm)->DetachCurrentThread((JavaVM *)vm);
}

static JNIEnv *thread_env(void) {
    if (!g_ui.vm) return NULL;
    JNIEnv *env = NULL;
    jint rc = (*g_ui.vm)->GetEnv(g_ui.vm, (void **)&env, JNI_VERSION_1_6);
    if (rc == JNI_OK) return env;
    if (rc != JNI_EDETACHED) return NULL;
    if ((*g_ui.vm)->AttachCurrentThread(g_ui.vm, &env, NULL) != JNI_OK) return NULL;
    pthread_setspecific(g_detach_key, g_ui.vm);
    return env;
}

// UTF-8 to a Java string. Java's own conversion wants modified UTF-8, which has no 4-byte forms, so
// this converts to UTF-16 itself; invalid bytes become U+FFFD.
static jstring utf8_string(JNIEnv *env, const char *s) {
    if (!s) return NULL;
    const size_t n = strlen(s);
    jchar *out = malloc((n + 1) * sizeof(jchar));
    if (!out) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < n;) {
        const uint8_t c = (uint8_t)s[i];
        uint32_t cp = 0xFFFD;
        size_t len = 1;
        if (c < 0x80) {
            cp = c;
        } else if (c >= 0xC2 && c < 0xE0 && i + 1 < n && (s[i + 1] & 0xC0) == 0x80) {
            cp = ((c & 0x1Fu) << 6) | (s[i + 1] & 0x3Fu);
            len = 2;
        } else if (c >= 0xE0 && c < 0xF0 && i + 2 < n && (s[i + 1] & 0xC0) == 0x80 && (s[i + 2] & 0xC0) == 0x80) {
            cp = ((c & 0x0Fu) << 12) | ((s[i + 1] & 0x3Fu) << 6) | (s[i + 2] & 0x3Fu);
            len = 3;
            if (cp < 0x800 || (cp >= 0xD800 && cp < 0xE000)) {
                cp = 0xFFFD;
            }
        } else if (c >= 0xF0 && c < 0xF5 && i + 3 < n && (s[i + 1] & 0xC0) == 0x80 && (s[i + 2] & 0xC0) == 0x80 &&
                   (s[i + 3] & 0xC0) == 0x80) {
            cp = ((c & 0x07u) << 18) | ((s[i + 1] & 0x3Fu) << 12) | ((s[i + 2] & 0x3Fu) << 6) | (s[i + 3] & 0x3Fu);
            len = 4;
            if (cp < 0x10000 || cp > 0x10FFFF) {
                cp = 0xFFFD;
            }
        }
        i += len;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out[o++] = (jchar)(0xD800 + (cp >> 10));
            out[o++] = (jchar)(0xDC00 + (cp & 0x3FF));
        } else {
            out[o++] = (jchar)cp;
        }
    }
    jstring js = (*env)->NewString(env, out, (jsize)o);
    free(out);
    return js;
}

static jstring utf16_string(JNIEnv *env, const uint16_t *s, uint32_t len) {
    if (!s) return (*env)->NewString(env, (const jchar *)u"", 0);
    return (*env)->NewString(env, (const jchar *)s, (jsize)len);
}

// Callbacks from Ps4Ui, on the UI thread.
static void JNICALL native_button(JNIEnv *env, jclass cls, jint kind, jint serial, jint index, jint caret);
static void JNICALL native_text(JNIEnv *env, jclass cls, jint kind, jint serial, jstring text, jint caret);
// The on-screen controls and the settings menu, on the UI thread.
static void JNICALL native_pad(JNIEnv *env, jclass cls, jint buttons, jfloat lx, jfloat ly, jfloat rx, jfloat ry, jfloat l2,
                               jfloat r2) {
    (void)env;
    (void)cls;
    ps4_pad_android_virtual(buttons, lx, ly, rx, ry, l2, r2);
}
static void JNICALL native_motion(JNIEnv *env, jclass cls, jfloat wx, jfloat wy, jfloat wz, jfloat ax, jfloat ay, jfloat az) {
    (void)env;
    (void)cls;
    ps4_pad_android_motion(wx, wy, wz, ax, ay, az);
}
static jint JNICALL native_settings(JNIEnv *env, jclass cls) {
    (void)env;
    (void)cls;
    return ps4_host_settings_bits();
}
static jboolean JNICALL native_set_settings(JNIEnv *env, jclass cls, jint bits) {
    (void)env;
    (void)cls;
    return ps4_host_settings_store(bits) ? JNI_TRUE : JNI_FALSE;
}

static bool clear_exception(JNIEnv *env) {
    if (!(*env)->ExceptionCheck(env)) return false;
    (*env)->ExceptionClear(env);
    return true;
}

static void init_once(void) {
    pthread_key_create(&g_detach_key, detach_thread);
    ANativeActivity *a = ps4_android_activity();
    if (!a) return;
    g_ui.vm = a->vm;
    JNIEnv *env = thread_env();
    if (!env) return;
    // The application's own classes are only visible through the activity's class loader.
    jclass act_cls = (*env)->GetObjectClass(env, a->clazz);
    jmethodID get_loader = (*env)->GetMethodID(env, act_cls, "getClassLoader", "()Ljava/lang/ClassLoader;");
    jobject loader = (*env)->CallObjectMethod(env, a->clazz, get_loader);
    jclass loader_cls = (*env)->FindClass(env, "java/lang/ClassLoader");
    jmethodID load_class = (*env)->GetMethodID(env, loader_cls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
    jstring name = (*env)->NewStringUTF(env, "ps4recomp.Ps4Ui");
    jclass cls = (jclass)(*env)->CallObjectMethod(env, loader, load_class, name);
    if (clear_exception(env) || !cls) {
        LOGE("ps4recomp.Ps4Ui is not in the application: the dialogs have no window");
        return;
    }
    g_ui.cls = (jclass)(*env)->NewGlobalRef(env, cls);
    g_ui.activity = (*env)->NewGlobalRef(env, a->clazz);

    const JNINativeMethod natives[] = {
        {"nativeButton", "(IIII)V", (void *)native_button},
        {"nativeText", "(IILjava/lang/String;I)V", (void *)native_text},
        {"nativePad", "(IFFFFFF)V", (void *)native_pad},
        {"nativeMotion", "(FFFFFF)V", (void *)native_motion},
        {"nativeSettings", "()I", (void *)native_settings},
        {"nativeSetSettings", "(I)Z", (void *)native_set_settings},
    };
    if ((*env)->RegisterNatives(env, g_ui.cls, natives, 6) != JNI_OK) {
        clear_exception(env);
        LOGE("Ps4Ui natives cannot be registered");
        return;
    }
    const char *act = "Landroid/app/Activity;";
    char sig[256];
    snprintf(sig, sizeof sig, "(%sIILjava/lang/String;Ljava/lang/String;[Ljava/lang/String;IZI)V", act);
    g_ui.panel = (*env)->GetStaticMethodID(env, g_ui.cls, "panel", sig);
    snprintf(sig, sizeof sig, "(%sIILjava/lang/String;I)V", act);
    g_ui.progress = (*env)->GetStaticMethodID(env, g_ui.cls, "progress", sig);
    snprintf(sig, sizeof sig,
             "(%sIILjava/lang/String;Ljava/lang/String;Ljava/lang/String;IIZZZLjava/lang/String;Ljava/lang/String;)V", act);
    g_ui.text = (*env)->GetStaticMethodID(env, g_ui.cls, "text", sig);
    snprintf(sig, sizeof sig, "(%sILjava/lang/String;I)V", act);
    g_ui.set_text = (*env)->GetStaticMethodID(env, g_ui.cls, "setText", sig);
    snprintf(sig, sizeof sig, "(%sII)V", act);
    g_ui.set_caret = (*env)->GetStaticMethodID(env, g_ui.cls, "setCaret", sig);
    snprintf(sig, sizeof sig, "(%sI)V", act);
    g_ui.dismiss = (*env)->GetStaticMethodID(env, g_ui.cls, "dismiss", sig);
    snprintf(sig, sizeof sig, "(%sZIF)V", act);
    g_ui.icon = (*env)->GetStaticMethodID(env, g_ui.cls, "icon", sig);
    snprintf(sig, sizeof sig, "(%sLjava/lang/String;)Z", act);
    g_ui.permission = (*env)->GetStaticMethodID(env, g_ui.cls, "permission", sig);
    if (clear_exception(env) || !g_ui.panel || !g_ui.progress || !g_ui.text || !g_ui.set_text || !g_ui.set_caret ||
        !g_ui.dismiss || !g_ui.icon || !g_ui.permission) {
        LOGE("ps4recomp.Ps4Ui does not have the expected methods");
        return;
    }
    // The pad's vibration is optional: a build without it only loses the rumble.
    snprintf(sig, sizeof sig, "(%sIII)V", act);
    g_ui.rumble = (*env)->GetStaticMethodID(env, g_ui.cls, "rumble", sig);
    clear_exception(env);
    snprintf(sig, sizeof sig, "(%s)V", act);
    g_ui.immersive = (*env)->GetStaticMethodID(env, g_ui.cls, "immersive", sig);
    clear_exception(env);
    g_ui.controls = (*env)->GetStaticMethodID(env, g_ui.cls, "controls", sig);
    clear_exception(env);
    g_ui.menu = (*env)->GetStaticMethodID(env, g_ui.cls, "menu", sig);
    clear_exception(env);
    snprintf(sig, sizeof sig, "(%sLjava/lang/String;)Z", act);
    g_ui.load_exec = (*env)->GetStaticMethodID(env, g_ui.cls, "loadExec", sig);
    clear_exception(env);
    g_ui.ready = true;
}

static JNIEnv *ui_env(void) {
    pthread_once(&g_once, init_once);
    return g_ui.ready ? thread_env() : NULL;
}

bool ps4_android_controls_start(void) {
    JNIEnv *env = ui_env();
    if (!env || !g_ui.controls) return false;
    (*env)->CallStaticVoidMethod(env, g_ui.cls, g_ui.controls, g_ui.activity);
    clear_exception(env);
    return true;
}

int ps4_android_load_exec(const char *path) {
    JNIEnv *env = ui_env();
    if (!env || !g_ui.load_exec || !path) return -1;
    jstring jp = utf8_string(env, path);
    if (!jp) return -1;
    jboolean ok = (*env)->CallStaticBooleanMethod(env, g_ui.cls, g_ui.load_exec, g_ui.activity, jp);
    (*env)->DeleteLocalRef(env, jp);
    return clear_exception(env) ? -1 : (ok ? 0 : -1);
}

bool ps4_android_menu_available(void) {
    JNIEnv *env = ui_env();
    return env && g_ui.menu;
}

bool ps4_android_menu_open(void) {
    JNIEnv *env = ui_env();
    if (!env || !g_ui.menu) return false;
    (*env)->CallStaticVoidMethod(env, g_ui.cls, g_ui.menu, g_ui.activity);
    clear_exception(env);
    return true;
}

void ps4_android_immersive(void) {
    JNIEnv *env = ui_env();
    if (!env || !g_ui.immersive) return;
    (*env)->CallStaticVoidMethod(env, g_ui.cls, g_ui.immersive, g_ui.activity);
    clear_exception(env);
}

bool ps4_android_rumble(int device_id, int large, int small) {
    JNIEnv *env = ui_env();
    if (!env || !g_ui.rumble) return false;
    (*env)->CallStaticVoidMethod(env, g_ui.cls, g_ui.rumble, g_ui.activity, (jint)device_id, (jint)large, (jint)small);
    return !clear_exception(env);
}

// Shows a message dialog of `kind` with up to three buttons (labels in UTF-8).
static bool show_panel(int kind, uint32_t serial, const char *title, const char *message, const char *const *buttons,
                       int button_count, int focus, bool bar, int value) {
    JNIEnv *env = ui_env();
    if (!env) return false;
    jclass str_cls = (*env)->FindClass(env, "java/lang/String");
    jobjectArray arr = (*env)->NewObjectArray(env, button_count, str_cls, NULL);
    for (int i = 0; i < button_count; i++) {
        jstring s = utf8_string(env, buttons[i]);
        (*env)->SetObjectArrayElement(env, arr, i, s);
        (*env)->DeleteLocalRef(env, s);
    }
    jstring jtitle = utf8_string(env, title);
    jstring jmsg = utf8_string(env, message ? message : "");
    (*env)->CallStaticVoidMethod(env, g_ui.cls, g_ui.panel, g_ui.activity, (jint)kind, (jint)serial, jtitle, jmsg, arr,
                                 (jint)focus, (jboolean)bar, (jint)value);
    (*env)->DeleteLocalRef(env, jtitle);
    (*env)->DeleteLocalRef(env, jmsg);
    (*env)->DeleteLocalRef(env, arr);
    (*env)->DeleteLocalRef(env, str_cls);
    return !clear_exception(env);
}

static void dismiss_kind(int kind) {
    JNIEnv *env = ui_env();
    if (!env) return;
    (*env)->CallStaticVoidMethod(env, g_ui.cls, g_ui.dismiss, g_ui.activity, (jint)kind);
    clear_exception(env);
}

static bool show_text(int kind, uint32_t serial, const uint16_t *title, uint32_t title_len, const uint16_t *hint,
                      uint32_t hint_len, const uint16_t *text, uint32_t text_len, uint32_t max_len, uint32_t caret,
                      uint32_t option, uint32_t type, uint32_t enter_label) {
    JNIEnv *env = ui_env();
    if (!env) return false;
    jstring jtitle = title && title_len ? utf16_string(env, title, title_len) : NULL;
    jstring jhint = hint && hint_len ? utf16_string(env, hint, hint_len) : NULL;
    jstring jtext = utf16_string(env, text, text_len);
    jstring jok = (*env)->NewStringUTF(env, enter_label == ORBIS_IME_ENTER_LABEL_GO ? "Go" : "OK");
    jstring jcancel = (*env)->NewStringUTF(env, "Cancel");
    (*env)->CallStaticVoidMethod(env, g_ui.cls, g_ui.text, g_ui.activity, (jint)kind, (jint)serial, jtitle, jhint, jtext,
                                 (jint)max_len, (jint)caret, (jboolean)((option & ORBIS_IME_OPTION_MULTILINE) != 0),
                                 (jboolean)((option & ORBIS_IME_OPTION_PASSWORD) != 0),
                                 (jboolean)(type == ORBIS_IME_TYPE_NUMBER), jok, jcancel);
    if (jtitle) (*env)->DeleteLocalRef(env, jtitle);
    if (jhint) (*env)->DeleteLocalRef(env, jhint);
    (*env)->DeleteLocalRef(env, jtext);
    (*env)->DeleteLocalRef(env, jok);
    (*env)->DeleteLocalRef(env, jcancel);
    return !clear_exception(env);
}

static void set_text_kind(int kind, uint32_t serial, const uint16_t *text, uint32_t len, uint32_t caret) {
    (void)serial;
    JNIEnv *env = ui_env();
    if (!env) return;
    jstring jtext = utf16_string(env, text, len);
    (*env)->CallStaticVoidMethod(env, g_ui.cls, g_ui.set_text, g_ui.activity, (jint)kind, jtext, (jint)caret);
    (*env)->DeleteLocalRef(env, jtext);
    clear_exception(env);
}

bool ps4_android_permission(const char *permission) {
    JNIEnv *env = ui_env();
    if (!env) return false;
    jstring jp = (*env)->NewStringUTF(env, permission);
    const jboolean granted = (*env)->CallStaticBooleanMethod(env, g_ui.cls, g_ui.permission, g_ui.activity, jp);
    (*env)->DeleteLocalRef(env, jp);
    return !clear_exception(env) && granted;
}

// ---- What the player's input means to each library ----------------------------------------------

// The message dialog's mode and button type, kept for the button press (the dialog is one at a time).
static struct {
    uint32_t mode;
    uint32_t type;
} g_msg;

// Whether the first button of the invitation and store dialogs is an action (Send, purchase)
// rather than the only button, Close or Cancel.
static bool g_invitation_has_send;
static bool g_commerce_has_action;

static void JNICALL native_button(JNIEnv *env, jclass cls, jint kind, jint serial, jint index, jint caret) {
    (void)env;
    (void)cls;
    const uint32_t s = (uint32_t)serial;
    switch (kind) {
    case KIND_MSG:
        if (g_msg.mode == MSG_DIALOG_MODE_PROGRESS_BAR) {
            ps4_msg_dialog_finish(s, MSG_DIALOG_BUTTON_ID_INVALID, MSG_DIALOG_RESULT_USER_CANCELED);
        } else if (index == 0) {
            ps4_msg_dialog_finish(s, MSG_DIALOG_BUTTON_ID_BUTTON1, MSG_DIALOG_RESULT_OK);
        } else if (g_msg.type == MSG_DIALOG_BUTTON_TYPE_OK_CANCEL || g_msg.type == MSG_DIALOG_BUTTON_TYPE_WAIT_CANCEL ||
                   g_msg.type == MSG_DIALOG_BUTTON_TYPE_OK_CANCEL_FOCUS_CANCEL) {
            ps4_msg_dialog_finish(s, MSG_DIALOG_BUTTON_ID_INVALID, MSG_DIALOG_RESULT_USER_CANCELED);
        } else {
            ps4_msg_dialog_finish(s, MSG_DIALOG_BUTTON_ID_BUTTON2, MSG_DIALOG_RESULT_OK);
        }
        break;
    case KIND_ERROR:
        ps4_error_dialog_finish(s);
        break;
    case KIND_IME:
        if (index == 0) {
            if (caret >= 0) ps4_ime_caret_moved(s, (uint32_t)caret);
            ps4_ime_enter_pressed(s);
        } else {
            ps4_ime_close_pressed(s);
        }
        break;
    case KIND_IME_DIALOG:
        ps4_ime_dialog_finish(s, index == 0);
        break;
    case KIND_INVITATION:
        if (index == 0 && g_invitation_has_send) {
            ps4_invitation_dialog_send(s);
        } else {
            ps4_invitation_dialog_finish(s, INVITATION_DIALOG_RESULT_USER_CANCELED);
        }
        break;
    case KIND_PROFILE:
        ps4_np_profile_dialog_finish(s, NP_PROFILE_DIALOG_RESULT_USER_CANCELED);
        break;
    case KIND_COMMERCE:
        ps4_np_commerce_finish(s, index == 0 && g_commerce_has_action ? NP_COMMERCE_RESULT_PURCHASED : NP_COMMERCE_RESULT_USER_CANCELED);
        break;
    case KIND_GCDD:
        ps4_gcdd_finish(s, GCDD_RESULT_USER_CANCELED);
        break;
    default:
        break;
    }
}

static void JNICALL native_text(JNIEnv *env, jclass cls, jint kind, jint serial, jstring text, jint caret) {
    (void)cls;
    const jsize len = (*env)->GetStringLength(env, text);
    const jchar *chars = (*env)->GetStringChars(env, text, NULL);
    if (!chars) return;
    if (kind == KIND_IME) {
        ps4_ime_text_edited((uint32_t)serial, (const uint16_t *)chars, (uint32_t)len, (uint32_t)caret);
    } else if (kind == KIND_IME_DIALOG) {
        ps4_ime_dialog_text_edited((uint32_t)serial, (const uint16_t *)chars, (uint32_t)len, (uint32_t)caret);
    }
    (*env)->ReleaseStringChars(env, text, chars);
}

// ---- MsgDialog -----------------------------------------------------------------------------------

// Button labels per ButtonType; NULL = no button.
static const struct {
    const char *first;
    const char *second;
} k_button_texts[] = {
    {"OK", NULL},     {"Yes", "No"}, {NULL, NULL},     {"OK", "Cancel"}, {NULL, NULL},
    {"Wait", NULL},   {"Wait", "Cancel"}, {"Yes", "No"}, {"OK", "Cancel"}, {NULL, NULL},
};

static const char *const k_system_texts[] = {
    "No product available in the store.",
    "PSN chat restriction.",
    "User-generated Media restriction",
    NULL,
    "Camera not connected.",
    "Warning: profile picture and name are not set",
};

bool ps4_msg_dialog_ui_show(const MsgDialogView *v) {
    const char *buttons[2] = {NULL, NULL};
    int count = 0;
    int focus = 0;
    const char *message = v->msg;
    bool bar = false;
    if (v->mode == MSG_DIALOG_MODE_USER_MSG) {
        const char *b1 = NULL, *b2 = NULL;
        if (v->type == MSG_DIALOG_BUTTON_TYPE_2BUTTONS) {
            b1 = v->button1 ? v->button1 : "";
            b2 = v->button2 ? v->button2 : "";
        } else if (v->type < sizeof k_button_texts / sizeof k_button_texts[0]) {
            b1 = k_button_texts[v->type].first;
            b2 = k_button_texts[v->type].second;
        }
        if (b1) buttons[count++] = b1;
        if (b2) buttons[count++] = b2;
        // The focus sits on the second button for the "focus No / Cancel" types.
        focus = (v->type >= MSG_DIALOG_BUTTON_TYPE_YESNO_FOCUS_NO && count == 2) ? 1 : 0;
    } else if (v->mode == MSG_DIALOG_MODE_PROGRESS_BAR) {
        bar = true;
        if (v->type == MSG_DIALOG_PROGRESSBAR_TYPE_PERCENTAGE_CANCEL) buttons[count++] = "Cancel";
    } else {
        message = v->type < sizeof k_system_texts / sizeof k_system_texts[0] ? k_system_texts[v->type] : NULL;
        buttons[count++] = "OK";
    }
    g_msg.mode = v->mode;
    g_msg.type = v->type;
    return show_panel(KIND_MSG, v->serial, "Message", message, buttons, count, focus, bar, 0);
}

void ps4_msg_dialog_ui_progress(uint32_t serial, const char *msg, uint32_t value) {
    JNIEnv *env = ui_env();
    if (!env) return;
    jstring jmsg = utf8_string(env, msg ? msg : "");
    (*env)->CallStaticVoidMethod(env, g_ui.cls, g_ui.progress, g_ui.activity, (jint)KIND_MSG, (jint)serial, jmsg,
                                 (jint)(value > 100 ? 100 : value));
    (*env)->DeleteLocalRef(env, jmsg);
    clear_exception(env);
}

void ps4_msg_dialog_ui_dismiss(void) { dismiss_kind(KIND_MSG); }

// ---- ErrorDialog ---------------------------------------------------------------------------------

bool ps4_error_dialog_ui_show(uint32_t serial, const char *message) {
    const char *buttons[1] = {"OK"};
    return show_panel(KIND_ERROR, serial, "Error", message, buttons, 1, 0, false, 0);
}

void ps4_error_dialog_ui_dismiss(void) { dismiss_kind(KIND_ERROR); }

// ---- Ime and ImeDialog ---------------------------------------------------------------------------

bool ps4_ime_ui_show(const ImeView *v) {
    return show_text(KIND_IME, v->serial, NULL, 0, NULL, 0, v->text, v->text_len, v->max_text_length, v->caret, v->option,
                     v->type, v->enter_label);
}

void ps4_ime_ui_set_text(uint32_t serial, const uint16_t *text, uint32_t len, uint32_t caret) {
    set_text_kind(KIND_IME, serial, text, len, caret);
}

void ps4_ime_ui_set_caret(uint32_t serial, uint32_t caret) {
    (void)serial;
    JNIEnv *env = ui_env();
    if (!env) return;
    (*env)->CallStaticVoidMethod(env, g_ui.cls, g_ui.set_caret, g_ui.activity, (jint)KIND_IME, (jint)caret);
    clear_exception(env);
}

void ps4_ime_ui_dismiss(void) { dismiss_kind(KIND_IME); }

bool ps4_ime_dialog_ui_show(const ImeDialogView *v) {
    return show_text(KIND_IME_DIALOG, v->serial, v->title, v->title_len, v->placeholder, v->placeholder_len, v->text,
                     v->text_len, v->max_text_length, v->caret, v->option, v->type, v->enter_label);
}

void ps4_ime_dialog_ui_set_text(uint32_t serial, const uint16_t *text, uint32_t len, uint32_t caret) {
    set_text_kind(KIND_IME_DIALOG, serial, text, len, caret);
}

void ps4_ime_dialog_ui_dismiss(void) { dismiss_kind(KIND_IME_DIALOG); }

// ---- Invitation, profile, store and game data dialogs -----------------------------------------------

bool ps4_invitation_dialog_ui_show(const InvitationDialogView *v) {
    char text[1024];
    size_t n = 0;
    const char *buttons[2];
    int count;
    bool has_send = false;
    if (v->mode == INVITATION_DIALOG_MODE_SEND) {
        n += (size_t)snprintf(text + n, sizeof text - n, "Send Invitation");
        if (v->sessionId[0]) n += (size_t)snprintf(text + n, sizeof text - n, "\n\nSession: %s", v->sessionId);
        if (v->userEditable) {
            n += (size_t)snprintf(text + n, sizeof text - n, "\n\nSelect friends to invite: no friends are available.");
        }
        if (v->message[0]) n += (size_t)snprintf(text + n, sizeof text - n, "\n\nMessage: %s", v->message);
        // Send needs a recipient: with the picker, one the player selected (none can be).
        count = 0;
        if (!v->userEditable) {
            buttons[count++] = "Send";
            has_send = true;
        }
        buttons[count++] = "Cancel";
    } else {
        snprintf(text, sizeof text, "Invitations\n\nYou have no pending invitations.");
        buttons[0] = "Cancel";
        count = 1;
    }
    (void)n;
    g_invitation_has_send = has_send;
    return show_panel(KIND_INVITATION, v->serial, "Invitation Dialog", text, buttons, count, 0, false, 0);
}

void ps4_invitation_dialog_ui_dismiss(void) { dismiss_kind(KIND_INVITATION); }

static const char *profile_title(uint32_t mode) {
    switch (mode) {
    case NP_PROFILE_DIALOG_MODE_FRIEND_REQUEST: return "Friend Request";
    case NP_PROFILE_DIALOG_MODE_ADD_TO_BLOCK_LIST: return "Block List";
    case NP_PROFILE_DIALOG_MODE_GRIEF_REPORT: return "Report";
    default: return "Profile";
    }
}

static const char *profile_subtitle(uint32_t mode) {
    switch (mode) {
    case NP_PROFILE_DIALOG_MODE_FRIEND_REQUEST: return "Send Friend Request";
    case NP_PROFILE_DIALOG_MODE_ADD_TO_BLOCK_LIST: return "Add to Block List";
    case NP_PROFILE_DIALOG_MODE_GRIEF_REPORT: return "Report Player";
    default: return "Player Profile";
    }
}

bool ps4_np_profile_dialog_ui_show(const NpProfileDialogView *v) {
    char text[160];
    snprintf(text, sizeof text, "%s\n%s\n\nThis player's profile could not be loaded.", v->target, profile_subtitle(v->mode));
    const char *buttons[1] = {"Close"};
    return show_panel(KIND_PROFILE, v->serial, profile_title(v->mode), text, buttons, 1, 0, false, 0);
}

void ps4_np_profile_dialog_ui_dismiss(void) { dismiss_kind(KIND_PROFILE); }

static const char *commerce_title(int32_t mode) {
    switch (mode) {
    case NP_COMMERCE_MODE_PRODUCT: return "Product";
    case NP_COMMERCE_MODE_PRODUCT_CODE: return "Redeem Code";
    case NP_COMMERCE_MODE_CHECKOUT: return "Purchase Confirmation";
    case NP_COMMERCE_MODE_DOWNLOADLIST: return "My Downloads";
    case NP_COMMERCE_MODE_PLUS: return "Plus Membership";
    default: return "Store";
    }
}

static const char *commerce_action(int32_t mode) {
    switch (mode) {
    case NP_COMMERCE_MODE_CATEGORY:
    case NP_COMMERCE_MODE_PRODUCT:
    case NP_COMMERCE_MODE_CHECKOUT: return "Simulate purchase";
    case NP_COMMERCE_MODE_PRODUCT_CODE: return "Redeem code";
    case NP_COMMERCE_MODE_PLUS: return "Join Plus";
    default: return NULL;
    }
}

static const char *commerce_empty(int32_t mode) {
    switch (mode) {
    case NP_COMMERCE_MODE_CATEGORY: return "Top store category.";
    case NP_COMMERCE_MODE_PRODUCT_CODE: return "Enter a promotion code.";
    case NP_COMMERCE_MODE_DOWNLOADLIST: return "All downloadable content.";
    case NP_COMMERCE_MODE_PLUS: return "Join Plus.";
    default: return "No product specified.";
    }
}

static const char *commerce_description(int32_t mode) {
    switch (mode) {
    case NP_COMMERCE_MODE_CATEGORY: return "Browsing a store category.";
    case NP_COMMERCE_MODE_PRODUCT: return "Viewing a product.";
    case NP_COMMERCE_MODE_PRODUCT_CODE: return "Redeeming a promotion code.";
    case NP_COMMERCE_MODE_CHECKOUT: return "Confirming a purchase.";
    case NP_COMMERCE_MODE_DOWNLOADLIST: return "Viewing owned downloads.";
    case NP_COMMERCE_MODE_PLUS: return "Joining Plus.";
    default: return "";
    }
}

bool ps4_np_commerce_ui_show(const NpCommerceView *v) {
    char text[4096];
    size_t n = 0;
#define ADD(...)                                                                  \
    do {                                                                          \
        if (n < sizeof text) n += (size_t)snprintf(text + n, sizeof text - n, __VA_ARGS__); \
    } while (0)
    ADD("%s\n", commerce_description(v->mode));
    if (v->userName[0]) {
        ADD("\nUser: %s (id %d)", v->userName, v->userId);
    } else {
        ADD("\nUser id: %d", v->userId);
    }
    if (v->mode != NP_COMMERCE_MODE_PRODUCT_CODE && v->mode != NP_COMMERCE_MODE_PLUS) ADD("\nService label: %u", v->serviceLabel);
    if (v->mode == NP_COMMERCE_MODE_PLUS) {
        ADD("\nPlus feature: %s", v->features == 0 ? "none" : (v->features & 1) ? "Realtime Multiplay" : "unknown");
    }
    if (v->targetCount == 0) {
        ADD("\n\n%s", commerce_empty(v->mode));
    } else {
        ADD("\n\n%s", v->targetCount == 1 ? "Target:" : "Targets:");
        const bool checkout_form = v->mode == NP_COMMERCE_MODE_CHECKOUT || v->mode == NP_COMMERCE_MODE_DOWNLOADLIST;
        for (uint32_t i = 0; i < v->targetCount; i++) {
            const char *label = v->targets[i];
            // "service:product-sku" labels are split in CHECKOUT and DOWNLOADLIST modes.
            const char *colon = checkout_form ? strchr(label, ':') : NULL;
            const char *product = colon ? colon + 1 : label;
            const char *dash = checkout_form ? strchr(product, '-') : NULL;
            if (checkout_form && (colon || dash)) {
                ADD("\n\u2022 Product %.*s", dash ? (int)(dash - product) : (int)strlen(product), product);
                if (dash) ADD("\n    SKU: %s", dash + 1);
                if (colon) ADD("\n    Service: %.*s", (int)(colon - label), label);
            } else {
                ADD("\n\u2022 %s", label);
            }
        }
    }
#undef ADD
    char title[128];
    snprintf(title, sizeof title, "%s", commerce_title(v->mode));
    if (v->targetCount == 1 && (v->mode == NP_COMMERCE_MODE_PRODUCT || v->mode == NP_COMMERCE_MODE_CATEGORY)) {
        snprintf(title, sizeof title, "%s: %s", commerce_title(v->mode), v->targets[0]);
    }
    const char *action = commerce_action(v->mode);
    const char *buttons[2];
    int count = 0;
    if (action) buttons[count++] = action;
    buttons[count++] = "Close";
    g_commerce_has_action = action != NULL;
    return show_panel(KIND_COMMERCE, v->serial, title, text, buttons, count, 0, false, 0);
}

void ps4_np_commerce_ui_dismiss(void) { dismiss_kind(KIND_COMMERCE); }

void ps4_np_commerce_ui_icon(bool shown, int32_t pos, int32_t layout) {
    JNIEnv *env = ui_env();
    if (!env) return;
    const float scale = layout == NP_COMMERCE_ICON_LAYOUT_FIXED_90 ? 0.90f
                        : layout == NP_COMMERCE_ICON_LAYOUT_FOLLOW_SAFE_AREA ? 0.95f
                                                                             : 1.0f;
    (*env)->CallStaticVoidMethod(env, g_ui.cls, g_ui.icon, g_ui.activity, (jboolean)shown, (jint)pos, (jfloat)scale);
    clear_exception(env);
}

bool ps4_gcdd_ui_show(const GcddView *v) {
    char text[2048];
    size_t n = 0;
#define ADD(...)                                                                  \
    do {                                                                          \
        if (n < sizeof text) n += (size_t)snprintf(text + n, sizeof text - n, __VA_ARGS__); \
    } while (0)
    const bool receive = v->mode == GCDD_MODE_RECV;
    if (receive) {
        ADD("Couldn't get game data: %s", kNoService);
    } else {
        ADD("%s\n%s\n", v->data_name, v->data_detail);
        if (v->mode == GCDD_MODE_SEND_URL) {
            ADD("\nLink: %s%s", v->data_url, v->with_item_id ? " (+ item ID)" : "");
        } else {
            ADD("\nAttached game data: %u bytes", v->data_size);
        }
        if (v->expire_minutes <= 0) {
            ADD("\nExpires: never");
        } else {
            ADD("\nExpires: %d minutes", v->expire_minutes);
        }
        if (v->platform_count) {
            ADD("\nPlatforms: ");
            for (uint32_t i = 0; i < v->platform_count; i++) ADD("%s%s", i ? ", " : "", v->platforms[i]);
        }
        ADD("\n\nMessage: %s\n", v->message);
        if (v->user_editable) {
            ADD("\nTo: choose up to %u friend%s. No friends available: %s", v->user_max_count,
                v->user_max_count == 1 ? "" : "s", kNoService);
        } else {
            ADD("\nTo: ");
            for (uint32_t i = 0; i < v->recipient_count; i++) ADD("%s%s", i ? ", " : "", v->recipients[i]);
            ADD("\n\nCouldn't send: %s", kNoService);
        }
    }
#undef ADD
    // Nothing can be received or sent without the online service, so the only way out is closing.
    const char *buttons[1] = {receive ? "Close" : "Cancel"};
    return show_panel(KIND_GCDD, v->serial, receive ? "Received Game Data" : "Send Game Data", text, buttons, 1, 0, false, 0);
}

void ps4_gcdd_ui_dismiss(void) { dismiss_kind(KIND_GCDD); }

#endif // __ANDROID__
