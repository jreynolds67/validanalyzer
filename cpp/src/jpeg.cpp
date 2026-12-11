#include "valid/jpeg.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace valid::jpeg {

namespace {

constexpr std::array<int, 64> kZigzag = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
    41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
    30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

// Annex K.1 luminance quantization (natural order).
constexpr std::array<int, 64> kLumaQ = {
    16, 11, 10, 16, 24,  40,  51,  61,  12, 12, 14, 19, 26,  58,  60,  55,
    14, 13, 16, 24, 40,  57,  69,  56,  14, 17, 22, 29, 51,  87,  80,  62,
    18, 22, 37, 56, 68,  109, 103, 77,  24, 35, 55, 64, 81,  104, 113, 92,
    49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99};

// Annex K.3 luminance Huffman tables.
constexpr std::array<std::uint8_t, 16> kDcBits = {0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0};
constexpr std::array<std::uint8_t, 12> kDcVals = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
constexpr std::array<std::uint8_t, 16> kAcBits = {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d};
constexpr std::array<std::uint8_t, 162> kAcVals = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
    0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
    0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
    0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa};

struct Code { std::uint16_t bits = 0; std::uint8_t len = 0; };

// Canonical codes (Annex C) indexed by symbol.
template <std::size_t N>
std::array<Code, 256> build_codes(const std::array<std::uint8_t, 16>& bits, const std::array<std::uint8_t, N>& vals) {
    std::array<Code, 256> t{};
    std::uint16_t code = 0;
    std::size_t k = 0;
    for (int len = 1; len <= 16; ++len) {
        for (int i = 0; i < bits[static_cast<std::size_t>(len - 1)]; ++i) t[vals[k++]] = {code++, static_cast<std::uint8_t>(len)};
        code = static_cast<std::uint16_t>(code << 1);
    }
    return t;
}

class BitWriter {
public:
    explicit BitWriter(std::string& out) : out_(out) {}
    void put(std::uint32_t bits, int len) {
        acc_ = (acc_ << len) | (bits & ((1u << len) - 1));
        n_ += len;
        while (n_ >= 8) {
            const auto b = static_cast<unsigned char>(acc_ >> (n_ - 8));
            out_ += static_cast<char>(b);
            if (b == 0xFF) out_ += '\0';  // byte stuffing
            n_ -= 8;
        }
        acc_ &= (1u << n_) - 1;
    }
    void flush() { if (n_ > 0) put(0x7F, 8 - n_); }  // pad with 1-bits
private:
    std::string& out_;
    std::uint32_t acc_ = 0;
    int n_ = 0;
};

int category(int v) {
    int a = v < 0 ? -v : v, n = 0;
    while (a) { ++n; a >>= 1; }
    return n;
}

void put16(std::string& s, int v) { s += static_cast<char>((v >> 8) & 0xFF); s += static_cast<char>(v & 0xFF); }

void marker(std::string& s, int m) { s += '\xFF'; s += static_cast<char>(m); }

template <std::size_t N>
void write_dht(std::string& s, int cls_id, const std::array<std::uint8_t, 16>& bits, const std::array<std::uint8_t, N>& vals) {
    marker(s, 0xC4);
    put16(s, static_cast<int>(2 + 1 + 16 + N));
    s += static_cast<char>(cls_id);
    for (auto b : bits) s += static_cast<char>(b);
    for (auto v : vals) s += static_cast<char>(v);
}

}  // namespace

std::string encode_gray(const std::uint8_t* data, int width, int height, std::ptrdiff_t stride, int quality) {
    static const auto dc_codes = build_codes(kDcBits, kDcVals);
    static const auto ac_codes = build_codes(kAcBits, kAcVals);
    // cos((2x+1) u pi / 16) * C(u) / 2
    static const auto basis = [] {
        std::array<float, 64> b{};
        for (int u = 0; u < 8; ++u)
            for (int x = 0; x < 8; ++x)
                b[static_cast<std::size_t>(u * 8 + x)] = static_cast<float>(
                    (u == 0 ? std::sqrt(0.5) : 1.0) * 0.5 * std::cos((2 * x + 1) * u * 3.14159265358979323846 / 16));
        return b;
    }();

    quality = std::clamp(quality, 1, 100);
    const int scale = quality < 50 ? 5000 / quality : 200 - 2 * quality;
    std::array<int, 64> q{};
    std::array<float, 64> inv_q{};
    for (std::size_t i = 0; i < 64; ++i) {
        q[i] = std::clamp((kLumaQ[i] * scale + 50) / 100, 1, 255);
        inv_q[i] = 1.0f / static_cast<float>(q[i]);
    }

    std::string s;
    s.reserve(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) / 6 + 1024);
    marker(s, 0xD8);
    marker(s, 0xE0);  // JFIF APP0
    put16(s, 16);
    s.append("JFIF\0", 5);
    s += '\x01'; s += '\x01'; s += '\0';
    put16(s, 1); put16(s, 1);
    s += '\0'; s += '\0';
    marker(s, 0xDB);
    put16(s, 67);
    s += '\0';
    for (int k = 0; k < 64; ++k) s += static_cast<char>(q[static_cast<std::size_t>(kZigzag[static_cast<std::size_t>(k)])]);
    marker(s, 0xC0);
    put16(s, 11);
    s += '\x08';
    put16(s, height); put16(s, width);
    s += '\x01'; s += '\x01'; s += '\x11'; s += '\0';
    write_dht(s, 0x00, kDcBits, kDcVals);
    write_dht(s, 0x10, kAcBits, kAcVals);
    marker(s, 0xDA);
    put16(s, 8);
    s += '\x01'; s += '\x01'; s += '\0'; s += '\0'; s += '\x3F'; s += '\0';

    BitWriter bw(s);
    int prev_dc = 0;
    float blk[64], tmp[64];
    int coef[64];
    for (int by = 0; by < height; by += 8) {
        for (int bx = 0; bx < width; bx += 8) {
            for (int y = 0; y < 8; ++y) {
                const int sy = std::min(by + y, height - 1);
                const std::uint8_t* row = data + sy * stride;
                for (int x = 0; x < 8; ++x) blk[y * 8 + x] = static_cast<float>(row[std::min(bx + x, width - 1)]) - 128.0f;
            }
            // Separable 2-D DCT-II: rows, then columns.
            for (int y = 0; y < 8; ++y)
                for (int u = 0; u < 8; ++u) {
                    float a = 0;
                    for (int x = 0; x < 8; ++x) a += blk[y * 8 + x] * basis[static_cast<std::size_t>(u * 8 + x)];
                    tmp[y * 8 + u] = a;
                }
            for (int u = 0; u < 8; ++u)
                for (int v = 0; v < 8; ++v) {
                    float a = 0;
                    for (int y = 0; y < 8; ++y) a += tmp[y * 8 + u] * basis[static_cast<std::size_t>(v * 8 + y)];
                    const std::size_t i = static_cast<std::size_t>(v * 8 + u);
                    coef[i] = static_cast<int>(std::lround(a * inv_q[i]));
                }
            // DC
            const int diff = coef[0] - prev_dc;
            prev_dc = coef[0];
            const int dcat = category(diff);
            bw.put(dc_codes[static_cast<std::size_t>(dcat)].bits, dc_codes[static_cast<std::size_t>(dcat)].len);
            if (dcat) bw.put(static_cast<std::uint32_t>(diff < 0 ? diff - 1 : diff), dcat);
            // AC
            int run = 0;
            for (int k = 1; k < 64; ++k) {
                const int v = coef[kZigzag[static_cast<std::size_t>(k)]];
                if (v == 0) { ++run; continue; }
                while (run > 15) { bw.put(ac_codes[0xF0].bits, ac_codes[0xF0].len); run -= 16; }
                const int cat = category(v);
                const auto sym = static_cast<std::size_t>((run << 4) | cat);
                bw.put(ac_codes[sym].bits, ac_codes[sym].len);
                bw.put(static_cast<std::uint32_t>(v < 0 ? v - 1 : v), cat);
                run = 0;
            }
            if (run) bw.put(ac_codes[0x00].bits, ac_codes[0x00].len);
        }
    }
    bw.flush();
    marker(s, 0xD9);
    return s;
}

std::vector<std::uint8_t> downscale(const std::uint8_t* data, int width, int height, std::ptrdiff_t stride,
                                   int max_width, int& ow, int& oh) {
    if (max_width <= 0 || width <= max_width) {
        ow = width;
        oh = height;
        std::vector<std::uint8_t> out(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
        for (int y = 0; y < height; ++y) std::copy_n(data + y * stride, width, out.data() + static_cast<std::size_t>(y) * width);
        return out;
    }
    ow = max_width;
    oh = std::max(2, static_cast<int>(std::lround(static_cast<double>(height) * ow / width / 2.0)) * 2);
    std::vector<std::uint8_t> out(static_cast<std::size_t>(ow) * static_cast<std::size_t>(oh));
    std::vector<int> x0(static_cast<std::size_t>(ow) + 1);
    for (int x = 0; x <= ow; ++x) x0[static_cast<std::size_t>(x)] = static_cast<int>(static_cast<long long>(x) * width / ow);
    std::vector<std::uint32_t> acc(static_cast<std::size_t>(ow));
    for (int y = 0; y < oh; ++y) {
        const int y0 = static_cast<int>(static_cast<long long>(y) * height / oh);
        const int y1 = std::max(y0 + 1, static_cast<int>(static_cast<long long>(y + 1) * height / oh));
        std::fill(acc.begin(), acc.end(), 0u);
        for (int sy = y0; sy < y1; ++sy) {
            const std::uint8_t* row = data + sy * stride;
            for (int x = 0; x < ow; ++x) {
                std::uint32_t a = 0;
                for (int sx = x0[static_cast<std::size_t>(x)]; sx < x0[static_cast<std::size_t>(x) + 1]; ++sx) a += row[sx];
                acc[static_cast<std::size_t>(x)] += a;
            }
        }
        for (int x = 0; x < ow; ++x) {
            const auto n = static_cast<std::uint32_t>((x0[static_cast<std::size_t>(x) + 1] - x0[static_cast<std::size_t>(x)]) * (y1 - y0));
            out[static_cast<std::size_t>(y) * ow + x] = static_cast<std::uint8_t>((acc[static_cast<std::size_t>(x)] + n / 2) / n);
        }
    }
    return out;
}

}  // namespace valid::jpeg
