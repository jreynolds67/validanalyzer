// Coherence and polarity through the in-app loopback, read blind.
//
// The generator delays channels by fractions of a sample and inverts some;
// the reader gets only LoopbackSource units and must report, per channel,
// the carrier delay relative to the median of all channels (in samples)
// and the polarity. Nothing about the impairments reaches the reader.
//
//   test_coherence <docs/profiles dir>
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"

#include <algorithm>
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

static live::Snapshot run(gen::LoopbackSource& src, const std::string& profile_path, long long frames) {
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

// One scenario: per-channel delays in samples and inversions; the reader
// must recover delay minus median(delays) to `tol` samples.
static void scenario(const char* name, const std::string& prof, const std::vector<double>& delay_samples,
                     const std::vector<int>& inverted, bool dither, double tol) {
    gen::GeneratorConfig c;
    c.format = gen::find_format("720p59.94");
    c.audio.dither = dither;
    for (int i = 0; i < gen::kChannels; ++i)
        c.audio.channel_offset_ms[size_t(i)] = delay_samples[size_t(i)] / c.audio.sample_rate * 1e3;
    for (int ch : inverted) c.audio.invert[size_t(ch - 1)] = true;

    gen::LoopbackOptions opt;
    opt.realtime = false;
    gen::LoopbackSource src(c, opt);
    const auto s = run(src, prof, 60 + 8 * 240);

    std::vector<double> sorted = delay_samples;
    std::sort(sorted.begin(), sorted.end());
    const double med = 0.5 * (sorted[7] + sorted[8]);
    std::printf("%s\n", name);
    double worst = 0;
    for (const auto& v : s.channels) {
        const size_t i = size_t(v.channel - 1);
        const double want = delay_samples[i] - med;
        const bool want_inv = std::find(inverted.begin(), inverted.end(), v.channel) != inverted.end();
        const double got = v.coherence_samples.value_or(NAN);
        std::printf("  ch %2d %-5s coh %+9.4f (want %+9.4f, err %+.4f)  %s  carrier-edge %+7.3f smp  resid %+6.2f deg\n",
                    v.channel, audio::leg_name(v.leg), got, want, got - want,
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

    // Clean: no impairments at all.
    scenario("clean", prof, std::vector<double>(16, 0.0), {}, false, 0.005);

    // Fractional skews from 0.01 to 47.3 samples, both signs, on both legs
    // and both carrier families, with two channels inverted.
    std::vector<double> d(16, 0.0);
    d[2] = 0.01;    // ch3
    d[5] = 0.1;     // ch6
    d[8] = 0.5;     // ch9
    d[11] = -0.25;  // ch12
    d[13] = 47.3;   // ch14: more than a 1 kHz carrier period would wrap
    d[0] = 0.03;    // ch1
    scenario("skews + inversions", prof, d, {5, 16}, false, 0.005);

    // Same with TPDF dither at the 24-bit LSB.
    scenario("skews + inversions, dithered", prof, d, {2, 11}, true, 0.005);

    if (failures) { std::printf("%d check(s) failed\n", failures); return 1; }
    std::printf("all coherence tests passed\n");
    return 0;
}
