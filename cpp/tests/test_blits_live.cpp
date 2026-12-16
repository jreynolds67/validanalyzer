// BLITS A/V timing, read blind through the in-app loopback (build plan
// item 5): BLITS 5.1 on channels 1-6 with keyed offsets out to +/-6 s,
// VALID on the rest. Each BLITS channel is timed on its 12 s sequence
// against the clock ring's BLITS turn, so offsets past VALID's +/-2 s read
// whole. Every reading must equal its keyed offset plus the loopback's own
// constant, which a zero-offset VALID channel shows. Also checks the tone
// level (true peak, dBFS) on both families.
//
//   test_blits_live <docs/profiles dir>
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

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
    live::Snapshot s;
    int blits_measurements = 0;
};

static Run run(gen::LoopbackSource& src, const std::string& profile_path, long long frames) {
    live::Config cfg;
    cfg.format = src.format();
    cfg.profile = profile::load(profile_path);
    // No 50 Hz profile exists yet: the 59.94 one, overridden (bench use).
    cfg.allow_profile_mismatch = cfg.format.fps() < 59;
    live::Analyzer an(cfg);
    Run r;
    long long n = 0;
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) {
            an.push_frame(u.frame, u.t_s);
            if (++n >= frames) break;
        } else if (u.kind == source::Unit::Kind::Audio) {
            an.push_audio(u.audio, u.channels, u.t_s);
        }
        an.take_events();
        for (const auto& m : an.take_measurements())
            if (std::string(m.family) == "BLITS") {
                ++r.blits_measurements;
                if (std::getenv("BLITS_TRACE"))
                    std::printf("    ch%d a %.6f v %.6f delta %+.4f\n", m.channel, m.audio_epoch_s, m.video_epoch_s, m.delta_ms);
            }
    }
    r.s = an.snapshot();
    return r;
}

static void scenario(const char* name, const std::string& prof, const char* format, double level_dbfs,
                     const std::array<double, gen::kChannels>& ms, double seconds, bool check_roles) {
    gen::GeneratorConfig c;
    c.format = gen::find_format(format);
    c.audio.tone = gen::tone_preset("blits");
    c.audio.tone_dbfs = level_dbfs;
    c.audio.channel_offset_ms = ms;
    gen::LoopbackOptions opt;
    opt.realtime = false;
    gen::LoopbackSource src(c, opt);
    const auto r = run(src, prof, static_cast<long long>(seconds * c.format.fps()));
    std::printf("%s (%s, tone %.1f dBFS)\n", name, format, level_dbfs);
    // The loopback's own constant: the zero-offset VALID channel.
    const auto& ref = r.s.channels[6];
    CHECK(ref.headline_ms.has_value() && ms[6] == 0.0);
    const double bias = ref.headline_ms.value_or(NAN);
    std::printf("  ring turn %s, loopback constant (ch7, VALID) %+.4f ms, %d BLITS readings\n",
                r.s.ring_turn ? std::to_string(*r.s.ring_turn).c_str() : "-", bias, r.blits_measurements);
    const char* roles[] = {"L", "R", "C", "LFE", "Ls", "Rs"};
    double worst = 0;
    for (const auto& v : r.s.channels) {
        const std::size_t i = std::size_t(v.channel - 1);
        const bool blits = i < 6;
        const double want = ms[i] + bias;
        const double got = v.headline_ms.value_or(NAN);
        const auto& br = r.s.blits[i];
        std::printf("  ch %2d %-5s %-4s %-8s keyed %+9.2f  read %+11.4f (err %+.4f)  n %lld  level %+.3f dBFS  role %s grp %d\n",
                    v.channel, v.family.c_str(), audio::leg_name(v.leg), analysis::status_name(v.status), ms[i], got,
                    got - want, v.n_total, v.level_dbfs.value_or(NAN), br.role.value_or("-").c_str(), br.variant);
        CHECK(v.headline_ms.has_value());
        CHECK(v.status == analysis::Status::Locked);
        // BLITS reads ~0.4 sample (0.008 ms) earlier than VALID at 59.94:
        // our generator rounds the 11.8 x 1.001 s section-3 end to a whole
        // sample (566966.4 -> 566966). At 50 the end is exact but falls on a
        // zero of the 2 kHz tone (3400 whole cycles), so muting there is
        // ambiguous by a sample and a fractional delay can read one sample
        // (0.02 ms) late. VALID at 50 Hz runs on the 59.94 profile
        // (overridden; no 50 Hz profile yet): loose.
        const bool fifty = c.format.fps() < 59;
        CHECK(std::abs(got - want) < (blits ? 0.025 : fifty ? 0.05 : 0.005));
        CHECK(v.family == (blits ? "BLITS" : "VALID"));
        CHECK(v.level_dbfs.has_value() && std::abs(*v.level_dbfs - level_dbfs) < 0.01);
        if (blits) {
            // Ls vs Rs comes from burst order within one set: with the two
            // keyed seconds apart they are in different sets, unresolved.
            if (check_roles) CHECK(br.role.value_or("") == roles[i]);
            CHECK(br.variant == 1);
            worst = std::max(worst, std::abs(got - want));
        }
    }
    std::printf("  worst BLITS error %.4f ms\n", worst);
}

// A simulated downmix of the BLITS 5.1 beside it: Lo, Ro and Mono on
// channels 9-11 (the 5.1 on 1-6, VALID ch7 as the loopback reference).
// The reader must hear every folded stem on each and time the fold-down
// like any BLITS channel (its section-3 tone is the stems' in sum).
static void downmix_scenario(const std::string& prof) {
    gen::GeneratorConfig c;
    c.format = gen::find_format("720p59.94");
    c.audio.tone = gen::tone_preset("blits");
    c.audio.tone[8] = gen::ToneRole::BlitsLo;
    c.audio.tone[9] = gen::ToneRole::BlitsRo;
    c.audio.tone[10] = gen::ToneRole::BlitsMono;
    gen::LoopbackOptions opt;
    opt.realtime = false;
    gen::LoopbackSource src(c, opt);
    const auto r = run(src, prof, static_cast<long long>(70 * c.format.fps()));
    std::printf("downmix Lo/Ro/Mono on ch9-11 (720p59.94)\n");
    const double bias = r.s.channels[6].headline_ms.value_or(NAN);
    const std::vector<std::vector<std::string>> want = {
        {"L", "C", "Ls"}, {"R", "C", "Rs"}, {"L", "R", "C", "Ls", "Rs"}};
    for (int k = 0; k < 3; ++k) {
        const std::size_t i = std::size_t(8 + k);
        const auto& v = r.s.channels[i];
        const auto& br = r.s.blits[i];
        std::string heard;
        for (const auto& x : br.roles) heard += (heard.empty() ? "" : "+") + x;
        const double got = v.headline_ms.value_or(NAN);
        std::printf("  ch %2d %-5s %-8s read %+9.4f (err %+.4f)  heard %s  level %+.3f dBFS  grp %d\n", v.channel,
                    v.family.c_str(), analysis::status_name(v.status), got, got - bias, heard.c_str(),
                    v.level_dbfs.value_or(NAN), br.variant);
        CHECK(br.roles == want[std::size_t(k)]);
        CHECK(!br.role.has_value());
        CHECK(v.family == "BLITS");
        CHECK(v.status == analysis::Status::Locked);
        CHECK(std::abs(got - bias) < 0.025);
        CHECK(br.variant == 1);
    }
}

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: test_blits_live <profiles dir>\n"); return 2; }
    const std::string dir = argv[1];

    std::array<double, gen::kChannels> none{};
    scenario("no offsets", dir + "/valid8_720p5994.json", "720p59.94", -20.0, none, 70, true);

    // Offsets past VALID's +/-2 s on BLITS channels, fractional samples
    // included; VALID channels keyed inside +/-2 s.
    std::array<double, gen::kChannels> ms{};
    ms[0] = 0.0;       // L
    ms[1] = 3.3;       // R
    ms[2] = -250.01;   // C
    ms[3] = 2600.0;    // LFE: past +2 s
    ms[4] = -4321.4;   // Ls
    ms[5] = 4700.25;   // Rs: past +4.8 s a reading is shown as RANGE_WARNING
    ms[8] = 12.5;      // ch9 VALID
    ms[15] = -40.0;    // ch16 VALID
    scenario("keyed offsets out to +/-6 s", dir + "/valid8_720p5994.json", "720p59.94", -18.0, ms, 90, false);
    scenario("keyed offsets, 50 Hz", dir + "/valid8_720p5994.json", "720p50", -20.0, ms, 90, false);
    downmix_scenario(dir + "/valid8_720p5994.json");

    if (failures) { std::printf("%d check(s) failed\n", failures); return 1; }
    std::printf("all BLITS live tests passed\n");
    return 0;
}
