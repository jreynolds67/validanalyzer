// Coherence and polarity through the in-app loopback, read blind.
//
// Coherence is the carrier's phase offset only (Jack, Dec 13): a plain
// delay, however large, already shows in the ms reading and must read ~0
// here. The generator delays channels (whole signal) and separately shifts
// some carriers' phase with the gates left in place; the reader gets only
// LoopbackSource units and must report, per channel, the phase shift
// relative to the median of all channels (in samples) and the polarity.
// Nothing about the impairments reaches the reader.
//
//   test_coherence <docs/profiles dir>
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"

#include <algorithm>
#include <array>
#include <functional>
#include <cmath>
#include <cstdio>
#include <string>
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

static live::Snapshot run(gen::LoopbackSource& src, const std::string& profile_path, long long frames,
                          const std::function<void(long long)>& on_frame = {}) {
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
            if (on_frame) on_frame(n);
            if (++n >= frames) break;
        } else if (u.kind == source::Unit::Kind::Audio) {
            an.push_audio(u.audio, u.channels, u.t_s);
        } else if (u.kind == source::Unit::Kind::Discontinuity) {
            an.discontinuity(u.text, u.t_s);
        }
        an.take_events();
        an.take_measurements();
    }
    an.flush();
    return an.snapshot();
}

// One scenario: per-channel delays (whole signal) and carrier phase
// shifts in samples, and inversions. The reader must report shift minus
// median(shift) to `tol` samples, whatever the delays are.
static void scenario(const char* name, const std::string& prof, const std::vector<double>& delay_samples,
                     const std::vector<double>& shift_samples, const std::vector<int>& inverted, bool dither,
                     double tol) {
    gen::GeneratorConfig c;
    c.format = gen::find_format("720p59.94");
    c.audio.dither = dither;
    for (int i = 0; i < gen::kChannels; ++i) {
        c.audio.channel_offset_ms[size_t(i)] = delay_samples[size_t(i)] / c.audio.sample_rate * 1e3;
        c.audio.carrier_shift_samples[size_t(i)] = shift_samples[size_t(i)];
    }
    for (int ch : inverted) c.audio.invert[size_t(ch - 1)] = true;

    gen::LoopbackOptions opt;
    opt.realtime = false;
    gen::LoopbackSource src(c, opt);
    const auto s = run(src, prof, 60 + 8 * 240);

    std::vector<double> sorted = shift_samples;
    std::sort(sorted.begin(), sorted.end());
    const double med = 0.5 * (sorted[7] + sorted[8]);
    std::printf("%s\n", name);
    double worst = 0;
    for (const auto& v : s.channels) {
        const size_t i = size_t(v.channel - 1);
        const double want = shift_samples[i] - med;
        const bool want_inv = std::find(inverted.begin(), inverted.end(), v.channel) != inverted.end();
        const double got = v.coherence_samples.value_or(NAN);
        std::printf("  ch %2d %-5s delay %+10.2f smp  coh %+8.4f (want %+8.4f, err %+.4f)  %s  carrier-edge %+7.3f smp  resid %+6.2f deg\n",
                    v.channel, audio::leg_name(v.leg), delay_samples[i], got, want, got - want,
                    v.inverted ? (*v.inverted ? "INV" : "ok ") : "-- ", v.carrier_minus_edge_samples.value_or(NAN),
                    v.carrier_residual_deg.value_or(NAN));
        CHECK(v.coherence_samples.has_value());
        CHECK(std::abs(got - want) < tol);
        CHECK(v.inverted.has_value() && *v.inverted == want_inv);
        worst = std::max(worst, std::abs(got - want));
    }
    std::printf("  worst error %.5f samples\n", worst);
}

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: test_coherence <profiles dir>\n"); return 2; }
    const std::string prof = std::string(argv[1]) + "/valid8_720p5994.json";
    const std::vector<double> none(16, 0.0);

    // Clean: no impairments at all.
    scenario("clean", prof, none, none, {}, false, 0.005);

    // Keyed offsets, no phase shift: large and fractional delays on both
    // legs, two channels inverted. The ms column shows these; coherence
    // must stay ~0 (Hitomi shows 0.0 on a delayed but clean leg).
    std::vector<double> d(16, 0.0);
    d[0] = 0.03;                // ch1
    d[2] = 0.01;                // ch3
    d[3] = 12.5 * 48;           // ch4: +12.5 ms
    d[5] = 0.1;                 // ch6
    d[6] = 34.7 * 48;           // ch7: +34.7 ms
    d[8] = 0.5;                 // ch9
    d[9] = -20.0 * 48;          // ch10: -20 ms
    d[11] = -0.25;              // ch12
    d[12] = 342.6 * 48;         // ch13: +342.6 ms
    d[13] = 47.3;               // ch14: more than a 1 kHz carrier period
    scenario("keyed offsets: delay only", prof, d, none, {5, 16}, false, 0.01);

    // Carrier phase shifts with the gates in place, some on delayed legs.
    std::vector<double> p(16, 0.0);
    p[1] = 1.2;    // ch2
    p[3] = 1.2;    // ch4, also +12.5 ms
    p[6] = -0.5;   // ch7, also +34.7 ms
    p[10] = 0.1;   // ch11
    p[12] = 2.0;   // ch13, also +342.6 ms
    p[14] = 0.02;  // ch15
    scenario("phase shifts on delayed and undelayed legs", prof, d, p, {5, 16}, false, 0.01);

    // Same with TPDF dither at the 24-bit LSB.
    scenario("phase shifts, dithered", prof, d, p, {2, 11}, true, 0.01);

    // Offsets and an inversion changed half a second in, while the first f0
    // is still being measured (Jack, Dec 12: an inverted channel showed no
    // polarity). The jump pulls that f0 a few tenths of a hertz off, every
    // carrier fit is then too rough to use, and the f0 must be re-measured.
    {
        gen::GeneratorConfig c;
        c.format = gen::find_format("720p59.94");
        gen::LoopbackOptions opt;
        opt.realtime = false;
        gen::LoopbackSource src(c, opt);
        std::array<double, gen::kChannels> ms{};
        std::array<bool, gen::kChannels> inv{};
        ms[3] = 3.0; ms[11] = 3.0;  // ch4, ch12
        inv[13] = true;             // ch14
        const auto s = run(src, prof, 60 + 10 * 240, [&](long long n) { if (n == 30) src.set_offsets(0.0, ms, inv); });
        std::printf("settings changed during the first f0 estimate\n");
        for (const auto& v : s.channels) {
            const size_t i = size_t(v.channel - 1);
            const double want = 0.0;  // delays only: no phase offset
            const double got = v.coherence_samples.value_or(NAN);
            std::printf("  ch %2d f0 %9.3f coh %+9.4f (want %+9.4f)  %s\n", v.channel, v.f0_hz.value_or(NAN), got, want,
                        v.inverted ? (*v.inverted ? "INV" : "ok ") : "-- ");
            CHECK(v.coherence_samples.has_value() && std::abs(got - want) < 0.05);
            CHECK(v.inverted.has_value() && *v.inverted == inv[i]);
        }
    }

    // A phase shift keyed live (the web UI's Phase field), on top of a
    // large delay on another channel: only the phase shows.
    {
        gen::GeneratorConfig c;
        c.format = gen::find_format("720p59.94");
        gen::LoopbackOptions opt;
        opt.realtime = false;
        gen::LoopbackSource src(c, opt);
        std::array<double, gen::kChannels> ms{}, ph{};
        std::array<bool, gen::kChannels> inv{};
        ms[4] = 34.7;  // ch5
        ph[2] = 1.2;   // ch3
        const auto s = run(src, prof, 60 + 10 * 240, [&](long long n) { if (n == 30) src.set_offsets(0.0, ms, inv, ph); });
        std::printf("live phase shift\n");
        for (const auto& v : s.channels) {
            const size_t i = size_t(v.channel - 1);
            const double got = v.coherence_samples.value_or(NAN);
            std::printf("  ch %2d coh %+8.4f (want %+8.4f)  ms %+9.4f\n", v.channel, got, ph[i], v.headline_ms.value_or(NAN));
            CHECK(v.coherence_samples.has_value() && std::abs(got - ph[i]) < 0.01);
            CHECK(v.inverted.has_value() && !*v.inverted);
        }
    }

    if (failures) { std::printf("%d check(s) failed\n", failures); return 1; }
    std::printf("all coherence tests passed\n");
    return 0;
}
