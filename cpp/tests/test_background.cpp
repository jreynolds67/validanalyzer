// Work a live input moves off the measurement thread must read what it
// reads on it, on one 720p59.94 loopback:
//   tone estimates   the same tones, readings and time to LOCKED as when
//                    they are made inside the analysis pass.
//   QR search        the same source and event times.
//
//   test_background <docs/profiles dir>
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"
#include "valid/qrmon.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <thread>
#include <utility>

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
    std::map<std::pair<int, long>, double> delta;  // (channel, cycle) -> ms
    double all_locked = NAN;                       // stream time
    live::Snapshot last;
};

static Run run(const std::string& dir, bool background, double end) {
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    gen::LoopbackOptions o;
    o.realtime = false;
    gen::LoopbackSource src(g, o);
    live::Config cfg;
    cfg.format = src.format();
    cfg.profile = profile::load(dir + "/valid8_720p5994.json");
    cfg.background_estimates = background;
    live::Analyzer an(cfg);
    Run r;
    long long n = 0;
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) {
            an.push_frame(u.frame, u.t_s);
            if (u.t_s >= end) break;
            // Faster than real time, the stream would outrun the estimates.
            if (background && u.t_s > 5) std::this_thread::sleep_for(std::chrono::milliseconds(8));
            if (++n % 15 == 0 && std::isnan(r.all_locked)) {
                const auto s = an.snapshot();
                if (std::all_of(s.channels.begin(), s.channels.end(),
                                [](const auto& c) { return c.status == analysis::Status::Locked; }))
                    r.all_locked = u.t_s;
            }
        } else if (u.kind == source::Unit::Kind::Audio) {
            an.push_audio(u.audio, u.channels, u.t_s);
        }
        for (const auto& m : an.take_measurements()) r.delta[{m.channel, std::lround(m.video_epoch_s / 4.004 * 4)}] = m.delta_ms;
        an.take_events();
    }
    r.last = an.snapshot();
    return r;
}

static double worst(const Run& a, const Run& b, std::size_t& n) {
    double w = 0;
    n = 0;
    for (const auto& [k, d] : a.delta)
        if (const auto it = b.delta.find(k); it != b.delta.end()) {
            w = std::max(w, std::abs(d - it->second));
            ++n;
        }
    return w;
}

int main(int argc, char** argv) {
    if (argc < 2) { std::printf("usage: test_background <profiles dir>\n"); return 2; }
    const std::string dir = argv[1];
    const Run in_pass = run(dir, false, 26), bg = run(dir, true, 26);
    std::size_t n = 0;
    const double w = worst(bg, in_pass, n);
    std::printf("all LOCKED at %.1f s in the pass, %.1f s in the background\n", in_pass.all_locked, bg.all_locked);
    std::printf("same cycles: %zu, max difference %.5f ms\n", n, w);
    CHECK(in_pass.all_locked < 22 && bg.all_locked < 22);
    CHECK(n >= 48 && w < 0.005);
    for (std::size_t c = 0; c < 16; ++c) {
        const auto &a = in_pass.last.channels[c], &b = bg.last.channels[c];
        CHECK(a.f0_hz && b.f0_hz && std::abs(*a.f0_hz - *b.f0_hz) < 0.01);
    }

    {
        gen::GeneratorConfig g;
        g.format = gen::find_format("720p59.94");
        gen::LoopbackOptions o;
        o.realtime = false;
        gen::LoopbackSource src(g, o);
        qrmon::Options q;
        q.background = true;
        qrmon::Monitor mon(q), inline_mon;
        for (int i = 0; i < 240;) {
            const auto u = src.next();
            if (u.kind != source::Unit::Kind::Frame) continue;
            mon.push(u.frame, u.t_s);
            inline_mon.push(u.frame, u.t_s);
            ++i;
        }
        const auto a = mon.sources(), b = inline_mon.sources();
        std::printf("QR: %zu source(s) in the background, %zu inline\n", a.size(), b.size());
        CHECK(a.size() == 1 && b.size() == 1 && a[0]->id == b[0]->id);
        if (a.size() == 1 && b.size() == 1) CHECK(a[0]->events == b[0]->events);
        mon.reset();
        CHECK(mon.sources().empty());
    }
    std::printf(failures ? "%d failure(s)\n" : "ok\n", failures);
    return failures ? 1 : 0;
}
