// BLITS role detector: synthetic Tech 3304 sequences (13.40 s) and a
// shortened 12.0 s variant, routed in scrambled channel orders, two
// staggered sets, plus non-BLITS channels that must stay unidentified.
#include "valid/blits.hpp"

#include <cmath>
#include <cstdio>
#include <numbers>
#include <random>
#include <string>
#include <vector>

namespace {

constexpr int kFs = 48000;

struct Variant {
    const char* name;
    double period;    // cycle length
    double sec2_end;  // end of the 1 kHz section (L/R)
    double sec3;      // 2 kHz start
};
// Tech 3304: section 2 4.8-9.9 s (+0.3 s silence), section 3 10.2-13.2 s.
constexpr Variant kStd{"Tech 3304 13.40 s", 13.4, 9.9, 10.2};
// A guessed shorter variant (Hitomi shows 12 s): section 2 cut by 1.4 s.
constexpr Variant kShort{"12.0 s variant", 12.0, 8.5, 8.8};

// One sample of BLITS role `role` (0..5 = L R C LFE Ls Rs) at time t.
double blits(const Variant& v, int role, double t, double amp) {
    t = std::fmod(t, v.period);
    if (t < 0) t += v.period;
    static const double hz[] = {880, 880, 1320, 82.5, 660, 660};
    const double b0 = 0.8 * role;
    if (t >= b0 && t < b0 + 0.6) return amp * std::sin(2 * std::numbers::pi * hz[role] * (t - b0));
    if (role == 1 && t >= 4.8 && t < v.sec2_end) return amp * std::sin(2 * std::numbers::pi * 1000 * t);
    if (role == 0 && t >= 4.8 && t < v.sec2_end) {
        const double u = t - 4.8;
        const bool on = u < 1.0 || (u >= 1.3 && u < 1.6) || (u >= 1.9 && u < 2.2) || (u >= 2.5 && u < 2.8) || u >= 3.1;
        return on ? amp * std::sin(2 * std::numbers::pi * 1000 * t) : 0.0;
    }
    if (t >= v.sec3 && t < v.sec3 + 3.0) return amp * 0.5 * std::sin(2 * std::numbers::pi * 2000 * (t - v.sec3));
    return 0.0;
}

// A VALID-like channel: steady tone with a 375 ms gap every 4 s.
double valid_tone(double hz, double t, double amp) {
    return std::fmod(t, 4.004) < 0.375 ? 0.0 : amp * std::sin(2 * std::numbers::pi * hz * t);
}

struct Route { int kind; int role; double stagger; };  // kind 0 = BLITS, 1 = VALID, 2 = noise

bool run(const Variant& v, const std::vector<Route>& routes, const std::vector<std::string>& want,
         const std::vector<int>& want_set, double seconds) {
    const int nch = static_cast<int>(routes.size());
    valid::blits::Detector det(kFs);
    std::mt19937 rng(7);
    std::normal_distribution<double> noise(0.0, 1e-4);  // -80 dBFS floor
    const double amp = std::pow(10.0, -18.0 / 20.0);  // -18 dBFS peak
    std::vector<double> block;
    const int chunk = 1920;  // 40 ms units, like the live loop
    const long long total = static_cast<long long>(seconds * kFs);
    for (long long n0 = 0; n0 < total; n0 += chunk) {
        block.assign(static_cast<std::size_t>(chunk) * nch, 0.0);
        for (int f = 0; f < chunk; ++f) {
            const double t = double(n0 + f) / kFs;
            for (int c = 0; c < nch; ++c) {
                const auto& r = routes[c];
                double x = r.kind == 0 ? blits(v, r.role, t - r.stagger, amp)
                         : r.kind == 1 ? valid_tone(r.role == 0 ? 979.52 : 432.567, t, amp)
                                       : 0.05 * std::sin(2 * std::numbers::pi * 300 * t) *
                                             std::sin(2 * std::numbers::pi * 3.1 * t) +
                                         0.04 * std::sin(2 * std::numbers::pi * 1730 * t);  // speech-ish
                block[static_cast<std::size_t>(f) * nch + c] = x + noise(rng);
            }
        }
        det.push(block, nch);
    }
    const auto res = det.results();
    bool ok = true;
    for (int c = 0; c < nch; ++c) {
        const std::string got = res[c].role.value_or("-");
        const bool pass = got == want[c] && res[c].set == want_set[c];
        ok = ok && pass;
        std::printf("  ch%-2d %-6s set %d  period %s  %s\n", c + 1, got.c_str(), res[c].set,
                    res[c].period_s ? (std::to_string(*res[c].period_s).substr(0, 6) + " s").c_str() : "-",
                    pass ? "ok" : ("FAIL, want " + want[c] + " set " + std::to_string(want_set[c])).c_str());
    }
    return ok;
}

}  // namespace

int main() {
    bool ok = true;
    for (const Variant* v : {&kStd, &kShort}) {
        std::printf("%s, standard routing on 1-6, VALID on 7-8:\n", v->name);
        ok &= run(*v,
                  {{0, 0, 0}, {0, 1, 0}, {0, 2, 0}, {0, 3, 0}, {0, 4, 0}, {0, 5, 0}, {1, 0, 0}, {1, 1, 0}},
                  {"L", "R", "C", "LFE", "Ls", "Rs", "-", "-"}, {1, 1, 1, 1, 1, 1, 0, 0}, 3 * v->period);
        std::printf("%s, scrambled routing, two sets 3.3 s apart, speech-like ch13:\n", v->name);
        ok &= run(*v,
                  {{0, 5, 0}, {0, 4, 0}, {0, 1, 0}, {0, 0, 0}, {0, 3, 0}, {0, 2, 0},
                   {0, 0, 3.3}, {0, 1, 3.3}, {0, 4, 3.3}, {0, 5, 3.3}, {0, 2, 3.3}, {0, 3, 3.3}, {2, 0, 0}},
                  {"Rs", "Ls", "R", "L", "LFE", "C", "L", "R", "Ls", "Rs", "C", "LFE", "-"},
                  {1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 0}, 3 * v->period);
        std::printf("%s, lone Rs with L and C in its set:\n", v->name);
        ok &= run(*v, {{0, 0, 0}, {0, 2, 0}, {0, 5, 0}}, {"L", "C", "Rs"}, {1, 1, 1}, 3 * v->period);
    }
    std::printf("%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
