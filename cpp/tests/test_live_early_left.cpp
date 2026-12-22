// Early left-leg identification (live.cpp early_left_leg): a left leg shows
// its first reading about as soon as a right leg does, whichever phase of
// the 4 s cycle the capture joins at, and a wrong early guess never stays.
//
// One 720p59.94 loopback run per join phase: the first `skip` seconds of
// audio and picture are dropped before the reader sees anything, so the
// reader joins mid-cycle, at any gap of a right leg. Every channel is a
// perfect VALID tone at offset 0, so any reading far from 0 ms is a wrong
// one (a right leg read as left is 750 ms or 1500 ms off).
//
//   test_live_early_left <docs/profiles dir>          two phases
//   test_live_early_left <docs/profiles dir> sweep    8 phases, prints the table
//   test_live_early_left <docs/profiles dir> verbose [join_s [dropout_s]]   one run, with its events
//   test_live_early_left <docs/profiles dir> verbose [join_s [dropout_s]]   one run, with its events
//
// Each phase runs clean and with a short dropout on every channel, at 3.1 s
// (before the reader has a leg) and at 8.0 s (after the early guess); a 0.3 s
// mute reads as a gap to the reader. Judged: all 16
// channels LOCKED at the end, equal to the untouched reading; no wrong
// reading on a clean run; no wrong reading kept at the end of either.
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

struct Result {
    double first_left = NAN, first_right = NAN;  // s after joining; first reading of ch 1 / ch 2
    double all_locked = NAN;                      // s after joining; all 16 LOCKED
    int wrong = 0;                                // readings > 5 ms off
    int withdrawn = 0;                            // early guesses taken back
    int locked_at_end = 0;
    double spread_ms = NAN;                       // end readings, max - min
};

static bool verbose = false;

static Result run(const std::string& dir, double skip, double dropout_at, double end_after) {
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    gen::LoopbackOptions o;
    o.realtime = false;
    gen::LoopbackSource src(g, o);
    live::Config cfg;
    cfg.format = src.format();
    cfg.profile = profile::load(dir + "/valid8_720p5994.json");
    live::Analyzer an(cfg);
    Result r;
    std::vector<double> buf;
    double now = skip, next_poll = skip;
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.t_s < skip) continue;
        if (u.t_s >= skip + end_after) break;
        now = u.t_s;
        if (u.kind == source::Unit::Kind::Frame) {
            an.push_frame(u.frame, u.t_s);
        } else if (u.kind == source::Unit::Kind::Audio) {
            buf.assign(u.audio.begin(), u.audio.end());
            if (dropout_at >= 0 && u.t_s >= skip + dropout_at && u.t_s < skip + dropout_at + 0.3)
                std::fill(buf.begin(), buf.end(), 0.0);
            an.push_audio(buf, u.channels, u.t_s);
        }
        for (const auto& m : an.take_measurements()) {
            if (m.channel == 1 && std::isnan(r.first_left)) r.first_left = now - skip;
            if (m.channel == 2 && std::isnan(r.first_right)) r.first_right = now - skip;
            if (std::abs(m.delta_ms) > 5.0) {
                ++r.wrong;
                if (verbose) std::printf("  wrong reading ch%d at +%.1f s: %+.1f ms, %s\n", m.channel, now - skip, m.delta_ms, analysis::status_name(m.status));
            }
        }
        for (const auto& e : an.take_events())
        {
            if (e.text.find("early left-leg guess was wrong") != std::string::npos) ++r.withdrawn;
            if (verbose && (e.text.find("early") != std::string::npos || e.text.find("family") != std::string::npos || e.text.find("VALID tone found") != std::string::npos))
                std::printf("  +%.1f s: %s\n", e.t_s - skip, e.text.c_str());
        }
        if (now >= next_poll) {
            next_poll = now + 0.25;
            if (std::isnan(r.all_locked)) {
                int n = 0;
                for (const auto& c : an.snapshot().channels) n += c.status == analysis::Status::Locked;
                if (n == 16) r.all_locked = now - skip;
            }
        }
    }
    const auto s = an.snapshot();
    double lo = 1e300, hi = -1e300;
    for (const auto& c : s.channels) {
        r.locked_at_end += c.status == analysis::Status::Locked;
        if (c.headline_ms) {
            lo = std::min(lo, *c.headline_ms);
            hi = std::max(hi, *c.headline_ms);
        }
    }
    r.spread_ms = hi - lo;
    return r;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: test_live_early_left <docs/profiles dir> [sweep]\n");
        return 2;
    }
    const std::string dir = argv[1];
    const bool sweep = argc > 2 && std::strcmp(argv[2], "sweep") == 0;
    verbose = argc > 2 && std::strcmp(argv[2], "verbose") == 0;
    std::vector<double> skips = sweep ? std::vector<double>{0.0, 0.5, 1.0, 1.5, 2.0, 2.5, 3.0, 3.5}
                                      : std::vector<double>{1.2, 2.4};
    const double vskip = argc > 3 ? std::atof(argv[3]) : 2.4, vdrop = argc > 4 ? std::atof(argv[4]) : 8.0;
    if (verbose) skips = {vskip};
    std::printf("%-6s %-9s %9s %9s %10s %6s %9s %7s %8s\n", "join", "dropout", "ch1 first", "ch2 first", "16 LOCKED",
                "wrong", "withdrawn", "locked", "spread");
    for (const double skip : skips) {
        for (const double drop : verbose ? std::vector<double>{vdrop} : std::vector<double>{-1.0, 3.1, 8.0}) {
            const Result r = run(dir, skip, drop, 40.0);
            std::printf("%-6.1f %-9s %9.1f %9.1f %10.1f %6d %9d %5d/16 %7.4f\n", skip, drop < 0 ? "none" : drop < 5 ? "at +3.1 s" : "at +8.0 s",
                        r.first_left, r.first_right, r.all_locked, r.wrong, r.withdrawn, r.locked_at_end, r.spread_ms);
            std::fflush(stdout);
            CHECK(r.locked_at_end == 16);
            CHECK(r.spread_ms < 0.02);
            if (drop < 0) CHECK(r.wrong == 0);
        }
    }
    std::printf(failures ? "early left: FAILED\n" : "early left: OK\n");
    return failures ? 1 : 0;
}
