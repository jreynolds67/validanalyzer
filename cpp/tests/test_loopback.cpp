// In-app loopback (generator -> reader) tests.
//
// The reader gets nothing but LoopbackSource units, exactly as it would
// from a file or a card, and must recover the generator's deliberate
// offsets from the signal alone. Judged differentially (spec 8.2): two
// runs with different offsets must read back with that difference, so the
// decoder's own constant bias cancels. Then a live set_offsets() mid-run
// is not announced (as on a real wire) and must be re-measured from the
// signal through the reader's step reset.
//
//   test_loopback <docs/profiles dir>
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <cstdio>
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

struct Run {
    std::vector<double> headline;  // per channel, NaN if none
    std::vector<std::string> status;
    long long discontinuities = 0;
    std::optional<int> ring_turn;          // the clock ring's BLITS map, from video
    std::optional<double> ring_phase_s;
    long long frames = 0;                  // frames delivered
};

// Feed `frames` frames from `src` into a fresh analyzer. `at_frame`, if
// >= 0, calls `change` once that many frames have been delivered.
template <class Change>
static Run run(gen::LoopbackSource& src, const std::string& profile_path, long long frames,
               long long at_frame, Change change) {
    live::Config cfg;
    cfg.format = src.format();
    cfg.profile = profile::load(profile_path);
    live::Analyzer an(cfg);
    long long n = 0;
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) {
            an.push_frame(u.frame, u.t_s);
            if (++n == at_frame) change();
            if (n >= frames) break;
        } else if (u.kind == source::Unit::Kind::Audio) {
            an.push_audio(u.audio, u.channels, u.t_s);
        } else if (u.kind == source::Unit::Kind::Discontinuity) {
            an.discontinuity(u.text, u.t_s);
        }
        an.take_events();
        an.take_measurements();
    }
    an.flush();
    const auto s = an.snapshot();
    Run r;
    r.discontinuities = s.discontinuities;
    r.ring_turn = s.ring_turn;
    r.ring_phase_s = s.ring_phase_s;
    r.frames = n;
    for (const auto& c : s.channels) {
        r.headline.push_back(c.headline_ms.value_or(NAN));
        r.status.push_back(analysis::status_name(c.status));
    }
    return r;
}

static gen::GeneratorConfig config(double global_ms, int ch = 0, double ch_ms = 0) {
    gen::GeneratorConfig c;
    c.format = gen::find_format("720p59.94");
    c.audio.global_offset_ms = global_ms;
    if (ch) c.audio.channel_offset_ms[size_t(ch - 1)] = ch_ms;
    return c;
}

// Pump `x` until its pending change is on air, then check the next
// sequence of frames (luma and preview chroma) against a fresh source
// built from the same settings: reused clock frames must be exact.
static bool same_frame(const video::Frame& fa, const video::Frame& fb, long long n) {
    for (int r = 0; r < fa.height; ++r)
        if (std::memcmp(fa.data + r * fa.stride, fb.data + r * fb.stride, size_t(fa.width))) {
            int c = 0;
            while (fa.data[r * fa.stride + c] == fb.data[r * fb.stride + c]) ++c;
            std::printf("  luma differs: frame %lld after the change, row %d col %d (%d vs %d)\n", n, r, c,
                        fa.data[r * fa.stride + c], fb.data[r * fb.stride + c]);
            return false;
        }
    if (fa.has_color() != fb.has_color()) return false;
    if (fa.has_color())
        for (int r = 0; r < fa.chroma_height; ++r)
            if (std::memcmp(fa.cb + r * fa.chroma_stride, fb.cb + r * fb.chroma_stride, size_t(fa.chroma_width)) ||
                std::memcmp(fa.cr + r * fa.chroma_stride, fb.cr + r * fb.chroma_stride, size_t(fa.chroma_width))) {
                std::printf("  chroma differs: frame %lld after the change, row %d\n", n, r);
                return false;
            }
    return true;
}

// Pump `x` until its pending change is on air, then check the frame it
// went on air with and the next sequence of frames (luma and preview
// chroma) against a fresh source built from the same settings: reused
// clock frames must be exact, and the swap frame must not glitch.
static bool same_as_fresh(gen::LoopbackSource& x, const gen::LoopbackOptions& opt) {
    x.set_want_color(true);
    double t = -1;  // x's last frame time: y is brought to the same frame
    std::vector<std::uint8_t> sy, scb, scr;  // a copy of x's swap frame
    video::Frame swap;
    while (x.change_pending()) {
        const auto u = x.next();
        if (u.kind == source::Unit::Kind::End) return false;
        if (u.kind != source::Unit::Kind::Frame) continue;
        t = u.t_s;
        swap = u.frame;
        sy.assign(u.frame.data, u.frame.data + size_t(u.frame.stride) * u.frame.height);
        swap.data = sy.data();
        if (u.frame.has_color()) {
            const size_t n = size_t(u.frame.chroma_stride) * u.frame.chroma_height;
            scb.assign(u.frame.cb, u.frame.cb + n);
            scr.assign(u.frame.cr, u.frame.cr + n);
            swap.cb = scb.data();
            swap.cr = scr.data();
        }
    }
    gen::LoopbackSource y(x.settings(), opt);
    y.set_want_color(true);
    while (t >= 0) {
        const auto u = y.next();
        if (u.kind == source::Unit::Kind::Frame && u.t_s >= t - 1e-9) {
            if (!same_frame(swap, u.frame, 0)) return false;
            break;
        }
    }
    for (long long n = 0; n < 2 * 240 + 30;) {
        const auto a = x.next();
        auto b = y.next();
        while (b.kind != a.kind) b = y.next();  // both alternate frame, audio
        if (a.kind != source::Unit::Kind::Frame) continue;
        ++n;
        if (!same_frame(a.frame, b.frame, n)) return false;
    }
    return true;
}

static std::string test_font() {
    if (const char* f = std::getenv("VALID_TEST_FONT")) return f;
    for (const char* f : {"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/System/Library/Fonts/Supplemental/Arial.ttf",
                          "C:/Windows/Fonts/arial.ttf"})
        if (std::filesystem::exists(f)) return f;
    return {};
}

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: test_loopback <profiles dir>\n"); return 2; }
    const std::string prof = std::string(argv[1]) + "/valid8_720p5994.json";
    const long long frames = 60 + 7 * 240;  // lead-in + 7 cycles

    gen::LoopbackOptions opt;
    opt.realtime = false;
    // A fixed clock, so two sources draw the same QR beacon frame for frame.
    opt.utc_now = [] { return std::int64_t{1797310000000000000}; };

    // Source contract: the reader-facing format and class, nothing more.
    gen::LoopbackSource a(config(-7.3), opt);
    CHECK(std::string(a.source_class()) == "generator");
    CHECK(a.format().width == 1280 && a.format().height == 720 && a.format().audio_channels == 16);
    CHECK(a.describe().find("7.3") == std::string::npos);  // no offsets leak into describe()

    const Run ra = run(a, prof, frames, -1, [] {});
    gen::LoopbackSource b(config(12.5, 5, 20.0), opt);
    const Run rb = run(b, prof, frames, -1, [] {});

    CHECK(ra.headline.size() == 16 && rb.headline.size() == 16);
    for (size_t i = 0; i < ra.headline.size() && i < rb.headline.size(); ++i) {
        const double want = (i == 4) ? 39.8 : 19.8;
        const double d = rb.headline[i] - ra.headline[i];
        std::printf("  ch %2zu  A %+8.4f  B %+8.4f  delta %+8.4f (want %+5.1f)  %s/%s\n", i + 1, ra.headline[i],
                    rb.headline[i], d, want, ra.status[i].c_str(), rb.status[i].c_str());
        CHECK(std::abs(d - want) < 0.1);
        CHECK(ra.status[i] == "LOCKED" && rb.status[i] == "LOCKED");
    }

    // The clock ring's BLITS map, read back from the picture alone: the
    // generator's first epoch (frame 60) starts turn 1, so the last frame's
    // place in the 720-frame map is known.
    for (const Run* r : {&ra, &rb}) {
        const double want = double((r->frames - 1 - 60) % 720) * 1001.0 / 60000.0;
        const double got = r->ring_phase_s.value_or(NAN);
        double d = std::fmod(got - want + 6.006 + 12.012, 12.012) - 6.006;
        std::printf("  ring: turn %d, phase %.3f s (want %.3f s)\n", r->ring_turn.value_or(0), got, want);
        CHECK(r->ring_turn && std::abs(d) < 0.1);
        CHECK(r->ring_turn && *r->ring_turn == 1 + int(std::floor(got / 4.004)));
    }

    // A plain band (no map) reads as no ring, not as a wrong turn.
    {
        auto cfg = config(0.0);
        cfg.clock.circle = gen::CircleMode::Blank;
        gen::LoopbackSource p(cfg, opt);
        const Run rp = run(p, prof, 60 + 4 * 240, -1, [] {});
        CHECK(!rp.ring_turn);
    }

    // Circle modes. The hand is the same in GLITS and Blank, so the reader
    // times them as it does BLITS (and GLITS is not mistaken for a BLITS
    // turn). Bounce and Off draw no hand: no video timing, so nothing locks.
    for (auto mode : {gen::CircleMode::Glits, gen::CircleMode::Blank}) {
        auto cfg = config(-7.3);
        cfg.clock.circle = mode;
        gen::LoopbackSource p(cfg, opt);
        const Run rp = run(p, prof, frames, -1, [] {});
        CHECK(!rp.ring_turn);
        for (size_t i = 0; i < rp.headline.size() && i < ra.headline.size(); ++i) {
            const double d = rp.headline[i] - ra.headline[i];
            if (std::abs(d) >= 0.05 || rp.status[i] != "LOCKED")
                std::printf("  circle %s ch %2zu: %+8.4f vs BLITS %+8.4f %s\n", gen::circle_mode_name(mode), i + 1,
                            rp.headline[i], ra.headline[i], rp.status[i].c_str());
            CHECK(std::abs(d) < 0.05);
            CHECK(rp.status[i] == "LOCKED");
        }
    }
    for (auto mode : {gen::CircleMode::Bounce, gen::CircleMode::Off}) {
        auto cfg = config(-7.3);
        cfg.clock.circle = mode;
        gen::LoopbackSource p(cfg, opt);
        const Run rp = run(p, prof, 60 + 4 * 240, -1, [] {});
        int locked = 0;
        for (const auto& s : rp.status) locked += s == "LOCKED";
        std::printf("  circle %s: %d locked, first status %s\n", gen::circle_mode_name(mode), locked,
                    rp.status.empty() ? "-" : rp.status[0].c_str());
        CHECK(locked == 0);
    }
    // A live set_picture() goes on air like any other change.
    {
        gen::LoopbackSource p(config(0.0), opt);
        p.set_picture(gen::CircleMode::Bounce, false);
        // The new frames build off-air, on low-priority threads; it goes on air
        // at the next swap after that. So it is waited for by the clock: on a
        // busy machine many cycles pulled at full speed go by before.
        const auto until = std::chrono::steady_clock::now() + std::chrono::minutes(2);
        while ((p.change_pending() || p.settings().clock.circle != gen::CircleMode::Bounce) && std::chrono::steady_clock::now() < until)
            if (p.next().kind == source::Unit::Kind::Frame) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CHECK(p.settings().clock.circle == gen::CircleMode::Bounce && !p.settings().edge_markers);
        CHECK(!p.change_pending());
    }

    // Live change: start at -7.3 ms, key in +15 ms after two cycles. The
    // source swaps just before the next epoch without telling the reader, which
    // finds the step from the signal (step reset).
    gen::LoopbackSource c(config(-7.3), opt);
    std::array<double, gen::kChannels> none{};
    const Run rc = run(c, prof, 60 + 10 * 240, 60 + 2 * 240, [&] { c.set_offsets(15.0, none); });
    CHECK(rc.discontinuities == 0);  // the reader is not told; it finds the step
    CHECK(std::abs(c.settings().audio.global_offset_ms - 15.0) < 1e-12);
    CHECK(!c.change_pending());
    for (size_t i = 0; i < rc.headline.size(); ++i) {
        const double d = rc.headline[i] - ra.headline[i];
        if (std::abs(d - 22.3) >= 0.1 || rc.status[i] != "LOCKED")
            std::printf("  live change ch %2zu: delta %+8.4f (want +22.3) %s\n", i + 1, d, rc.status[i].c_str());
        CHECK(std::abs(d - 22.3) < 0.1);
        CHECK(rc.status[i] == "LOCKED");
    }

    // A live change keeps the pre-rendered clock frames when the clock and
    // the picture under it are unchanged (an offset change: building them
    // took seconds), and rebuilds them when not; either way the frames on
    // air are exactly what a fresh build of the new settings gives.
    {
        gen::LoopbackSource x(config(0.0), opt);
        std::array<double, gen::kChannels> ch{};
        ch[2] = 4.0;
        x.set_offsets(0.0, ch);
        CHECK(same_as_fresh(x, opt));
        CHECK(x.reused_builds() == 1);
    }
    if (const std::string font = test_font(); !font.empty()) {
        auto cfg = config(0.0);
        cfg.font_path = font;
        gen::LoopbackSource x(cfg, opt);
        std::array<double, gen::kChannels> ch{};
        ch[10] = -56.0;  // the OFFSETS ACTIVE burn-in appears, away from the clock
        x.set_offsets(0.0, ch);
        CHECK(same_as_fresh(x, opt));
        CHECK(x.reused_builds() == 1);
        // Text over the clock: its frames must be rendered again.
        gen::TextLine over;
        over.text = "OVER THE CLOCK";
        over.x = 0.40;
        over.y = 0.45;
        over.size = 0.08;
        x.set_text(font, {over}, false);
        CHECK(same_as_fresh(x, opt));
        CHECK(x.reused_builds() == 1);
    } else {
        std::printf("  (no font found: set VALID_TEST_FONT to check reuse with burn-in text)\n");
    }

    if (failures) { std::printf("%d check(s) failed\n", failures); return 1; }
    std::printf("all loopback tests passed\n");
    return 0;
}
