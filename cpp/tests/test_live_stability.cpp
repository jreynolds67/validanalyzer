// Reading stability: inputs that must not disturb, or must be reported.
//
// One 720p59.94 loopback run, its audio edited before the reader sees it:
//   ch 3     ch1 + ch2 summed (a mono-summed pair): the gaps become -6 dB
//   ch 4     ch5 + ch6 summed   dips. Must read MONO_SUM_SUSPECT, not "not VALID".
//   ch 7     2 ms late for one 4 s span (one outlier cycle): shown at once
//            (step out, step back: two events), never leaving LOCKED, and
//            back on the old reading after.
//   ch 9     3 ms late from 30 s on (a real retiming): must log one step,
//            stay LOCKED through it and read the new offset.
// Every cycle must be paired with the same video epoch on all channels.
//
//   test_live_stability <docs/profiles dir>
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"

#include <cmath>
#include <cstdio>
#include <map>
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

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: test_live_stability <profiles dir>\n");
        return 2;
    }
    const std::string dir = argv[1];
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    gen::LoopbackOptions o;
    o.realtime = false;
    gen::LoopbackSource src(g, o);

    live::Config cfg;
    cfg.format = src.format();
    cfg.profile = profile::load(dir + "/valid8_720p5994.json");
    live::Analyzer an(cfg);

    constexpr int fs = 48000;
    const long long frames = 60 + 14 * 240;
    const double outlier_from = 37.0, outlier_to = 41.0, step_at = 30.0;
    std::vector<double> buf, hist7, hist9;  // ch7 and ch9 as generated
    std::map<int, int> steps;
    std::map<int, int> mono_events;
    std::map<int, bool> lost_lock;  // left LOCKED after first locking
    std::map<int, bool> was_locked;
    std::vector<live::Measurement> all;
    long long n = 0;
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) {
            an.push_frame(u.frame, u.t_s);
            if (++n >= frames) break;
            if (n % 30 == 0) {
                for (const auto& c : an.snapshot().channels) {
                    const bool l = c.status == analysis::Status::Locked;
                    if (was_locked[c.channel] && !l) lost_lock[c.channel] = true;
                    was_locked[c.channel] = was_locked[c.channel] || l;
                }
            }
        } else if (u.kind == source::Unit::Kind::Audio) {
            const int nc = u.channels;
            buf.assign(u.audio.begin(), u.audio.end());
            const std::size_t len = buf.size() / static_cast<std::size_t>(nc);
            for (std::size_t i = 0; i < len; ++i) {
                double* s = buf.data() + i * nc;
                const double t = u.t_s + static_cast<double>(i) / fs;
                s[2] = 0.5 * (s[0] + s[1]);
                s[3] = 0.5 * (s[4] + s[5]);
                hist7.push_back(s[6]);
                hist9.push_back(s[8]);
                const std::size_t k = hist7.size() - 1;
                if (t >= outlier_from && t < outlier_to) s[6] = hist7[k - 96];  // 2 ms
                if (t >= step_at) s[8] = hist9[k - 144];                        // 3 ms
            }
            an.push_audio(buf, nc, u.t_s);
        } else if (u.kind == source::Unit::Kind::Discontinuity) {
            an.discontinuity(u.text, u.t_s);
        }
        for (const auto& e : an.take_events()) {
            std::printf("%6.1f %s\n", e.t_s, e.text.c_str());
            int ch = 0;
            if (std::sscanf(e.text.c_str(), "ch%d:", &ch) == 1) {
                if (e.text.find(": step ") != std::string::npos) ++steps[ch];
                if (e.text.find("mono-summed") != std::string::npos) ++mono_events[ch];
            }
        }
        for (auto& m : an.take_measurements()) all.push_back(m);
    }

    const auto s = an.snapshot();
    for (const auto& c : s.channels)
        std::printf("ch%-2d %-16s %-5s f0 %9.3f  median %+8.4f ms  n %lld\n", c.channel,
                    analysis::status_name(c.status), audio::leg_name(c.leg), c.f0_hz.value_or(NAN),
                    c.headline_ms.value_or(NAN), c.n_total);
    auto ch = [&](int c) -> const live::ChannelView& { return s.channels[static_cast<std::size_t>(c - 1)]; };
    const double base = ch(1).headline_ms.value_or(NAN);

    // Mono sum.
    for (int c : {3, 4}) {
        CHECK(ch(c).status == analysis::Status::MonoSumSuspect);
        CHECK(mono_events[c] == 1);
    }
    for (int c = 1; c <= 16; ++c)
        if (c != 3 && c != 4) CHECK(ch(c).status == analysis::Status::Locked && mono_events[c] == 0);

    // One outlier cycle: shown on that cycle only (Jack, Dec 14: readings
    // show at once and settle as they go), then the next cycle steps back.
    int outliers7 = 0, shown7 = 0;
    for (const auto& m : all)
        if (m.channel == 7 && m.delta_ms > base + 1.0) {
            ++outliers7;
            if (std::abs(m.headline_ms - m.delta_ms) < 1e-9) ++shown7;
        }
    std::printf("ch7 outlier cycles: %d, shown at once: %d\n", outliers7, shown7);
    CHECK(outliers7 == 1 && shown7 == 1);
    CHECK(steps[7] == 2);
    CHECK(!lost_lock[7]);
    CHECK(std::abs(ch(7).headline_ms.value_or(NAN) - base) < 0.01);

    // A real step: one event, LOCKED throughout, new level.
    CHECK(steps[9] == 1);
    CHECK(!lost_lock[9]);
    CHECK(std::abs(ch(9).headline_ms.value_or(NAN) - (base + 3.0)) < 0.02);
    for (int c = 1; c <= 16; ++c)
        if (c != 7 && c != 9) CHECK(steps[c] == 0);

    // Each cycle has one video epoch, whichever channel paired it.
    std::size_t split = 0;
    for (std::size_t i = 0; i < all.size(); ++i)
        for (std::size_t j = i + 1; j < all.size(); ++j)
            if (std::abs(all[i].video_epoch_s - all[j].video_epoch_s) < 2.0 &&
                all[i].video_epoch_s != all[j].video_epoch_s) ++split;
    std::printf("%zu measurements, %zu cross-channel pairs with differing video epochs\n", all.size(), split);
    CHECK(split == 0);

    if (failures) std::printf("%d failure(s)\n", failures);
    else std::printf("live stability: all checks passed\n");
    return failures ? 1 : 0;
}
