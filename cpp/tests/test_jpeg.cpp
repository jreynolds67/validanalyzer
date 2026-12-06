// Preview JPEG encoder and downscaler (web UI, spec 9.2).
//
//   - the output decodes with an independent decoder (ffmpeg) to the same
//     size and close to the input (PSNR), including sizes that are not a
//     multiple of 8
//   - the area-average downscale keeps the aspect, averages exactly, and
//     1080p encodes fast enough for the preview thread
// The decode check is skipped (reported) if ffmpeg is not on PATH.

#include "valid/jpeg.hpp"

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
    }

    std::printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
