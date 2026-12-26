// SPDX-License-Identifier: GPL-2.0-or-later
// The window the video core presents to. shadPS4 uses an SDL window; here the host (the Android
// runtime) hands over an ANativeWindow, and the size is whatever the host reports.
#pragma once

#include <atomic>

#include "common/types.h"

namespace Frontend {

enum class WindowSystemType : u8 {
    Headless,
    Windows,
    X11,
    Wayland,
    Metal,
    Android,
};

struct WindowSystemInfo {
    void* display_connection = nullptr;
    void* render_surface = nullptr; ///< ANativeWindow* on Android
    float render_surface_scale = 1.0f;
    WindowSystemType type = WindowSystemType::Headless;
};

class WindowSDL {
public:
    WindowSDL(void* native_window, s32 width, s32 height) : width{width}, height{height} {
        info.render_surface = native_window;
#ifdef __ANDROID__
        info.type = WindowSystemType::Android;
#endif
    }

    s32 GetWidth() const { return width.load(); }
    s32 GetHeight() const { return height.load(); }
    WindowSystemInfo GetWindowInfo() const { return info; }
    void Resize(s32 w, s32 h) {
        width = w;
        height = h;
    }

private:
    WindowSystemInfo info;
    std::atomic<s32> width, height;
};

} // namespace Frontend
