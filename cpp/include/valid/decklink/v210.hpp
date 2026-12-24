// v210: 10-bit Y'CbCr 4:2:2 packed six pixels to four little-endian 32-bit
// words, rows padded to 48-pixel (128-byte) blocks. The pixel format the
// card captures and plays (bmdFormat10BitYUV).
#pragma once

#include "valid/gen/frame.hpp"

#include <cstdint>

namespace valid::decklink {

// Narrow-range 10-bit luma to the full-range 8-bit luma every source hands
// the reader. Identical to the in-app loopback's conversion and to
// FileSource's ffmpeg tv->pc scale, so all three sources agree.
inline std::uint8_t full8_from_y10(std::uint16_t y10) {
    const double v = (double(y10) - 64.0) * 255.0 / 876.0;
    const long r = v < 0 ? 0 : long(v + 0.5);
    return std::uint8_t(r > 255 ? 255 : r);
}

// Packs rows [y0, y1) of `f` into `out` (row y at out + y * row_bytes).
// Pixels past the frame width up to the 48-pixel block are black.
void pack_rows(const gen::Frame& f, int y0, int y1, std::uint8_t* out, long row_bytes);

// Packs only six-pixel groups [g0, g1) of rows [y0, y1). Row y, group g
// lands at out + (y - out_y0) * row_bytes + (g - out_g0) * 16, so a region
// can be packed into a buffer of just its own size.
void pack_region(const gen::Frame& f, int y0, int y1, int g0, int g1, std::uint8_t* out, long row_bytes,
                 int out_y0 = 0, int out_g0 = 0);

// Full-range 8-bit luma (width * height, tightly packed) from a v210 frame.
// field 0 (upper) or 1 (lower) of an interlaced frame: that field alone as a
// whole picture, its own lines where they are and the mean of the two around
// it for each line between, so nothing in it moves up or down.
void unpack_luma8(const std::uint8_t* v210, long row_bytes, int width, int height, std::uint8_t* out, int field = -1);

// Display chroma (the web preview's colour) from a v210 frame: full-range
// 8-bit 4:2:0 Cb and Cr planes, (width / 2) x ((height + 1) / 2), tightly
// packed, each sample the mean of a vertical 4:2:2 pair. Of one field: that
// field's line of the pair. Not on the measurement path.
void unpack_chroma420_8(const std::uint8_t* v210, long row_bytes, int width, int height, std::uint8_t* cb,
                        std::uint8_t* cr, int field = -1);

// 10-bit planes from a v210 frame (for tests and the recorder).
gen::Frame unpack(const std::uint8_t* v210, long row_bytes, int width, int height);

}  // namespace valid::decklink
