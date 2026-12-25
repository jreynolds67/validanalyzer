// A rotated picture must not move the reading. The reader times video by
// the clock hand crossing the profile's event angle, so a tilt used to read
// 11 ms per degree off (and upside down, ~2 s) while showing LOCKED. The
// flash's timing does not depend on rotation, so the reader learns the
// angle from it (silently). Gamma must not move the reading either.
//
//   test_rotation <docs/profiles dir> [gamma|large|small]
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <iterator>
#include <numbers>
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
    std::string source;
    double ch1 = NAN;
    bool all_locked = true;
};

// The 720p loopback, luma turned by `deg` about the picture centre
// (bilinear) and, if `gamma` != 1, passed through a gamma curve.
static Result run(const std::string& dir, double deg, double gamma = 1.0) {
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    gen::LoopbackOptions o;
    o.realtime = false;
    gen::LoopbackSource src(g, o);
    live::Config cfg;
    cfg.format = src.format();
    cfg.profile = profile::load(dir + "/valid8_720p5994.json");
    live::Analyzer an(cfg);
    const double c = std::cos(deg * std::numbers::pi / 180), s = std::sin(deg * std::numbers::pi / 180);
    std::vector<std::uint8_t> out;
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) {
            const auto& f = u.frame;
            const int W = f.width, H = f.height;
            const double mx = (W - 1) / 2.0, my = (H - 1) / 2.0;
            out.assign(static_cast<std::size_t>(W) * H, 16);
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    const double dx = x - mx, dy = y - my;
                    const double sx = c * dx + s * dy + mx, sy = -s * dx + c * dy + my;
                    const int x0 = static_cast<int>(std::floor(sx + 1e-9)), y0 = static_cast<int>(std::floor(sy + 1e-9));
                    if (x0 < 0 || y0 < 0 || x0 >= W || y0 >= H) continue;
                    const int x1 = std::min(x0 + 1, W - 1), y1 = std::min(y0 + 1, H - 1);
                    const double fx = std::clamp(sx - x0, 0.0, 1.0), fy = std::clamp(sy - y0, 0.0, 1.0);
                    auto p = [&](int xx, int yy) { return static_cast<double>(f.data[yy * f.stride + xx]); };
                    double v = (1 - fx) * (1 - fy) * p(x0, y0) + fx * (1 - fy) * p(x1, y0) +
                               (1 - fx) * fy * p(x0, y1) + fx * fy * p(x1, y1);
                    if (gamma != 1.0) v = 16 + 219 * std::pow(std::clamp((v - 16) / 219, 0.0, 1.0), gamma);
                    out[static_cast<std::size_t>(y) * W + x] = static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0, 255.0)));
                }
            video::Frame vf;
            vf.data = out.data();
            vf.width = W;
            vf.height = H;
            vf.stride = W;
            an.push_frame(vf, u.t_s);
            if (u.t_s > 36) break;
        } else if (u.kind == source::Unit::Kind::Audio) {
            an.push_audio(u.audio, u.channels, u.t_s);
        }
        an.take_measurements();
        if (std::getenv("VALID_TEST_VERBOSE"))
            for (const auto& e : an.take_events()) std::printf("    %.2f %s\n", e.t_s, e.text.c_str());
    }
    const auto snap = an.snapshot();
    Result r;
    r.source = snap.event_angle_source;
    r.ch1 = snap.channels[0].headline_ms.value_or(NAN);
    for (const auto& ch : snap.channels) r.all_locked &= ch.status == analysis::Status::Locked;
    std::printf("rotation %+.1f deg gamma %.2f: angle %.2f (%s), ch1 %+.4f ms, all locked %d\n", deg, gamma,
                snap.event_angle_deg.value_or(NAN), r.source.c_str(), r.ch1, r.all_locked);
    return r;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: test_rotation <profiles dir> [gamma|large|small]\n");
        return 2;
    }
    const std::string dir = argv[1];
    // Each part is its own ctest test (CMakeLists.txt), so they can run side by side.
    const std::string only = argc > 2 ? argv[2] : "";
    struct Case { const char* part; double deg, gamma; };
    const Case cases[] = {{"gamma", 0, 0.7},   {"gamma", 0, 1.4},    {"large", 180.0, 1.0},
                          {"large", 5.0, 1.0}, {"small", -0.5, 1.0}, {"small", 0.1, 1.0}};
    if (!only.empty() && std::none_of(std::begin(cases), std::end(cases), [&](const Case& c) { return only == c.part; })) {
        std::fprintf(stderr, "no part named %s\n", only.c_str());
        return 2;
    }
    const auto upright = run(dir, 0);
    CHECK(upright.source == "calibrated from flash" && upright.all_locked);
    for (const auto& c : cases) {
        if (!only.empty() && only != c.part) continue;
        const auto r = run(dir, c.deg, c.gamma);
        CHECK(r.all_locked && std::abs(r.ch1 - upright.ch1) < 0.02);
    }
    if (failures) {
        std::printf("%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("all rotation tests passed\n");
    return 0;
}
