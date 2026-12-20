// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * PS4Recomp - GNM surface tiling and CPU readback, shared by the renderer backends.
 *
 * Ported in large part from shadPS4 (GPL-2.0-or-later):
 * SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
 *   tiling.{h,cpp}, tile.h (src/video_core/amdgpu, src/video_core/texture_cache) and
 *   tiling.comp (src/video_core/host_shaders) - CPU port of the (de)tiling compute shader
 *
 * Plain C++17 with no GPU API; this file was split out of ps4_gnm_resources.mm. The declarations are
 * in ps4_gnm_resources.h (tiling) and ps4_gnm_surface.h (row conversion).
 */

#if defined(__APPLE__)
#include <dispatch/dispatch.h>
#endif
#include "ps4_gnm_bits.h"
#include "ps4_gnm_resources.h"
#include "ps4_gnm_surface.h"
#include "recomp_runtime.h"

#include <math.h>
#include <string.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <thread>
#include <type_traits>
#include <vector>

namespace ps4gnm {

// =====================================================================================
// 4. Tiling (port of shadPS4 tiling.h/.cpp, tile.h and host_shaders/tiling.comp)
// =====================================================================================

static const uint32_t kMicroTileSize = 8;
static const uint32_t kDramRowSize = 1024;
static const uint32_t kPipeInterleaveBits = 8;

bool IsValidTileMode(uint32_t t) {
    return t <= 26 || t == 31;
}

const char* NameOf(TileMode t) {
    static const char* names[] = {
        "Depth2DThin64", "Depth2DThin128", "Depth2DThin256", "Depth2DThin512", "Depth2DThin1K",
        "Depth1DThin", "Depth2DThinPrt256", "Depth2DThinPrt1K", "DisplayLinearAligned",
        "Display1DThin", "Display2DThin", "DisplayThinPrt", "Display2DThinPrt", "Thin1DThin",
        "Thin2DThin", "Thin3DThin", "ThinThinPrt", "Thin2DThinPrt", "Thin3DThinPrt",
        "Thick1DThick", "Thick2DThick", "Thick3DThick", "ThickThickPrt", "Thick2DThickPrt",
        "Thick3DThickPrt", "Thick2DXThick", "Thick3DXThick"};
    const uint32_t i = (uint32_t)t;
    if (i <= 26) return names[i];
    if (i == 31) return "DisplayLinearGeneral";
    return "TileMode?";
}

bool IsMacroTiled(ArrayMode a) {
    switch (a) {
    case ArrayMode::ArrayLinearGeneral:
    case ArrayMode::ArrayLinearAligned:
    case ArrayMode::Array1DTiledThin1:
    case ArrayMode::Array1DTiledThick:
        return false;
    default:
        return true;
    }
}

uint32_t GetMicroTileThickness(ArrayMode a) {
    switch (a) {
    case ArrayMode::Array1DTiledThick:
    case ArrayMode::Array2DTiledThick:
    case ArrayMode::Array3DTiledThick:
    case ArrayMode::ArrayPrtTiledThick:
    case ArrayMode::ArrayPrt2DTiledThick:
    case ArrayMode::ArrayPrt3DTiledThick:
        return 4;
    case ArrayMode::Array2DTiledXThick:
    case ArrayMode::Array3DTiledXThick:
        return 8;
    default:
        return 1;
    }
}

uint32_t GetAltNumBanks(MacroTileMode m) {
    switch (m) {
    case MacroTileMode::Mode_1x1_2_Dup:
    case MacroTileMode::Mode_1x1_2_Dup2:
    case MacroTileMode::Mode_1x1_2_Dup3:
        return 2;
    case MacroTileMode::Mode_1x1_2:
    case MacroTileMode::Mode_1x1_8_Dup:
    case MacroTileMode::Mode_1x1_4_Dup:
        return 4;
    case MacroTileMode::Mode_1x8_16:
        return 16;
    default:
        return 8;
    }
}

ArrayMode GetArrayMode(TileMode t) {
    switch (t) {
    case TileMode::Depth1DThin:
    case TileMode::Display1DThin:
    case TileMode::Thin1DThin:
        return ArrayMode::Array1DTiledThin1;
    case TileMode::Depth2DThin64:
    case TileMode::Depth2DThin128:
    case TileMode::Depth2DThin256:
    case TileMode::Depth2DThin512:
    case TileMode::Depth2DThin1K:
    case TileMode::Display2DThin:
    case TileMode::Thin2DThin:
        return ArrayMode::Array2DTiledThin1;
    case TileMode::DisplayThinPrt:
    case TileMode::ThinThinPrt:
        return ArrayMode::ArrayPrtTiledThin1;
    case TileMode::Depth2DThinPrt256:
    case TileMode::Depth2DThinPrt1K:
    case TileMode::Display2DThinPrt:
    case TileMode::Thin2DThinPrt:
        return ArrayMode::ArrayPrt2DTiledThin1;
    case TileMode::Thin3DThin:
        return ArrayMode::Array3DTiledThin1;
    case TileMode::Thin3DThinPrt:
        return ArrayMode::ArrayPrt3DTiledThin1;
    case TileMode::Thick1DThick:
        return ArrayMode::Array1DTiledThick;
    case TileMode::Thick2DThick:
        return ArrayMode::Array2DTiledThick;
    case TileMode::Thick3DThick:
        return ArrayMode::Array3DTiledThick;
    case TileMode::ThickThickPrt:
        return ArrayMode::ArrayPrtTiledThick;
    case TileMode::Thick2DThickPrt:
        return ArrayMode::ArrayPrt2DTiledThick;
    case TileMode::Thick3DThickPrt:
        return ArrayMode::ArrayPrt3DTiledThick;
    case TileMode::Thick2DXThick:
        return ArrayMode::Array2DTiledXThick;
    case TileMode::Thick3DXThick:
        return ArrayMode::Array3DTiledXThick;
    case TileMode::DisplayLinearAligned:
        return ArrayMode::ArrayLinearAligned;
    case TileMode::DisplayLinearGeneral:
    default:
        return ArrayMode::ArrayLinearGeneral;
    }
}

MicroTileMode GetMicroTileMode(TileMode t) {
    const uint32_t i = (uint32_t)t;
    if (i <= 7) return MicroTileMode::Depth;
    if (i == 8 || i == 9 || i == 10 || i == 11 || i == 12 || i == 31) return MicroTileMode::Display;
    if (i >= 13 && i <= 18) return MicroTileMode::Thin;
    return MicroTileMode::Thick;
}

PipeConfig GetPipeConfig(TileMode t) {
    switch (t) {
    case TileMode::DisplayThinPrt:
    case TileMode::Thin3DThin:
    case TileMode::ThinThinPrt:
    case TileMode::Thick3DThick:
    case TileMode::ThickThickPrt:
    case TileMode::Thick3DThickPrt:
    case TileMode::Thick3DXThick:
        return PipeConfig::P8_32x32_8x16;
    case TileMode::DisplayLinearGeneral:
        return PipeConfig::P2;
    default:
        return PipeConfig::P8_32x32_16x16;
    }
}

PipeConfig GetAltPipeConfig(TileMode t) {
    return t == TileMode::DisplayLinearGeneral ? PipeConfig::P2 : PipeConfig::P16_32x32_8x16;
}

uint32_t GetSampleSplit(TileMode t) {
    switch (t) {
    case TileMode::Display2DThin:
    case TileMode::DisplayThinPrt:
    case TileMode::Display2DThinPrt:
    case TileMode::Thin2DThin:
    case TileMode::Thin3DThin:
    case TileMode::ThinThinPrt:
    case TileMode::Thin2DThinPrt:
    case TileMode::Thin3DThinPrt:
        return 2;
    default:
        return 1;
    }
}

uint32_t GetTileSplitHw(TileMode t) {
    switch (t) {
    case TileMode::Depth2DThin128:
        return 128;
    case TileMode::Depth2DThin256:
    case TileMode::Depth2DThinPrt256:
        return 256;
    case TileMode::Depth2DThin512:
        return 512;
    case TileMode::Depth2DThin1K:
    case TileMode::Depth2DThinPrt1K:
        return 1024;
    default:
        return 64;
    }
}

uint32_t GetBankWidth(MacroTileMode) {
    return 1;
}

uint32_t GetBankHeight(MacroTileMode m) {
    switch (m) {
    case MacroTileMode::Mode_1x2_16:
    case MacroTileMode::Mode_1x2_16_Dup:
        return 2;
    case MacroTileMode::Mode_1x4_16:
    case MacroTileMode::Mode_1x4_16_Dup:
        return 4;
    case MacroTileMode::Mode_1x8_16:
        return 8;
    default:
        return 1;
    }
}

uint32_t GetNumBanks(MacroTileMode m) {
    switch (m) {
    case MacroTileMode::Mode_1x1_2:
    case MacroTileMode::Mode_1x1_2_Dup:
    case MacroTileMode::Mode_1x1_2_Dup2:
    case MacroTileMode::Mode_1x1_2_Dup3:
        return 2;
    case MacroTileMode::Mode_1x1_4:
    case MacroTileMode::Mode_1x1_4_Dup:
        return 4;
    case MacroTileMode::Mode_1x1_8:
    case MacroTileMode::Mode_1x1_8_Dup:
        return 8;
    default:
        return 16;
    }
}

uint32_t GetMacrotileAspect(MacroTileMode m) {
    switch (m) {
    case MacroTileMode::Mode_1x2_16:
    case MacroTileMode::Mode_1x1_16:
    case MacroTileMode::Mode_1x1_16_Dup:
    case MacroTileMode::Mode_1x2_16_Dup:
    case MacroTileMode::Mode_1x1_16_Dup2:
        return 2;
    case MacroTileMode::Mode_1x4_16:
    case MacroTileMode::Mode_1x8_16:
    case MacroTileMode::Mode_1x4_16_Dup:
        return 4;
    default:
        return 1;
    }
}

uint32_t GetAltBankHeight(MacroTileMode m) {
    switch (m) {
    case MacroTileMode::Mode_1x1_16:
    case MacroTileMode::Mode_1x1_16_Dup:
    case MacroTileMode::Mode_1x2_16_Dup:
        return 2;
    case MacroTileMode::Mode_1x4_16:
    case MacroTileMode::Mode_1x2_16:
    case MacroTileMode::Mode_1x8_16:
    case MacroTileMode::Mode_1x4_16_Dup:
        return 4;
    default:
        return 1;
    }
}

uint32_t GetAltMacrotileAspect(MacroTileMode m) {
    switch (m) {
    case MacroTileMode::Mode_1x4_16:
    case MacroTileMode::Mode_1x2_16:
    case MacroTileMode::Mode_1x8_16:
    case MacroTileMode::Mode_1x4_16_Dup:
        return 2;
    default:
        return 1;
    }
}

bool IsPrt(ArrayMode a) {
    switch (a) {
    case ArrayMode::ArrayPrtTiledThin1:
    case ArrayMode::ArrayPrtTiledThick:
    case ArrayMode::ArrayPrt2DTiledThin1:
    case ArrayMode::ArrayPrt2DTiledThick:
    case ArrayMode::ArrayPrt3DTiledThin1:
    case ArrayMode::ArrayPrt3DTiledThick:
        return true;
    default:
        return false;
    }
}

uint32_t GetPipeCount(PipeConfig p) {
    switch (p) {
    case PipeConfig::P2:
        return 2;
    case PipeConfig::P16_32x32_8x16:
        return 16;
    default:
        return 8;
    }
}

uint32_t CalculateTileSplit(TileMode t, ArrayMode a, MicroTileMode mt, uint32_t bpp) {
    const uint32_t sample_split = GetSampleSplit(t);
    const uint32_t tile_split_hw = GetTileSplitHw(t);
    const uint32_t thickness = GetMicroTileThickness(a);
    const uint32_t tile_bytes_1x = (bpp * kMicroTileSize * kMicroTileSize * thickness + 7) / 8;
    const uint32_t color_tile_split = std::max(256u, sample_split * tile_bytes_1x);
    const uint32_t tile_split = mt == MicroTileMode::Depth ? tile_split_hw : color_tile_split;
    return std::min(kDramRowSize, tile_split);
}

MacroTileMode CalculateMacrotileMode(TileMode t, uint32_t bpp, uint32_t num_samples) {
    const ArrayMode a = GetArrayMode(t);
    const MicroTileMode mt = GetMicroTileMode(t);
    const uint32_t thickness = GetMicroTileThickness(a);
    const uint32_t tile_bytes_1x = bpp * kMicroTileSize * kMicroTileSize * thickness / 8;
    const uint32_t split = CalculateTileSplit(t, a, mt, bpp);
    const uint32_t tile_bytes = std::min(split, num_samples * tile_bytes_1x);
    const uint32_t idx = BitWidth(tile_bytes / 64) - 1;
    return IsPrt(a) ? (MacroTileMode)(idx + 8) : (MacroTileMode)idx;
}

void GetMacroTileExtents(TileMode t, uint32_t bpp, uint32_t num_samples, bool alt, uint32_t* w,
                         uint32_t* h) {
    // Formula from the comment above shadPS4's tile.h macro_tile_extents tables. The table
    // columns are bpp 8,16,32,64,128 (bit_width(bpp)-4), so 96 bpp uses the 64 bpp column.
    *w = *h = 0;
    if (!IsMacroTiled(GetArrayMode(t))) return;
    const uint32_t col = BitWidth(bpp) - 4;
    const uint32_t table_bpp = 8u << col;
    const MacroTileMode m = CalculateMacrotileMode(t, table_bpp, num_samples);
    const uint32_t pipes = GetPipeCount(alt ? GetAltPipeConfig(t) : GetPipeConfig(t));
    const uint32_t aspect = alt ? GetAltMacrotileAspect(m) : GetMacrotileAspect(m);
    const uint32_t banks = alt ? GetAltNumBanks(m) : GetNumBanks(m);
    const uint32_t bank_h = alt ? GetAltBankHeight(m) : GetBankHeight(m);
    *w = pipes * GetBankWidth(m) * kMicroTileSize * aspect;
    *h = banks * bank_h * kMicroTileSize / aspect;
}

// ---- image size (tile.h) ----

void SizeLinearAligned(uint32_t pitch, uint32_t height, uint32_t bpp, uint32_t samples,
                              uint32_t* op, uint32_t* oh, uint64_t* osz) {
    const uint32_t pitch_align = std::max(8u, 64u / ((bpp + 7) / 8));
    uint32_t pa = (pitch + pitch_align - 1) & ~(pitch_align - 1);
    const uint32_t ha = height;
    uint64_t log_sz = (uint64_t)pa * ha * samples;
    const uint32_t slice_align = std::max(64u, 256u / ((bpp + 7) / 8));
    while (log_sz % slice_align) {
        pa += pitch_align;
        log_sz = (uint64_t)pa * ha * samples;
    }
    *op = pa;
    *oh = ha;
    *osz = (log_sz * bpp + 7) / 8;
}

static void SizeMicroTiled(uint32_t pitch, uint32_t height, uint32_t thickness, uint32_t bpp,
                           uint32_t samples, uint32_t* op, uint32_t* oh, uint64_t* osz) {
    uint32_t pa = (pitch + 7) & ~7u;
    const uint32_t ha = (height + 7) & ~7u;
    uint64_t log_sz = ((uint64_t)pa * ha * bpp * samples + 7) / 8;
    while ((log_sz * thickness) % 256) {
        pa += 8;
        log_sz = ((uint64_t)pa * ha * bpp * samples + 7) / 8;
    }
    *op = pa;
    *oh = ha;
    *osz = log_sz;
}

static bool SizeMacroTiled(uint32_t pitch, uint32_t height, uint32_t bpp, uint32_t samples,
                           TileMode t, bool alt, uint32_t* op, uint32_t* oh, uint64_t* osz) {
    uint32_t pw, ph;
    GetMacroTileExtents(t, bpp, samples, alt, &pw, &ph);
    if (pw == 0 || ph == 0) return false;
    const uint32_t pa = (pitch + pw - 1) & ~(pw - 1);
    const uint32_t ha = (height + ph - 1) & ~(ph - 1);
    *op = pa;
    *oh = ha;
    *osz = ((uint64_t)pa * ha * samples * bpp + 7) / 8;
    return true;
}

static bool IsMacroTiledMip(uint32_t pitch, uint32_t height, uint32_t bpp, uint32_t samples,
                            TileMode t, uint32_t mip, bool alt) {
    if (mip == 0) return true;
    uint32_t pw, ph;
    GetMacroTileExtents(t, bpp, samples, alt, &pw, &ph);
    return pitch >= pw && height >= ph;
}

bool ComputeSurfaceLayout(const SurfaceDesc& d, SurfaceLayout* out) {
    *out = SurfaceLayout{};
    if (!IsValidTileMode((uint32_t)d.tile_mode) || d.levels == 0 || d.levels > kMaxMips ||
        d.bpp == 0 || d.bpp > 128 || (d.bpp & 7) != 0 || !HasSingleBit(d.num_samples) ||
        d.num_samples > 8) {
        return false;
    }
    const ArrayMode am = GetArrayMode(d.tile_mode);
    out->array_mode = am;
    const uint32_t thickness = GetMicroTileThickness(am);
    const bool macro = IsMacroTiled(am);
    uint64_t total = 0;
    for (uint32_t mip = 0; mip < d.levels; ++mip) {
        uint32_t mip_w = d.pitch >> mip;
        uint32_t mip_h = d.height >> mip;
        if (d.is_block) {
            mip_w = (mip_w + 3) / 4;
            mip_h = (mip_h + 3) / 4;
        }
        mip_w = std::max(mip_w, 1u);
        mip_h = std::max(mip_h, 1u);
        uint32_t mip_d = std::max(d.depth >> mip, 1u);
        if (d.is_pow2) {
            mip_w = BitCeil(mip_w);
            mip_h = BitCeil(mip_h);
            mip_d = BitCeil(mip_d);
        }
        MipLayout& m = out->mips[mip];
        uint32_t mip_thickness = 1;
        uint64_t sz = 0;
        if (am == ArrayMode::ArrayLinearGeneral) {
            // shadPS4 does not handle LinearGeneral; treat as unpadded linear.
            m.pitch = mip_w;
            m.height = mip_h;
            sz = ((uint64_t)mip_w * mip_h * d.bpp * d.num_samples + 7) / 8;
        } else if (am == ArrayMode::ArrayLinearAligned) {
            SizeLinearAligned(mip_w, mip_h, d.bpp, d.num_samples, &m.pitch, &m.height, &sz);
        } else if (macro &&
                   IsMacroTiledMip(mip_w, mip_h, d.bpp, d.num_samples, d.tile_mode, mip, d.alt_tile)) {
            mip_thickness = thickness;
            if (!SizeMacroTiled(mip_w, mip_h, d.bpp, d.num_samples, d.tile_mode, d.alt_tile,
                                &m.pitch, &m.height, &sz)) {
                return false;
            }
        } else {
            mip_thickness = std::min(thickness, 4u);
            SizeMicroTiled(mip_w, mip_h, mip_thickness, d.bpp, d.num_samples, &m.pitch, &m.height, &sz);
            if (macro) {
                out->micro_tiled_mips |= 1u << mip;
                m.micro_tiled = true;
            }
        }
        uint32_t num_slices = mip_d * d.layers;
        num_slices += (0u - num_slices) & (mip_thickness - 1);
        m.slices = num_slices;
        m.size = (uint32_t)(sz * num_slices);
        m.offset = (uint32_t)total;
        total += (uint64_t)m.size;
    }
    out->num_mips = d.levels;
    out->total_size = (uint32_t)std::min<uint64_t>(total, 0xFFFFFFFFull);
    return total <= 0xFFFFFFFFull;
}

void MakeSingleLevelLayout(const SurfaceDesc& d, uint32_t padded_pitch, uint32_t padded_height,
                           uint32_t slice_bytes, SurfaceLayout* out) {
    // shadPS4 ImageInfo(ColorBuffer/DepthBuffer): mips_layout[0] = {slice*layers, pitch, height, 0}
    *out = SurfaceLayout{};
    out->array_mode = GetArrayMode(d.tile_mode);
    out->num_mips = 1;
    MipLayout& m = out->mips[0];
    m.offset = 0;
    m.pitch = padded_pitch;
    m.height = padded_height;
    m.slices = std::max(1u, d.layers);
    m.size = slice_bytes * m.slices;
    out->total_size = m.size;
}

// ---- address computation (tiling.comp) ----

struct TileParams {
    uint32_t bpp = 32;           // BITS_PER_PIXEL
    uint32_t samples = 1;        // NUM_SAMPLES
    MicroTileMode micro = MicroTileMode::Thin;
    uint32_t thickness = 1;      // MICRO_TILE_THICKNESS
    ArrayMode array = ArrayMode::ArrayLinearAligned;
    bool macro = false;
    bool tiled = false;
    uint32_t num_pipes = 8, pipe_bits = 3;
    PipeConfig pipe_cfg = PipeConfig::P8_32x32_16x16;
    uint32_t bank_width = 1, bank_height = 1, num_banks = 16, bank_bits = 4;
    uint32_t tile_split = 1024, aspect = 1;
    uint32_t bank_swizzle = 0;
};

static bool MakeTileParams(const SurfaceDesc& d, TileParams* p) {
    *p = TileParams{};
    p->bpp = d.bpp;
    p->samples = d.num_samples;
    p->array = GetArrayMode(d.tile_mode);
    p->micro = GetMicroTileMode(d.tile_mode);
    p->thickness = GetMicroTileThickness(p->array);
    p->macro = IsMacroTiled(p->array);
    p->tiled = d.tile_mode != TileMode::DisplayLinearAligned && d.tile_mode != TileMode::DisplayLinearGeneral;
    p->bank_swizzle = d.bank_swizzle;
    if (p->macro) {
        const MacroTileMode m = CalculateMacrotileMode(d.tile_mode, d.bpp, d.num_samples);
        p->pipe_cfg = GetPipeConfig(d.tile_mode);
        // tiling.comp: NUM_PIPES = PIPE_CONFIG == P2 ? 2 : 8
        p->num_pipes = p->pipe_cfg == PipeConfig::P2 ? 2 : 8;
        p->pipe_bits = p->pipe_cfg == PipeConfig::P2 ? 1 : 3;
        p->bank_width = GetBankWidth(m);
        p->bank_height = GetBankHeight(m);
        p->num_banks = GetNumBanks(m);
        p->bank_bits = BitWidth(p->num_banks) - 1;
        p->tile_split = CalculateTileSplit(d.tile_mode, p->array, p->micro, d.bpp);
        p->aspect = GetMacrotileAspect(m);
    }
    return true;
}

static inline uint32_t B1(uint32_t v, uint32_t b) {
    return (v >> b) & 1u;
}

static uint32_t PixelIndexWithinMicroTile(const TileParams& P, uint32_t x, uint32_t y, uint32_t z,
                                          uint32_t thickness) {
    uint32_t p0 = 0, p1 = 0, p2 = 0, p3 = 0, p4 = 0, p5 = 0, p6 = 0, p7 = 0, p8 = 0;
    const uint32_t x0 = B1(x, 0), x1 = B1(x, 1), x2 = B1(x, 2);
    const uint32_t y0 = B1(y, 0), y1 = B1(y, 1), y2 = B1(y, 2);
    const uint32_t z0 = B1(z, 0), z1 = B1(z, 1), z2 = B1(z, 2);
    if (P.micro == MicroTileMode::Display) {
        switch (P.bpp) {
        case 8: p0 = x0; p1 = x1; p2 = x2; p3 = y1; p4 = y0; p5 = y2; break;
        case 16: p0 = x0; p1 = x1; p2 = x2; p3 = y0; p4 = y1; p5 = y2; break;
        case 32: p0 = x0; p1 = x1; p2 = y0; p3 = x2; p4 = y1; p5 = y2; break;
        case 64: p0 = x0; p1 = y0; p2 = x1; p3 = x2; p4 = y1; p5 = y2; break;
        case 128: p0 = x0; p1 = y0; p2 = x1; p3 = y1; p4 = x2; p5 = y2; break;
        default: break; // 96 bpp: tiling.comp leaves all bits 0
        }
    } else if (P.micro == MicroTileMode::Thin || P.micro == MicroTileMode::Depth) {
        p0 = x0; p1 = y0; p2 = x1; p3 = y1; p4 = x2; p5 = y2;
    } else {
        switch (P.bpp) {
        case 8:
        case 16: p0 = x0; p1 = y0; p2 = x1; p3 = y1; p4 = z0; p5 = z1; break;
        case 32: p0 = x0; p1 = y0; p2 = x1; p3 = z0; p4 = y1; p5 = z1; break;
        case 64:
        case 128: p0 = x0; p1 = y0; p2 = z0; p3 = x1; p4 = y1; p5 = z1; break;
        default: break;
        }
        p6 = x2;
        p7 = y2;
        if (thickness == 8) p8 = z2;
    }
    return p0 | (p1 << 1) | (p2 << 2) | (p3 << 3) | (p4 << 4) | (p5 << 5) | (p6 << 6) | (p7 << 7) |
           (p8 << 8);
}

// element offset in bytes within a micro tile (sample 0)
static inline uint32_t MicroElementOffset(const TileParams& P, uint32_t pixel_index) {
    // depth: pixel_offset = idx*bpp*samples; others idx*bpp (sample_offset = 0)
    return P.micro == MicroTileMode::Depth ? pixel_index * P.bpp * P.samples / 8
                                           : pixel_index * P.bpp / 8;
}

static uint64_t AddrMicroTiled(const TileParams& P, uint32_t x, uint32_t y, uint32_t slice,
                               uint32_t pitch, uint32_t height, uint32_t thickness) {
    const uint64_t micro_tile_bytes = 64ull * thickness * P.bpp * P.samples / 8;
    const uint64_t slice_bytes = ((uint64_t)pitch * height * thickness * P.bpp * P.samples + 7) / 8;
    const uint32_t tiles_per_row = pitch / kMicroTileSize;
    const uint64_t slice_offset = (uint64_t)(slice / thickness) * slice_bytes;
    const uint64_t tile_offset =
        ((uint64_t)(y / kMicroTileSize) * tiles_per_row + x / kMicroTileSize) * micro_tile_bytes;
    const uint32_t pi = PixelIndexWithinMicroTile(P, x, y, slice, thickness);
    return slice_offset + tile_offset + MicroElementOffset(P, pi);
}

static uint32_t PipeFromCoord(const TileParams& P, uint32_t x, uint32_t y, uint32_t slice) {
    const uint32_t tx = x / kMicroTileSize, ty = y / kMicroTileSize;
    const uint32_t x3 = B1(tx, 0), x4 = B1(tx, 1), x5 = B1(tx, 2);
    const uint32_t y3 = B1(ty, 0), y4 = B1(ty, 1), y5 = B1(ty, 2);
    uint32_t p0 = 0, p1 = 0, p2 = 0;
    if (P.pipe_cfg == PipeConfig::P2) {
        p0 = x3 ^ y3;
    } else if (P.pipe_cfg == PipeConfig::P8_32x32_8x16) {
        p0 = x4 ^ y3 ^ x5;
        p1 = x3 ^ y4;
        p2 = x5 ^ y5;
    } else if (P.pipe_cfg == PipeConfig::P8_32x32_16x16) {
        p0 = x3 ^ y3 ^ x4;
        p1 = x4 ^ y4;
        p2 = x5 ^ y5;
    }
    uint32_t pipe = p0 | (p1 << 1) | (p2 << 2);
    uint32_t pipe_swizzle = 0;
    if (P.array == ArrayMode::Array3DTiledThin1 || P.array == ArrayMode::Array3DTiledThick ||
        P.array == ArrayMode::Array3DTiledXThick) {
        pipe_swizzle += std::max(1u, P.num_pipes / 2 - 1) * (slice / P.thickness);
    }
    pipe_swizzle &= (P.num_pipes - 1);
    return pipe ^ pipe_swizzle;
}

static uint32_t BankFromCoord(const TileParams& P, uint32_t x, uint32_t y, uint32_t slice,
                              uint32_t tile_split_slice) {
    const uint32_t tx = x / kMicroTileSize / (P.bank_width * P.num_pipes);
    const uint32_t ty = y / kMicroTileSize / P.bank_height;
    const uint32_t x3 = B1(tx, 0), x4 = B1(tx, 1), x5 = B1(tx, 2), x6 = B1(tx, 3);
    const uint32_t y3 = B1(ty, 0), y4 = B1(ty, 1), y5 = B1(ty, 2), y6 = B1(ty, 3);
    uint32_t b0 = 0, b1 = 0, b2 = 0, b3 = 0;
    if (P.num_banks == 16) {
        b0 = x3 ^ y6;
        b1 = x4 ^ y5 ^ y6;
        b2 = x5 ^ y4;
        b3 = x6 ^ y3;
    } else if (P.num_banks == 8) {
        b0 = x3 ^ y5;
        b1 = x4 ^ y4 ^ y5;
        b2 = x5 ^ y3;
    } else if (P.num_banks == 4) {
        b0 = x3 ^ y4;
        b1 = x4 ^ y3;
    } else if (P.num_banks == 2) {
        b0 = x3 ^ y3;
    }
    uint32_t bank = b0 | (b1 << 1) | (b2 << 2) | (b3 << 3);
    uint32_t slice_rotation = 0, tile_split_rotation = 0;
    const ArrayMode a = P.array;
    if (a == ArrayMode::Array2DTiledThin1 || a == ArrayMode::Array2DTiledThick ||
        a == ArrayMode::Array2DTiledXThick) {
        slice_rotation = ((P.num_banks / 2) - 1) * (slice / P.thickness);
    } else if (a == ArrayMode::Array3DTiledThin1 || a == ArrayMode::Array3DTiledThick ||
               a == ArrayMode::Array3DTiledXThick) {
        slice_rotation = std::max(1u, (P.num_pipes / 2) - 1) * (slice / P.thickness) / P.num_pipes;
    }
    if (a == ArrayMode::Array2DTiledThin1 || a == ArrayMode::Array3DTiledThin1 ||
        a == ArrayMode::ArrayPrt2DTiledThin1 || a == ArrayMode::ArrayPrt3DTiledThin1) {
        tile_split_rotation = ((P.num_banks / 2) + 1) * tile_split_slice;
    }
    bank ^= P.bank_swizzle + slice_rotation;
    bank ^= tile_split_rotation;
    bank &= (P.num_banks - 1);
    return bank;
}

struct MacroGeom {
    uint32_t micro_tile_bytes_full; // MICRO_TILE_BYTES
    uint32_t micro_tile_bytes;      // after tile split
    uint32_t slices_per_tile;
    bool split;
    uint32_t macro_tile_pitch, macro_tile_height;
    uint64_t macro_tile_bytes;
    uint32_t macro_tiles_per_row;
    uint64_t slice_bytes;
    uint32_t addr_shift;            // NUM_PIPE_INTERLEAVE_BITS + pipe bits + bank bits
};

static void MakeMacroGeom(const TileParams& P, uint32_t pitch, uint32_t height, MacroGeom* g) {
    g->micro_tile_bytes_full = 64u * P.thickness * P.bpp * P.samples / 8;
    g->micro_tile_bytes = g->micro_tile_bytes_full;
    g->slices_per_tile = 1;
    g->split = g->micro_tile_bytes_full > P.tile_split && P.thickness == 1;
    if (g->split) {
        g->slices_per_tile = g->micro_tile_bytes_full / P.tile_split;
        g->micro_tile_bytes = P.tile_split;
    }
    g->macro_tile_pitch = (kMicroTileSize * P.bank_width * P.num_pipes) * P.aspect;
    g->macro_tile_height = (kMicroTileSize * P.bank_height * P.num_banks) / P.aspect;
    g->macro_tile_bytes = (uint64_t)g->micro_tile_bytes * (g->macro_tile_pitch / kMicroTileSize) *
                          (g->macro_tile_height / kMicroTileSize) / (P.num_pipes * P.num_banks);
    g->macro_tiles_per_row = pitch / g->macro_tile_pitch;
    const uint64_t per_slice = (uint64_t)g->macro_tiles_per_row * (height / g->macro_tile_height);
    g->slice_bytes = per_slice * g->macro_tile_bytes;
    g->addr_shift = kPipeInterleaveBits + P.pipe_bits + P.bank_bits;
}

// base offset (element_offset == 0) for a micro tile, plus the pipe/bank bits
static inline void MacroTileBase(const TileParams& P, const MacroGeom& g, uint32_t x, uint32_t y,
                                 uint32_t slice, uint32_t tile_split_slice, uint64_t* base,
                                 uint64_t* pb_bits) {
    const uint32_t mtx = x / g.macro_tile_pitch, mty = y / g.macro_tile_height;
    const uint64_t macro_tile_offset = ((uint64_t)mty * g.macro_tiles_per_row + mtx) * g.macro_tile_bytes;
    const uint64_t slice_offset =
        g.slice_bytes * (tile_split_slice + (uint64_t)g.slices_per_tile * (slice / P.thickness));
    const uint32_t tile_row = (y / kMicroTileSize) % P.bank_height;
    const uint32_t tile_col = ((x / kMicroTileSize) / P.num_pipes) % P.bank_width;
    const uint64_t tile_offset = (uint64_t)(tile_row * P.bank_width + tile_col) * g.micro_tile_bytes;
    *base = slice_offset + macro_tile_offset + tile_offset;
    if (IsPrt(P.array)) {
        x %= g.macro_tile_pitch;
        y %= g.macro_tile_height;
    }
    const uint32_t pipe = PipeFromCoord(P, x, y, slice);
    const uint32_t bank = BankFromCoord(P, x, y, slice, tile_split_slice);
    *pb_bits = ((uint64_t)pipe << kPipeInterleaveBits) |
               ((uint64_t)bank << (kPipeInterleaveBits + P.pipe_bits));
}

static inline uint64_t MacroCombine(const MacroGeom& g, uint64_t total, uint64_t pb_bits) {
    return (total & ((1u << kPipeInterleaveBits) - 1)) | pb_bits |
           ((total >> kPipeInterleaveBits) << g.addr_shift);
}

static uint64_t AddrMacroTiled(const TileParams& P, uint32_t x, uint32_t y, uint32_t slice,
                               uint32_t pitch, uint32_t height) {
    MacroGeom g;
    MakeMacroGeom(P, pitch, height, &g);
    const uint32_t pi = PixelIndexWithinMicroTile(P, x, y, slice, P.thickness);
    uint32_t e = MicroElementOffset(P, pi);
    uint32_t split_slice = 0;
    if (g.split) {
        split_slice = e / P.tile_split;
        e %= P.tile_split;
    }
    uint64_t base, pb;
    MacroTileBase(P, g, x, y, slice, split_slice, &base, &pb);
    return MacroCombine(g, base + e, pb);
}

uint64_t TiledElementOffset(const SurfaceDesc& d, const SurfaceLayout& l, uint32_t mip, uint32_t x,
                            uint32_t y, uint32_t slice) {
    TileParams P;
    MakeTileParams(d, &P);
    const MipLayout& m = l.mips[mip];
    if (!P.tiled) {
        return m.offset + (((uint64_t)slice * m.height + y) * m.pitch + x) * (d.bpp / 8);
    }
    if (P.macro) {
        if (l.micro_tiled_mips & (1u << mip)) {
            return m.offset + AddrMicroTiled(P, x, y, slice, m.pitch, m.height, std::min(P.thickness, 4u));
        }
        return m.offset + AddrMacroTiled(P, x, y, slice, m.pitch, m.height);
    }
    return m.offset + AddrMicroTiled(P, x, y, slice, m.pitch, m.height, P.thickness);
}

// ---- fast (de)tiler ----

template <bool kTile>
static inline void CopyElem(const uint8_t* tiled_src, uint8_t* tiled_dst, size_t tiled_size,
                            uint64_t taddr, uint8_t* lin_dst, const uint8_t* lin_src, uint32_t bpe) {
    if (taddr + bpe > tiled_size) {
        if (!kTile) memset(lin_dst, 0, bpe);
        return;
    }
    if (kTile) {
        memcpy(tiled_dst + taddr, lin_src, bpe);
    } else {
        // common sizes get fixed-size copies
        switch (bpe) {
        case 4: memcpy(lin_dst, tiled_src + taddr, 4); break;
        case 8: memcpy(lin_dst, tiled_src + taddr, 8); break;
        case 16: memcpy(lin_dst, tiled_src + taddr, 16); break;
        case 2: memcpy(lin_dst, tiled_src + taddr, 2); break;
        case 1: lin_dst[0] = tiled_src[taddr]; break;
        default: memcpy(lin_dst, tiled_src + taddr, bpe); break;
        }
    }
}

// Runs f(0..n-1), spread over the CPU cores when the work is large enough to pay for it
// (tiling large surfaces, e.g. 4K render targets, takes tens of milliseconds on one core).
template <class F>
static void ParallelFor(uint32_t n, bool parallel, F&& f) {
    if (!parallel || n < 2) {
        for (uint32_t i = 0; i < n; ++i) f(i);
        return;
    }
#if defined(__APPLE__)
    using Fn = std::remove_reference_t<F>;
    dispatch_apply_f(n, DISPATCH_APPLY_AUTO, (void*)&f,
                     [](void* ctx, size_t i) { (*static_cast<Fn*>(ctx))((uint32_t)i); });
#else
    // Workers take indices from a shared counter; the caller works too.
    const uint32_t workers = std::min<uint32_t>(n, std::max(1u, std::thread::hardware_concurrency()));
    std::atomic<uint32_t> next{0};
    auto run = [&] {
        for (uint32_t i; (i = next.fetch_add(1, std::memory_order_relaxed)) < n;) f(i);
    };
    std::vector<std::thread> pool;
    pool.reserve(workers - 1);
    for (uint32_t w = 1; w < workers; ++w) pool.emplace_back(run);
    run();
    for (std::thread& t : pool) t.join();
#endif
}

// kMode: 0 detile (tiled_src -> lin_dst), 1 tile (lin_src -> tiled_dst), 2 map: for every
// linear element store its tiled byte offset in map[linear offset / bpe] (~0u past tiled_size).
template <int kMode>
static bool ProcessSurface(const SurfaceDesc& d, const SurfaceLayout& l, const uint8_t* tiled_src,
                           uint8_t* tiled_dst, size_t tiled_size, uint8_t* lin_dst,
                           const uint8_t* lin_src, size_t linear_size, uint32_t first_mip,
                           uint32_t num_mips, bool visible_only, uint32_t* map = nullptr) {
    constexpr bool kTile = kMode == 1;
    TileParams P;
    if (!MakeTileParams(d, &P)) return false;
    const uint32_t bpe = d.bpp / 8;
    const uint32_t last = (uint32_t)std::min<uint64_t>((uint64_t)first_mip + num_mips, l.num_mips);
    for (uint32_t mip = first_mip; mip < last; ++mip) {
        const MipLayout& m = l.mips[mip];
        const uint32_t pitch = m.pitch, height = m.height;
        if (pitch == 0 || height == 0) continue;
        uint32_t w = pitch, h = height, slices = m.slices;
        if (visible_only) {
            uint32_t vw = std::max(1u, d.width >> mip), vh = std::max(1u, d.height >> mip);
            if (d.is_block) {
                vw = (vw + 3) / 4;
                vh = (vh + 3) / 4;
            }
            w = std::min(w, vw);
            h = std::min(h, vh);
            slices = std::min(slices, std::max(1u, d.depth >> mip) * d.layers);
        }
        const uint64_t lin_slice = (uint64_t)pitch * height * bpe;
        if ((uint64_t)m.offset + lin_slice * slices > linear_size) {
            return false;
        }
        if (!P.tiled) {
            // linear: rows are already laid out like the linear buffer
            const uint64_t row = (uint64_t)pitch * bpe;
            for (uint32_t s = 0; s < slices; ++s) {
                for (uint32_t y = 0; y < h; ++y) {
                    const uint64_t off = m.offset + s * lin_slice + y * row;
                    const uint64_t n = (uint64_t)w * bpe;
                    if constexpr (kMode == 2) {
                        for (uint32_t x = 0; x < w; ++x) {
                            const uint64_t o = off + (uint64_t)x * bpe;
                            map[o / bpe] = o + bpe <= tiled_size ? (uint32_t)o : ~0u;
                        }
                        continue;
                    }
                    if (off + n > tiled_size) {
                        if (!kTile) memset(lin_dst + off, 0, n);
                        continue;
                    }
                    if (kTile) memcpy(tiled_dst + off, lin_src + off, n);
                    else memcpy(lin_dst + off, tiled_src + off, n);
                }
            }
            continue;
        }
        const bool micro_path = !P.macro || (l.micro_tiled_mips & (1u << mip));
        const uint32_t thick = P.macro ? std::min(P.thickness, 4u) : P.thickness;
        const uint32_t call_thick = micro_path ? thick : P.thickness;
        // element-offset LUT for (x&7, y&7, z&7)
        uint32_t lut[512];
        for (uint32_t z = 0; z < 8; ++z)
            for (uint32_t y = 0; y < 8; ++y)
                for (uint32_t x = 0; x < 8; ++x)
                    lut[(z << 6) | (y << 3) | x] =
                        MicroElementOffset(P, PixelIndexWithinMicroTile(P, x, y, z, call_thick));
        const uint32_t tiles_x = (w + 7) / 8, tiles_y = (h + 7) / 8;
        // every tile row writes its own linear rows / tiles: rows run in parallel on big surfaces
        const bool parallel = (uint64_t)tiles_x * tiles_y >= 4096;
        if (micro_path) {
            const uint64_t mtb = 64ull * thick * P.bpp * P.samples / 8;
            const uint64_t slice_bytes = ((uint64_t)pitch * height * thick * P.bpp * P.samples + 7) / 8;
            const uint32_t tiles_per_row = pitch / 8;
            for (uint32_t s = 0; s < slices; ++s) {
                const uint64_t soff = m.offset + (uint64_t)(s / thick) * slice_bytes;
                const uint32_t zl = (s & 7) << 6;
                ParallelFor(tiles_y, parallel, [&](uint32_t ty) {
                    for (uint32_t tx = 0; tx < tiles_x; ++tx) {
                        const uint64_t tbase = soff + ((uint64_t)ty * tiles_per_row + tx) * mtb;
                        const uint32_t y0 = ty * 8, x0 = tx * 8;
                        const uint32_t ye = std::min(h, y0 + 8), xe = std::min(w, x0 + 8);
                        if constexpr (kMode == 0) {
                            // A complete single-sample 32-bit microtile needs one bounds check,
                            // rather than a size dispatch and bounds check for every texel.
                            // Keep edge pixels clipped to the visible extent as on the general path.
                            if (bpe == 4 && P.samples == 1 && tbase <= tiled_size && mtb <= tiled_size - tbase) {
                                const uint8_t* tile = tiled_src + tbase;
                                for (uint32_t y = y0; y < ye; ++y) {
                                    uint8_t* row = lin_dst + m.offset + s * lin_slice + uint64_t(y) * pitch * 4;
                                    const uint32_t* offsets = &lut[zl | ((y & 7) << 3)];
                                    for (uint32_t x = x0; x < xe; ++x)
                                        memcpy(row + uint64_t(x) * 4, tile + offsets[x & 7], 4);
                                }
                                continue;
                            }
                        }
                        for (uint32_t y = y0; y < ye; ++y) {
                            const uint64_t lrow = m.offset + s * lin_slice + ((uint64_t)y * pitch) * bpe;
                            const uint32_t* lrowlut = &lut[zl | ((y & 7) << 3)];
                            for (uint32_t x = x0; x < xe; ++x) {
                                const uint64_t ta = tbase + lrowlut[x & 7];
                                const uint64_t lo = lrow + (uint64_t)x * bpe;
                                if constexpr (kMode == 2)
                                    map[lo / bpe] = ta + bpe <= tiled_size ? (uint32_t)ta : ~0u;
                                else
                                    CopyElem<kTile>(tiled_src, tiled_dst, tiled_size, ta,
                                                    kTile ? nullptr : lin_dst + lo,
                                                    kTile ? lin_src + lo : nullptr, bpe);
                            }
                        }
                    }
                });
            }
        } else {
            MacroGeom g;
            MakeMacroGeom(P, pitch, height, &g);
            const uint32_t nsplit = g.split ? g.slices_per_tile : 1;
            for (uint32_t s = 0; s < slices; ++s) {
                const uint32_t zl = (s & 7) << 6;
                ParallelFor(tiles_y, parallel, [&](uint32_t ty) {
                    uint64_t bases[16], pbs[16];
                    for (uint32_t tx = 0; tx < tiles_x; ++tx) {
                        const uint32_t y0 = ty * 8, x0 = tx * 8;
                        for (uint32_t sp = 0; sp < nsplit && sp < 16; ++sp) {
                            MacroTileBase(P, g, x0, y0, s, sp, &bases[sp], &pbs[sp]);
                        }
                        const uint32_t ye = std::min(h, y0 + 8), xe = std::min(w, x0 + 8);
                        for (uint32_t y = y0; y < ye; ++y) {
                            const uint64_t lrow = m.offset + s * lin_slice + ((uint64_t)y * pitch) * bpe;
                            const uint32_t* lrowlut = &lut[zl | ((y & 7) << 3)];
                            for (uint32_t x = x0; x < xe; ++x) {
                                uint32_t e = lrowlut[x & 7];
                                uint32_t sp = 0;
                                if (g.split) {
                                    sp = e / P.tile_split;
                                    e %= P.tile_split;
                                }
                                const uint64_t ta = m.offset + MacroCombine(g, bases[sp] + e, pbs[sp]);
                                const uint64_t lo = lrow + (uint64_t)x * bpe;
                                if constexpr (kMode == 2)
                                    map[lo / bpe] = ta + bpe <= tiled_size ? (uint32_t)ta : ~0u;
                                else
                                    CopyElem<kTile>(tiled_src, tiled_dst, tiled_size, ta,
                                                    kTile ? nullptr : lin_dst + lo,
                                                    kTile ? lin_src + lo : nullptr, bpe);
                            }
                        }
                    }
                });
            }
        }
    }
    return true;
}

bool DetileSurface(const SurfaceDesc& d, const SurfaceLayout& l, const uint8_t* tiled,
                   size_t tiled_size, uint8_t* linear, size_t linear_size, uint32_t first_mip,
                   uint32_t num_mips, bool visible_only) {
    if (!tiled || !linear) return false;
    return ProcessSurface<0>(d, l, tiled, nullptr, tiled_size, linear, nullptr, linear_size,
                                 first_mip, num_mips, visible_only);
}

bool TileSurface(const SurfaceDesc& d, const SurfaceLayout& l, const uint8_t* linear,
                 size_t linear_size, uint8_t* tiled, size_t tiled_size, uint32_t first_mip,
                 uint32_t num_mips, bool visible_only) {
    if (!tiled || !linear) return false;
    return ProcessSurface<1>(d, l, nullptr, tiled, tiled_size, nullptr, linear, linear_size,
                                first_mip, num_mips, visible_only);
}

bool BuildDetileMap(const SurfaceDesc& d, const SurfaceLayout& l, size_t tiled_size, uint32_t first_mip,
                    uint32_t num_mips, std::vector<uint32_t>* map) {
    const uint32_t bpe = d.bpp / 8;
    if (!map || bpe == 0 || l.total_size == 0 || tiled_size > 0xFFFFFFFFull) return false;
    map->assign((size_t)(l.total_size / bpe), ~0u);
    return ProcessSurface<2>(d, l, nullptr, nullptr, tiled_size, nullptr, nullptr, l.total_size, first_mip,
                             num_mips, true, map->data());
}



static inline uint8_t U8F(float v) {
    if (!(v > 0.f)) return 0;
    if (v >= 1.f) return 255;
    return (uint8_t)(v * 255.f + 0.5f);
}
static inline float HalfToFloat(uint16_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 0x1F, m = h & 0x3FF;
    float v;
    if (e == 0) v = ldexpf((float)m, -24);
    else if (e == 31) v = m ? NAN : INFINITY;
    else v = ldexpf((float)(m | 0x400), (int)e - 25);
    return s ? -v : v;
}
static inline float UF11(uint32_t v) { // 6e5
    const uint32_t e = (v >> 6) & 0x1F, m = v & 0x3F;
    if (e == 0) return ldexpf((float)m, -20);
    if (e == 31) return 65504.f;
    return ldexpf((float)(m | 0x40), (int)e - 21);
}
static inline float UF10(uint32_t v) { // 5e5
    const uint32_t e = (v >> 5) & 0x1F, m = v & 0x1F;
    if (e == 0) return ldexpf((float)m, -19);
    if (e == 31) return 65504.f;
    return ldexpf((float)(m | 0x20), (int)e - 20);
}

// decode one pixel to logical RGBA (memory/format channel order)
static bool DecodePixel(RowFmt f, const uint8_t* p, float c[4], uint32_t* nch) {
    *nch = 4;
    c[3] = 1.f;
    switch (f) {
    case RowFmt::RGBA8:
        for (int i = 0; i < 4; ++i) c[i] = p[i] / 255.f;
        return true;
    case RowFmt::BGRA8:
        c[0] = p[2] / 255.f; c[1] = p[1] / 255.f; c[2] = p[0] / 255.f; c[3] = p[3] / 255.f;
        return true;
    case RowFmt::RGB10A2:
    case RowFmt::BGR10A2: {
        uint32_t v;
        memcpy(&v, p, 4);
        const float lo = (v & 0x3FF) / 1023.f, mid = ((v >> 10) & 0x3FF) / 1023.f,
                    hi = ((v >> 20) & 0x3FF) / 1023.f;
        c[1] = mid;
        c[3] = (v >> 30) / 3.f;
        if (f == RowFmt::RGB10A2) { c[0] = lo; c[2] = hi; } else { c[2] = lo; c[0] = hi; }
        return true;
    }
    case RowFmt::RGBA16F:
    case RowFmt::BGRA16F: {
        uint16_t h[4];
        memcpy(h, p, 8);
        for (int i = 0; i < 4; ++i) c[i] = HalfToFloat(h[i]);
        if (f == RowFmt::BGRA16F) std::swap(c[0], c[2]);
        return true;
    }
    case RowFmt::RGBA16U: {
        uint16_t h[4];
        memcpy(h, p, 8);
        for (int i = 0; i < 4; ++i) c[i] = h[i] / 65535.f;
        return true;
    }
    case RowFmt::RG11B10F: {
        uint32_t v;
        memcpy(&v, p, 4);
        c[0] = UF11(v & 0x7FF); c[1] = UF11((v >> 11) & 0x7FF); c[2] = UF10(v >> 22);
        *nch = 3;
        return true;
    }
    case RowFmt::RGBA32F:
        memcpy(c, p, 16);
        return true;
    case RowFmt::R8: c[0] = p[0] / 255.f; c[1] = c[2] = 0; *nch = 1; return true;
    case RowFmt::RG8: c[0] = p[0] / 255.f; c[1] = p[1] / 255.f; c[2] = 0; *nch = 2; return true;
    case RowFmt::R16F: {
        uint16_t h; memcpy(&h, p, 2); c[0] = HalfToFloat(h); c[1] = c[2] = 0; *nch = 1; return true;
    }
    case RowFmt::R16U: {
        uint16_t h; memcpy(&h, p, 2); c[0] = h / 65535.f; c[1] = c[2] = 0; *nch = 1; return true;
    }
    case RowFmt::R32F: memcpy(&c[0], p, 4); c[1] = c[2] = 0; *nch = 1; return true;
    case RowFmt::B5G6R5: {
        uint16_t v; memcpy(&v, p, 2);
        c[2] = (v & 31) / 31.f; c[1] = ((v >> 5) & 63) / 63.f; c[0] = (v >> 11) / 31.f; *nch = 3;
        return true;
    }
    case RowFmt::BGR5A1: {
        uint16_t v; memcpy(&v, p, 2);
        c[2] = (v & 31) / 31.f; c[1] = ((v >> 5) & 31) / 31.f; c[0] = ((v >> 10) & 31) / 31.f;
        c[3] = (float)(v >> 15);
        return true;
    }
    case RowFmt::ABGR4: {
        uint16_t v; memcpy(&v, p, 2);
        c[3] = (v & 15) / 15.f; c[2] = ((v >> 4) & 15) / 15.f; c[1] = ((v >> 8) & 15) / 15.f;
        c[0] = (v >> 12) / 15.f;
        return true;
    }
    default:
        return false;
    }
}

uint32_t RowFmtBytes(RowFmt f) {
    switch (f) {
    case RowFmt::RGBA16F: case RowFmt::BGRA16F: case RowFmt::RGBA16U: return 8;
    case RowFmt::RGBA32F: return 16;
    case RowFmt::R8: return 1;
    case RowFmt::RG8: case RowFmt::R16F: case RowFmt::R16U: case RowFmt::B5G6R5:
    case RowFmt::BGR5A1: case RowFmt::ABGR4: return 2;
    case RowFmt::Unknown: return 0;
    default: return 4;
    }
}

void ConvertRow(RowFmt f, const uint8_t* src, uint8_t* dst, uint32_t width) {
    const uint32_t bpe = RowFmtBytes(f);
    if (f == RowFmt::BGRA8) {
        memcpy(dst, src, (size_t)width * 4);
        return;
    }
    if (f == RowFmt::RGBA8) {
        for (uint32_t x = 0; x < width; ++x) {
            dst[4 * x + 0] = src[4 * x + 2];
            dst[4 * x + 1] = src[4 * x + 1];
            dst[4 * x + 2] = src[4 * x + 0];
            dst[4 * x + 3] = src[4 * x + 3];
        }
        return;
    }
    for (uint32_t x = 0; x < width; ++x) {
        float c[4];
        uint32_t n;
        if (!DecodePixel(f, src + (size_t)x * bpe, c, &n)) {
            memset(dst + 4 * x, 0, 4);
            continue;
        }
        dst[4 * x + 0] = U8F(c[2]);
        dst[4 * x + 1] = U8F(c[1]);
        dst[4 * x + 2] = U8F(c[0]);
        dst[4 * x + 3] = U8F(c[3]);
    }
}

static RowFmt RowFmtFromVideoOut(uint32_t fmt) {
    switch (fmt) {
    case kVideoOutA8R8G8B8Srgb: return RowFmt::BGRA8;
    case kVideoOutA8B8G8R8Srgb: return RowFmt::RGBA8;
    case kVideoOutA2R10G10B10:
    case kVideoOutA2R10G10B10Srgb:
    case kVideoOutA2R10G10B10Bt2020Pq: return RowFmt::BGR10A2;
    case kVideoOutA16R16G16B16Float: return RowFmt::BGRA16F;
    default: return RowFmt::BGRA8;
    }
}

// The sRGB curve for the rows of a linear display buffer.
// shortcut: on 8-bit values, which bands dark gradients; the CPU only presents as a fallback.
void EncodeLinearVideoOut(uint32_t videoout_format, uint8_t* bgra, size_t pixels) {
    if (!IsLinearVideoOut(videoout_format)) return;
    static const std::array<uint8_t, 256> curve = [] {
        std::array<uint8_t, 256> t{};
        for (int i = 0; i < 256; ++i) {
            const float c = i / 255.f;
            t[i] = (uint8_t)lroundf(255.f * (c <= 0.0031308f ? 12.92f * c : 1.055f * powf(c, 1.f / 2.4f) - 0.055f));
        }
        return t;
    }();
    for (size_t i = 0; i < pixels * 4; ++i)
        if ((i & 3) != 3) bgra[i] = curve[bgra[i]];
}

bool ReadVideoOutBufferBGRA8(const uint8_t* mem_base, uint64_t mem_size, uint64_t address,
                             uint32_t width, uint32_t height, uint32_t pitch, bool tiled,
                             uint32_t videoout_format, uint8_t* out, uint32_t out_row_bytes) {
    if (!mem_base || !out || address == 0 || address >= mem_size || width == 0 || height == 0) return false;
    const RowFmt rf = RowFmtFromVideoOut(videoout_format);
    const uint32_t bpe = RowFmtBytes(rf);
    SurfaceDesc d;
    d.tile_mode = tiled ? TileMode::Display2DThin : TileMode::DisplayLinearAligned;
    d.bpp = bpe * 8;
    d.width = width;
    d.height = height;
    // shadPS4 ImageInfo(BufferAttributeGroup): tiled pitch = align(width, 128), linear = width
    d.pitch = tiled ? ((std::max(pitch, width) + 127) & ~127u) : std::max(pitch, width);
    SurfaceLayout l;
    if (!ComputeSurfaceLayout(d, &l)) return false;
    const uint64_t avail = mem_size - address;
    std::vector<uint8_t> lin((size_t)l.total_size);
    if (!DetileSurface(d, l, mem_base + address, (size_t)std::min<uint64_t>(avail, l.total_size),
                       lin.data(), lin.size(), 0, 1, true)) {
        return false;
    }
    const uint32_t row = l.LinearRowBytes(0, d.bpp);
    for (uint32_t y = 0; y < height; ++y) {
        ConvertRow(rf, lin.data() + (size_t)y * row, out + (size_t)y * out_row_bytes, width);
        EncodeLinearVideoOut(videoout_format, out + (size_t)y * out_row_bytes, width);
    }
    return true;
}


} // namespace ps4gnm

// CPU fallback for presentation: detile a VideoOut buffer into BGRA8 (tiling_mode 0 = tiled).
extern "C" int ps4_gnm_read_display_cpu(GuestContext *ctx, uint64_t addr, uint32_t width, uint32_t height,
                                        uint32_t pitch, uint32_t tiling_mode, uint32_t pixel_format,
                                        uint8_t *out_bgra) {
    if (!ctx || !out_bgra) return 0;
    return ps4gnm::ReadVideoOutBufferBGRA8(ctx->mem_base, ctx->mem_size, addr, width, height, pitch,
                                           tiling_mode == 0, pixel_format, out_bgra, width * 4) ? 1 : 0;
}
