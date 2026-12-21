// SPDX-License-Identifier: GPL-2.0-or-later
// Settings of the host application on hosts without Cocoa (Android and Linux), resolved once
// before the guest starts (ps4_host_settings_init, called from main()). The same values as
// ps4_settings.m on macOS: the system language (sceSystemServiceParamGetInt(ORBIS_SYSTEM_SERVICE_
// PARAM_ID_LANG)), the PS4 Pro (Neo) mode reported to the game (sceKernelIsNeoMode; on by
// default), the FPS counter and controller vibration (scePadSetVibration; off by default).
//
// Values come from <settings dir>/<title id>.cfg, the file the macOS host writes too
// (ps4_settings_file.h). There is no startup dialog here: a host that has one asks before the
// guest starts and writes the file (ps4_host_settings_available is false). Environment
// variables override the stored values: PS4_LANG, PS4_PRO=0|1 (or PS4_NEO_MODE), MTL_HUD_ENABLED=0|1,
// PS4_VIBRATION=0|1.
//
// Settings dir: $PS4RECOMP_DATA_DIR/settings (it follows the save data location, so a separate data
// dir also has its own settings), else $XDG_DATA_HOME/PS4Recomp/settings, else
// $HOME/.local/share/PS4Recomp/settings, else ./settings.
//
// The language is the first of the user's locales that the game's data has: PS4_LOCALES (BCP 47
// tags separated by ':', which the Android shell fills from the system configuration), else
// LANGUAGE, LC_ALL, LC_MESSAGES and LANG. The game reads it only as the default for a new
// profile; see ps4_settings.m.

#if !defined(__APPLE__)

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "ps4_game_key.h"
#include "ps4_language.h"
#include "ps4_settings_file.h"
#include "ps4_vfs.h"
#include "recomp_runtime.h"

#define MAX_LOCALES 32
#define LOCALE_STORE 1024

// Languages with a speech pack in the game data, else those of its trophy packs; every language
// when the data has neither.
static uint32_t available_langs(void) {
    const char *root = ps4_vfs_get_app_root();
    uint32_t set = 0;
    for (int i = 0; i < PS4_LANG_COUNT; i++) {
        char p[2300];
        struct stat st;
        snprintf(p, sizeof(p), "%s/build/ps4/main/sound1/streams/speech/%s-sp.psarc", root ? root : ".",
                 ps4_languages[i].pack);
        bool ok = stat(p, &st) == 0;
        if (!ok) {
            snprintf(p, sizeof(p), "%s/build/ps4/main/sound1/streams/speech/%s", root ? root : ".",
                     ps4_languages[i].pack);
            ok = stat(p, &st) == 0;
        }
        if (ok) set |= 1u << i;
    }
    if (set) return set;
    for (int i = 0; i < 100; i++) {
        char guest[64], host[1024];
        snprintf(guest, sizeof(guest), "/app0/sce_sys/trophy/trophy%02d.trp", i);
        if (ps4_vfs_resolve(guest, host, sizeof(host)) != 0) break;
        struct stat st;
        if (stat(host, &st) != 0) break;
        set |= ps4_language_trp(host);
    }
    return set ? set : PS4_LANG_ALL;
}

// One locale of a POSIX variable ("en_US.UTF-8", "pt_BR@euro") as a BCP 47 tag ("en-US"); false
// for "C", "POSIX" and an empty name, which name no language.
static bool posix_to_bcp47(const char *in, size_t n, char *out, size_t out_size) {
    size_t len = 0;
    while (len < n && in[len] != '.' && in[len] != '@') len++;
    if (len == 0 || len + 1 > out_size) return false;
    if ((len == 1 && in[0] == 'C') || (len == 5 && strncmp(in, "POSIX", 5) == 0)) return false;
    for (size_t i = 0; i < len; i++) out[i] = in[i] == '_' ? '-' : in[i];
    out[len] = '\0';
    return true;
}

// Splits a ':'-separated list into locales, converting the POSIX spelling when `posix` is set.
static int add_locales(const char *list, bool posix, char *store, size_t *used, const char **locales, int n) {
    while (list && *list && n < MAX_LOCALES) {
        const char *end = strchr(list, ':');
        const size_t len = end ? (size_t)(end - list) : strlen(list);
        char tag[64];
        bool ok = false;
        if (posix) {
            ok = posix_to_bcp47(list, len, tag, sizeof(tag));
        } else if (len > 0 && len < sizeof(tag)) {
            memcpy(tag, list, len);
            tag[len] = '\0';
            ok = true;
        }
        if (ok) {
            const size_t need = strlen(tag) + 1;
            if (*used + need > LOCALE_STORE) break;
            memcpy(store + *used, tag, need);
            locales[n++] = store + *used;
            *used += need;
        }
        list = end ? end + 1 : NULL;
    }
    return n;
}

// The first of the user's locales that is in the set.
static int system_language(uint32_t set) {
    char store[LOCALE_STORE];
    size_t used = 0;
    const char *locales[MAX_LOCALES];
    int n = add_locales(getenv("PS4_LOCALES"), false, store, &used, locales, 0);
    const char *posix_vars[] = {"LANGUAGE", "LC_ALL", "LC_MESSAGES", "LANG"};
    for (size_t i = 0; i < sizeof(posix_vars) / sizeof(posix_vars[0]); i++) {
        n = add_locales(getenv(posix_vars[i]), true, store, &used, locales, n);
    }
    return ps4_language_pick(locales, n, set);
}

static pthread_once_t g_ui_lang_once = PTHREAD_ONCE_INIT;
static int g_ui_lang;
static void ui_language_once(void) { g_ui_lang = system_language(PS4_LANG_ALL); }

int ps4_host_ui_language(void) {
    pthread_once(&g_ui_lang_once, ui_language_once);
    return g_ui_lang;
}

// The stored choice, and the values in use: environment variables override the choice.
static int g_lang, g_pro;
static atomic_bool g_hud, g_vibration;
static pthread_once_t g_settings_once = PTHREAD_ONCE_INIT;

static bool env_set(const char *name) {
    const char *e = getenv(name);
    return e && *e;
}

static void settings_dir(char *out, size_t n) {
    const char *data_dir = getenv("PS4RECOMP_DATA_DIR");
    if (data_dir && *data_dir) {
        snprintf(out, n, "%s/settings", data_dir);
        return;
    }
    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg && *xdg) {
        snprintf(out, n, "%s/PS4Recomp/settings", xdg);
        return;
    }
    const char *home = getenv("HOME");
    if (home && *home) {
        snprintf(out, n, "%s/.local/share/PS4Recomp/settings", home);
        return;
    }
    snprintf(out, n, "./settings");
}

static void settings_once(void) {
    char dir[1500], key[256], base[256];
    settings_dir(dir, sizeof(dir));
    if (!ps4_current_game_key(key, sizeof(key))) snprintf(key, sizeof(key), "default");
    if (!ps4_game_key_for_root(NULL, ps4_vfs_get_app_root(), base, sizeof(base))) snprintf(base, sizeof(base), "default");
    Ps4SettingsFile s = {.lang = -1, .pro = 1, .upscale = 0, .hud = 1, .vibration = 0, .metal = 3};
    ps4_settings_file_load(dir, key, base, &s);
    if (s.lang < 0 || s.lang >= PS4_LANG_COUNT) s.lang = system_language(available_langs());

    const int env_lang = ps4_language_from_name(getenv("PS4_LANG"));
    g_lang = env_lang >= 0 ? env_lang : s.lang;
    if (env_set("PS4_NEO_MODE")) {
        g_pro = getenv("PS4_NEO_MODE")[0] == '1';
    } else if (env_set("PS4_PRO")) {
        g_pro = strcmp(getenv("PS4_PRO"), "0") != 0;
    } else {
        g_pro = s.pro != 0;
    }
    atomic_store(&g_hud, env_set("MTL_HUD_ENABLED") ? strcmp(getenv("MTL_HUD_ENABLED"), "0") != 0 : s.hud != 0);
    atomic_store(&g_vibration, env_set("PS4_VIBRATION") ? strcmp(getenv("PS4_VIBRATION"), "0") != 0 : s.vibration != 0);
    fprintf(stderr, "[ps4-settings] language %d, PS4 Pro mode %s, FPS HUD %s, vibration %s\n", g_lang,
            g_pro ? "on" : "off", atomic_load(&g_hud) ? "on" : "off", atomic_load(&g_vibration) ? "on" : "off");
}

void ps4_host_settings_init(void) { pthread_once(&g_settings_once, settings_once); }

// No settings window on this host: the settings file and the environment are the only sources.
bool ps4_host_settings_available(void) { return false; }

int ps4_host_choose_language(void) {
    ps4_host_settings_init();
    return g_lang;
}

int ps4_host_setting_pro_mode(void) {
    ps4_host_settings_init();
    return g_pro;
}

int ps4_host_setting_hud(void) {
    ps4_host_settings_init();
    return atomic_load(&g_hud);
}

int ps4_host_setting_vibration(void) {
    ps4_host_settings_init();
    return atomic_load(&g_vibration);
}

// The settings the Android settings menu changes, as bits: 1 = controller vibration, 2 = PS4 Pro
// mode. ps4_host_settings_bits reads the values in use.
int ps4_host_settings_bits(void) {
    ps4_host_settings_init();
    return (atomic_load(&g_vibration) ? 1 : 0) | (g_pro ? 2 : 0);
}

// Stores the settings of ps4_host_settings_bits in the game's settings file (the next start reads
// them) and applies vibration at once. The game read PS4 Pro mode at startup, so that one is for
// the next start. Returns false when the file cannot be written.
bool ps4_host_settings_store(int bits) {
    ps4_host_settings_init();
    atomic_store(&g_vibration, (bits & 1) != 0);
    char dir[1500], key[256], base[256], path[1800];
    settings_dir(dir, sizeof(dir));
    if (!ps4_current_game_key(key, sizeof(key))) snprintf(key, sizeof(key), "default");
    if (!ps4_game_key_for_root(NULL, ps4_vfs_get_app_root(), base, sizeof(base))) snprintf(base, sizeof(base), "default");
    Ps4SettingsFile s = {.lang = -1, .pro = 1, .upscale = 0, .hud = 1, .vibration = 0, .metal = 3};
    ps4_settings_file_load(dir, key, base, &s);
    if (s.lang < 0 || s.lang >= PS4_LANG_COUNT) s.lang = g_lang;
    s.pro = (bits & 2) != 0;
    s.vibration = (bits & 1) != 0;
    s.hud = atomic_load(&g_hud) ? 1 : 0;
    mkdir(dir, 0775);
    snprintf(path, sizeof(path), "%s/%s.cfg", dir, key);
    const bool ok = ps4_settings_file_write(path, &s);
    fprintf(stderr, "[ps4-settings] %s %s: PS4 Pro mode %s, vibration %s\n", ok ? "stored in" : "cannot write", path,
            s.pro ? "on" : "off", s.vibration ? "on" : "off");
    return ok;
}

#endif // !__APPLE__
