#include "valid/decklink/v210.hpp"

#include <algorithm>
#include <cstring>

namespace valid::decklink {

namespace {

inline void put32(std::uint8_t* p, std::uint32_t w) {
    p[0] = std::uint8_t(w);
    p[1] = std::uint8_t(w >> 8);
    p[2] = std::uint8_t(w >> 16);
    p[3] = std::uint8_t(w >> 24);
}

inline std::uint32_t get32(const std::uint8_t* p) {
    return std::uint32_t(p[0]) | std::uint32_t(p[1]) << 8 | std::uint32_t(p[2]) << 16 | std::uint32_t(p[3]) << 24;
}

inline std::uint32_t w3(unsigned a, unsigned b, unsigned c) {
    return (a & 0x3FF) | (b & 0x3FF) << 10 | (c & 0x3FF) << 20;
}

// One six-pixel group g of row y: words Cb0 Y0 Cr0 | Y1 Cb1 Y2 | Cr1 Y3 Cb2 | Y4 Cr2 Y5.
void pack_group(const gen::Frame& f, int y, int g, std::uint8_t* p) {
    unsigned Y[6], C[6];  // C: Cb0 Cr0 Cb1 Cr1 Cb2 Cr2
    for (int i = 0; i < 6; ++i) {
        const int x = g * 6 + i;
        Y[i] = x < f.width ? f.Y(x, y) : 64u;
    }
    for (int i = 0; i < 3; ++i) {
        const int cx = g * 3 + i;
        const bool in = cx < f.width / 2;
        C[2 * i] = in ? f.Cb(cx, y) : 512u;
        C[2 * i + 1] = in ? f.Cr(cx, y) : 512u;
    }
    put32(p + 0, w3(C[0], Y[0], C[1]));
    put32(p + 4, w3(Y[1], C[2], Y[2]));
    put32(p + 8, w3(C[3], Y[3], C[4]));
    put32(p + 12, w3(Y[4], C[5], Y[5]));
}

}  // namespace

void pack_region(const gen::Frame& f, int y0, int y1, int g0, int g1, std::uint8_t* out, long row_bytes,
                 int out_y0, int out_g0) {
    for (int y = y0; y < y1; ++y) {
        std::uint8_t* row = out + std::size_t(y - out_y0) * std::size_t(row_bytes);
        for (int g = g0; g < g1; ++g) pack_group(f, y, g, row + std::size_t(g - out_g0) * 16);
    }
}

void pack_rows(const gen::Frame& f, int y0, int y1, std::uint8_t* out, long row_bytes) {
    const int groups = int(row_bytes / 16);
    pack_region(f, y0, y1, 0, groups, out, row_bytes);
}

void unpack_luma8(const std::uint8_t* v210, long row_bytes, int width, int height, std::uint8_t* out, int field) {
    // 1024-entry table: the conversion is a pure function of the code value.
    static const auto lut = [] {
        struct T { std::uint8_t v[1024]; } t{};
        for (int i = 0; i < 1024; ++i) t.v[i] = full8_from_y10(std::uint16_t(i));
        return t;
    }();
    for (int y = std::max(field, 0); y < height; y += field < 0 ? 1 : 2) {
        const std::uint8_t* row = v210 + std::size_t(y) * std::size_t(row_bytes);
        std::uint8_t* o = out + std::size_t(y) * std::size_t(width);
        for (int x0 = 0; x0 < width; x0 += 6) {
            const std::uint8_t* p = row + std::size_t(x0 / 6) * 16;
            const std::uint32_t a = get32(p), b = get32(p + 4), c = get32(p + 8), d = get32(p + 12);
            const unsigned Y[6] = {(a >> 10) & 0x3FF, b & 0x3FF, (b >> 20) & 0x3FF,
                                   (c >> 10) & 0x3FF, d & 0x3FF, (d >> 20) & 0x3FF};
            const int n = width - x0 < 6 ? width - x0 : 6;
            for (int i = 0; i < n; ++i) o[x0 + i] = lut.v[Y[i]];
        }
    }
    if (field < 0) return;
    // The other field's lines.
    for (int y = 1 - field; y < height; y += 2) {
        std::uint8_t* o = out + std::size_t(y) * std::size_t(width);
        const std::uint8_t* above = y > 0 ? o - width : o + width;
        const std::uint8_t* below = y + 1 < height ? o + width : o - width;
        for (int x = 0; x < width; ++x) o[x] = std::uint8_t((above[x] + below[x] + 1) / 2);
    }
}

void unpack_chroma420_8(const std::uint8_t* v210, long row_bytes, int width, int height, std::uint8_t* cb,
                        std::uint8_t* cr, int field) {
    // 2047-entry table over the sum of a vertical pair.
    static const auto lut = [] {
        struct T { std::uint8_t v[2048]; } t{};
        for (unsigned i = 0; i < 2048; ++i) t.v[i] = gen::full8_from_c10_pair(i);
        return t;
    }();
    const int cw = width / 2, ch = (height + 1) / 2;
    for (int cy = 0; cy < ch; ++cy) {
        const std::uint8_t* r0 = v210 + std::size_t(2 * cy) * std::size_t(row_bytes);
        const std::uint8_t* r1 = 2 * cy + 1 < height ? r0 + row_bytes : r0;
        if (field == 0) r1 = r0;
        else if (field == 1) r0 = r1;
        std::uint8_t* ob = cb + std::size_t(cy) * std::size_t(cw);
        std::uint8_t* orr = cr + std::size_t(cy) * std::size_t(cw);
        for (int c0 = 0; c0 < cw; c0 += 3) {
            const std::size_t off = std::size_t(c0 / 3) * 16;
            const std::uint32_t a = get32(r0 + off), b = get32(r0 + off + 4), c = get32(r0 + off + 8), d = get32(r0 + off + 12);
            const std::uint32_t e = get32(r1 + off), f = get32(r1 + off + 4), g = get32(r1 + off + 8), h = get32(r1 + off + 12);
            const unsigned B[3] = {(a & 0x3FF) + (e & 0x3FF), ((b >> 10) & 0x3FF) + ((f >> 10) & 0x3FF),
                                   ((c >> 20) & 0x3FF) + ((g >> 20) & 0x3FF)};
            const unsigned R[3] = {((a >> 20) & 0x3FF) + ((e >> 20) & 0x3FF), (c & 0x3FF) + (g & 0x3FF),
                                   ((d >> 10) & 0x3FF) + ((h >> 10) & 0x3FF)};
            const int n = cw - c0 < 3 ? cw - c0 : 3;
            for (int i = 0; i < n; ++i) {
                ob[c0 + i] = lut.v[B[i]];
                orr[c0 + i] = lut.v[R[i]];
            }
        }
    }
}

gen::Frame unpack(const std::uint8_t* v210, long row_bytes, int width, int height) {
    gen::Frame f(width, height);
    for (int y = 0; y < height; ++y) {
        const std::uint8_t* row = v210 + std::size_t(y) * std::size_t(row_bytes);
        for (int x0 = 0; x0 < width; x0 += 6) {
            const std::uint8_t* p = row + std::size_t(x0 / 6) * 16;
            const std::uint32_t a = get32(p), b = get32(p + 4), c = get32(p + 8), d = get32(p + 12);
            const unsigned Y[6] = {(a >> 10) & 0x3FF, b & 0x3FF, (b >> 20) & 0x3FF,
                                   (c >> 10) & 0x3FF, d & 0x3FF, (d >> 20) & 0x3FF};
            const unsigned C[6] = {a & 0x3FF, (a >> 20) & 0x3FF, (b >> 10) & 0x3FF,
                                   c & 0x3FF, (c >> 20) & 0x3FF, (d >> 10) & 0x3FF};
            for (int i = 0; i < 6 && x0 + i < width; ++i) f.Y(x0 + i, y) = std::uint16_t(Y[i]);
            for (int i = 0; i < 3 && x0 / 2 + i < width / 2; ++i) {
                f.Cb(x0 / 2 + i, y) = std::uint16_t(C[2 * i]);
                f.Cr(x0 / 2 + i, y) = std::uint16_t(C[2 * i + 1]);
            }
        }
    }
    return f;
}

}  // namespace valid::decklink
