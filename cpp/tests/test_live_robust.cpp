// Live loop robustness: inputs the clean loopback never produces.
//
// One 720p59.94 loopback run, its audio edited before the reader sees it:
//   ch 1-4   silent (unused low groups). They must not starve the other
//            channels of their first f0 estimate (they did: 5-16 never
//            locked until end of stream).
//   ch 13    switched to ch 9's tone (1005 Hz) at 20 s with no silence,
//            like a router take: must re-acquire and lock on the new tone.
//   ch 15    a click train (impulsive, no tone segment): must not grow the
//            channel's audio buffer without bound.
//   ch 16    a -80 dBFS noise floor: must read NO_TONE, not "not VALID".
// Everything is judged before flush(), as a live service never flushes.
//
//   test_live_robust <docs/profiles dir>
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"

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

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: test_live_robust <profiles dir>\n");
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

    const long long frames = 60 + 14 * 240;
    const double swap_s = 20.0;
    std::vector<double> buf;
    std::uint32_t rng = 12345;
    bool tone_changed = false;
    std::size_t max_buffered = 0;
    long long n = 0;
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) {
            an.push_frame(u.frame, u.t_s);
            if (++n >= frames) break;
        } else if (u.kind == source::Unit::Kind::Audio) {
            const int nc = u.channels;
            buf.assign(u.audio.begin(), u.audio.end());
            const std::size_t len = buf.size() / static_cast<std::size_t>(nc);
            const auto first = static_cast<long long>(std::llround(u.t_s * 48000.0));
            for (std::size_t i = 0; i < len; ++i) {
                double* s = buf.data() + i * nc;
                for (int c = 0; c < 4; ++c) s[c] = 0.0;
                if (u.t_s + static_cast<double>(i) / 48000.0 >= swap_s) s[12] = s[8];
                s[14] = (first + static_cast<long long>(i)) % 1200 == 0 ? 0.5 : 0.0;
                rng = rng * 1664525u + 1013904223u;
                s[15] = 1e-4 * (static_cast<double>(rng >> 8) / 8388608.0 - 1.0);
            }
            an.push_audio(buf, nc, u.t_s);
            for (int c = 1; c <= 16; ++c) max_buffered = std::max(max_buffered, an.buffered_samples(c));
        } else if (u.kind == source::Unit::Kind::Discontinuity) {
            an.discontinuity(u.text, u.t_s);
        }
        for (const auto& e : an.take_events())
            if (e.text.rfind("ch13: tone changed", 0) == 0) tone_changed = true;
        an.take_measurements();
    }

    const auto s = an.snapshot();
    for (const auto& c : s.channels)
        std::printf("ch%-2d %-16s f0 %9.3f  median %+8.4f ms  n %lld  buffered %.1f s\n", c.channel,
                    analysis::status_name(c.status), c.f0_hz.value_or(NAN), c.headline_ms.value_or(NAN), c.n_total,
                    an.buffered_samples(c.channel) / 48000.0);
    auto status = [&](int ch) { return std::string(analysis::status_name(s.channels[static_cast<std::size_t>(ch - 1)].status)); };
    for (int ch = 1; ch <= 4; ++ch) CHECK(status(ch) == "NO_TONE");
    for (int ch : {5, 6, 7, 8, 9, 10, 11, 12, 14}) CHECK(status(ch) == "LOCKED");
    CHECK(tone_changed);
    CHECK(status(13) == "LOCKED");
    CHECK(std::abs(s.channels[12].f0_hz.value_or(0) - 1005.245) < 1.0);
    CHECK(status(15) != "LOCKED");
    CHECK(status(16) == "NO_TONE");
    // audio_history_s (12 s) + the trim step and search overlap.
    std::printf("largest channel buffer %.1f s\n", max_buffered / 48000.0);
    CHECK(max_buffered <= static_cast<std::size_t>(14.5 * 48000));
    if (failures) std::printf("%d failure(s)\n", failures);
    else std::printf("live robustness: all checks passed\n");
    return failures ? 1 : 0;
}
