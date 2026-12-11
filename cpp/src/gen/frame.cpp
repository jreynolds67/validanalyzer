#include "valid/gen/frame.hpp"

#include <algorithm>
#include <cmath>

namespace valid::gen {

namespace {
uint16_t clamp10(double v) {
    // 0x000-0x003 and 0x3FC-0x3FF are reserved for SDI timing references.
    const long q = std::lround(v);
    return uint16_t(std::clamp<long>(q, 4, 1019));
}
}  // namespace

YCbCr10 rgb_to_ycbcr709(double r, double g, double b) {
    const double yl = 0.2126 * r + 0.7152 * g + 0.0722 * b;
    YCbCr10 c;
    c.y = 64.0 + 876.0 * yl;
    c.cb = 512.0 + 896.0 * (b - yl) / 1.8556;
    c.cr = 512.0 + 896.0 * (r - yl) / 1.5748;
    return c;
}

double y10_from_full8(double y8) { return 64.0 + y8 * (940.0 - 64.0) / 255.0; }

Frame::Frame(int w, int h)
    : width(w), height(h), y(size_t(w) * h, 64), cb(size_t(w / 2) * h, 512),
      cr(size_t(w / 2) * h, 512) {}

void Frame::append_planar_le(std::vector<uint8_t>& out) const {
    const size_t start = out.size();
    out.resize(start + 2 * (y.size() + cb.size() + cr.size()));
    uint8_t* p = out.data() + start;
    for (const auto* plane : {&y, &cb, &cr})
        for (uint16_t v : *plane) {
            *p++ = uint8_t(v & 0xFF);
            *p++ = uint8_t(v >> 8);
        }
}

Overlay::Overlay(int x0_, int y0_, int w, int h)
    : x0(x0_), y0(y0_), width(w), height(h), y(size_t(w) * h, 0.f),
      cb(size_t(w) * h, 512.f), cr(size_t(w) * h, 512.f), alpha(size_t(w) * h, 0.f) {}

void composite(Frame& f, const Overlay& ov) {
    for (int oy = 0; oy < ov.height; ++oy) {
        const int fy = ov.y0 + oy;
        if (fy < 0 || fy >= f.height) continue;
        for (int ox = 0; ox < ov.width; ++ox) {
            const int fx = ov.x0 + ox;
            if (fx < 0 || fx >= f.width) continue;
            const size_t i = ov.at(ox, oy);
            const float a = ov.alpha[i];
            if (a <= 0.f) continue;
            const double bg = f.Y(fx, fy);
            f.Y(fx, fy) = clamp10(bg * (1.0 - a) + ov.y[i] * a);
        }
        // Chroma, one 4:2:2 pair at a time.
        for (int ox = 0; ox < ov.width; ox += 2) {
            const int fx = ov.x0 + ox;  // even, since x0 is even
            if (fx < 0 || fx / 2 >= f.width / 2) continue;
            double asum = 0, cbsum = 0, crsum = 0;
            for (int k = 0; k < 2; ++k) {
                if (ox + k >= ov.width) continue;
                const size_t i = ov.at(ox + k, oy);
                asum += ov.alpha[i];
                cbsum += ov.alpha[i] * ov.cb[i];
                crsum += ov.alpha[i] * ov.cr[i];
            }
            if (asum <= 0) continue;
            const double a = asum / 2.0;
            const int cx = fx / 2;
            const double bcb = f.Cb(cx, fy), bcr = f.Cr(cx, fy);
            f.Cb(cx, fy) = clamp10(bcb * (1.0 - a) + (cbsum / asum) * a);
            f.Cr(cx, fy) = clamp10(bcr * (1.0 - a) + (crsum / asum) * a);
        }
    }
}

}  // namespace valid::gen
