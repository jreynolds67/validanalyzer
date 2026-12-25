// 1080i out and in, without hardware (spec 6.6 step 6).
//
//  1. An interlaced frame shows two pictures of the 1080p generator at twice
//     the frame rate: the upper lines of one, the lower lines of the next.
//  2. The pre-rendered playout program is byte-identical to packing every
//     generator frame in full.
//  3. A field unpacks to its own lines, unmoved, and the mean of its
//     neighbours between them.
//  4. Generator -> mock card -> reader: two pictures a frame, half a frame
//     apart, and the offsets that the same generator reads in 1080p.
//  5. The default pre-roll fits the card's sound buffer.
//  6. An interlaced file, written and read back: the generator's fields, in
//     order (skipped without ffmpeg).
//  7. The in-app loopback, which cannot do interlaced, says so.
//
//   test_interlaced <docs/profiles dir>
#include "valid/decklink/capture.hpp"
#include "valid/decklink/mock.hpp"
#include "valid/decklink/playout.hpp"
#include "valid/decklink/v210.hpp"
#include "valid/gen/file_output.hpp"
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"
#include "valid/source.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace valid;

static int failures = 0;
#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            ++failures;                                                              \
        }                                                                            \
    } while (0)

static gen::GeneratorConfig config(const std::string& fmt, double global_ms = 0) {
    gen::GeneratorConfig c;
    c.format = gen::find_format(fmt);
    c.lead_in_frames = c.format.interlaced ? 30 : 60;   // the same second
    c.audio.global_offset_ms = global_ms;
    return c;
}

static void test_fields(const std::string& i, const std::string& p) {
    const gen::Generator gi(config(i)), gp(config(p));
    CHECK(gi.format().fields() == 2 && gp.format().fields() == 1);
    CHECK(gi.format().cycle_period_s() == gp.format().cycle_period_s());
    CHECK(gi.epoch_sample() == gp.epoch_sample());
    const int W = gi.format().width, H = gi.format().height;
    for (const int k : {0, 28, 29, 30, 31, 77, 149}) {   // the crosshair is around frames 30 and 150
        const gen::Frame f = gi.video_frame(k), a = gp.video_frame(2 * k), b = gp.video_frame(2 * k + 1);
        int bad = 0;
        for (int y = 0; y < H; ++y) {
            const gen::Frame& want = y % 2 ? b : a;
            bad += !std::equal(&f.y[size_t(y) * W], &f.y[size_t(y) * W] + W, &want.y[size_t(y) * W]);
            bad += !std::equal(&f.cb[size_t(y) * W / 2], &f.cb[size_t(y) * W / 2] + W / 2, &want.cb[size_t(y) * W / 2]);
            bad += !std::equal(&f.cr[size_t(y) * W / 2], &f.cr[size_t(y) * W / 2] + W / 2, &want.cr[size_t(y) * W / 2]);
        }
        if (bad) std::printf("  %s frame %d: %d line(s) differ\n", i.c_str(), k, bad);
        CHECK(bad == 0);
        CHECK(gi.samples_before_frame(k) == gp.samples_before_frame(2 * k));
    }
}

static void test_program(const std::string& fmt) {
    const auto cfg = config(fmt);
    auto p = decklink::GeneratorOutput::build(cfg);
    const gen::Generator g(cfg);
    const int W = cfg.format.width, H = cfg.format.height;
    const long rb = decklink::v210_row_bytes(W);
    std::vector<std::uint8_t> want(size_t(rb) * H), got;
    int bad = 0;
    for (int k = 0; k < cfg.format.frames_per_cycle + cfg.lead_in_frames; k += (k > 26 && k < 34) ? 1 : 5) {
        decklink::pack_rows(g.video_frame(k), 0, H, want.data(), rb);
        decklink::GeneratorOutput::frame_bytes(*p, k, got);
        bad += got != want;
    }
    if (bad) std::printf("  %s: %d frame(s) differ from a full pack\n", fmt.c_str(), bad);
    CHECK(bad == 0);
}

static void test_unpack() {
    std::mt19937 rng(11);
    const int w = 1920, h = 8;
    gen::Frame f(w, h);
    for (auto& v : f.y) v = std::uint16_t(64 + rng() % 877);
    for (auto& v : f.cb) v = std::uint16_t(64 + rng() % 897);
    for (auto& v : f.cr) v = std::uint16_t(64 + rng() % 897);
    const long rb = decklink::v210_row_bytes(w);
    std::vector<std::uint8_t> buf(size_t(rb) * h), whole(size_t(w) * h), one(whole.size());
    decklink::pack_rows(f, 0, h, buf.data(), rb);
    decklink::unpack_luma8(buf.data(), rb, w, h, whole.data());
    for (const int field : {0, 1}) {
        decklink::unpack_luma8(buf.data(), rb, w, h, one.data(), field);
        int bad = 0;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const auto at = [&](int yy) { return int(whole[size_t(yy) * w + x]); };
                const int up = y > 0 ? y - 1 : y + 1, down = y + 1 < h ? y + 1 : y - 1;
                bad += one[size_t(y) * w + x] != (y % 2 == field ? at(y) : (at(up) + at(down) + 1) / 2);
            }
        CHECK(bad == 0);
        // Chroma: this field's line of each pair.
        std::vector<std::uint8_t> cb(size_t(w) / 2 * h / 2), cr(cb.size());
        decklink::unpack_chroma420_8(buf.data(), rb, w, h, cb.data(), cr.data(), field);
        for (int cy = 0; cy < h / 2; ++cy)
            for (int cx = 0; cx < w / 2; ++cx) {
                bad += cb[size_t(cy) * w / 2 + cx] != gen::full8_from_c10_pair(2u * f.Cb(cx, 2 * cy + field));
                bad += cr[size_t(cy) * w / 2 + cx] != gen::full8_from_c10_pair(2u * f.Cr(cx, 2 * cy + field));
            }
        CHECK(bad == 0);
    }
}

struct Reading {
    std::vector<double> ms;
    int locked = 0;
};

// The generator out of the mock card, back in, and read.
static Reading read(const gen::GeneratorConfig& cfg, const std::string& profile_path, double seconds) {
    decklink::MockOptions mo;
    mo.realtime = false;
    auto card = std::make_shared<decklink::MockCard>(mo);
    decklink::CaptureOptions co;
    co.card = card;
    co.mode = cfg.format.name;
    co.block_when_full = true;
    decklink::DeckLinkSource src(co);
    decklink::PlayoutOptions po;
    po.card = card;
    po.preroll_frames = 8;
    decklink::GeneratorOutput out(cfg, po);

    const auto fmt = src.format();
    const double field_s = 1.0 / fmt.fps();
    CHECK(std::abs(fmt.fps() - cfg.format.fps() * cfg.format.fields()) < 1e-9);
    CHECK(fmt.progressive == !cfg.format.interlaced && fmt.by_field == cfg.format.interlaced);
    live::Config lc;
    lc.format = fmt;
    lc.profile = profile::load(profile_path);
    CHECK(profile::check(lc.profile, fmt).ok);
    live::Analyzer an(lc);
    double last = -1, first = -1;
    std::int64_t last_host = 0;
    int uneven = 0, notes = 0, run = 0, wrong_run = 0;
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) {
            if (first < 0) first = u.t_s;
            if (last >= 0 && std::abs(u.t_s - last - field_s) > 1e-6) ++uneven;
            if (cfg.format.interlaced && run == 1 && std::llabs(u.host_ns - last_host - std::llround(1e9 * field_s)) > 2) ++uneven;
            last = u.t_s;
            last_host = u.host_ns;
            ++run;
            an.push_frame(u.frame, u.t_s);
            if (u.t_s - first > seconds) break;
        } else if (u.kind == source::Unit::Kind::Audio) {
            wrong_run += run != cfg.format.fields();   // every picture of the frame before its sound
            run = 0;
            an.push_audio(u.audio, u.channels, u.t_s);
        } else {
            notes += first >= 0;   // before the first picture: the signal coming up
        }
        an.take_events();
        an.take_measurements();
    }
    an.flush();
    CHECK(uneven == 0 && notes == 0 && wrong_run == 0);
    Reading r;
    for (const auto& c : an.snapshot().channels) {
        r.ms.push_back(c.headline_ms.value_or(NAN));
        r.locked += c.status == analysis::Status::Locked;
    }
    return r;
}

// The default pre-roll fits the card's sound buffer (one second, in the mock
// too) at every frame rate, before playback starts and while it runs.
static void test_preroll(const std::string& fmt) {
    decklink::PlayoutOptions po;
    po.card = std::make_shared<decklink::MockCard>(decklink::MockOptions{});
    try {
        decklink::GeneratorOutput out(config(fmt), po);
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        const auto s = out.stats();
        if (!s.error.empty()) std::printf("  %s: %s\n", fmt.c_str(), s.error.c_str());
        CHECK(s.error.empty() && s.displayed > 0);
        CHECK(double(s.scheduled - s.displayed - s.late - s.dropped) <= 0.5 * gen::find_format(fmt).fps());
    } catch (const std::exception& e) {
        std::printf("  %s: %s\n", fmt.c_str(), e.what());
        CHECK(!"the output starts");
    }
}

static void test_file(const std::string& i, const std::string& p) {
#ifdef _WIN32
    const char* probe = "ffmpeg -version > NUL 2>&1 && ffprobe -version > NUL 2>&1";
#else
    const char* probe = "ffmpeg -version > /dev/null 2>&1 && ffprobe -version > /dev/null 2>&1";
#endif
    if (std::system(probe) != 0) {
        std::printf("  %s file: skipped, no ffmpeg\n", i.c_str());
        return;
    }
    const int frames = 34;   // the crosshair is around frame 30
    const auto path = std::filesystem::temp_directory_path() / ("valid_test_interlaced_" + i + "_" + std::to_string(std::random_device{}()) + ".mov");
    gen::Generator gi(config(i));
    const gen::Generator gp(config(p));
    gen::FileOutputOptions o;
    o.path = path.string();
    o.frames = frames;
    o.progress = false;
    gen::write_file(gi, o);

    source::FileOptions fo;
    fo.path = path.string();
    int pictures = 0, bad_lines = 0, bad_times = 0, bad_order = 0, run = 0;
    long long compared = 0;
    {
        source::FileSource src(fo);
        const auto fmt = src.format();
        CHECK(!fmt.progressive && fmt.by_field && std::abs(fmt.fps() - gp.format().fps()) < 1e-9);
        for (;;) {
            const auto u = src.next();
            if (u.kind == source::Unit::Kind::End) break;
            if (u.kind == source::Unit::Kind::Audio) {
                bad_order += run != 2;
                run = 0;
            }
            if (u.kind != source::Unit::Kind::Frame) continue;
            ++run;
            bad_times += std::abs(u.t_s - pictures / fmt.fps()) > 1e-6;
            if (pictures >= 2 * frames) { ++pictures; continue; }
            const gen::Frame want = gp.video_frame(pictures);
            for (int y = pictures % 2; y < fmt.height; y += 2)
                for (int x = 0; x < fmt.width; ++x) {
                    // Grey only: ffmpeg 8 reads the luma of coloured areas
                    // differently, in progressive files as well.
                    const size_t c = size_t(y) * fmt.width / 2 + x / 2;
                    if (want.cb[c] != 512 || want.cr[c] != 512) continue;
                    ++compared;
                    const double v = (want.y[size_t(y) * fmt.width + x] - 64) * 255.0 / 876.0;
                    if (std::abs(u.frame.at(x, y) - std::clamp(v, 0.0, 255.0)) > 2.1) { ++bad_lines; break; }
                }
            ++pictures;
        }
    }
    std::error_code ec;
    std::filesystem::remove(path, ec);
    std::printf("  %s file: %d fields, %d line(s) differ\n", i.c_str(), pictures, bad_lines);
    CHECK(compared > 1'000'000);
    CHECK(pictures == 2 * frames && bad_lines == 0 && bad_times == 0 && bad_order == 0);
}

template <class F>
static bool refuses(F f) {
    try {
        f();
    } catch (const std::invalid_argument& e) {
        std::printf("  refused: %s\n", e.what());
        return true;
    }
    return false;
}

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: test_interlaced <profiles dir>\n"); return 2; }
    const std::string prof = std::string(argv[1]) + "/valid8_1080p5994.json";
    const std::string prof50 = std::string(argv[1]) + "/valid8_1080p50.json";

    test_fields("1080i59.94", "1080p59.94");
    test_fields("1080i50", "1080p50");
    test_program("1080i59.94");
    test_unpack();

    CHECK(!decklink::find_mode("1080i59.94").progressive && decklink::find_mode("1080i59.94").fps_num == 30000);
    CHECK(decklink::match_mode(1920, 1080, 30000, 1001, false)->name == "1080i59.94");
    CHECK(decklink::match_mode(1920, 1080, 30000, 1001, true)->name == "1080p29.97");

    for (const char* f : {"1080i59.94", "1080i50", "1080p59.94", "1080p29.97", "1080p23.98"}) test_preroll(f);

    test_file("1080i59.94", "1080p59.94");
    test_file("1080i50", "1080p50");

    // Read side by side: they share nothing. Both rates, against the same
    // generator as whole pictures; one with other sound timing.
    struct Case { const char* fmt; double ms; const std::string& profile; Reading r; };
    Case cases[] = {{"1080p59.94", -7.3, prof, {}}, {"1080i59.94", -7.3, prof, {}}, {"1080i59.94", 12.5, prof, {}},
                    {"1080p50", -7.3, prof50, {}},  {"1080i50", -7.3, prof50, {}}};
    std::vector<std::thread> readers;
    for (auto& c : cases) readers.emplace_back([&c] { c.r = read(config(c.fmt, c.ms), c.profile, 26); });
    for (auto& t : readers) t.join();
    for (const auto& c : cases) {
        const Case& whole = c.profile == prof ? cases[0] : cases[3];
        CHECK(c.r.locked == 16 && c.r.ms.size() == 16);
        double worst = 0;
        for (size_t ch = 0; ch < std::min(c.r.ms.size(), whole.r.ms.size()); ++ch) {
            const double off = c.r.ms[ch] - whole.r.ms[ch] - (c.ms - whole.ms);
            if (!(std::abs(off) <= std::abs(worst))) worst = off;
        }
        std::printf("  %-10s generator %+5.1f ms: %2d locked, ch 1 reads %+8.4f, at most %+.4f ms from %s\n", c.fmt, c.ms,
                    c.r.locked, c.r.ms.empty() ? NAN : c.r.ms[0], worst, whole.fmt);
        CHECK(std::abs(worst) < 0.05);
        CHECK(!c.r.ms.empty() && std::abs(c.r.ms[0] - c.ms) < 0.1);
    }

    CHECK(refuses([] { gen::LoopbackSource s(config("1080i59.94"), {}); }));

    std::printf(failures ? "%d FAILED\n" : "all ok\n", failures);
    return failures ? 1 : 0;
}
