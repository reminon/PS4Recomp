// SPDX-License-Identifier: GPL-2.0-or-later
// CPU readback of GNM surfaces, shared by the renderer backends: the Liverpool tiling (declared in
// ps4_gnm_resources.h) and the conversion of linear rows to BGRA8. Plain C++17, no GPU API.
#ifndef PS4_GNM_SURFACE_H
#define PS4_GNM_SURFACE_H

#include <stddef.h>
#include <stdint.h>

namespace ps4gnm {

enum class RowFmt {
    Unknown, RGBA8, BGRA8, RGB10A2, BGR10A2, RGBA16F, BGRA16F, RGBA16U, RG11B10F, RGBA32F, R8, RG8,
    R16F, R16U, R32F, B5G6R5, BGR5A1, ABGR4,
};

// Padded pitch, height and byte size of a linear aligned surface of one level (the layout of
// a linear render target).
void SizeLinearAligned(uint32_t pitch, uint32_t height, uint32_t bpp, uint32_t samples, uint32_t* op,
                       uint32_t* oh, uint64_t* osz);

// Bytes of one element of the row format; 0 for Unknown.
uint32_t RowFmtBytes(RowFmt f);
// Converts one row of `width` elements of format `f` to BGRA8.
void ConvertRow(RowFmt f, const uint8_t* src, uint8_t* dst, uint32_t width);
// The sRGB curve for the rows of a linear display buffer (VideoOut formats that hold linear values).
void EncodeLinearVideoOut(uint32_t videoout_format, uint8_t* bgra, size_t pixels);

} // namespace ps4gnm

#endif // PS4_GNM_SURFACE_H
