// Phone app and generator QR codes (QR Notes.md, parts 2 and 3).
//
//   test_qr               the notes' test vectors decode to the values the
//                         notes give and scramble back to the same bytes; a
//                         generator-style message builds and parses; codes
//                         drawn into a 1080p picture (clean, blurred and
//                         noisy, downscaled, mirrored, two at once) are found
//                         and read back exactly.
//   test_qr --logs <dir>  every code in the QR Reader capture logs parses,
//                         rebuilds to the same bytes, and its time matches
//                         the time the log recorded. Exit 77 if <dir> is
//                         missing (the logs hold real device IDs and stay
//                         out of the repo).
#include "valid/qr.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

using namespace valid;
using qr::Bytes;

namespace {

int failures = 0;
void expect(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}

Bytes unhex(const std::string& s) {
    Bytes b;
    for (std::size_t i = 0; i + 1 < s.size(); i += 2) b.push_back(static_cast<std::uint8_t>(std::stoi(s.substr(i, 2), nullptr, 16)));
    return b;
}

// "2026-12-13T00:10:10.202482531Z" -> ns since 1970.
std::uint64_t iso_ns(const std::string& s) {
    int Y, M, D, h, m, sec;
    if (std::sscanf(s.c_str(), "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &m, &sec) != 6) return 0;
    // days_from_civil (H. Hinnant)
    Y -= M <= 2;
    const long era = (Y >= 0 ? Y : Y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(Y - era * 400);
    const unsigned doy = (153 * (M + (M > 2 ? -3 : 9)) + 2) / 5 + D - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const long days = era * 146097 + static_cast<long>(doe) - 719468;
    std::uint64_t ns = static_cast<std::uint64_t>(((days * 24 + h) * 60 + m) * 60 + sec) * 1000000000ull;
    if (const auto dot = s.find('.'); dot != std::string::npos) {
        std::string frac;
        for (std::size_t i = dot + 1; i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])); ++i) frac += s[i];
        frac.resize(9, '0');
        ns += std::stoull(frac);
    }
    return ns;
}

bool rebuilds(const Bytes& raw, const qr::Message& m) {
    const std::size_t pad = m.is_phone() ? raw.size() : 0;
    return qr::build(m, raw[2], pad) == raw;
}

// ---- the notes' test vectors (part 2), iPhone 16 Pro, retired device ID --

struct Vector {
    const char* name;
    const char* hex;
};
const Vector kVectors[] = {
    {"synced", "474c133cbcd28bc96d4ec9b41405941e66c48e0506938f4d2786954710bbeb6af045221a07a0cbf159bf77ff0085ccf2f95f8c462332996f140a0521333a"},
    {"ntp off", "474c705fae5b6c1985bab3096918651721236a68133a76d8afc2b7d67b2d202cd3773bb5731a163c1cbed48d393a300c068362b1fbdeefd4ea7519aff47a"},
    {"no time", "474cb29dcf48c64c0cdd23c18d6abf7cbedfcce6f35a52caa66547ae47b3efe8b14680cb4c2608b3f84cad9215ac7b8ac5c1430281e352a977180c864302"},
    {"no timestamp", "474c3e11896bf4d5e309c934df656b2d41dd4d8fe8578be6739a4d05a1f3daed5509273098cce6731a8d6511ab763b3e1facd66b964b86c34221b3fafddd"},
    {"cycle 1", "474cc4ebf47659a0faa63d4e699851ab54cc26f3fdcd20391d9bb872298457345f3118876a35222691dbc5a68f61becbc663120927b0d8ecf6fb5e2f341a"},
    {"cycle 2", "474c9db2fbd20b090dfe911849ae2d0e7344a25b82e272b97f1c8e47008040a050a8d46ab5799f6c361baed748a4d2e9578844a2518b66b37abd7d1d2db5"},
    {"cycle 3", "474c537c9cc283cd6f4fea064988dcd1870e16342af9d94f84422133baddcdc5418362313bbedfcc66b37abd7d9dedd54987e070389cce67100804028163"},
    {"cycle 4", "474c341b8c4a47afde34f4096f9bc20922d549806795ca2f21150a7b4221b37abdfdddcdc54103a2510b2693ea7599ef54aa5589679048a45229b7f8fc7e"},
    {"tilt", "474c694681efa1af28c8b880e75f20abc7bcde68132a95e9d7c8e4f2799f6c361b2e1728148ac541836231bb7e3f3c1e8f64b2590f24924987e0f0783c1e"},
};

std::optional<qr::Message> vec(const char* name) {
    for (const auto& v : kVectors)
        if (std::string(v.name) == name) return qr::parse(unhex(v.hex));
    return std::nullopt;
}

void test_vectors() {
    std::printf("Test vectors (QR Notes part 2)\n");
    const std::array<std::uint8_t, 6> id{0x68, 0x73, 0x43, 0x9a, 0xb9, 0xb5};
    for (const auto& v : kVectors) {
        const Bytes raw = unhex(v.hex);
        const auto m = qr::parse(raw);
        expect(m.has_value(), std::string(v.name) + ": parses");
        if (!m) continue;
        expect(m->is_phone() && raw.size() == 62, std::string(v.name) + ": GL, 62 bytes");
        expect(m->header == std::array<std::uint8_t, 3>{0x01, 0x00, 0x0c}, std::string(v.name) + ": header 01 00 0c");
        expect(rebuilds(raw, *m), std::string(v.name) + ": scrambles back to the same bytes");
        expect(m->is_tilt_warning() == (std::string(v.name) == "tilt") && (m->is_tilt_warning() || m->device_id == id),
               std::string(v.name) + ": device ID");
    }

    // The step-by-step example: raw byte 3 is raw 2 ^ 0x2f (plain 0 is 01).
    const Bytes raw = unhex(kVectors[0].hex);
    expect(qr::descramble(raw)[0] == 0x01 && (raw[3] ^ raw[2]) == 0x2f, "raw 3 = raw 2 ^ 2f");

    if (auto m = vec("synced")) {
        const auto t = m->find(qr::field::kTime) ? qr::time_of(*m->find(qr::field::kTime)) : std::nullopt;
        expect(t && t->ns == 1797120398491801407ull && t->status == std::array<std::uint8_t, 2>{0xf1, 0x03} && t->phone_synced(),
               "synced: 1797120398491801407 ns, f1 03");
        const auto d = m->find(qr::field::kDevice) ? qr::device_of(*m->find(qr::field::kDevice)) : std::nullopt;
        expect(d && d->model == "iPhone17,1" && d->os_string() == "27.2.1" && d->software_string() == "1.2.16" &&
                   d->serial == 0xffff && d->week == 38 && d->year == 24,
               "synced: iPhone17,1, iOS 27.2.1, app 1.2.16, week 38 2024");
        expect(d && qr::device_field(*d) == *m->find(qr::field::kDevice), "field 03 rebuilds");
    }
    if (auto m = vec("ntp off")) {
        const auto t = qr::time_of(*m->find(qr::field::kTime));
        expect(t && t->ns == iso_ns("2026-12-13T00:10:10.202482531Z") && t->status == std::array<std::uint8_t, 2>{0x7f, 0x80} &&
                   !t->phone_synced(),
               "ntp off: 00:10:10.202482531, 7f 80, not synced");
    }
    if (auto m = vec("no time")) {
        const auto t = qr::time_of(*m->find(qr::field::kTime));
        expect(t && t->ns == 0 && !t->phone_synced(), "no time: 0, not synced");
    }
    if (auto m = vec("no timestamp")) {
        const auto* f9 = m->find(qr::field::kModel);
        const auto* fa = m->find(qr::field::kNetwork);
        expect(!m->find(qr::field::kTime) && f9 && f9->data == Bytes{0xdd, 0xab, 0xa9, 0, 0} && fa && fa->data == Bytes{0x02},
               "no timestamp: 09 dd ab a9 00 00, 0a 02");
    }
    auto types = [](const qr::Message& m) {
        std::vector<int> t;
        for (const auto& f : m.fields) t.push_back(f.type);
        return t;
    };
    if (auto m = vec("cycle 1")) expect(types(*m) == std::vector<int>{2, 3}, "cycle 1: fields 02, 03");
    if (auto m = vec("cycle 2")) expect(types(*m) == std::vector<int>{9, 10}, "cycle 2: fields 09, 0a");
    if (auto m = vec("cycle 3"))
        expect(types(*m) == std::vector<int>{6} && m->fields[0].data == Bytes{0x17, 0, 0x4c, 0x04, 0x17, 0, 0xb0, 0x04},
               "cycle 3: field 06 = 23, 1100, 23, 1200");
    if (auto m = vec("cycle 4")) {
        expect(types(*m) == std::vector<int>{4, 5}, "cycle 4: fields 04, 05");
        expect(qr::field04_number(m->fields[0]) == 30827u && m->fields[1].data == Bytes{0x6d, 0xed, 0x1e, 0x32, 0x55},
               "cycle 4: 04 number 30827, 05 6d ed 1e 32 55");
    }
    if (auto m = vec("tilt"))
        expect(m->is_tilt_warning() && types(*m) == std::vector<int>{4} && qr::field04_number(m->fields[0]) == 38200u,
               "tilt: all-ff ID, only 04 = 38200");

    // Corruption: any single flipped byte must fail the strict check or
    // change the message (there is no checksum, the padding is the check).
    int caught = 0, total = 0;
    for (std::size_t i = 3; i < raw.size(); ++i)
        for (int bit = 0; bit < 8; ++bit) {
            Bytes bad = raw;
            bad[i] ^= static_cast<std::uint8_t>(1 << bit);
            ++total;
            const auto m = qr::parse(bad);
            if (!m) ++caught;
        }
    std::printf("  ..   single-bit errors rejected by the padding check: %d of %d\n", caught, total);
    expect(caught > total * 9 / 10, "most single-bit errors are rejected");
    expect(!qr::parse(unhex("414c133c")) && !qr::parse(unhex(std::string("41") + (kVectors[0].hex + 2))), "wrong magic rejected");
}

void test_generator_message() {
    std::printf("Generator-style message (notes part 2, generator 2 message 2)\n");
    const Bytes plain = unhex(
        "01000c0200000000010317" "4d61746368426f7800000000" "010b011d021b100914"
        "0409" "0000000000ff00" "0907" "e100000000" "0a0301" "00");
    const Bytes raw = qr::scramble(plain, 0x5a, "MB");
    const auto m = qr::parse(raw);
    expect(m && m->magic == "MB", "MB parses");
    if (!m) return;
    expect(qr::descramble(raw) == plain, "descramble inverts scramble");
    expect(rebuilds(raw, *m), "rebuilds with a single trailing 00");
    const auto d = qr::device_of(*m->find(qr::field::kDevice));
    expect(d && d->model == qr::kGeneratorModel && d->os_string() == "1.11.1" && d->software_string() == "1.13.2" && d->serial == 4123 &&
               d->week == 9 && d->year == 20,
           "generator, firmware 1.11.1, software 1.13.2, serial 4123, week 9 2020");

    // Build one from scratch: time, next time, counter.
    qr::Message g;
    g.magic = "MB";
    g.device_id = {0x02, 0, 0, 0, 0, 0x01};
    g.fields.push_back(qr::time_field(qr::field::kTime, {1797310000123456789ull, {0x00, 0x01}}));
    g.fields.push_back({qr::field::kCounter, {3}});
    const Bytes out = qr::build(g, 0x11, 0);
    const auto back = qr::parse(out);
    expect(back && *back == g, "a built generator message parses back equal");
    const auto t = back ? qr::time_of(*back->find(qr::field::kTime)) : std::nullopt;
    expect(t && t->ns == 1797310000123456789ull, "its time survives");
}

// ---- pictures --------------------------------------------------------------

struct Image {
    int w, h;
    std::vector<std::uint8_t> px;
    std::uint8_t& at(int x, int y) { return px[static_cast<std::size_t>(y) * w + x]; }
};

// A VALID-like grey background with bars, and the code drawn at (x0, y0),
// `scale` px per module, 4-module white quiet zone (as Valid with QR.png).
Image background(int w, int h) {
    Image im{w, h, std::vector<std::uint8_t>(static_cast<std::size_t>(w) * h)};
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) im.at(x, y) = static_cast<std::uint8_t>(x < w / 8 ? 104 : 60 + 25 * ((x * 7 / w) % 7));
    return im;
}

void draw(Image& im, const qr::Symbol& s, int x0, int y0, int scale, int quiet = 1) {
    const int total = (s.size + 2 * quiet) * scale;
    for (int y = 0; y < total; ++y)
        for (int x = 0; x < total; ++x) {
            const int mx = x / scale - quiet, my = y / scale - quiet;
            const bool dark = mx >= 0 && my >= 0 && mx < s.size && my < s.size && s.at(mx, my);
            im.at(x0 + x, y0 + y) = dark ? 16 : 235;
        }
}

Image blur_noise(const Image& in, double sigma, unsigned seed) {
    Image out = in;
    std::mt19937 rng(seed);
    std::normal_distribution<double> n(0, sigma);
    for (int y = 1; y < in.h - 1; ++y)
        for (int x = 1; x < in.w - 1; ++x) {
            int s = 0;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) s += in.px[static_cast<std::size_t>(y + dy) * in.w + x + dx];
            out.at(x, y) = static_cast<std::uint8_t>(std::clamp(s / 9.0 + n(rng), 0.0, 255.0));
        }
    return out;
}

Image downscale(const Image& in, int w, int h) {
    Image out{w, h, std::vector<std::uint8_t>(static_cast<std::size_t>(w) * h)};
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const double sx = (x + 0.5) * in.w / w - 0.5, sy = (y + 0.5) * in.h / h - 0.5;
            const int ix = std::clamp(static_cast<int>(sx), 0, in.w - 2), iy = std::clamp(static_cast<int>(sy), 0, in.h - 2);
            const double fx = sx - ix, fy = sy - iy;
            auto p = [&](int a, int b) { return double(in.px[static_cast<std::size_t>(b) * in.w + a]); };
            out.at(x, y) = static_cast<std::uint8_t>(std::lround((p(ix, iy) * (1 - fx) + p(ix + 1, iy) * fx) * (1 - fy) +
                                                                 (p(ix, iy + 1) * (1 - fx) + p(ix + 1, iy + 1) * fx) * fy));
        }
    return out;
}

bool found_exactly(qr::Finder& f, Image& im, const std::vector<Bytes>& want) {
    const auto got = f.find(im.px.data(), im.w, im.h, im.w);
    if (got.size() != want.size()) return false;
    for (const auto& w : want)
        if (std::none_of(got.begin(), got.end(), [&](const qr::Found& g) { return g.payload == w; })) return false;
    return true;
}

void test_pictures() {
    std::printf("Drawing and finding codes\n");
    const Bytes phone = unhex(kVectors[0].hex);
    const auto sym = qr::encode(phone);
    expect(sym.version == 4 && sym.size == 33, "a 62-byte payload is version 4 (33 modules) at error correction M");

    qr::Finder finder;
    // Valid with QR.png: about 224 px square, top left, in the grey bar.
    Image im = background(1920, 1080);
    draw(im, sym, 10, 268, 6, 2);
    expect(found_exactly(finder, im, {phone}), "1080p, top left, clean");
    {
        const auto got = finder.find(im.px.data(), im.w, im.h, im.w);
        expect(!got.empty() && std::abs(got[0].cx() - (10 + 6 * 18.5)) < 8 && std::abs(got[0].cy() - (268 + 6 * 18.5)) < 8,
               "found where it was drawn");
    }
    Image soft = blur_noise(im, 6.0, 1);
    expect(found_exactly(finder, soft, {phone}), "blurred, noise sigma 6");
    Image small = downscale(im, 1280, 720);
    expect(found_exactly(finder, small, {phone}), "downscaled to 720p (4 px per module)");

    Image mirror = im;
    for (int y = 0; y < im.h; ++y) std::reverse(mirror.px.begin() + y * im.w, mirror.px.begin() + (y + 1) * im.w);
    expect(found_exactly(finder, mirror, {phone}), "mirrored");

    // Two sources in shot: a phone and a generator code.
    qr::Message g;
    g.magic = "MB";
    g.device_id = {0x02, 0, 0, 0, 0, 0x01};
    g.fields.push_back(qr::time_field(qr::field::kTime, {1797310000123456789ull, {0x00, 0x01}}));
    const Bytes mb = qr::build(g, 0x77, 0);
    Image two = background(1920, 1080);
    draw(two, sym, 10, 268, 6, 2);
    draw(two, qr::encode(mb), 1400, 500, 5, 2);
    expect(found_exactly(finder, two, {phone, mb}), "two codes in one picture");

    // Every vector draws and reads back.
    int ok = 0;
    for (const auto& v : kVectors) {
        Image p = background(1920, 1080);
        draw(p, qr::encode(unhex(v.hex)), 10, 268, 6, 2);
        ok += found_exactly(finder, p, {unhex(v.hex)});
    }
    expect(ok == static_cast<int>(std::size(kVectors)), "every test vector draws and reads back");

    Image none = background(1920, 1080);
    expect(finder.find(none.px.data(), none.w, none.h, none.w).empty(), "no code, nothing found");
}

int test_logs(const std::filesystem::path& dir) {
    if (!std::filesystem::is_directory(dir)) {
        std::printf("QR Reader logs not found at %s, skipped\n", dir.string().c_str());
        return 77;
    }
    std::printf("Capture logs in %s\n", dir.string().c_str());
    int codes = 0, bad_parse = 0, bad_rebuild = 0, timed = 0, bad_time = 0, gl = 0, mb = 0;
    for (const auto& e : std::filesystem::directory_iterator(dir)) {
        if (e.path().extension() != ".txt") continue;
        std::ifstream in(e.path());
        std::string line;
        while (std::getline(in, line)) {
            std::vector<std::string> col;
            std::size_t a = 0;
            for (std::size_t b; (b = line.find('\t', a)) != std::string::npos; a = b + 1) col.push_back(line.substr(a, b - a));
            col.push_back(line.substr(a));
            if (col.size() < 3 || col[2].rfind("hex:", 0) != 0) continue;
            const Bytes raw = unhex(col[2].substr(4));
            ++codes;
            const auto m = qr::parse(raw);
            if (!m) {
                ++bad_parse;
                continue;
            }
            (m->is_phone() ? gl : mb)++;
            if (!rebuilds(raw, *m)) ++bad_rebuild;
            if (col.size() >= 4 && !col[3].empty() && m->find(qr::field::kTime)) {
                ++timed;
                const auto t = qr::time_of(*m->find(qr::field::kTime));
                if (!t || t->ns != iso_ns(col[3])) ++bad_time;
            }
        }
    }
    std::printf("  ..   %d codes (%d GL, %d MB), %d with a logged time\n", codes, gl, mb, timed);
    expect(codes > 3000, "the logs hold over 3000 codes");
    expect(bad_parse == 0, "every logged code parses (" + std::to_string(bad_parse) + " failed)");
    expect(bad_rebuild == 0, "every logged code rebuilds to the same bytes (" + std::to_string(bad_rebuild) + " differ)");
    expect(timed > 500 && bad_time == 0, "every decoded time matches the log to the ns (" + std::to_string(bad_time) + " differ)");
    return failures ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::string(argv[1]) == "--logs") return test_logs(argv[2]);
    test_vectors();
    test_generator_message();
    test_pictures();
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
