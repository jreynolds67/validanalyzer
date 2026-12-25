// Unit tests for the C++ generator. No framework: each CHECK prints and
// counts failures; the process exits non-zero if any failed.
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <numbers>
#include <stdexcept>
#include <string>
#include <vector>

#include "valid/blits_ring.hpp"
#include "valid/gen/audio.hpp"
#include "valid/gen/background.hpp"
#include "valid/gen/clock.hpp"
#include "valid/gen/format.hpp"
#include "valid/gen/generator.hpp"
#include "valid/gen/text.hpp"

using namespace valid::gen;

static int failures = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            ++failures;                                                      \
        }                                                                    \
    } while (0)

static void test_formats() {
    const auto f = find_format("720p59.94");
    CHECK(f.frames_per_cycle == 240);
    CHECK(f.samples_per_cycle() == 192192);
    CHECK(std::abs(f.degrees_per_frame() - 1.5) < 1e-12);
    const auto g = find_format("720p50");
    CHECK(g.frames_per_cycle == 200);
    CHECK(g.samples_per_cycle() == 192000);
    CHECK(find_format("1080p29.97").frames_per_cycle == 120);
    CHECK(find_format("1080p23.98").samples_per_cycle() == 192192);
    // 25 and 50 Hz work, but nobody can choose them.
    CHECK(offered_formats() == " 720p59.94 1080p59.94 1080p29.97 1080p23.98 1080p24 1080i59.94");
    for (const auto& a : all_formats()) {
        bool refused = false;
        try {
            CHECK(find_offered_format(a.name) == a);
        } catch (const std::invalid_argument&) {
            refused = true;
        }
        CHECK(refused == !a.offered());
    }
}

// BLITS per EBU Tech 3304: 13.4 s loop, idents L R C LFE Ls Rs at 0.8 s
// steps, a 1 kHz stereo section with four breaks on L, a 2 kHz phase check
// 6 dB down. VALID channels are untouched by a BLITS neighbour.
static void test_blits() {
    const auto fmt = find_format("1080p59.94");
    AudioConfig cfg;
    cfg.tone = tone_preset("blits");
    cfg.blits = BlitsVariant::Ebu13_4;
    CHECK(cfg.tone[6] == ToneRole::Valid);
    AudioSequence seq(fmt, cfg);
    const int fs = 48000;
    CHECK(seq.period(1) == 643200);
    CHECK(seq.period(7) == 192192);
    auto rms = [&](int ch, double t0, double t1) {
        const auto& b = seq.raw_cycle(ch);
        double acc = 0;
        const int64_t n0 = int64_t(t0 * fs), n1 = int64_t(t1 * fs);
        for (int64_t n = n0; n < n1; ++n) acc += b[n] * b[n];
        return std::sqrt(acc / double(n1 - n0));
    };
    auto crossings = [&](int ch, double t0, double t1) {
        const auto& b = seq.raw_cycle(ch);
        int z = 0;
        for (int64_t n = int64_t(t0 * fs) + 1; n < int64_t(t1 * fs); ++n)
            if ((b[n - 1] < 0) != (b[n] < 0)) ++z;
        return z;
    };
    const double a = std::pow(10.0, -20.0 / 20.0) / std::sqrt(2.0);
    const double hz[6] = {880, 880, 1320, 82.5, 660, 660};
    for (int i = 0; i < 6; ++i) {
        const int ch = i + 1;
        CHECK(std::abs(rms(ch, 0.8 * i + 0.01, 0.8 * i + 0.59) - a) < 0.02 * a);
        CHECK(rms(ch, 0.8 * i + 0.61, 0.8 * i + 0.79) == 0.0);
        // ~2 crossings per cycle over the middle 0.5 s.
        const double f = crossings(ch, 0.8 * i + 0.05, 0.8 * i + 0.55) / (2 * 0.5);
        CHECK(std::abs(f - hz[i]) < 3.0);
        // Section 3 on every channel: 2 kHz, 6 dB down; then silence.
        CHECK(std::abs(rms(ch, 10.3, 13.1) - a / 2) < 0.03 * a);
        CHECK(std::abs(crossings(ch, 10.5, 11.5) / 2.0 - 2000) < 3);
        CHECK(rms(ch, 13.21, 13.39) == 0.0);
    }
    // Section 2: R steady 4.8-9.9; L breaks 5.8-6.1, 6.4-6.7, 7.0-7.3,
    // 7.6-7.9; both silent 9.9-10.2; C..Rs silent throughout.
    CHECK(rms(2, 4.81, 9.89) > 0.98 * a);
    for (double t0 : {5.8, 6.4, 7.0, 7.6}) {
        CHECK(rms(1, t0 + 0.01, t0 + 0.29) == 0.0);
        CHECK(rms(1, t0 + 0.31, t0 + 0.59) > 0.95 * a);
    }
    CHECK(rms(1, 9.91, 10.19) == 0.0 && rms(2, 9.91, 10.19) == 0.0);
    for (int ch = 3; ch <= 6; ++ch) CHECK(rms(ch, 4.8, 10.2) == 0.0);
    // L and R 1 kHz are coherent (identical samples where both are on).
    CHECK(seq.raw_cycle(1)[int(5.5 * fs)] == seq.raw_cycle(2)[int(5.5 * fs)]);
    // Neighbouring VALID channel unchanged.
    AudioSequence plain(fmt, AudioConfig{});
    CHECK(seq.raw_cycle(7) == plain.raw_cycle(7));
    CHECK(parse_tone_role("lfe") == ToneRole::BlitsLFE);
    bool threw = false;
    try { parse_tone_role("X"); } catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw);
}

// The Hitomi 12 s BLITS the clock ring maps: exactly three VALID cycles,
// Tech 3304 sections 1 and 2 stretched by the cycle (x1.001 at 59.94), a
// 1.7 s 2 kHz section 10.1-11.8 s and 0.2 s silences either side.
static void test_blits_hitomi() {
    for (const char* name : {"1080p59.94", "1080p50"}) {
        const auto fmt = find_format(name);
        AudioConfig cfg;
        cfg.tone = tone_preset("blits");
        CHECK(cfg.blits == BlitsVariant::Hitomi12);  // the default
        AudioSequence seq(fmt, cfg);
        const int fs = 48000;
        const double k = double(fmt.samples_per_cycle(fs)) / (4.0 * fs);  // 1.001 or 1
        CHECK(seq.period(1) == 3 * fmt.samples_per_cycle(fs));
        CHECK(seq.period(7) == fmt.samples_per_cycle(fs));
        auto rms = [&](int ch, double t0, double t1) {
            const auto& b = seq.raw_cycle(ch);
            double acc = 0;
            const int64_t n0 = int64_t(t0 * k * fs), n1 = int64_t(t1 * k * fs);
            for (int64_t n = n0; n < n1; ++n) acc += b[n] * b[n];
            return std::sqrt(acc / double(n1 - n0));
        };
        const double a = std::pow(10.0, -20.0 / 20.0) / std::sqrt(2.0);
        for (int ch = 1; ch <= 6; ++ch) {
            const int i = ch - 1;
            CHECK(std::abs(rms(ch, 0.8 * i + 0.01, 0.8 * i + 0.59) - a) < 0.02 * a);
            CHECK(rms(ch, 0.8 * i + 0.61, 0.8 * i + 0.79) == 0.0);
            CHECK(rms(ch, 9.91, 10.09) == 0.0);
            CHECK(std::abs(rms(ch, 10.11, 11.79) - a / 2) < 0.03 * a);
            CHECK(rms(ch, 11.81, 11.99) == 0.0);
        }
        CHECK(rms(2, 4.81, 9.89) > 0.98 * a);
        for (double t0 : {5.8, 6.4, 7.0, 7.6}) {
            CHECK(rms(1, t0 + 0.01, t0 + 0.29) == 0.0);
            CHECK(rms(1, t0 + 0.31, t0 + 0.59) > 0.95 * a);
        }
    }
    CHECK(parse_blits_variant("EBU") == BlitsVariant::Ebu13_4);
    CHECK(parse_blits_variant("hitomi") == BlitsVariant::Hitomi12);
}

// The ring's block map: the turn order and sections of valid/blits_ring.hpp.
static void test_ring_map() {
    using valid::blits::RingColour;
    using valid::blits::ring_colour;
    CHECK(ring_colour(0.3) == RingColour::L && ring_colour(0.7) == RingColour::Black);
    CHECK(ring_colour(1.1) == RingColour::R && ring_colour(4.3) == RingColour::Rs);
    CHECK(ring_colour(5.5) == RingColour::Both && ring_colour(5.95) == RingColour::Break);
    CHECK(ring_colour(6.25) == RingColour::Both && ring_colour(7.75) == RingColour::Break);
    CHECK(ring_colour(8.0) == RingColour::Both && ring_colour(9.95) == RingColour::Black);
    CHECK(ring_colour(11.0) == RingColour::Ref2k && ring_colour(11.9) == RingColour::Black);
    CHECK(ring_colour(12.3) == RingColour::L);
}

static void test_audio_sequence() {
    const auto f = find_format("720p59.94");
    AudioConfig cfg;
    AudioSequence seq(f, cfg);
    const double amp = std::pow(10.0, -20.0 / 20.0);
    const auto& ch1 = seq.raw_cycle(1);  // left leg, 3922 cycles
    const auto& ch2 = seq.raw_cycle(2);  // right leg
    CHECK(int64_t(ch1.size()) == 192192);

    // Hard gate, 18 000 samples, starting one sample before the epoch's
    // carrier zero as the reference does (spec 3.3); wraps the loop point.
    bool muted = ch1[192191] == 0.0;
    for (int n = 0; n < 17999; ++n) muted &= (ch1[n] == 0.0);
    CHECK(muted);
    CHECK(ch1[17999] != 0.0);
    CHECK(ch1[192190] != 0.0);
    // Right legs: gaps at +750 ms and +1500 ms, none at the epoch.
    CHECK(ch2[0] == 0.0);  // sin(0) -- carrier zero crossing at the epoch
    CHECK(ch2[1] != 0.0);
    bool r1 = true, r2 = true;
    for (int n = 36000; n < 54000; ++n) r1 &= (ch2[n] == 0.0);
    for (int n = 72000; n < 90000; ++n) r2 &= (ch2[n] == 0.0);
    CHECK(r1 && r2);
    CHECK(ch2[54000] != 0.0 || ch2[54001] != 0.0);

    // Carrier from the rational increment, exact integer cycles.
    const double expect = amp * std::sin(2.0 * std::numbers::pi * 3922.0 * 50000.0 / 192192.0);
    CHECK(std::abs(ch1[50000] - expect) < 1e-12);
    // Loop continuity: the last sounding sample before the wrap (ch1 mutes
    // from 192191) continues the carrier.
    const double last = amp * std::sin(2.0 * std::numbers::pi * 3922.0 * 192190.0 / 192192.0);
    CHECK(std::abs(ch1[192190] - last) < 1e-12);

    // No offset -> delayed == raw, bit for bit.
    CHECK(seq.delayed_cycle(1) == ch1);
}

static void test_fractional_delay() {
    const int N = 192192, cycles = 1732;
    std::vector<double> x(N);
    for (int n = 0; n < N; ++n)
        x[n] = std::sin(2.0 * std::numbers::pi * cycles * double(n) / N);

    const auto yi = circular_delay(x, 480.0);
    CHECK(yi[480] == x[0] && yi[0] == x[N - 480]);

    const double d = 123.37;
    const auto y = circular_delay(x, d);
    double err = 0.0;
    for (int n = 0; n < N; n += 97)
        err = std::max(err, std::abs(y[n] - std::sin(2.0 * std::numbers::pi * cycles *
                                                      (double(n) - d) / N)));
    std::printf("  fractional delay max error %.2e\n", err);
    CHECK(err < 1e-4);
}

static void test_stream_alignment() {
    GeneratorConfig cfg;
    cfg.audio.global_offset_ms = 10.0;  // 480 samples, audio late
    Generator gen(cfg);
    CHECK(gen.epoch_sample() == 48048);  // 60 frames x 800.8
    CHECK(gen.phase_of(60) == 0);
    CHECK(gen.phase_of(59) == 239);
    CHECK(gen.samples_before_frame(240) == 192192);
    CHECK(gen.samples_before_frame(5) == 4004);

    std::vector<int32_t> buf(2 * kChannels);
    gen.audio_s32(48048 + 478, 2, buf.data());
    CHECK(buf[0] != 0);              // ch1 still sounding just before
    CHECK(buf[kChannels + 0] == 0);  // ch1 gap starts 480 samples late (one before the zero)
}

static void test_checkfield_exact() {
    GeneratorConfig cfg;  // pathological by default
    cfg.edge_markers = false;  // test_edge_dashes checks they touch only the edge
    Generator gen(cfg);
    const Frame f = gen.video_frame(60 + 120);  // half a cycle from the epoch
    // Corners and just outside the clock: untouched RP 198 words.
    CHECK(f.Y(0, 0) == 0x198 && f.Cb(0, 0) == 0x300 && f.Cr(0, 0) == 0x300);
    CHECK(f.Y(1279, 359) == 0x198);
    CHECK(f.Y(0, 360) == 0x110 && f.Cb(0, 360) == 0x200 && f.Cr(639, 719) == 0x200);
    const ClockRenderer clk(cfg.format, cfg.clock);
    const int xo = int(clk.center_x() + clk.outer_radius() + 3);
    CHECK(f.Y(xo, 200) == 0x198 && f.Y(xo, 500) == 0x110);
    CHECK(f.Cb(xo / 2, 200) == 0x300);

    // Every pixel outside the clock's square is a checkfield word.
    const int r = int(clk.outer_radius()) + 3;
    bool exact = true;
    for (int y = 0; y < f.height; ++y)
        for (int x = 0; x < f.width; ++x) {
            if (std::abs(x - 640) <= r && std::abs(y - 360) <= r) continue;
            exact &= f.Y(x, y) == (y < 360 ? 0x198 : 0x110);
        }
    CHECK(exact);

    // On the epoch frame the crosshair's horizontal line crosses the whole
    // picture through the clock centre; elsewhere the checkfield is exact.
    const Frame e = gen.video_frame(60);
    CHECK(e.Y(0, 360) < 0x110 && e.Y(0, 359) < 0x198 && e.Y(1279, 360) < 0x110);
    CHECK(e.Y(20, 20) == 0x198 && e.Y(20, 700) == 0x110);
    CHECK(e.Y(640, 30) == 0x198);  // the vertical arm stays inside the ring
    // The full-width line is on the epoch frame and one either side; two
    // frames out only the star remains, which stays inside the ring.
    CHECK(gen.video_frame(61).Y(0, 360) < 0x110 && gen.video_frame(59).Y(0, 360) < 0x110);
    CHECK(gen.video_frame(62).Y(0, 360) == 0x110 && gen.video_frame(58).Y(0, 360) == 0x110);
    CHECK(gen.video_frame(63).Y(640, 360) < 0x110 && gen.video_frame(57).Y(640, 360) < 0x110);
    CHECK(gen.video_frame(64).Y(640, 360) == 0x110);
}

static void test_clock() {
    const auto fmt = find_format("720p59.94");
    ClockConfig cfg;
    ClockRenderer clk(fmt, cfg);
    CHECK(clk.frames_from_epoch(0) == 0 && clk.frames_from_epoch(239) == -1);
    CHECK(clk.frames_from_epoch(1) == 1 && clk.frames_from_epoch(120) == 120);
    CHECK(clk.crosshair(0) && clk.crosshair(3) && clk.crosshair(237));
    CHECK(!clk.crosshair(4) && !clk.crosshair(236) && !clk.crosshair(120));
    CHECK(std::abs(clk.hand_deg(60) - 90.0) < 1e-12);

    GeneratorConfig gcfg;
    gcfg.background = Background::Grey;
    Generator gen(gcfg);
    const int cx = 640, cy = 360;
    const double R = clk.ring_radius();
    const uint16_t grey = 502;

    // Open interior: the background shows through the clock centre except
    // on crosshair frames.
    const Frame rest = gen.video_frame(60 + 120);
    CHECK(rest.Y(cx + 30, cy + 30) == grey && rest.Y(cx, cy) == grey);
    const Frame epoch = gen.video_frame(60);
    const auto black = uint16_t(std::lround(y10_from_full8(0.0)));
    CHECK(epoch.Y(cx, cy) == black);
    CHECK(epoch.Y(cx, cy - int(0.3 * R)) < grey - 100);  // soft vertical arm
    CHECK(epoch.Y(cx + 30, cy + 30) == grey);          // between the arms
    CHECK(epoch.Y(cx, cy - int(0.9 * R)) != black);    // arm ends inside ring

    // White borders either side of the band, keylines against it.
    const auto white = uint16_t(std::lround(y10_from_full8(250.0)));
    CHECK(rest.Y(cx, int(cy + 0.895 * R)) == white);
    CHECK(rest.Y(cx, int(cy + 0.999 * R)) == white);
    CHECK(rest.Y(cx, int(cy + 0.80 * R)) == grey);     // inside the glow
    CHECK(rest.Y(cx, int(cy + 1.10 * R)) == grey);     // outside the glow

    // Quarter turn: hand at 3 o'clock, tail dissolving behind it over
    // ~105 degrees, band base ahead of it -- no fill left from the epoch.
    const Frame q = gen.video_frame(60 + 60);
    const double rb = 0.948 * R;
    const auto at = [&](double deg) {
        const double t = (deg - 90.0) * std::numbers::pi / 180.0;
        return q.Y(int(cx + rb * std::cos(t)), int(cy + rb * std::sin(t)));
    };
    CHECK(at(87.0) > at(60.0) && at(60.0) > at(30.0) && at(30.0) > at(0.0));
    CHECK(at(87.0) > uint16_t(std::lround(y10_from_full8(220.0))));
    // Ahead of the hand: the previous turn's blocks (turn 3 of the BLITS
    // map, nominal 8-12 s), fully revealed: 100 deg = 9.1 s red (1 kHz on
    // both), 180 deg = 10 s black, 250 deg = 10.8 s grey (2 kHz).
    CHECK(at(100.0) == 185 && at(180.0) == 64 && at(250.0) == 520);
    const auto cb_at = [&](double deg) {
        const double t = (deg - 90.0) * std::numbers::pi / 180.0;
        return q.Cb(int(cx + rb * std::cos(t)) / 2, int(cy + rb * std::sin(t)));
    };
    CHECK(cb_at(100.0) == 445 && cb_at(250.0) == 512);
    // The tail is colourless for its first ~50 deg, then the block shows
    // through: at 30 deg behind the hand (60 deg) chroma is still neutral.
    CHECK(cb_at(60.0) == 512);
    // Past the tail, this turn's blocks: hand at 300 deg, 90 deg (1.0 s) is
    // R's green ident, 210 deg behind the hand.
    const Frame h = gen.video_frame(60 + 200);
    CHECK(h.Y(int(cx + rb), cy) == 463);

    // Three turns repeat exactly; one turn later only the ring differs.
    CHECK(gen.frames_per_sequence() == 720 && gen.ring_phase_of(60 + 725) == 5);
    const Frame a0 = gen.video_frame(60 + 100), a1 = gen.video_frame(60 + 340),
                a3 = gen.video_frame(60 + 820);
    CHECK(a0.y == a3.y && a0.cb == a3.cb && a0.cr == a3.cr);
    CHECK(a0.y != a1.y);

    // Ring map off: the plain band, the same every turn.
    gcfg.clock.circle = CircleMode::Blank;
    Generator plain(gcfg);
    CHECK(plain.frames_per_sequence() == 240);
    const Frame p = plain.video_frame(60 + 60);
    const auto base = uint16_t(std::lround(y10_from_full8(40.0)));
    const auto pat = [&](double deg) {
        const double t = (deg - 90.0) * std::numbers::pi / 180.0;
        return p.Y(int(cx + rb * std::cos(t)), int(cy + rb * std::sin(t)));
    };
    CHECK(pat(100.0) == base && pat(180.0) == base && pat(340.0) == base);
}

static std::string find_test_font() {
    if (const char* p = std::getenv("VA_TEST_FONT")) return p;
    for (const char* p : {"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                          "/usr/share/fonts/TTF/DejaVuSans.ttf",
                          "/Library/Fonts/Arial.ttf"})
        if (std::filesystem::exists(p)) return p;
    return {};
}

static void test_text() {
    const auto t = parse_text_line("0.1,0.2,0.05,#FF8000,Hello, world");
    CHECK(t.text == "Hello, world");
    CHECK(std::abs(t.r - 1.0) < 1e-12 && std::abs(t.g - 128 / 255.0) < 1e-12 && t.b == 0.0);

    const std::string font = find_test_font();
    if (font.empty()) { std::printf("  (no test font; set VA_TEST_FONT)\n"); return; }

    TextRenderer tr(font);
    TextLine line{"VALID 0123", 0.05, 0.05, 0.05, 1, 1, 1};
    const Overlay ov = tr.render(line, 1280, 720);
    float amax = 0.f;
    for (float a : ov.alpha) amax = std::max(amax, a);
    CHECK(ov.width > 100 && ov.height >= 30);
    CHECK(amax > 0.99f);

    GeneratorConfig cfg;
    cfg.font_path = font;
    cfg.audio.global_offset_ms = 5.0;
    Generator gen(cfg);
    CHECK(gen.warnings().empty());
    const Frame f = gen.video_frame(0);
    // Some white (Y near 940) text pixels now sit in the upper-left.
    int bright = 0;
    for (int y = 30; y < 110; ++y)
        for (int x = 60; x < 700; ++x) bright += f.Y(x, y) > 900;
    CHECK(bright > 200);
    // And the far right of the top band is still pure checkfield.
    CHECK(f.Y(1270, 20) == 0x198);

    // The format and level labels as the page's text preview shows them
    // cover exactly what the generator burns in.
    for (const char* name : {"1080p59.94", "720p59.94"}) {
        GeneratorConfig with, without;
        with.format = without.format = find_format(name);
        with.font_path = font;
        with.default_idents = without.default_idents = false;
        const Generator a(with), b(without);
        const auto labels = centre_labels(tr, with);
        CHECK(labels.size() == 2 && labels[0].text == std::string(name).substr(0, std::string(name).find('.')) &&
              labels[1].text == "-20 dBFS");
        std::vector<CentreLabelBox> boxes;
        for (const auto& l : labels) boxes.push_back(centre_label_box(l));
        int outside = 0, not_white = 0, changed = 0;
        for (int y = 0; y < with.format.height; ++y)
            for (int x = 0; x < with.format.width; ++x) {
                bool in = false;
                for (const auto& q : boxes) {
                    if (x < q.x0 || y < q.y0 || x >= q.x0 + q.width || y >= q.y0 + q.height) continue;
                    in = true;
                    if (q.alpha[size_t(y - q.y0) * size_t(q.width) + size_t(x - q.x0)] > 0.999f) not_white += a.base().Y(x, y) < 935;
                }
                const bool diff = a.base().Y(x, y) != b.base().Y(x, y);
                changed += diff;
                outside += diff && !in;
            }
        CHECK(changed > 1000 && outside == 0 && not_white == 0);
    }
}

static void test_edge_dashes() {
    for (const char* name : {"1080p59.94", "720p59.94"}) {
        const auto fmt = find_format(name);
        const int W = fmt.width, H = fmt.height;
        const auto pat = edge_dash_pattern(W, H);
        CHECK(pat.period == H / 9);
        CHECK(W % pat.period == 0 && H % pat.period == 0);
        GeneratorConfig cfg;
        cfg.format = fmt;
        Generator g(cfg);
        const Frame& b = g.base();
        auto white = [&](int x, int y) { return b.Y(x, y) == 940; };
        // Every corner pixel is lit; mirror symmetry on all four edges.
        CHECK(white(0, 0) && white(W - 1, 0) && white(0, H - 1) && white(W - 1, H - 1));
        int lit = 0, runs = 0;
        for (int x = 0; x < W; ++x) {
            CHECK(white(x, 0) == pat.on(x));
            CHECK(white(x, 0) == white(W - 1 - x, 0));
            CHECK(white(x, 0) == white(x, H - 1));
            lit += white(x, 0);
            runs += white(x, 0) && (x == 0 || !white(x - 1, 0));
        }
        CHECK(lit == W / pat.period * pat.dash);
        CHECK(runs == W / pat.period + 1);  // whole dashes plus the two corner halves
        for (int y = 0; y < H; ++y) {
            CHECK(white(0, y) == pat.on(y));
            CHECK(white(0, y) == white(0, H - 1 - y));
            CHECK(white(0, y) == white(W - 1, y));
        }
        // Inside the edge, nothing changes.
        cfg.edge_markers = false;
        Generator plain(cfg);
        bool inner_same = true;
        for (int y = 1; y < H - 1 && inner_same; ++y)
            for (int x = 1; x < W - 1; ++x)
                if (b.Y(x, y) != plain.base().Y(x, y)) { inner_same = false; break; }
        CHECK(inner_same);
    }
    CHECK(edge_dash_pattern(1920, 1080).dash == 60);
    CHECK(edge_dash_pattern(1280, 720).dash == 40);
}

static void test_circle_modes() {
    GeneratorConfig cfg;  // 720p59.94
    cfg.edge_markers = false;
    CHECK(parse_circle_mode("GLITS") == CircleMode::Glits);
    CHECK(std::string(circle_mode_name(CircleMode::Bounce)) == "bounce");
    bool threw = false;
    try { parse_circle_mode("spin"); } catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw);
    const int F = cfg.format.frames_per_cycle;
    // Off: the circle draws nothing, but the epoch crosshair is still there.
    {
        cfg.clock.circle = CircleMode::Off;
        Generator g(cfg);
        CHECK(g.frames_per_sequence() == F);
        const Frame f = g.video_frame(60 + 100);
        CHECK(f.y == g.base().y);
        CHECK(g.video_frame(60).y != g.base().y);  // the flash
    }
    // Bounce: a ball that moves every frame, repeats every cycle and stays
    // inside the picture.
    {
        cfg.clock.circle = CircleMode::Bounce;
        Generator g(cfg);
        const auto& clk = g.clock();
        CHECK(!clk.has_ring());
        CHECK(g.frames_per_sequence() == F);
        const auto b0 = clk.box(100), b1 = clk.box(101), b2 = clk.box(100 + F);
        CHECK(b0.x0 != b1.x0 || b0.y0 != b1.y0);
        CHECK(b0.x0 == b2.x0 && b0.y0 == b2.y0);
        for (int p = 0; p < F; ++p) {
            const auto b = clk.box(p);
            CHECK(b.x0 >= 0 && b.y0 >= 0 && b.x1 <= cfg.format.width && b.y1 <= cfg.format.height);
            CHECK(b.x1 - b.x0 <= 2 * int(0.03 * 720) + 10);
        }
        const Overlay ov = clk.render(100);
        int lit = 0;
        for (float a : ov.alpha) lit += a > 0.99f;
        CHECK(lit > 3 * 21 * 21);  // about pi r^2, r = 21.6 px
    }
    // GLITS: the ring repeats every turn; well behind the hand the band
    // shows green for the L gap and red for the R gaps, black elsewhere.
    {
        cfg.clock.circle = CircleMode::Glits;
        Generator g(cfg);
        CHECK(g.frames_per_sequence() == F);
        const auto& clk = g.clock();
        CHECK(clk.has_ring());
        // Hand at 355 deg; sample the band at angle a.
        const Overlay ov = clk.render(F * 355 / 360);
        const double R = clk.ring_radius() * 0.948;
        auto at = [&](double deg) {
            const double rad = deg * std::numbers::pi / 180.0;
            const int x = int(std::lround(clk.center_x() + R * std::sin(rad) - 0.5));
            const int y = int(std::lround(clk.center_y() - R * std::cos(rad) - 0.5));
            const size_t i = ov.at(x - ov.x0, y - ov.y0);
            return std::array<double, 3>{ov.y[i], ov.cb[i], ov.cr[i]};
        };
        // A turn is 4 s: the L gap 0-0.375 s = 0-34 deg, the R gaps 67-101
        // and 135-169 deg, all more than 182 deg behind a hand at 355 (or
        // just ahead of it, showing the last turn, which is the same).
        const auto green = at(17), red1 = at(84), red2 = at(152), dark = at(50), dark2 = at(110);
        CHECK(std::abs(green[0] - 463) < 3 && std::abs(green[2] - 254) < 3);
        CHECK(std::abs(red1[0] - 185) < 3 && std::abs(red1[2] - 800) < 3);
        CHECK(std::abs(red2[0] - 185) < 3 && std::abs(red2[2] - 800) < 3);
        CHECK(std::abs(dark[0] - 64) < 3 && std::abs(dark2[0] - 64) < 3);
    }
    // Blank: neutral band, one turn.
    {
        cfg.clock.circle = CircleMode::Blank;
        Generator g(cfg);
        CHECK(g.frames_per_sequence() == F);
        const Overlay ov = g.clock().render(100);
        bool neutral = true;
        for (size_t i = 0; i < ov.alpha.size(); ++i)
            if (ov.alpha[i] > 0 && (std::abs(ov.cb[i] - 512) > 0.5 || std::abs(ov.cr[i] - 512) > 0.5)) neutral = false;
        CHECK(neutral);
    }
    // Blits (default): three turns.
    {
        cfg.clock.circle = CircleMode::Blits;
        Generator g(cfg);
        CHECK(g.frames_per_sequence() == 3 * F);
    }
}

static void test_blits2() {
    CHECK(parse_tone_role("ls2") == ToneRole::Blits2Ls);
    CHECK(std::string(tone_role_name(ToneRole::Blits2LFE)) == "LFE2");
    CHECK(parse_tone_role(tone_role_name(ToneRole::Blits2R)) == ToneRole::Blits2R);
    CHECK(blits_variant_of(ToneRole::BlitsC) == 1 && blits_variant_of(ToneRole::Blits2C) == 2);
    CHECK(blits_variant_of(ToneRole::Valid) == 0);
    CHECK(blits_slot_of(ToneRole::Blits2Rs) == 5 && blits_slot_of(ToneRole::BlitsL) == 0);
    const auto t = tone_preset("blits2");
    CHECK(t[0] == ToneRole::BlitsL && t[5] == ToneRole::BlitsRs);
    CHECK(t[6] == ToneRole::Blits2L && t[11] == ToneRole::Blits2Rs && t[12] == ToneRole::Valid);

    // BLITS2 is BLITS1 with the last section at 1.5 kHz: identical up to
    // 10.1 s, then a 1.5 kHz tone at the same level.
    const auto fmt = find_format("720p59.94");
    AudioConfig cfg;
    cfg.tone = t;
    AudioSequence seq(fmt, cfg);
    CHECK(seq.period(1) == seq.period(7));
    const auto& b1 = seq.raw_cycle(3);  // C, BLITS1
    const auto& b2 = seq.raw_cycle(9);  // C2
    const double scale = double(seq.period(3)) / (12.0 * 48000);
    const int64_t s3 = std::llround(10.1 * 48000 * scale), e3 = std::llround(11.8 * 48000 * scale);
    bool same_before = true;
    for (int64_t n = 0; n < s3; ++n) same_before = same_before && b1[size_t(n)] == b2[size_t(n)];
    CHECK(same_before);
    // Frequency by zero crossings over section 3.
    auto hz = [&](const std::vector<double>& v) {
        int z = 0;
        for (int64_t n = s3 + 1; n < e3; ++n) z += (v[size_t(n - 1)] < 0) != (v[size_t(n)] < 0);
        return z / 2.0 / (double(e3 - s3 - 1) / 48000.0);
    };
    CHECK(std::abs(hz(b1) - 2000.0) < 5);
    CHECK(std::abs(hz(b2) - 1500.0) < 5);
    double p1 = 0, p2 = 0;
    for (int64_t n = s3; n < e3; ++n) { p1 = std::max(p1, std::abs(b1[size_t(n)])); p2 = std::max(p2, std::abs(b2[size_t(n)])); }
    CHECK(std::abs(p1 - p2) < 1e-3);
    // The ident bursts are the same family as BLITS1's (C = 1320 Hz).
    CHECK(seq.raw_cycle(9)[size_t(std::llround(1.9 * 48000 * scale))] != 0.0);
}

int main() {
    test_formats();
    test_audio_sequence();
    test_blits();
    test_blits_hitomi();
    test_ring_map();
    test_fractional_delay();
    test_stream_alignment();
    test_checkfield_exact();
    test_clock();
    test_text();
    test_edge_dashes();
    test_circle_modes();
    test_blits2();
    if (failures) {
        std::printf("%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("all generator tests passed\n");
    return 0;
}
