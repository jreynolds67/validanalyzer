// Phone mode (spec 4, 6.7, 6.8).
//
//   test_phone                 synthetic camera scenes: a textured "phone"
//                              that drifts in a busy picture, fading along a
//                              Hann pulse integrated over the shutter, with
//                              a click train + burst on one audio channel in
//                              room noise and reverb, at a keyed A/V offset.
//                              The reader must recover the offset blind.
//   test_phone --profiles <dir>
//                              the above, plus auto-detection: the same
//                              phone scene at 720p59.94 with 16 channels,
//                              read with the VALID reader alongside, must
//                              switch the display to PHONE; the VALID
//                              generator loopback must stay VALID and never
//                              produce a phone click train.
//   test_phone <file> [expect_ms tol_ms]
//                              replay a recording through FileSource and
//                              print every fade, train and measurement; with
//                              expect/tol, fail unless the median reading of
//                              the paired cycles is within tol of expect.
#include "valid/auto_reader.hpp"
#include "valid/gen/loopback.hpp"
#include "valid/phone.hpp"
#include "valid/source.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

using namespace valid;

namespace {

constexpr double kPi = 3.14159265358979323846;
int failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}

double hann_alpha(double t, double c) {
    const double x = t - c;
    if (std::abs(x) >= phone::kFadeWidthS / 2) return 0;
    const double v = std::cos(kPi * x / phone::kFadeWidthS);
    return 0.8 * v * v;
}

struct Scene {
    double fps = 59.94;
    double offset_ms = 0;      // audio late
    double period_s = 4.008;
    double first_s = 1.3;
    double duration_s = 18.0;
    double shutter_fraction = 0.5;
    double noise = 0.002;      // room noise rms (full scale 1)
    double click_amp = 0.25;
    bool reverb = true;
    int phone_w = 160, phone_h = 90;
    unsigned seed = 1;
    int W = 640, H = 360, nch = 2;
    std::vector<double> holes;  // s from a cycle's first click, one cycle each: 33 ms of sound the card left out
    std::string valid_profile;  // set: read with AutoReader (VALID + phone)
};

struct Outcome {
    std::vector<double> readings;  // per-cycle deltas, ms
    std::optional<double> headline;
    std::string status;
    int fades = 0;
    std::string shown;  // AutoReader's displayed mode
    double phone_shown_at = -1;   // stream time AutoReader first showed PHONE
    double first_train_at = -1;   // stream time of the first click-train event
    bool clock_located = false;   // the VALID reader accepted a clock
};

Outcome run_scene(const Scene& sc) {
    const int W = sc.W, H = sc.H, fs = 48000, nch = sc.nch;
    std::mt19937 rng(sc.seed);
    std::normal_distribution<double> gn(0.0, 1.0);
    std::uniform_int_distribution<int> bit(0, 1);

    // Static background texture and phone content (QR-like blocks + white).
    std::vector<std::uint8_t> bg(static_cast<std::size_t>(W * H));
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            bg[static_cast<std::size_t>(y * W + x)] =
                static_cast<std::uint8_t>(90 + 40 * std::sin(x * 0.05) * std::cos(y * 0.07) + ((x / 23 + y / 17) % 3) * 15);
    std::vector<std::uint8_t> phone(static_cast<std::size_t>(sc.phone_w * sc.phone_h));
    for (int y = 0; y < sc.phone_h; ++y)
        for (int x = 0; x < sc.phone_w; ++x) {
            std::uint8_t v = 235;
            if (x > 6 && x < sc.phone_h - 6 && y > 6 && y < sc.phone_h - 6) {
                const int bx = x / 6, by = y / 6;
                v = ((bx * 7919 + by * 104729 + static_cast<int>(sc.seed)) % 5 < 2) ? 20 : 235;
            }
            phone[static_cast<std::size_t>(y * sc.phone_w + x)] = v;
        }

    // Audio: the whole take up front.
    const auto ns = static_cast<std::size_t>(sc.duration_s * fs);
    std::vector<double> au(ns * nch, 0.0);
    for (std::size_t i = 0; i < ns; ++i)
        for (int c = 0; c < nch; ++c) au[i * nch + static_cast<std::size_t>(c)] = sc.noise * gn(rng);
    std::vector<double> centres;
    for (double c = sc.first_s; c + 1.2 < sc.duration_s; c += sc.period_s) centres.push_back(c);
    std::uniform_real_distribution<double> ph(0, 2 * kPi);
    for (double c : centres) {
        const double t0 = c + sc.offset_ms / 1000.0;
        for (int k = 0; k < phone::kClicks; ++k) {
            const double tk = t0 + k * phone::kClickSpacingS;
            // One windowed cycle of 3.5 kHz starting at tk (true onset).
            for (int i = 0; i < 40; ++i) {
                const double t = static_cast<double>(i) / fs;
                const double L = 1.0 / 3500.0;
                if (t > L) break;
                const double w = 0.5 - 0.5 * std::cos(2 * kPi * t / L);
                const auto n = static_cast<std::size_t>(std::llround(tk * fs)) + static_cast<std::size_t>(i);
                if (n < ns) au[n * nch] += sc.click_amp * w * std::sin(2 * kPi * 3500 * t);
            }
        }
        // Burst: 32 slots of 3 random tones (our own content).
        const auto b0 = static_cast<std::size_t>((t0 + phone::kBurstStartS) * fs);
        for (int s = 0; s < 32; ++s) {
            const double f[3] = {800.0 + 140.0 * (s % 7), 2000.0 + 140.0 * (s % 11), 4000.0 + 140.0 * (s % 13)};
            const double p[3] = {ph(rng), ph(rng), ph(rng)};
            for (int i = 0; i < fs / 40; ++i) {
                const std::size_t n = b0 + static_cast<std::size_t>(s * (fs / 40) + i);
                if (n >= ns) break;
                const double t = static_cast<double>(i) / fs;
                for (int q = 0; q < 3; ++q) au[n * nch] += 0.08 * std::sin(2 * kPi * f[q] * t + p[q]);
            }
        }
    }
    if (sc.reverb) {
        // Sparse decaying echoes (room): 3 ms .. 80 ms, -10 dB and falling.
        std::vector<double> dry(ns);
        for (std::size_t i = 0; i < ns; ++i) dry[i] = au[i * nch];
        const double taps[][2] = {{0.003, 0.30}, {0.007, 0.22}, {0.013, 0.15}, {0.021, 0.10}, {0.034, 0.06}, {0.055, 0.04}, {0.080, 0.02}};
        for (const auto& tp : taps) {
            const auto d = static_cast<std::size_t>(tp[0] * fs);
            for (std::size_t i = d; i < ns; ++i) au[i * nch] += tp[1] * dry[i - d];
        }
    }

    std::vector<std::pair<std::size_t, std::size_t>> holes;   // samples
    for (std::size_t i = 0; i < sc.holes.size() && i < centres.size(); ++i) {
        const auto from = static_cast<std::size_t>((centres[i] + sc.offset_ms / 1000.0 + sc.holes[i]) * fs);
        holes.emplace_back(from, std::min(from + 1602, ns));
        std::fill(au.begin() + long(from * nch), au.begin() + long(holes.back().second * nch), 0.0);
    }

    profile::InputFormat fmt;
    fmt.width = W;
    fmt.height = H;
    if (std::abs(sc.fps - 59.94) < 0.01) { fmt.fps_num = 60000; fmt.fps_den = 1001; }
    else { fmt.fps_num = static_cast<int>(std::lround(sc.fps * 1000)); fmt.fps_den = 1000; }
    fmt.sample_rate = fs;
    fmt.audio_channels = nch;
    fmt.progressive = true;
    phone::Config gc;
    gc.format = fmt;
    gc.shutter_fraction = sc.shutter_fraction;
    auto owned = std::make_unique<phone::Analyzer>(gc);
    phone::Analyzer* gl = owned.get();
    std::unique_ptr<live::AutoReader> autor;
    if (!sc.valid_profile.empty()) {
        live::Config lc;
        lc.format = fmt;
        lc.profile = profile::load(sc.valid_profile);
        autor = std::make_unique<live::AutoReader>(std::make_unique<live::Analyzer>(lc), std::move(owned));
    }
    live::Reader& an = autor ? static_cast<live::Reader&>(*autor) : static_cast<live::Reader&>(*owned);

    const double fps = fmt.fps();
    const double S = sc.shutter_fraction / fps;
    std::vector<std::uint8_t> img(static_cast<std::size_t>(W * H));
    Outcome out;
    std::size_t a_pos = 0;
    for (int k = 0;; ++k) {
        const double t = k / fps;
        if (t >= sc.duration_s) break;
        // Exposure-integrated blend weight (frame time = exposure centre).
        double al = 0;
        for (int q = 0; q < 9; ++q) {
            const double tq = t - S / 2 + S * q / 8.0;
            for (double c : centres) al += hann_alpha(tq, c);
        }
        al /= 9;
        const int px = 200 + static_cast<int>(std::lround(12 * std::sin(t * 0.7))), py = 120 + static_cast<int>(std::lround(8 * std::sin(t * 1.1)));
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                double v = bg[static_cast<std::size_t>(y * W + x)];
                if (x >= px && x < px + sc.phone_w && y >= py && y < py + sc.phone_h) {
                    const double p = phone[static_cast<std::size_t>((y - py) * sc.phone_w + (x - px))];
                    v = (1 - al) * p + al * 67.0;
                }
                v += 2.0 * gn(rng);
                img[static_cast<std::size_t>(y * W + x)] = static_cast<std::uint8_t>(std::clamp(v, 0.0, 255.0));
            }
        video::Frame f{img.data(), W, H, W};
        an.push_frame(f, t);
        if (autor) {
            if (out.phone_shown_at < 0 && autor->active() == "PHONE") out.phone_shown_at = t;
            for (const auto& e : an.take_events()) {
                if (out.first_train_at < 0 && e.text.find("click train found") != std::string::npos) out.first_train_at = t;
                if (e.text.find("clock located") != std::string::npos) out.clock_located = true;
            }
        }
        const auto a_end = std::min(ns, static_cast<std::size_t>(std::floor((k + 1) / fps * fs)));
        if (a_end > a_pos) {
            for (const auto& [from, to] : holes)
                if (from >= a_pos && from < a_end) an.sound_missing(double(from) / fs, double(to) / fs);
            an.push_audio(std::span<const double>(au.data() + a_pos * nch, (a_end - a_pos) * nch), nch,
                          static_cast<double>(a_pos) / fs);
            a_pos = a_end;
        }
    }
    an.flush();
    for (const auto& m : an.take_measurements())
        if (m.channel == 1 && std::string(m.mode) == "PHONE") out.readings.push_back(m.delta_ms);
    if (autor) out.shown = autor->active();
    const auto snap = an.snapshot();
    out.headline = snap.channels[0].headline_ms;
    out.status = analysis::status_name(snap.channels[0].status);
    out.fades = static_cast<int>(gl->fades().size());
    // The other channels are noise only: they must never produce a train.
    bool clean = true;
    for (const auto& tr : gl->trains()) clean = clean && tr.channel == 1;
    check(clean, "no click train on the noise-only channels");
    return out;
}

int replay(const char* path, int argc, char** argv) {
    source::FileOptions fo;
    fo.path = path;
    source::FileSource src(fo);
    phone::Config gc;
    gc.format = src.format();
    std::printf("input %s\n", src.format().describe().c_str());
    phone::Analyzer an(gc);
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) an.push_frame(u.frame, u.t_s);
        else if (u.kind == source::Unit::Kind::Audio) an.push_audio(u.audio, u.channels, u.t_s);
        else if (u.kind == source::Unit::Kind::Discontinuity) an.discontinuity(u.text, u.t_s);
    }
    an.flush();
    for (const auto& e : an.take_events()) std::printf("event %9.4f %s\n", e.t_s, e.text.c_str());
    for (const auto& f : an.fades())
        std::printf("fade  %9.4f peak %.2f rms %.3f roi %d,%d %dx%d%s\n", f.centre_s, f.peak, f.rms, f.roi[0], f.roi[1],
                    f.roi[2], f.roi[3], f.roi_found ? "" : " (whole picture)");
    for (const auto& t : an.trains())
        std::printf("train ch%d %9.5f clicks %d spread %.3f ms burst %+.1f dB\n", t.channel, t.first_click_s, t.clicks,
                    t.spread_ms, t.burst_db);
    std::vector<double> d;
    for (const auto& m : an.take_measurements()) {
        std::printf("meas  ch%d audio %.5f video %.5f delta %+8.3f ms headline %+8.3f %s\n", m.channel, m.audio_epoch_s,
                    m.video_epoch_s, m.delta_ms, m.headline_ms, analysis::status_name(m.status));
        d.push_back(m.delta_ms);
    }
    const auto s = an.snapshot();
    if (s.cycle_period_s) std::printf("cycle period %.4f s\n", *s.cycle_period_s);
    if (argc >= 4) {
        if (d.empty()) { std::printf("FAIL no measurements\n"); return 1; }
        std::sort(d.begin(), d.end());
        const double med = d[d.size() / 2];
        const double want = std::atof(argv[2]), tol = std::atof(argv[3]);
        check(std::abs(med - want) <= tol, "median reading " + std::to_string(med) + " ms within " + argv[3] +
                                               " of " + argv[2] + " ms");
    }
    return failures ? 1 : 0;
}

}  // namespace

// VALID generator loopback through AutoReader: must stay VALID.
void valid_stays_valid(const std::string& profile_path) {
    gen::GeneratorConfig c;
    c.format = gen::find_format("720p59.94");
    c.audio.global_offset_ms = 6.0;
    gen::LoopbackOptions opt;
    opt.realtime = false;
    gen::LoopbackSource src(c, opt);
    live::Config lc;
    lc.format = src.format();
    lc.profile = profile::load(profile_path);
    phone::Config gc;
    gc.format = src.format();
    auto g = std::make_unique<phone::Analyzer>(gc);
    const phone::Analyzer* gl = g.get();
    live::AutoReader an(std::make_unique<live::Analyzer>(lc), std::move(g));
    bool ever_phone = false;
    for (long long k = 0; k < 60 + 6 * 240;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) { an.push_frame(u.frame, u.t_s); ++k; }
        else if (u.kind == source::Unit::Kind::Audio) an.push_audio(u.audio, u.channels, u.t_s);
        else if (u.kind == source::Unit::Kind::Discontinuity) an.discontinuity(u.text, u.t_s);
        ever_phone = ever_phone || an.active() == "PHONE";
    }
    an.flush();
    int locked = 0;
    for (const auto& ch : an.snapshot().channels) locked += ch.status == analysis::Status::Locked;
    int phone_meas = 0;
    for (const auto& m : an.take_measurements()) phone_meas += std::string(m.mode) == "PHONE";
    std::printf("     VALID loopback: shown %s, %d/16 locked, %zu phone trains, %zu phone fades\n", an.active().c_str(),
                locked, gl->trains().size(), gl->fades().size());
    check(!ever_phone && an.active() == "VALID", "VALID loopback is shown as VALID throughout");
    check(locked == 16, "VALID loopback: all 16 channels LOCKED alongside the phone reader");
    check(gl->trains().empty() && phone_meas == 0, "VALID loopback: no phone click train, no phone reading");
}

int main(int argc, char** argv) {
    std::string profiles;
    if (argc >= 3 && std::string(argv[1]) == "--profiles") profiles = argv[2];
    else if (argc >= 2) return replay(argv[1], argc, argv);

    struct Case { double fps, offset, shutter, noise; bool reverb; const char* name; };
    const Case cases[] = {
        {59.94, 0.0, 0.5, 0.002, true, "59.94 fps, 0 ms"},
        {59.94, 37.5, 0.5, 0.002, true, "59.94 fps, +37.5 ms"},
        {50.0, -22.0, 0.5, 0.002, true, "50 fps, -22 ms"},
        {50.0, 81.0, 1.0, 0.01, true, "50 fps, +81 ms, open shutter, noisy room"},
        {30.0, 80.0, 0.5, 0.002, true, "30 fps (webcam), +80 ms"},
        {59.94, -120.0, 0.25, 0.002, false, "59.94 fps, -120 ms, dry"},
    };
    const char* only = std::getenv("PHONE_CASE");  // run one case (debugging)
    int idx = -1;
    for (const auto& c : cases) {
        if (++idx, only && std::atoi(only) != idx) continue;
        Scene sc;
        sc.fps = c.fps;
        sc.offset_ms = c.offset;
        sc.shutter_fraction = c.shutter;
        sc.noise = c.noise;
        sc.reverb = c.reverb;
        const auto o = run_scene(sc);
        std::string rs;
        double worst = 0;
        for (double r : o.readings) {
            char b[32];
            std::snprintf(b, sizeof b, " %+.2f", r);
            rs += b;
            worst = std::max(worst, std::abs(r - c.offset));
        }
        std::printf("     %s: fades %d, readings%s\n", c.name, o.fades, rs.c_str());
        check(o.readings.size() >= 3, std::string(c.name) + ": at least 3 cycles paired");
        check(worst <= 2.0, std::string(c.name) + ": every cycle within 2 ms (worst " + std::to_string(worst) + ")");
        check(o.headline && std::abs(*o.headline - c.offset) <= 1.0,
              std::string(c.name) + ": headline within 1 ms");
        check(o.status == "LOCKED", std::string(c.name) + ": LOCKED (" + o.status + ")");
    }
    if (!only) {
        // Sound left out over the first click, the third one, just ahead of
        // the train, in its burst, and well before it.
        Scene sc;
        sc.fps = 59.94;
        sc.offset_ms = 37.5;
        sc.duration_s += 2 * sc.period_s;
        const auto whole = run_scene(sc).readings.size();
        sc.holes = {-0.01, 0.04, -0.035, 0.5, -1.0};
        const auto o = run_scene(sc);
        std::string rs;
        double worst = 0;
        for (double r : o.readings) {
            char b[32];
            std::snprintf(b, sizeof b, " %+.2f", r);
            rs += b;
            worst = std::max(worst, std::abs(r - sc.offset_ms));
        }
        std::printf("     sound left out: %zu readings instead of %zu:%s\n", o.readings.size(), whole, rs.c_str());
        check(o.readings.size() < whole && o.readings.size() + 3 >= whole, "sound left out: only the cycles it touches are skipped");
        check(worst <= 2.0, "sound left out: every reading within 2 ms");
    }
    if (!profiles.empty() && !only) {
        Scene sc;
        sc.W = 1280; sc.H = 720; sc.nch = 16; sc.fps = 59.94; sc.offset_ms = 23.0;
        sc.phone_w = 320; sc.phone_h = 180;
        sc.valid_profile = profiles + "/valid8_720p5994.json";
        const auto o = run_scene(sc);
        std::printf("     phone scene at 720p59.94, 16 ch, VALID reader alongside: shown %s, headline %s\n", o.shown.c_str(),
                    o.headline ? std::to_string(*o.headline).c_str() : "none");
        check(o.shown == "PHONE", "phone scene is shown as PHONE");
        std::printf("     first train at %.2f s, PHONE shown at %.2f s\n", o.first_train_at, o.phone_shown_at);
        // A phone session is ~3 cycles: the display must follow within one.
        check(o.first_train_at >= 0 && o.phone_shown_at >= 0 && o.phone_shown_at - o.first_train_at <= 4.5,
              "PHONE shown within one cycle of the first click train");
        check(!o.clock_located, "no VALID clock accepted in a picture without one");
        check(o.headline && std::abs(*o.headline - 23.0) <= 1.0, "phone scene read within 1 ms with both readers");
        valid_stays_valid(profiles + "/valid8_720p5994.json");
    }
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
