// Preview JPEG encoder and downscaler (web UI, spec 9.2).
//
//   - the output decodes with an independent decoder (ffmpeg) to the same
//     size and close to the input (PSNR), including sizes that are not a
//     multiple of 8
//   - the area-average downscale keeps the aspect, averages exactly, and
//     1080p encodes fast enough for the preview thread
// The decode check is skipped (reported) if ffmpeg is not on PATH.

#include "valid/jpeg.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace valid;

namespace {

int failures = 0;
void expect(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}

std::vector<std::uint8_t> pattern(int w, int h) {
    std::vector<std::uint8_t> img(static_cast<std::size_t>(w) * h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            double v = 255.0 * x / std::max(1, w - 1) * 0.6 + 40.0 * std::sin(y * 0.05);
            const double dx = x - w * 0.5, dy = y - h * 0.5;
            if (dx * dx + dy * dy < (h * 0.3) * (h * 0.3)) v = 230;      // a disc
            if (std::abs(dx) < 2 && dy < 0 && dy > -h * 0.28) v = 10;     // a hand
            img[static_cast<std::size_t>(y) * w + x] = static_cast<std::uint8_t>(std::clamp(v + 20, 0.0, 255.0));
        }
    return img;
}

bool have_ffmpeg() { return std::system("ffmpeg -version > /dev/null 2>&1") == 0; }

// Decodes with ffmpeg; returns false if it fails or the size differs.
bool decode(const std::string& jpg, int w, int h, std::vector<std::uint8_t>& out) {
    const auto dir = std::filesystem::temp_directory_path();
    const auto in = dir / "valid_test_jpeg.jpg", raw = dir / "valid_test_jpeg.gray";
    { std::ofstream(in, std::ios::binary) << jpg; }
    std::filesystem::remove(raw);
    const std::string cmd = "ffmpeg -v error -y -i '" + in.string() + "' -f rawvideo -pix_fmt gray '" + raw.string() + "'";
    if (std::system(cmd.c_str()) != 0) return false;
    std::ifstream f(raw, std::ios::binary);
    out.assign(std::istreambuf_iterator<char>(f), {});
    return out.size() == static_cast<std::size_t>(w) * h;
}

double psnr(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    double se = 0;
    for (std::size_t i = 0; i < a.size(); ++i) se += (a[i] - b[i]) * double(a[i] - b[i]);
    const double mse = se / a.size();
    return mse == 0 ? 99 : 10 * std::log10(255.0 * 255.0 / mse);
}

}  // namespace

int main() {
    std::printf("encode / decode\n");
    const bool ff = have_ffmpeg();
    if (!ff) std::printf("  skip ffmpeg not on PATH: decode checks not run\n");
    for (const auto& [w, h, q, min_db] : std::vector<std::tuple<int, int, int, double>>{
             {640, 360, 70, 32}, {640, 360, 90, 38}, {101, 37, 70, 28}, {8, 8, 70, 24}}) {
        const auto img = pattern(w, h);
        const auto jpg = jpeg::encode_gray(img.data(), w, h, w, q);
        const bool markers = jpg.size() > 4 && static_cast<unsigned char>(jpg[0]) == 0xFF &&
                             static_cast<unsigned char>(jpg[1]) == 0xD8 &&
                             static_cast<unsigned char>(jpg[jpg.size() - 2]) == 0xFF &&
                             static_cast<unsigned char>(jpg[jpg.size() - 1]) == 0xD9;
        char m[160];
        if (!ff) {
            std::snprintf(m, sizeof m, "%dx%d q%d: SOI/EOI present (%zu bytes)", w, h, q, jpg.size());
            expect(markers, m);
            continue;
        }
        std::vector<std::uint8_t> dec;
        const bool ok = decode(jpg, w, h, dec);
        const double db = ok ? psnr(img, dec) : 0;
        std::snprintf(m, sizeof m, "%dx%d q%d decodes with ffmpeg, PSNR %.1f dB (>= %.0f), %zu bytes", w, h, q, db,
                      min_db, jpg.size());
        expect(markers && ok && db >= min_db, m);
    }

    std::printf("colour 4:2:0\n");
    for (const auto& [w, h, min_db] : std::vector<std::tuple<int, int, double>>{{640, 360, 30}, {101, 37, 26}, {17, 9, 22}}) {
        // Smooth colour (so 4:2:0 itself loses little), as full-range
        // BT.601 Y'CbCr; compared after decoding to RGB.
        std::vector<std::uint8_t> rgb(static_cast<std::size_t>(w) * h * 3), y(static_cast<std::size_t>(w) * h);
        const int cw = (w + 1) / 2, ch = (h + 1) / 2;
        std::vector<double> cbf(static_cast<std::size_t>(w) * h), crf(cbf.size());
        for (int yy = 0; yy < h; ++yy)
            for (int x = 0; x < w; ++x) {
                const double r = 128 + 100 * std::sin(x * 0.02), g = 128 + 90 * std::cos(yy * 0.03),
                             b = 128 + 80 * std::sin((x + yy) * 0.015);
                const std::size_t i = static_cast<std::size_t>(yy) * w + x;
                rgb[3 * i] = static_cast<std::uint8_t>(r);
                rgb[3 * i + 1] = static_cast<std::uint8_t>(g);
                rgb[3 * i + 2] = static_cast<std::uint8_t>(b);
                const double Y = 0.299 * rgb[3 * i] + 0.587 * rgb[3 * i + 1] + 0.114 * rgb[3 * i + 2];
                y[i] = static_cast<std::uint8_t>(std::lround(Y));
                cbf[i] = 128 + (rgb[3 * i + 2] - Y) / 1.772;
                crf[i] = 128 + (rgb[3 * i] - Y) / 1.402;
            }
        std::vector<std::uint8_t> cb(static_cast<std::size_t>(cw) * ch), cr(cb.size());
        for (int cy = 0; cy < ch; ++cy)
            for (int cx = 0; cx < cw; ++cx) {
                double sb = 0, sr = 0;
                int n = 0;
                for (int yy = 2 * cy; yy < std::min(h, 2 * cy + 2); ++yy)
                    for (int x = 2 * cx; x < std::min(w, 2 * cx + 2); ++x) {
                        sb += cbf[static_cast<std::size_t>(yy) * w + x];
                        sr += crf[static_cast<std::size_t>(yy) * w + x];
                        ++n;
                    }
                cb[static_cast<std::size_t>(cy) * cw + cx] = static_cast<std::uint8_t>(std::lround(sb / n));
                cr[static_cast<std::size_t>(cy) * cw + cx] = static_cast<std::uint8_t>(std::lround(sr / n));
            }
        const auto jpg = jpeg::encode_ycc420(y.data(), w, h, w, cb.data(), cr.data(), cw, 85);
        char m[160];
        if (!ff) {
            std::snprintf(m, sizeof m, "%dx%d colour: %zu bytes", w, h, jpg.size());
            expect(jpg.size() > 100, m);
            continue;
        }
        const auto dir = std::filesystem::temp_directory_path();
        const auto in = dir / "valid_test_jpeg_c.jpg", raw = dir / "valid_test_jpeg_c.rgb";
        { std::ofstream(in, std::ios::binary) << jpg; }
        std::filesystem::remove(raw);
        const std::string cmd = "ffmpeg -v error -y -i '" + in.string() + "' -f rawvideo -pix_fmt rgb24 '" + raw.string() + "'";
        std::vector<std::uint8_t> dec;
        if (std::system(cmd.c_str()) == 0) {
            std::ifstream f(raw, std::ios::binary);
            dec.assign(std::istreambuf_iterator<char>(f), {});
        }
        const bool ok = dec.size() == rgb.size();
        const double db = ok ? psnr(rgb, dec) : 0;
        std::snprintf(m, sizeof m, "%dx%d colour decodes with ffmpeg to RGB, PSNR %.1f dB (>= %.0f), %zu bytes", w, h, db,
                      min_db, jpg.size());
        expect(ok && db >= min_db, m);
    }
    {
        // BT.709 -> JFIF (BT.601): pure 75% red, green and blue in 709
        // Y'CbCr (full range) come out as the 601 values of the same RGB.
        struct C { double r, g, b; };
        bool ok = true;
        for (const C c : {C{191, 0, 0}, C{0, 191, 0}, C{0, 0, 191}, C{128, 128, 128}}) {
            const double y7 = 0.2126 * c.r + 0.7152 * c.g + 0.0722 * c.b;
            std::uint8_t Y[4], cb = static_cast<std::uint8_t>(std::lround(128 + (c.b - y7) / 1.8556)),
                               cr = static_cast<std::uint8_t>(std::lround(128 + (c.r - y7) / 1.5748));
            for (auto& v : Y) v = static_cast<std::uint8_t>(std::lround(y7));
            jpeg::bt709_to_jfif(Y, 2, 2, &cb, &cr);
            const double y6 = 0.299 * c.r + 0.587 * c.g + 0.114 * c.b;
            ok = ok && std::abs(Y[0] - y6) <= 1.5 && std::abs(cb - (128 + (c.b - y6) / 1.772)) <= 1.5 &&
                 std::abs(cr - (128 + (c.r - y6) / 1.402)) <= 1.5;
        }
        expect(ok, "BT.709 -> BT.601 matrix: 75% R, G, B and grey within 1 code");
        const std::uint8_t src[4] = {10, 20, 30, 40};
        const auto up = jpeg::resize_area(src, 2, 2, 2, 4, 3);
        expect(up.size() == 12 && up[0] == 10 && up[3] == 20 && up[11] == 40, "resize_area upsamples by repeating pixels");
    }

    std::printf("fast paths against the plain sums\n");
    {
        std::uint32_t seed = 1;
        auto rnd = [&] { return static_cast<std::uint8_t>((seed = seed * 1664525u + 1013904223u) >> 24); };
        auto noise = [&](int n) {
            std::vector<std::uint8_t> v(static_cast<std::size_t>(n));
            for (auto& b : v) b = rnd();
            return v;
        };

        // Every output pixel is the rounded mean of its box.
        struct S { int w, h, ow, oh; };
        bool ok = true;
        for (const S s : {S{1920, 1080, 1280, 720}, S{960, 540, 640, 360}, S{960, 1080, 640, 360}, S{33, 21, 22, 14},
                          S{1920, 1080, 640, 360}, S{721, 487, 500, 337}, S{40, 30, 60, 45}}) {
            const int stride = s.w + 5;
            const auto src = noise(stride * s.h);
            const auto got = jpeg::resize_area(src.data(), s.w, s.h, stride, s.ow, s.oh);
            for (int y = 0; ok && y < s.oh; ++y)
                for (int x = 0; ok && x < s.ow; ++x) {
                    const int x0 = x * s.w / s.ow, x1 = std::max(x0 + 1, (x + 1) * s.w / s.ow);
                    const int y0 = y * s.h / s.oh, y1 = std::max(y0 + 1, (y + 1) * s.h / s.oh);
                    int sum = 0;
                    for (int j = y0; j < y1; ++j)
                        for (int i = x0; i < x1; ++i) sum += src[static_cast<std::size_t>(j) * stride + i];
                    const int n = (x1 - x0) * (y1 - y0);
                    ok = got[static_cast<std::size_t>(y) * s.ow + x] == (sum + n / 2) / n;
                }
        }
        expect(ok, "resize_area: each output the mean of its box, 7 sizes of noise");

        // One wide picture converts exactly as its 2x2 blocks do one at a time.
        const int w = 1278, h = 6, cw = w / 2;
        auto y = noise(w * h), cb = noise(cw * h / 2), cr = noise(cw * h / 2);
        const auto y_in = y, cb_in = cb, cr_in = cr;
        jpeg::bt709_to_jfif(y.data(), w, h, cb.data(), cr.data());
        ok = true;
        for (int r = 0; r < h / 2; ++r)
            for (int c = 0; c < cw; ++c) {
                const std::size_t ci = static_cast<std::size_t>(r) * cw + c, yi = static_cast<std::size_t>(2 * r) * w + 2 * c;
                std::uint8_t q[4] = {y_in[yi], y_in[yi + 1], y_in[yi + w], y_in[yi + w + 1]}, b = cb_in[ci], v = cr_in[ci];
                jpeg::bt709_to_jfif(q, 2, 2, &b, &v);
                ok = ok && y[yi] == q[0] && y[yi + 1] == q[1] && y[yi + w] == q[2] && y[yi + w + 1] == q[3] && cb[ci] == b && cr[ci] == v;
            }
        expect(ok, "bt709_to_jfif: a wide picture equals its 2x2 blocks");
    }

    std::printf("downscale\n");
    {
        const int w = 1920, h = 1080;
        std::vector<std::uint8_t> img(static_cast<std::size_t>(w) * h);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) img[static_cast<std::size_t>(y) * w + x] = static_cast<std::uint8_t>((x / 3 + y / 3) % 256);
        int ow = 0, oh = 0;
        const auto s = jpeg::downscale(img.data(), w, h, w, 640, ow, oh);
        bool exact = ow == 640 && oh == 360;
        for (int y = 0; exact && y < oh; ++y)
            for (int x = 0; x < ow; ++x)
                if (s[static_cast<std::size_t>(y) * ow + x] != (x + y) % 256) { exact = false; break; }
        expect(exact, "1920x1080 -> 640x360, each output the mean of its 3x3 block");
        int w2 = 0, h2 = 0;
        const auto same = jpeg::downscale(img.data(), 320, 200, w, 640, w2, h2);
        expect(w2 == 320 && h2 == 200 && same[199 * 320 + 319] == img[199 * w + 319], "narrower than the limit: copied");
        const int ww = 1280, hh = 720;
        std::vector<std::uint8_t> flat(static_cast<std::size_t>(ww) * hh, 77);
        const auto f = jpeg::downscale(flat.data(), ww, hh, ww, 500, w2, h2);
        bool all = true;
        for (auto v : f) all = all && v == 77;
        expect(w2 == 500 && h2 == 282 && all, "non-integer ratio: aspect kept (500x282), flat stays flat");

        const auto big = pattern(w, h);
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 10; ++i) {
            const auto sm = jpeg::downscale(big.data(), w, h, w, 640, ow, oh);
            (void)jpeg::encode_gray(sm.data(), ow, oh, ow, 70);
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 10;
        char m[96];
        std::snprintf(m, sizeof m, "1080p frame -> 640x360 JPEG in %.1f ms (< 20)", ms);
        expect(ms < 20, m);

        // Encode cost alone at preview sizes (the server thread's share).
        auto bench = [&](int pw, bool color) {
            int bw = 0, bh = 0;
            const auto sm = jpeg::downscale(big.data(), w, h, w, pw, bw, bh);
            std::vector<std::uint8_t> c(static_cast<std::size_t>((bw + 1) / 2) * ((bh + 1) / 2), 120);
            const auto b0 = std::chrono::steady_clock::now();
            for (int i = 0; i < 20; ++i)
                (void)(color ? jpeg::encode_ycc420(sm.data(), bw, bh, bw, c.data(), c.data(), (bw + 1) / 2, 70)
                             : jpeg::encode_gray(sm.data(), bw, bh, bw, 70));
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - b0).count() / 20;
        };
        const double g640 = bench(640, false), c640 = bench(640, true), c1280 = bench(1280, true), c1920 = bench(1920, true);
        char mb[200];
        std::snprintf(mb, sizeof mb, "encode only: 640 grey %.2f ms, 640 colour %.2f ms, 1280 colour %.2f ms, 1920 colour %.2f ms (1920 < 60, loose: ctest -j load)",
                      g640, c640, c1280, c1920);
        expect(c1920 < 60, mb);
    }

    std::printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
