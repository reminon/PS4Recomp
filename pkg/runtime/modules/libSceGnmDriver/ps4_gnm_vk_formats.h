// SPDX-License-Identifier: GPL-2.0-or-later
// Translation of the Metal enumerators the shared decoders return (ps4_gnm_resources.h carries them as
// uint32_t; ps4_gnm_mtl_shim.h names them where there is no Metal) to Vulkan.
#pragma once

#if defined(__ANDROID__) || defined(PS4_GNM_VK_TEST)

#include <vulkan/vulkan.h>

#include "ps4_gnm_mtl_shim.h"
#include "ps4_gnm_resources.h"

namespace ps4draw {
namespace vkr {

inline VkFormat VkFromMtlPixelFormat(uint32_t f) {
    switch ((MTLPixelFormat)f) {
    case MTLPixelFormatR8Unorm: return VK_FORMAT_R8_UNORM;
    case MTLPixelFormatR8Unorm_sRGB: return VK_FORMAT_R8_SRGB;
    case MTLPixelFormatR8Snorm: return VK_FORMAT_R8_SNORM;
    case MTLPixelFormatR8Uint: return VK_FORMAT_R8_UINT;
    case MTLPixelFormatR8Sint: return VK_FORMAT_R8_SINT;
    case MTLPixelFormatR16Unorm: return VK_FORMAT_R16_UNORM;
    case MTLPixelFormatR16Snorm: return VK_FORMAT_R16_SNORM;
    case MTLPixelFormatR16Uint: return VK_FORMAT_R16_UINT;
    case MTLPixelFormatR16Sint: return VK_FORMAT_R16_SINT;
    case MTLPixelFormatR16Float: return VK_FORMAT_R16_SFLOAT;
    case MTLPixelFormatRG8Unorm: return VK_FORMAT_R8G8_UNORM;
    case MTLPixelFormatRG8Unorm_sRGB: return VK_FORMAT_R8G8_SRGB;
    case MTLPixelFormatRG8Snorm: return VK_FORMAT_R8G8_SNORM;
    case MTLPixelFormatRG8Uint: return VK_FORMAT_R8G8_UINT;
    case MTLPixelFormatRG8Sint: return VK_FORMAT_R8G8_SINT;
    case MTLPixelFormatB5G6R5Unorm: return VK_FORMAT_R5G6B5_UNORM_PACK16;
    case MTLPixelFormatABGR4Unorm: return VK_FORMAT_R4G4B4A4_UNORM_PACK16;
    case MTLPixelFormatBGR5A1Unorm: return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
    case MTLPixelFormatR32Uint: return VK_FORMAT_R32_UINT;
    case MTLPixelFormatR32Sint: return VK_FORMAT_R32_SINT;
    case MTLPixelFormatR32Float: return VK_FORMAT_R32_SFLOAT;
    case MTLPixelFormatRG16Unorm: return VK_FORMAT_R16G16_UNORM;
    case MTLPixelFormatRG16Snorm: return VK_FORMAT_R16G16_SNORM;
    case MTLPixelFormatRG16Uint: return VK_FORMAT_R16G16_UINT;
    case MTLPixelFormatRG16Sint: return VK_FORMAT_R16G16_SINT;
    case MTLPixelFormatRG16Float: return VK_FORMAT_R16G16_SFLOAT;
    case MTLPixelFormatRGBA8Unorm: return VK_FORMAT_R8G8B8A8_UNORM;
    case MTLPixelFormatRGBA8Unorm_sRGB: return VK_FORMAT_R8G8B8A8_SRGB;
    case MTLPixelFormatRGBA8Snorm: return VK_FORMAT_R8G8B8A8_SNORM;
    case MTLPixelFormatRGBA8Uint: return VK_FORMAT_R8G8B8A8_UINT;
    case MTLPixelFormatRGBA8Sint: return VK_FORMAT_R8G8B8A8_SINT;
    case MTLPixelFormatBGRA8Unorm: return VK_FORMAT_B8G8R8A8_UNORM;
    case MTLPixelFormatBGRA8Unorm_sRGB: return VK_FORMAT_B8G8R8A8_SRGB;
    case MTLPixelFormatRGB10A2Unorm: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case MTLPixelFormatRGB10A2Uint: return VK_FORMAT_A2B10G10R10_UINT_PACK32;
    case MTLPixelFormatRG11B10Float: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case MTLPixelFormatRGB9E5Float: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    case MTLPixelFormatRG32Uint: return VK_FORMAT_R32G32_UINT;
    case MTLPixelFormatRG32Sint: return VK_FORMAT_R32G32_SINT;
    case MTLPixelFormatRG32Float: return VK_FORMAT_R32G32_SFLOAT;
    case MTLPixelFormatRGBA16Unorm: return VK_FORMAT_R16G16B16A16_UNORM;
    case MTLPixelFormatRGBA16Snorm: return VK_FORMAT_R16G16B16A16_SNORM;
    case MTLPixelFormatRGBA16Uint: return VK_FORMAT_R16G16B16A16_UINT;
    case MTLPixelFormatRGBA16Sint: return VK_FORMAT_R16G16B16A16_SINT;
    case MTLPixelFormatRGBA16Float: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case MTLPixelFormatRGBA32Uint: return VK_FORMAT_R32G32B32A32_UINT;
    case MTLPixelFormatRGBA32Sint: return VK_FORMAT_R32G32B32A32_SINT;
    case MTLPixelFormatRGBA32Float: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case MTLPixelFormatBC1_RGBA: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case MTLPixelFormatBC1_RGBA_sRGB: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case MTLPixelFormatBC2_RGBA: return VK_FORMAT_BC2_UNORM_BLOCK;
    case MTLPixelFormatBC2_RGBA_sRGB: return VK_FORMAT_BC2_SRGB_BLOCK;
    case MTLPixelFormatBC3_RGBA: return VK_FORMAT_BC3_UNORM_BLOCK;
    case MTLPixelFormatBC3_RGBA_sRGB: return VK_FORMAT_BC3_SRGB_BLOCK;
    case MTLPixelFormatBC4_RUnorm: return VK_FORMAT_BC4_UNORM_BLOCK;
    case MTLPixelFormatBC4_RSnorm: return VK_FORMAT_BC4_SNORM_BLOCK;
    case MTLPixelFormatBC5_RGUnorm: return VK_FORMAT_BC5_UNORM_BLOCK;
    case MTLPixelFormatBC5_RGSnorm: return VK_FORMAT_BC5_SNORM_BLOCK;
    case MTLPixelFormatBC6H_RGBFloat: return VK_FORMAT_BC6H_SFLOAT_BLOCK;
    case MTLPixelFormatBC6H_RGBUfloat: return VK_FORMAT_BC6H_UFLOAT_BLOCK;
    case MTLPixelFormatBC7_RGBAUnorm: return VK_FORMAT_BC7_UNORM_BLOCK;
    case MTLPixelFormatBC7_RGBAUnorm_sRGB: return VK_FORMAT_BC7_SRGB_BLOCK;
    case MTLPixelFormatDepth16Unorm: return VK_FORMAT_D16_UNORM;
    case MTLPixelFormatDepth32Float: return VK_FORMAT_D32_SFLOAT;
    case MTLPixelFormatDepth32Float_Stencil8: return VK_FORMAT_D32_SFLOAT_S8_UINT;
    default: return VK_FORMAT_UNDEFINED;
    }
}

inline VkFormat VkFromMtlVertexFormat(uint32_t f) {
    switch ((MTLVertexFormat)f) {
    case MTLVertexFormatUChar: return VK_FORMAT_R8_UINT;
    case MTLVertexFormatChar: return VK_FORMAT_R8_SINT;
    case MTLVertexFormatUCharNormalized: return VK_FORMAT_R8_UNORM;
    case MTLVertexFormatCharNormalized: return VK_FORMAT_R8_SNORM;
    case MTLVertexFormatUChar2: return VK_FORMAT_R8G8_UINT;
    case MTLVertexFormatChar2: return VK_FORMAT_R8G8_SINT;
    case MTLVertexFormatUChar2Normalized: return VK_FORMAT_R8G8_UNORM;
    case MTLVertexFormatChar2Normalized: return VK_FORMAT_R8G8_SNORM;
    case MTLVertexFormatUChar4: return VK_FORMAT_R8G8B8A8_UINT;
    case MTLVertexFormatChar4: return VK_FORMAT_R8G8B8A8_SINT;
    case MTLVertexFormatUChar4Normalized: return VK_FORMAT_R8G8B8A8_UNORM;
    case MTLVertexFormatChar4Normalized: return VK_FORMAT_R8G8B8A8_SNORM;
    case MTLVertexFormatUShort: return VK_FORMAT_R16_UINT;
    case MTLVertexFormatShort: return VK_FORMAT_R16_SINT;
    case MTLVertexFormatUShortNormalized: return VK_FORMAT_R16_UNORM;
    case MTLVertexFormatShortNormalized: return VK_FORMAT_R16_SNORM;
    case MTLVertexFormatHalf: return VK_FORMAT_R16_SFLOAT;
    case MTLVertexFormatUShort2: return VK_FORMAT_R16G16_UINT;
    case MTLVertexFormatShort2: return VK_FORMAT_R16G16_SINT;
    case MTLVertexFormatUShort2Normalized: return VK_FORMAT_R16G16_UNORM;
    case MTLVertexFormatShort2Normalized: return VK_FORMAT_R16G16_SNORM;
    case MTLVertexFormatHalf2: return VK_FORMAT_R16G16_SFLOAT;
    case MTLVertexFormatUShort4: return VK_FORMAT_R16G16B16A16_UINT;
    case MTLVertexFormatShort4: return VK_FORMAT_R16G16B16A16_SINT;
    case MTLVertexFormatUShort4Normalized: return VK_FORMAT_R16G16B16A16_UNORM;
    case MTLVertexFormatShort4Normalized: return VK_FORMAT_R16G16B16A16_SNORM;
    case MTLVertexFormatHalf4: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case MTLVertexFormatFloat: return VK_FORMAT_R32_SFLOAT;
    case MTLVertexFormatFloat2: return VK_FORMAT_R32G32_SFLOAT;
    case MTLVertexFormatFloat3: return VK_FORMAT_R32G32B32_SFLOAT;
    case MTLVertexFormatFloat4: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case MTLVertexFormatInt: return VK_FORMAT_R32_SINT;
    case MTLVertexFormatInt2: return VK_FORMAT_R32G32_SINT;
    case MTLVertexFormatInt3: return VK_FORMAT_R32G32B32_SINT;
    case MTLVertexFormatInt4: return VK_FORMAT_R32G32B32A32_SINT;
    case MTLVertexFormatUInt: return VK_FORMAT_R32_UINT;
    case MTLVertexFormatUInt2: return VK_FORMAT_R32G32_UINT;
    case MTLVertexFormatUInt3: return VK_FORMAT_R32G32B32_UINT;
    case MTLVertexFormatUInt4: return VK_FORMAT_R32G32B32A32_UINT;
    case MTLVertexFormatInt1010102Normalized: return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
    case MTLVertexFormatUInt1010102Normalized: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    default: return VK_FORMAT_UNDEFINED; // incl. the 11/11/10 and 9/9/9/5 floats: read as UInt (shader unpacks)
    }
}

inline VkBlendFactor VkFromMtlBlendFactor(uint32_t f) {
    static const VkBlendFactor t[] = {
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_COLOR,
        VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
        VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
        VK_BLEND_FACTOR_CONSTANT_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA, VK_BLEND_FACTOR_SRC1_COLOR,
        VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR, VK_BLEND_FACTOR_SRC1_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA};
    return f < sizeof(t) / sizeof(t[0]) ? t[f] : VK_BLEND_FACTOR_ONE;
}

inline VkBlendOp VkFromMtlBlendOp(uint32_t o) {
    static const VkBlendOp t[] = {VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT, VK_BLEND_OP_MIN,
                                  VK_BLEND_OP_MAX};
    return o < 5 ? t[o] : VK_BLEND_OP_ADD;
}

// MTLColorWriteMask (red = 8, green = 4, blue = 2, alpha = 1) to VkColorComponentFlags.
inline VkColorComponentFlags VkFromMtlWriteMask(uint32_t m) {
    return ((m & 8) ? VK_COLOR_COMPONENT_R_BIT : 0) | ((m & 4) ? VK_COLOR_COMPONENT_G_BIT : 0) |
           ((m & 2) ? VK_COLOR_COMPONENT_B_BIT : 0) | ((m & 1) ? VK_COLOR_COMPONENT_A_BIT : 0);
}

// MTLCompareFunction and MTLStencilOperation list their members in VkCompareOp / VkStencilOp order.
inline VkCompareOp VkFromMtlCompare(uint32_t c) { return (VkCompareOp)(c < 8 ? c : 7); }
inline VkStencilOp VkFromMtlStencilOp(uint32_t o) { return (VkStencilOp)(o < 8 ? o : 0); }

inline VkSamplerAddressMode VkFromMtlAddress(uint32_t a, bool mirror_clamp_ok) {
    switch ((MTLSamplerAddressMode)a) {
    case MTLSamplerAddressModeClampToEdge: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case MTLSamplerAddressModeMirrorClampToEdge:
        return mirror_clamp_ok ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case MTLSamplerAddressModeRepeat: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case MTLSamplerAddressModeMirrorRepeat: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER; // ClampToZero, ClampToBorderColor
    }
}

inline VkComponentSwizzle VkFromCompSwizzle(ps4gnm::CompSwizzle s) {
    using C = ps4gnm::CompSwizzle;
    switch (s) {
    case C::Zero: return VK_COMPONENT_SWIZZLE_ZERO;
    case C::One: return VK_COMPONENT_SWIZZLE_ONE;
    case C::Red: return VK_COMPONENT_SWIZZLE_R;
    case C::Green: return VK_COMPONENT_SWIZZLE_G;
    case C::Blue: return VK_COMPONENT_SWIZZLE_B;
    case C::Alpha: return VK_COMPONENT_SWIZZLE_A;
    default: return VK_COMPONENT_SWIZZLE_IDENTITY;
    }
}

inline bool IsDepthFormat(VkFormat f) {
    return f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D32_SFLOAT_S8_UINT ||
           f == VK_FORMAT_D24_UNORM_S8_UINT;
}
inline bool HasStencil(VkFormat f) { return f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT; }

} // namespace vkr
} // namespace ps4draw

#endif
