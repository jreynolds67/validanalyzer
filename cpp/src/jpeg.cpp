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

// Annex K.1 chrominance quantization (natural order).
constexpr std::array<int, 64> kChromaQ = {
    17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99};

// Annex K.3 chrominance Huffman tables.
constexpr std::array<std::uint8_t, 16> kCDcBits = {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0};
constexpr std::array<std::uint8_t, 16> kCAcBits = {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77};
constexpr std::array<std::uint8_t, 162> kCAcVals = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
    0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
    0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
    0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
    0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
    0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa};

template <std::size_t N>
constexpr int count_codes(const std::array<std::uint8_t, N>& bits) {
    int n = 0;
    for (auto b : bits) n += b;
    return n;
}
static_assert(count_codes(kDcBits) == 12 && count_codes(kCDcBits) == 12);
static_assert(count_codes(kAcBits) == 162 && count_codes(kCAcBits) == 162);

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

// Arai-Agui-Nakajima 8-point forward DCT, in place on v[0], v[step], ...
// Outputs are scaled by aan_scale (folded into the quantizer below), so a
// block costs 80 multiplies instead of the 1024 of the direct form.
inline void aan_dct8(float* v, int step) {
    float* d[8];
    for (int i = 0; i < 8; ++i) d[i] = v + i * step;
    const float t0 = *d[0] + *d[7], t7 = *d[0] - *d[7], t1 = *d[1] + *d[6], t6 = *d[1] - *d[6];
    const float t2 = *d[2] + *d[5], t5 = *d[2] - *d[5], t3 = *d[3] + *d[4], t4 = *d[3] - *d[4];
    // Even part.
    const float e10 = t0 + t3, e13 = t0 - t3, e11 = t1 + t2, e12 = t1 - t2;
    *d[0] = e10 + e11;
    *d[4] = e10 - e11;
    const float z1 = (e12 + e13) * 0.707106781f;
    *d[2] = e13 + z1;
    *d[6] = e13 - z1;
    // Odd part.
    const float o10 = t4 + t5, o11 = t5 + t6, o12 = t6 + t7;
    const float z5 = (o10 - o12) * 0.382683433f;
    const float z2 = o10 * 0.541196100f + z5, z4 = o12 * 1.306562965f + z5, z3 = o11 * 0.707106781f;
    const float z11 = t7 + z3, z13 = t7 - z3;
    *d[5] = z13 + z2;
    *d[3] = z13 - z2;
    *d[1] = z11 + z4;
    *d[7] = z11 - z4;
}

// One component's quantizer and Huffman codes.
struct Table {
    std::array<int, 64> q{};          // natural order, as written to DQT
    std::array<float, 64> scale{};    // 1 / (q * AAN output scale), natural order
    const std::array<Code, 256>* dc = nullptr;
    const std::array<Code, 256>* ac = nullptr;
};

Table make_table(const std::array<int, 64>& base, int quality, const std::array<Code, 256>& dc,
                 const std::array<Code, 256>& ac) {
    static constexpr double kAan[8] = {1.0, 1.387039845, 1.306562965, 1.175875602,
                                       1.0, 0.785694958, 0.541196100, 0.275899379};
    quality = std::clamp(quality, 1, 100);
    const int s = quality < 50 ? 5000 / quality : 200 - 2 * quality;
    Table t;
    for (std::size_t i = 0; i < 64; ++i) {
        t.q[i] = std::clamp((base[i] * s + 50) / 100, 1, 255);
        t.scale[i] = static_cast<float>(1.0 / (t.q[i] * kAan[i / 8] * kAan[i % 8] * 8.0));
    }
    t.dc = &dc;
    t.ac = &ac;
    return t;
}

// Transforms, quantizes and entropy-codes one level-shifted 8x8 block.
void code_block(float* blk, const Table& t, int& prev_dc, BitWriter& bw) {
    for (int y = 0; y < 8; ++y) aan_dct8(blk + y * 8, 1);
    for (int x = 0; x < 8; ++x) aan_dct8(blk + x, 8);
    int coef[64];
    for (std::size_t i = 0; i < 64; ++i) {
        const float a = blk[i] * t.scale[i];
        coef[i] = static_cast<int>(a < 0 ? a - 0.5f : a + 0.5f);
    }
    const auto& dc = *t.dc;
    const auto& ac = *t.ac;
    const int diff = coef[0] - prev_dc;
    prev_dc = coef[0];
    const int dcat = category(diff);
    bw.put(dc[static_cast<std::size_t>(dcat)].bits, dc[static_cast<std::size_t>(dcat)].len);
    if (dcat) bw.put(static_cast<std::uint32_t>(diff < 0 ? diff - 1 : diff), dcat);
    int run = 0;
    for (int k = 1; k < 64; ++k) {
        const int v = coef[kZigzag[static_cast<std::size_t>(k)]];
        if (v == 0) { ++run; continue; }
        while (run > 15) { bw.put(ac[0xF0].bits, ac[0xF0].len); run -= 16; }
        const int cat = category(v);
        const auto sym = static_cast<std::size_t>((run << 4) | cat);
        bw.put(ac[sym].bits, ac[sym].len);
        bw.put(static_cast<std::uint32_t>(v < 0 ? v - 1 : v), cat);
        run = 0;
    }
    if (run) bw.put(ac[0x00].bits, ac[0x00].len);
}

// Loads an 8x8 block at (bx, by), replicating the last row/column past
// the edge, level-shifted to [-128, 127].
void load_block(const std::uint8_t* data, int width, int height, std::ptrdiff_t stride, int bx, int by, float* blk) {
    for (int y = 0; y < 8; ++y) {
        const std::uint8_t* row = data + std::min(by + y, height - 1) * stride;
        if (bx + 8 <= width)
            for (int x = 0; x < 8; ++x) blk[y * 8 + x] = static_cast<float>(row[bx + x]) - 128.0f;
        else
            for (int x = 0; x < 8; ++x) blk[y * 8 + x] = static_cast<float>(row[std::min(bx + x, width - 1)]) - 128.0f;
    }
}

const std::array<Code, 256>& luma_dc() { static const auto c = build_codes(kDcBits, kDcVals); return c; }
const std::array<Code, 256>& luma_ac() { static const auto c = build_codes(kAcBits, kAcVals); return c; }
const std::array<Code, 256>& chroma_dc() { static const auto c = build_codes(kCDcBits, kDcVals); return c; }
const std::array<Code, 256>& chroma_ac() { static const auto c = build_codes(kCAcBits, kCAcVals); return c; }

void write_dqt(std::string& s, int id, const Table& t) {
    marker(s, 0xDB);
    put16(s, 67);
    s += static_cast<char>(id);
    for (int k = 0; k < 64; ++k) s += static_cast<char>(t.q[static_cast<std::size_t>(kZigzag[static_cast<std::size_t>(k)])]);
}

void write_header(std::string& s) {
    marker(s, 0xD8);
    marker(s, 0xE0);  // JFIF APP0: full-range BT.601 Y'CbCr by definition
    put16(s, 16);
    s.append("JFIF\0", 5);
    s += '\x01'; s += '\x01'; s += '\0';
    put16(s, 1); put16(s, 1);
    s += '\0'; s += '\0';
}

}  // namespace

std::string encode_gray(const std::uint8_t* data, int width, int height, std::ptrdiff_t stride, int quality) {
    const Table t = make_table(kLumaQ, quality, luma_dc(), luma_ac());
    std::string s;
    s.reserve(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) / 6 + 1024);
    write_header(s);
    write_dqt(s, 0, t);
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
    float blk[64];
    for (int by = 0; by < height; by += 8)
        for (int bx = 0; bx < width; bx += 8) {
            load_block(data, width, height, stride, bx, by, blk);
            code_block(blk, t, prev_dc, bw);
        }
    bw.flush();
    marker(s, 0xD9);
    return s;
}

std::string encode_ycc420(const std::uint8_t* y, int width, int height, std::ptrdiff_t y_stride, const std::uint8_t* cb,
                          const std::uint8_t* cr, std::ptrdiff_t c_stride, int quality) {
    const Table ty = make_table(kLumaQ, quality, luma_dc(), luma_ac());
    const Table tc = make_table(kChromaQ, quality, chroma_dc(), chroma_ac());
    const int cw = (width + 1) / 2, ch = (height + 1) / 2;
    std::string s;
    s.reserve(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) / 5 + 2048);
    write_header(s);
    write_dqt(s, 0, ty);
    write_dqt(s, 1, tc);
    marker(s, 0xC0);
    put16(s, 17);
    s += '\x08';
    put16(s, height); put16(s, width);
    s += '\x03';
    s += '\x01'; s += '\x22'; s += '\0';  // Y: 2x2 sampling, table 0
    s += '\x02'; s += '\x11'; s += '\x01';  // Cb: 1x1, table 1
    s += '\x03'; s += '\x11'; s += '\x01';  // Cr
    write_dht(s, 0x00, kDcBits, kDcVals);
    write_dht(s, 0x10, kAcBits, kAcVals);
    write_dht(s, 0x01, kCDcBits, kDcVals);
    write_dht(s, 0x11, kCAcBits, kCAcVals);
    marker(s, 0xDA);
    put16(s, 12);
    s += '\x03';
    s += '\x01'; s += '\x00';
    s += '\x02'; s += '\x11';
    s += '\x03'; s += '\x11';
    s += '\0'; s += '\x3F'; s += '\0';

    BitWriter bw(s);
    int dc_y = 0, dc_cb = 0, dc_cr = 0;
    float blk[64];
    for (int my = 0; my < height; my += 16)
        for (int mx = 0; mx < width; mx += 16) {
            // A whole MCU is coded even past the edge (the decoder crops).
            for (int k = 0; k < 4; ++k) {
                load_block(y, width, height, y_stride, mx + (k & 1) * 8, my + (k >> 1) * 8, blk);
                code_block(blk, ty, dc_y, bw);
            }
            load_block(cb, cw, ch, c_stride, mx / 2, my / 2, blk);
            code_block(blk, tc, dc_cb, bw);
            load_block(cr, cw, ch, c_stride, mx / 2, my / 2, blk);
            code_block(blk, tc, dc_cr, bw);
        }
    bw.flush();
    marker(s, 0xD9);
    return s;
}

std::vector<std::uint8_t> resize_area(const std::uint8_t* data, int width, int height, std::ptrdiff_t stride, int ow,
                                      int oh) {
    std::vector<std::uint8_t> out(static_cast<std::size_t>(ow) * static_cast<std::size_t>(oh));
    if (ow == width && oh == height) {
        for (int y = 0; y < height; ++y) std::copy_n(data + y * stride, width, out.data() + static_cast<std::size_t>(y) * width);
        return out;
    }
    // Box edges. An output larger than the input (chroma that is already
    // subsampled) repeats source pixels: every box holds at least one.
    std::vector<int> x0(static_cast<std::size_t>(ow) + 1);
    for (int x = 0; x <= ow; ++x) x0[static_cast<std::size_t>(x)] = static_cast<int>(static_cast<long long>(x) * width / ow);
    std::vector<int> x1(static_cast<std::size_t>(ow));
    for (int x = 0; x < ow; ++x)
        x1[static_cast<std::size_t>(x)] = std::min(width, std::max(x0[static_cast<std::size_t>(x)] + 1, x0[static_cast<std::size_t>(x) + 1]));
    std::vector<std::uint32_t> acc(static_cast<std::size_t>(ow));
    for (int y = 0; y < oh; ++y) {
        const int y0 = static_cast<int>(static_cast<long long>(y) * height / oh);
        const int y1 = std::min(height, std::max(y0 + 1, static_cast<int>(static_cast<long long>(y + 1) * height / oh)));
        std::fill(acc.begin(), acc.end(), 0u);
        for (int sy = y0; sy < y1; ++sy) {
            const std::uint8_t* row = data + sy * stride;
            for (int x = 0; x < ow; ++x) {
                std::uint32_t a = 0;
                for (int sx = x0[static_cast<std::size_t>(x)]; sx < x1[static_cast<std::size_t>(x)]; ++sx) a += row[sx];
                acc[static_cast<std::size_t>(x)] += a;
            }
        }
        for (int x = 0; x < ow; ++x) {
            const auto n = static_cast<std::uint32_t>((x1[static_cast<std::size_t>(x)] - x0[static_cast<std::size_t>(x)]) * (y1 - y0));
            out[static_cast<std::size_t>(y) * ow + x] = static_cast<std::uint8_t>((acc[static_cast<std::size_t>(x)] + n / 2) / n);
        }
    }
    return out;
}

void bt709_to_jfif(std::uint8_t* y, int width, int height, std::uint8_t* cb, std::uint8_t* cr) {
    // M601 * inverse(M709) on (Y', Cb - 128, Cr - 128), fixed point / 4096.
    constexpr int kYb = 416, kYr = 803, kBb = 4054, kBr = -453, kRb = -297, kRr = 4028;
    const int cw = (width + 1) / 2, ch = (height + 1) / 2;
    auto clip = [](int v) { return static_cast<std::uint8_t>(v < 0 ? 0 : v > 255 ? 255 : v); };
    for (int cy = 0; cy < ch; ++cy)
        for (int cx = 0; cx < cw; ++cx) {
            const std::size_t ci = static_cast<std::size_t>(cy) * cw + cx;
            const int b = cb[ci] - 128, r = cr[ci] - 128;
            const int dy = kYb * b + kYr * r;
            for (int yy = 2 * cy; yy < std::min(2 * cy + 2, height); ++yy)
                for (int xx = 2 * cx; xx < std::min(2 * cx + 2, width); ++xx) {
                    std::uint8_t& p = y[static_cast<std::size_t>(yy) * width + xx];
                    p = clip(p + ((dy + 2048) >> 12));
                }
            cb[ci] = clip(128 + ((kBb * b + kBr * r + 2048) >> 12));
            cr[ci] = clip(128 + ((kRb * b + kRr * r + 2048) >> 12));
        }
}

void preview_size(int width, int height, int max_width, int& ow, int& oh) {
    if (max_width <= 0 || width <= max_width) {
        ow = width;
        oh = height;
        return;
    }
    ow = max_width;
    oh = std::max(2, static_cast<int>(std::lround(static_cast<double>(height) * ow / width / 2.0)) * 2);
}

std::vector<std::uint8_t> downscale(const std::uint8_t* data, int width, int height, std::ptrdiff_t stride,
                                   int max_width, int& ow, int& oh) {
    preview_size(width, height, max_width, ow, oh);
    return resize_area(data, width, height, stride, ow, oh);
}

}  // namespace valid::jpeg
