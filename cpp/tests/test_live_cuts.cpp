// Live loop on a switcher's output: one continuous timeline (no
// discontinuity) whose programme changes under the reader.
//
// The 720p59.94 loopback is buffered and, from the cut, replayed late by
// some frames (and the matching audio), as a cut to the same programme on
// another path would look:
//   av N     picture and sound cut together, N frames: the A/V truth is
//            unchanged, so no reading may move
//   video N  picture only: the truth moves by N frames at once
//   audio N  sound only: likewise, the other way
//   camera   15 s of a moving picture with no clock (audio still VALID),
//            then the programme back 80 frames late: no reading during
//            the camera, the right one after
//   av 40    ...with the jump inside the gap that marks the event in the sound
//   dip N    av, and 0.6 s after the cut, before the first flash, the middle of
//            the picture is 7 % darker for a few frames: not the clock's flash
//   move     the picture moved 60 px right and down (a DVE): the clock must
//            be found again where it now is
// After every cut, a LOCKED reading must be the truth (within 0.05 ms),
// and every channel must give a LOCKED reading on the truth from after the
// cut within a deadline.
//
//   test_live_cuts <docs/profiles dir> [case [-v]]
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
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

struct Case {
    const char* name;
    std::string mode;     // av | dip | video | audio | camera | move
    int frames;           // delay from the cut
    double deadline_s;    // all 16 LOCKED on the truth by cut + this
};

static bool verbose = false;

static void run(const std::string& dir, const Case& k) {
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    gen::LoopbackOptions o;
    o.realtime = false;
    gen::LoopbackSource src(g, o);
    live::Config cfg;
    cfg.format = src.format();
    cfg.profile = profile::load(dir + "/valid8_720p5994.json");
    live::Analyzer an(cfg);
    const int W = cfg.format.width, H = cfg.format.height;
    const double fps = cfg.format.fps();
    const double cut = 30.0, gap = k.mode == "camera" ? 15.0 : 0.0, end = cut + gap + k.deadline_s + 4.0;
    const bool vshift = k.mode != "audio", ashift = k.mode != "video";
    const long long dn = std::llround(k.frames / fps * 48000.0);
    // The truth after the cut, ms (+ = audio late): the picture later by
    // the delay reads the audio earlier.
    const double moved = (vshift ? -1.0 : 0.0) * k.frames / fps * 1000.0 + (ashift ? 1.0 : 0.0) * dn / 48.0;

    std::deque<std::vector<std::uint8_t>> frames;
    std::deque<double> audio;
    long long audio_first = 0;
    std::vector<std::uint8_t> shown(static_cast<std::size_t>(W) * H), noise(shown.size());
    std::uint32_t rng = 7;
    std::vector<double> out;
    double t0a = -1;
    std::array<double, 16> base{};
    bool have_base = false;
    int wrong = 0, during_gap = 0;
    // Each channel's first LOCKED reading on the truth from after the cut;
    // all_back: stream time (after the cut) the last of them came.
    std::array<bool, 16> fresh{};
    double all_back = -1;
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) {
            frames.emplace_back(shown.size());
            for (int y = 0; y < H; ++y) std::memcpy(frames.back().data() + static_cast<std::size_t>(y) * W, u.frame.data + y * u.frame.stride, W);
            while (static_cast<int>(frames.size()) > k.frames + 1) frames.pop_front();
            const std::uint8_t* p = frames.back().data();
            if (u.t_s >= cut && u.t_s < cut + gap) {
                for (auto& b : noise) { rng = rng * 1664525u + 1013904223u; b = static_cast<std::uint8_t>(16 + (rng >> 24) % 200); }
                p = noise.data();
            } else if (u.t_s >= cut + gap && vshift) {
                p = frames.front().data();
                if (k.mode == "move") {
                    std::fill(shown.begin(), shown.end(), 16);
                    for (int y = 60; y < H; ++y) std::memcpy(shown.data() + static_cast<std::size_t>(y) * W + 60, p + static_cast<std::size_t>(y - 60) * W, W - 60);
                    p = shown.data();
                }
            }
            if (const double q = (u.t_s - cut - 0.6) * fps; k.mode == "dip" && std::abs(q) < 4) {
                std::memcpy(shown.data(), p, shown.size());
                for (int y = -100; y <= 100; ++y)
                    for (int x = -100; x <= 100; ++x)
                        if (x * x + y * y <= 10000) {
                            auto& b = shown[static_cast<std::size_t>(H / 2 + y) * W + W / 2 + x];
                            b = static_cast<std::uint8_t>(b * (1 - 0.07 * (1 - std::abs(q) / 4)));
                        }
                p = shown.data();
            }
            an.push_frame(video::Frame{p, W, H, W}, u.t_s);
            if (u.t_s >= end) break;
        } else if (u.kind == source::Unit::Kind::Audio) {
            const int nc = u.channels;
            const long long n = static_cast<long long>(u.audio.size()) / nc;
            if (t0a < 0) t0a = u.t_s;
            const long long first = std::llround((u.t_s - t0a) * 48000.0);
            for (double s : u.audio) audio.push_back(s);
            while (static_cast<long long>(audio.size()) / nc > dn + 96000) {
                for (int c = 0; c < nc; ++c) audio.pop_front();
                ++audio_first;
            }
            out.assign(u.audio.begin(), u.audio.end());
            if (ashift)
                for (long long i = 0; i < n; ++i)
                    if (u.t_s + static_cast<double>(i) / 48000.0 >= cut + gap)
                        for (int c = 0; c < nc; ++c) out[i * nc + c] = audio[(first + i - dn - audio_first) * nc + c];
            an.push_audio(out, nc, u.t_s);
        }
        for (const auto& m : an.take_measurements()) {
            if (m.family != std::string("VALID") || m.channel < 1 || m.channel > 16) continue;
            const std::size_t ci = static_cast<std::size_t>(m.channel - 1);
            if (m.audio_epoch_s < cut - 1.0) {
                if (m.status == analysis::Status::Locked) base[ci] = m.headline_ms;
                continue;
            }
            if (m.audio_epoch_s >= cut && m.audio_epoch_s < cut + gap) { ++during_gap; continue; }
            const double truth = base[ci] + (m.audio_epoch_s >= cut + gap ? moved : 0.0);
            if (m.audio_epoch_s >= cut + gap && m.status == analysis::Status::Locked && std::abs(m.delta_ms - truth) <= 0.05 &&
                std::abs(m.headline_ms - truth) <= 0.05 && !fresh[ci]) {
                fresh[ci] = true;
                if (std::all_of(fresh.begin(), fresh.end(), [](bool b) { return b; })) all_back = an.snapshot().stream_time_s - (cut + gap);
            }
            if (m.status == analysis::Status::Locked && std::abs(m.delta_ms - truth) > 0.05) {
                if (wrong < 4) std::printf("  %s: ch%d a %.2f s reads %+.3f ms LOCKED, truth %+.3f\n", k.name, m.channel, m.audio_epoch_s, m.delta_ms, truth);
                ++wrong;
            }
        }
        for (const auto& e : an.take_events())
            if (verbose && e.t_s > cut - 1.0) std::printf("    %7.2f %s\n", e.t_s, e.text.c_str());
        if (!have_base && u.t_s > cut - 1.0) {
            const auto s = an.snapshot();
            have_base = std::all_of(s.channels.begin(), s.channels.end(), [](const auto& c) { return c.status == analysis::Status::Locked; });
            CHECK(have_base);
            have_base = true;
        }
    }
    std::printf("%-10s wrong LOCKED %d, readings during the camera %d, all 16 back on the truth after %.1f s (deadline %.0f)\n",
                k.name, wrong, during_gap, all_back, k.deadline_s);
    CHECK(wrong == 0);
    CHECK(during_gap == 0);
    CHECK(all_back >= 0 && all_back <= k.deadline_s);
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: test_live_cuts <profiles dir>\n");
        return 2;
    }
    const std::string dir = argv[1];
    const Case cases[] = {
        {"av 1", "av", 1, 10},
        {"av 5", "av", 5, 10},
        {"av 80", "av", 80, 14},
        {"av 40", "av", 40, 14},
        {"dip 150", "dip", 150, 14},
        {"video 20", "video", 20, 10},
        {"audio 20", "audio", 20, 10},
        {"camera", "camera", 80, 10},
        {"move", "move", 0, 20},
    };
    const std::string only = argc > 2 ? argv[2] : "";
    verbose = argc > 3;
    for (const auto& k : cases)
        if (only.empty() || only == k.name) run(dir, k);
    if (failures) std::printf("%d failure(s)\n", failures);
    else std::printf("live cuts: all checks passed\n");
    return failures ? 1 : 0;
}
