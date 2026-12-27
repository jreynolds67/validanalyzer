// Short faults in the sound or picture must never leave a wrong number
// marked LOCKED (overnight tests, Dec 22: each case below did, or left
// channels waiting ~30 s).
//
// One 720p59.94 loopback run per case, with the fault put into what the
// reader is given. Channels sit at 0 ms, so any other reading is wrong.
//   swap        left and right of every pair trade places in a 2 s silence:
//               they share a tone, so only the gaps show it (+1500 ms LOCKED
//               until restarted)
//   swapback    the same with no silence, and back again
//   mute N      sound off for 0.3 s at several points of the 4 s cycle
//   muteR1      0.1 s off across the start of a right leg's first gap
//   muteL       the same on a left leg's gap
//   start N     0.3 s off before the channels have a leg
//   black N     picture black for a moment beside the clock's flash (2.5 to
//               10 ms off, LOCKED, for 16 s); also no "phone found" in the phone reader
//   shift       the sound jumps from 100 ms late to on time in the middle of a
//               gap, 20 ms before the late one was due: only the old and the
//               new offset may be read
//
//   test_live_dropouts <docs/profiles dir> [case prefix [-v]]
#include "valid/gen/loopback.hpp"
#include "valid/phone.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

using namespace valid;

static int failures = 0;
static bool verbose = false;
#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            ++failures;                                                              \
        }                                                                            \
    } while (0)

// The generator's cycles start at 1.001 + 4.004 n: the flash, and the left
// legs' gap. Right legs' gaps start 0.75 and 1.5 s after it.
constexpr double kCycle6 = 1.001 + 6 * 4.004;  // 25.025 s

struct Fault {
    double at, length;  // length 0: from `at` to the end
    const char* kind;  // mute, swap, black, shift
};
struct Case {
    const char* name;
    std::vector<Fault> faults;
    double end;         // stream time to stop at
    double deadline_s;  // every channel LOCKED again this long after the last fault
};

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
    const bool picture = std::string(k.faults[0].kind) == "black";
    phone::Config gc;
    gc.format = src.format();
    phone::Analyzer gl(gc);

    double last_end = 0;
    bool shifts = false;
    for (const auto& f : k.faults) {
        last_end = std::max(last_end, f.at + f.length);
        shifts = shifts || f.kind == std::string("shift");
    }
    std::vector<double> buf, past;  // past: every sample so far, for shift
    std::vector<std::uint8_t> black(static_cast<std::size_t>(src.format().width) * src.format().height, 0);
    int wrong = 0, phones = 0, locked_at_end = 0;
    double all_back = -1, poll = last_end;
    auto off = [&](double ms) {
        const double e = std::abs(ms + 0.0104);
        return shifts ? std::min(e, std::abs(ms + 0.0104 - 100.0)) : e;
    };
    for (;;) {
        auto u = src.next();
        if (u.kind == source::Unit::Kind::End || u.t_s >= k.end) break;
        if (u.kind == source::Unit::Kind::Frame) {
            for (const auto& f : k.faults)
                if (f.kind == std::string("black") && u.t_s >= f.at && u.t_s < f.at + f.length) {
                    u.frame.data = black.data();
                    u.frame.stride = u.frame.width;
                    u.frame.cb = u.frame.cr = nullptr;
                }
            an.push_frame(u.frame, u.t_s);
            if (picture) gl.push_frame(u.frame, u.t_s);
        } else if (u.kind == source::Unit::Kind::Audio) {
            const std::size_t nc = static_cast<std::size_t>(u.channels), n = u.audio.size() / nc;
            buf.assign(u.audio.begin(), u.audio.end());
            const std::size_t base = past.size();
            if (shifts) past.insert(past.end(), buf.begin(), buf.end());
            for (std::size_t i = 0; i < n; ++i) {
                const double t = u.t_s + static_cast<double>(i) / 48000.0;
                for (const auto& f : k.faults) {
                    const bool shift = f.kind == std::string("shift");
                    if (shift ? t >= f.at : t < f.at || (f.length > 0 && t >= f.at + f.length)) continue;
                    double* s = &buf[i * nc];
                    const std::string kind = f.kind;
                    if (kind == "mute") std::fill(s, s + nc, 0.0);
                    if (kind == "swap") for (std::size_t c = 0; c + 1 < nc; c += 2) std::swap(s[c], s[c + 1]);
                    if (shift && base + i * nc < 4800 * nc) std::fill(s, s + nc, 0.0);
                    else if (shift) std::copy_n(past.begin() + static_cast<std::ptrdiff_t>(base + i * nc - 4800 * nc), nc, s);
                }
            }
            an.push_audio(buf, u.channels, u.t_s);
        }
        for (const auto& m : an.take_measurements()) {
            if (off(m.delta_ms) <= 0.1 && off(m.headline_ms) <= 0.1) continue;
            if (wrong++ < 4 || verbose)
                std::printf("  %s: ch%d at %.2f s reads %+.3f ms, %s\n", k.name, m.channel, m.audio_epoch_s, m.delta_ms, analysis::status_name(m.status));
        }
        for (const auto& e : an.take_events()) if (verbose) std::printf("    %7.2f %s\n", e.t_s, e.text.c_str());
        for (const auto& e : gl.take_events()) phones += e.text.find("phone found") != std::string::npos;
        if (u.t_s >= poll) {
            poll = u.t_s + 0.1;
            locked_at_end = 0;
            for (const auto& c : an.snapshot().channels) locked_at_end += c.status == analysis::Status::Locked;
            if (locked_at_end < 16) all_back = -1;
            else if (all_back < 0) all_back = u.t_s - last_end;
        }
    }
    std::printf("%-10s wrong readings %d, all 16 LOCKED %.1f s after the fault (deadline %.0f), phones %d\n", k.name, wrong, all_back,
                k.deadline_s, phones);
    std::fflush(stdout);
    CHECK(wrong == 0);
    if (shifts)  // and the new offset has been read, on every channel
        for (const auto& c : an.snapshot().channels) CHECK(c.headline_ms && std::abs(*c.headline_ms + 0.0104) <= 0.1);
    CHECK(locked_at_end == 16);
    CHECK(all_back >= 0 && all_back <= k.deadline_s);
    CHECK(phones == 0);
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: test_live_dropouts <profiles dir> [case prefix [-v]]\n");
        return 2;
    }
    const std::string dir = argv[1];
    const std::string only = argc > 2 ? argv[2] : "";
    verbose = argc > 3;
    const double e = kCycle6;
    const Case cases[] = {
        {"swap", {{e + 2.2, 2.0, "mute"}, {e + 4.2, 0, "swap"}}, e + 27, 18},
        {"swapback", {{e + 2.9, 15.0, "swap"}}, e + 38, 16},
        {"mute 1", {{e + 0.1, 0.3, "mute"}, {e + 8.6, 0.3, "mute"}}, e + 16, 6},
        {"mute 2", {{e + 1.3, 0.3, "mute"}, {e + 11.0, 0.3, "mute"}}, e + 18, 6},
        {"muteR1", {{e + 0.70, 0.1, "mute"}}, e + 9, 6},
        {"muteL", {{e - 0.05, 0.1, "mute"}}, e + 9, 6},
        {"start 1", {{6.0, 0.3, "mute"}}, 28, 20},
        {"start 2", {{10.0, 0.3, "mute"}}, 28, 16},
        {"black 1", {{e + 0.02, 0.1, "black"}}, e + 9, 1},
        {"black 2", {{e - 0.13, 0.1, "black"}}, e + 9, 1},
        {"black 3", {{e - 1.03, 1.0, "black"}}, e + 9, 8},
        {"shift", {{e + 0.08, 0, "shift"}}, e + 16, 12},
    };
    for (const auto& k : cases)
        if (only.empty() || std::string(k.name).rfind(only, 0) == 0) run(dir, k);
    std::printf(failures ? "live dropouts: FAILED\n" : "live dropouts: OK\n");
    return failures ? 1 : 0;
}
