// 10-bit Y'CbCr 4:2:2 frames and alpha overlays.
//
// Frames hold narrow-range 10-bit code values exactly as they go out on
// SDI (and into v210 / yuv422p10le). Overlays (clock, text) are rendered
// at 4:4:4 with coverage and composited onto a background; wherever an
// overlay's coverage is zero the background code values pass through
// untouched. That is what keeps the RP 198 checkfield bit-exact around
// the clock and idents.
#pragma once

#include <cstdint>
#include <vector>

namespace valid::gen {

struct YCbCr10 {
    double y = 64, cb = 512, cr = 512;
};

// BT.709 narrow-range 10-bit from non-linear R'G'B' in [0, 1].
YCbCr10 rgb_to_ycbcr709(double r, double g, double b);
// Narrow-range 10-bit luma from an 8-bit full-range figure, the unit every
// luma level in the spec and FINDINGS is quoted in.
double y10_from_full8(double y8);
// Narrow-range 10-bit chroma to full-range 8-bit (JFIF scaling, 128
// neutral), for display only: the web preview's colour. `twice` takes the
// sum of two code values (a vertical pair averaged for 4:2:0).
inline std::uint8_t full8_from_c10_pair(unsigned twice) {
    const double v = 128.0 + (double(twice) * 0.5 - 512.0) * 255.0 / 896.0;
    const long r = v < 0 ? 0 : long(v + 0.5);
    return std::uint8_t(r > 255 ? 255 : r);
}

struct Frame {
    int width = 0, height = 0;
    std::vector<uint16_t> y;   // width * height
    std::vector<uint16_t> cb;  // (width / 2) * height, co-sited with even luma
    std::vector<uint16_t> cr;

    Frame() = default;
    Frame(int w, int h);

    uint16_t& Y(int x, int yy) { return y[size_t(yy) * width + x]; }
    uint16_t Y(int x, int yy) const { return y[size_t(yy) * width + x]; }
    uint16_t& Cb(int cx, int yy) { return cb[size_t(yy) * (width / 2) + cx]; }
    uint16_t Cb(int cx, int yy) const { return cb[size_t(yy) * (width / 2) + cx]; }
    uint16_t& Cr(int cx, int yy) { return cr[size_t(yy) * (width / 2) + cx]; }
    uint16_t Cr(int cx, int yy) const { return cr[size_t(yy) * (width / 2) + cx]; }

    // yuv422p10le: Y plane, Cb plane, Cr plane, little-endian 16-bit words.
    void append_planar_le(std::vector<uint8_t>& out) const;
};

// A rectangular 4:4:4 overlay with per-pixel coverage in [0, 1].
// x0 must be even so chroma pairs line up with the frame's.
struct Overlay {
    int x0 = 0, y0 = 0, width = 0, height = 0;
    std::vector<float> y, cb, cr, alpha;

    Overlay() = default;
    Overlay(int x0_, int y0_, int w, int h);
    size_t at(int x, int yy) const { return size_t(yy) * width + x; }
};

// Composite `ov` over `frame` in place ("over" operator, coverage-weighted
// box chroma for each 4:2:2 pair). Pixels with zero coverage are not
// touched.
void composite(Frame& frame, const Overlay& ov);

}  // namespace valid::gen
