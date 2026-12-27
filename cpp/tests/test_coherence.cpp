// Coherence and polarity through the in-app loopback, read blind.
//
// Coherence is each channel's tone timing against the coherence reference
// channel, in samples (Jack, Dec 15, after the commercial generator's manual): the gate
// edge picks the cycle and the carrier zero the fraction, so a whole-signal
// delay shows (1 sample = 1.00, never wrapping) and so does a carrier phase
// shift with the gates left in place. The reference is channel 1 by
// default, checked against the median of channels 1-6; an automatic
// reference that is off moves to the next good channel in 1-6, one the
// operator picked stays (flagged), and with none of 1-6 measuring it falls
// back to channel 7 or later. The reader gets only LoopbackSource units.
//
//   test_coherence <docs/profiles dir>
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"

#include <algorithm>
#include <array>
#include <functional>
#include <optional>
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

static std::vector<std::string> events;

static live::Snapshot run(gen::LoopbackSource& src, const std::string& profile_path, long long frames,
                          const std::function<void(long long)>& on_frame = {}, std::optional<int> pin = {}) {
    live::Config cfg;
    cfg.format = src.format();
    cfg.profile = profile::load(profile_path);
    live::Analyzer an(cfg);
    events.clear();
    if (pin) an.set_coherence_ref(pin);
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
        for (auto& e : an.take_events()) events.push_back(e.text);
        an.take_measurements();
    }
    an.flush();
    return an.snapshot();
}

struct Want {
    int ref = 1;             // expected reference channel
    bool pinned = false, fallback = false, flagged = false;
};

// One scenario: per-channel delays (whole signal) and carrier phase shifts
// in samples, inversions, muted channels. The reader must report each
// channel's (delay + shift) minus the reference's to `tol` samples.
struct Scenario {
    std::vector<double> delay = std::vector<double>(16, 0.0), shift = std::vector<double>(16, 0.0);
    std::vector<int> inverted, muted;
    bool dither = false;
    double tol = 0.01;
    std::optional<int> pin;
    long long frames = 60 + 8 * 240;
};

static void scenario(const char* name, const std::string& prof, const Scenario& sc, const Want& w) {
    gen::GeneratorConfig c;
    c.format = gen::find_format("720p59.94");
    c.audio.dither = sc.dither;
    for (int i = 0; i < gen::kChannels; ++i) {
        c.audio.channel_offset_ms[size_t(i)] = sc.delay[size_t(i)] / c.audio.sample_rate * 1e3;
        c.audio.carrier_shift_samples[size_t(i)] = sc.shift[size_t(i)];
    }
    for (int ch : sc.inverted) c.audio.invert[size_t(ch - 1)] = true;
    for (int ch : sc.muted) c.audio.enabled[size_t(ch - 1)] = false;

    gen::LoopbackOptions opt;
    opt.realtime = false;
    gen::LoopbackSource src(c, opt);
    const auto s = run(src, prof, sc.frames, {}, sc.pin);

    const auto& r = s.coherence_ref;
    std::printf("%s: ref ch%d%s%s%s dev %+.4f over %d  [%s]\n", name, r.channel.value_or(0), r.pinned ? " pinned" : "",
                r.fallback ? " fallback" : "", r.flagged ? " FLAGGED" : "", r.deviation_samples.value_or(NAN), r.compared,
                r.warning.c_str());
    for (const auto& e : events)
        if (e.find("coherence") != std::string::npos) std::printf("  event: %s\n", e.c_str());
    CHECK(r.channel == w.ref);
    CHECK(r.pinned == w.pinned);
    CHECK(r.fallback == w.fallback);
    CHECK(r.flagged == w.flagged);
    const size_t ri = size_t(w.ref - 1);
    const double ref_t = sc.delay[ri] + sc.shift[ri];
    double worst = 0;
    for (const auto& v : s.channels) {
        const size_t i = size_t(v.channel - 1);
        const bool muted = std::find(sc.muted.begin(), sc.muted.end(), v.channel) != sc.muted.end();
        const double want = sc.delay[i] + sc.shift[i] - ref_t;
        const bool want_inv = std::find(sc.inverted.begin(), sc.inverted.end(), v.channel) != sc.inverted.end();
        const double got = v.coherence_samples.value_or(NAN);
        std::printf("  ch %2d %-5s delay %+10.2f shift %+5.2f smp  coh %+10.4f (want %+10.4f, err %+.4f)  %s  carrier-edge %+7.3f\n",
                    v.channel, audio::leg_name(v.leg), sc.delay[i], sc.shift[i], got, want, got - want,
                    v.inverted ? (*v.inverted ? "INV" : "ok ") : "-- ", v.carrier_minus_edge_samples.value_or(NAN));
        if (muted) {
            CHECK(!v.coherence_samples.has_value());
            continue;
        }
        CHECK(v.coherence_samples.has_value());
        CHECK(std::abs(got - want) < sc.tol);
        CHECK(v.inverted.has_value() && *v.inverted == want_inv);
        worst = std::max(worst, std::abs(got - want));
    }
    std::printf("  worst error %.5f samples\n", worst);
}

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: test_coherence <profiles dir>\n"); return 2; }
    const std::string prof = std::string(argv[1]) + "/valid8_720p5994.json";
    const std::vector<double> none(16, 0.0);

    // Clean: no impairments at all. Every channel reads 0 against ch1.
    scenario("clean", prof, Scenario{.tol = 0.005}, Want{});

    // Keyed delays, no phase shift: each reads its delay in samples against
    // ch1, from fractions of a sample to 342.6 ms (16445 samples), on both
    // legs, two channels inverted. Nothing wraps.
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
    scenario("keyed delays", prof, Scenario{.delay = d, .inverted = {5, 16}}, Want{});

    // The manual's example: Ls (ch5 in the 5.1 layout) one sample late
    // reads 1.00, below the ms column's 0.1 ms step.
    {
        Scenario sc;
        sc.delay[4] = 1.0;
        scenario("ch5 one sample late", prof, sc, Want{});
    }

    // Carrier phase shifts with the gates in place, some on delayed legs.
    std::vector<double> p(16, 0.0);
    p[1] = 1.2;    // ch2
    p[3] = 1.2;    // ch4, also +12.5 ms
    p[6] = -0.5;   // ch7, also +34.7 ms
    p[10] = 0.1;   // ch11
    p[12] = 2.0;   // ch13, also +342.6 ms
    p[14] = 0.02;  // ch15
    scenario("phase shifts on delayed and undelayed legs", prof, Scenario{.delay = d, .shift = p, .inverted = {5, 16}}, Want{});

    // Same with TPDF dither at the 24-bit LSB.
    scenario("phase shifts, dithered", prof, Scenario{.delay = d, .shift = p, .inverted = {2, 11}, .dither = true}, Want{});

    // Channel 1 is the odd one out (1 sample late, the rest of 1-6 in
    // step): the automatic reference moves to ch2, where ch1 reads +1.00.
    {
        Scenario sc;
        sc.delay[0] = 1.0;
        sc.frames = 60 + 12 * 240;
        scenario("ch1 off: automatic reference moves", prof, sc, Want{.ref = 2});
    }

    // The same with ch1 chosen by the operator: it stays, flagged.
    {
        Scenario sc;
        sc.delay[0] = 1.0;
        sc.pin = 1;
        sc.frames = 60 + 12 * 240;
        scenario("ch1 off, chosen by the operator", prof, sc, Want{.ref = 1, .pinned = true, .flagged = true});
    }

    // A chosen reference elsewhere (ch9): everything reads against it.
    {
        Scenario sc;
        sc.delay = d;
        sc.pin = 9;
        // ch9 is 0.5 samples late on d, so it is flagged against 1-6.
        scenario("operator reference ch9", prof, sc, Want{.ref = 9, .pinned = true, .flagged = true});
    }

    // Channels 1-6 silent: the reference falls back to 7 and up, marked,
    // and is checked there too: ch7 is 34.7 ms late on d, so ch8.
    {
        Scenario sc;
        sc.delay = d;
        sc.muted = {1, 2, 3, 4, 5, 6};
        scenario("ch1-6 silent: fallback", prof, sc, Want{.ref = 8, .fallback = true});
    }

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
            const double want = (ms[i] - ms[0]) * 48.0;  // delays read in samples against ch1
            const double got = v.coherence_samples.value_or(NAN);
            std::printf("  ch %2d f0 %9.3f coh %+9.4f (want %+9.4f)  %s\n", v.channel, v.f0_hz.value_or(NAN), got, want,
                        v.inverted ? (*v.inverted ? "INV" : "ok ") : "-- ");
            CHECK(v.coherence_samples.has_value() && std::abs(got - want) < 0.05);
            CHECK(v.inverted.has_value() && *v.inverted == inv[i]);
        }
    }

    // A phase shift keyed live (the web UI's Phase field), on top of a
    // large delay on another channel: both show, in samples.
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
            const double want = ph[i] + ms[i] * 48.0;
            std::printf("  ch %2d coh %+8.4f (want %+8.4f)  ms %+9.4f\n", v.channel, got, want, v.headline_ms.value_or(NAN));
            CHECK(v.coherence_samples.has_value() && std::abs(got - want) < 0.01);
            CHECK(v.inverted.has_value() && !*v.inverted);
        }
    }

    // Channel 1 goes 1 sample late mid-run (after the reference settled on
    // it): after the hold the automatic reference moves to ch2, logged.
    {
        gen::GeneratorConfig c;
        c.format = gen::find_format("720p59.94");
        gen::LoopbackOptions opt;
        opt.realtime = false;
        gen::LoopbackSource src(c, opt);
        std::array<double, gen::kChannels> ms{};
        std::array<bool, gen::kChannels> inv{};
        ms[0] = 1.0 / 48.0;  // ch1: one sample
        const auto s = run(src, prof, 60 + 16 * 240, [&](long long n) { if (n == 60 + 6 * 240) src.set_offsets(0.0, ms, inv); });
        std::printf("ch1 goes off mid-run: ref ch%d [%s]\n", s.coherence_ref.channel.value_or(0), s.coherence_ref.warning.c_str());
        for (const auto& e : events)
            if (e.find("coherence") != std::string::npos) std::printf("  event: %s\n", e.c_str());
        CHECK(s.coherence_ref.channel == 2);
        CHECK(std::any_of(events.begin(), events.end(),
                          [](const std::string& e) { return e.find("coherence reference ch1 -> ch2") != std::string::npos; }));
        for (const auto& v : s.channels) {
            const double want = v.channel == 1 ? 1.0 : 0.0;
            CHECK(v.coherence_samples.has_value() && std::abs(*v.coherence_samples - want) < 0.01);
        }
    }

    if (failures) { std::printf("%d check(s) failed\n", failures); return 1; }
    std::printf("all coherence tests passed\n");
    return 0;
}
