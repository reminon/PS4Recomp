// SPDX-License-Identifier: GPL-2.0-or-later
//
// Fast-clear colours for the Vulkan renderer: the CB_COLOR*_CLEAR_WORD registers decoded for the format
// of the Vulkan attachment (the counterpart of ps4_gnm_clear_color.h, which names Metal formats). The
// attachment has the layout of the guest surface, so the raw words decode bit for bit.
#pragma once

#include <vulkan/vulkan.h>

#include <cmath>
#include <cstdint>
#include <cstring>

namespace ps4vkclear {

inline float AsFloat(uint32_t v) {
    float f;
    memcpy(&f, &v, 4);
    return f;
}
inline float Half(uint32_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v;
    if (e == 0) v = ldexpf((float)m, -24);
    else if (e == 31) v = m ? NAN : INFINITY;
    else v = ldexpf(1.0f + (float)m / 1024.0f, (int)e - 15);
    return s ? -v : v;
}
inline float SnormByte(uint32_t v) {
    const int8_t b = (int8_t)(v & 255);
    return b < -127 ? -1.0f : b / 127.0f;
}
inline float UFloat(uint32_t v, int mbits) { // unsigned small float with a 5 bit exponent
    const uint32_t e = (v >> mbits) & 31, m = v & ((1u << mbits) - 1);
    if (e == 0) return ldexpf((float)m, -14 - mbits);
    if (e == 31) return m ? NAN : INFINITY;
    return ldexpf(1.0f + (float)m / (float)(1u << mbits), (int)e - 15);
}
inline float SrgbToLinear(float c) {
    return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
}

// false: no decoding for this format (the caller leaves the target as it is, or clears to zero when both
// words are zero, which is zero in every format).
inline bool ClearColorFor(VkFormat f, uint32_t w0, uint32_t w1, VkClearColorValue* out) {
    float r = 0, g = 0, b = 0, a = 1;
    int32_t ir = 0, ig = 0, ib = 0, ia = 0;
    uint32_t ur = 0, ug = 0, ub = 0, ua = 0;
    enum { kFloat, kInt, kUint } kind = kFloat;
    bool srgb = false;
    switch (f) {
    case VK_FORMAT_R8G8B8A8_SRGB: srgb = true; [[fallthrough]];
    case VK_FORMAT_R8G8B8A8_UNORM:
        r = (w0 & 255) / 255.f; g = ((w0 >> 8) & 255) / 255.f; b = ((w0 >> 16) & 255) / 255.f; a = (w0 >> 24) / 255.f;
        break;
    case VK_FORMAT_B8G8R8A8_SRGB: srgb = true; [[fallthrough]];
    case VK_FORMAT_B8G8R8A8_UNORM:
        b = (w0 & 255) / 255.f; g = ((w0 >> 8) & 255) / 255.f; r = ((w0 >> 16) & 255) / 255.f; a = (w0 >> 24) / 255.f;
        break;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        r = (w0 & 1023) / 1023.f; g = ((w0 >> 10) & 1023) / 1023.f; b = ((w0 >> 20) & 1023) / 1023.f; a = (w0 >> 30) / 3.f;
        break;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
        r = UFloat(w0 & 2047, 6); g = UFloat((w0 >> 11) & 2047, 6); b = UFloat(w0 >> 22, 5);
        break;
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        r = Half(w0 & 65535); g = Half(w0 >> 16); b = Half(w1 & 65535); a = Half(w1 >> 16);
        break;
    case VK_FORMAT_R16G16B16A16_UNORM:
        r = (w0 & 65535) / 65535.f; g = (w0 >> 16) / 65535.f; b = (w1 & 65535) / 65535.f; a = (w1 >> 16) / 65535.f;
        break;
    case VK_FORMAT_R16G16_SFLOAT: r = Half(w0 & 65535); g = Half(w0 >> 16); break;
    case VK_FORMAT_R16G16_UNORM: r = (w0 & 65535) / 65535.f; g = (w0 >> 16) / 65535.f; break;
    case VK_FORMAT_R16_SFLOAT: r = Half(w0 & 65535); break;
    case VK_FORMAT_R16_UNORM: r = (w0 & 65535) / 65535.f; break;
    case VK_FORMAT_R32_SFLOAT: r = AsFloat(w0); break;
    case VK_FORMAT_R32G32_SFLOAT: r = AsFloat(w0); g = AsFloat(w1); break;
    case VK_FORMAT_R32G32B32A32_SFLOAT: r = g = b = AsFloat(w0); a = AsFloat(w1); break;
    case VK_FORMAT_R8_SRGB: srgb = true; [[fallthrough]];
    case VK_FORMAT_R8_UNORM: r = (w0 & 255) / 255.f; break;
    case VK_FORMAT_R8G8_SRGB: srgb = true; [[fallthrough]];
    case VK_FORMAT_R8G8_UNORM: r = (w0 & 255) / 255.f; g = ((w0 >> 8) & 255) / 255.f; break;
    case VK_FORMAT_R8_SNORM: r = SnormByte(w0); break;
    case VK_FORMAT_R8G8_SNORM: r = SnormByte(w0); g = SnormByte(w0 >> 8); break;
    case VK_FORMAT_R8G8B8A8_SNORM:
        r = SnormByte(w0); g = SnormByte(w0 >> 8); b = SnormByte(w0 >> 16); a = SnormByte(w0 >> 24);
        break;
    case VK_FORMAT_R8_UINT: kind = kUint; ur = w0 & 255; break;
    case VK_FORMAT_R8G8_UINT: kind = kUint; ur = w0 & 255; ug = (w0 >> 8) & 255; break;
    case VK_FORMAT_R8G8B8A8_UINT: kind = kUint; ur = w0 & 255; ug = (w0 >> 8) & 255; ub = (w0 >> 16) & 255; ua = w0 >> 24; break;
    case VK_FORMAT_R8_SINT: kind = kInt; ir = (int8_t)(w0 & 255); break;
    case VK_FORMAT_R8G8_SINT: kind = kInt; ir = (int8_t)(w0 & 255); ig = (int8_t)((w0 >> 8) & 255); break;
    case VK_FORMAT_R8G8B8A8_SINT:
        kind = kInt; ir = (int8_t)(w0 & 255); ig = (int8_t)((w0 >> 8) & 255); ib = (int8_t)((w0 >> 16) & 255); ia = (int8_t)(w0 >> 24);
        break;
    case VK_FORMAT_R16_UINT: kind = kUint; ur = w0 & 65535; break;
    case VK_FORMAT_R16G16_UINT: kind = kUint; ur = w0 & 65535; ug = w0 >> 16; break;
    case VK_FORMAT_R16G16B16A16_UINT: kind = kUint; ur = w0 & 65535; ug = w0 >> 16; ub = w1 & 65535; ua = w1 >> 16; break;
    case VK_FORMAT_R16_SINT: kind = kInt; ir = (int16_t)(w0 & 65535); break;
    case VK_FORMAT_R16G16_SINT: kind = kInt; ir = (int16_t)(w0 & 65535); ig = (int16_t)(w0 >> 16); break;
    case VK_FORMAT_R16G16B16A16_SINT:
        kind = kInt; ir = (int16_t)(w0 & 65535); ig = (int16_t)(w0 >> 16); ib = (int16_t)(w1 & 65535); ia = (int16_t)(w1 >> 16);
        break;
    case VK_FORMAT_R32_UINT: kind = kUint; ur = w0; break;
    case VK_FORMAT_R32G32_UINT: kind = kUint; ur = w0; ug = w1; break;
    case VK_FORMAT_R32_SINT: kind = kInt; ir = (int32_t)w0; break;
    case VK_FORMAT_R32G32_SINT: kind = kInt; ir = (int32_t)w0; ig = (int32_t)w1; break;
    default:
        return false;
    }
    if (kind == kFloat) {
        if (srgb) { r = SrgbToLinear(r); g = SrgbToLinear(g); b = SrgbToLinear(b); }
        out->float32[0] = r; out->float32[1] = g; out->float32[2] = b; out->float32[3] = a;
    } else if (kind == kInt) {
        out->int32[0] = ir; out->int32[1] = ig; out->int32[2] = ib; out->int32[3] = ia;
    } else {
        out->uint32[0] = ur; out->uint32[1] = ug; out->uint32[2] = ub; out->uint32[3] = ua;
    }
    return true;
}

} // namespace ps4vkclear
