// BLITS role detector: synthetic Tech 3304 sequences (13.40 s) and a
// shortened 12.0 s variant, routed in scrambled channel orders, two
// staggered sets, plus non-BLITS channels that must stay unidentified.
#include "valid/blits.hpp"

#include <cmath>
#include <cstdlib>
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
    double sec3_len;  // 2 kHz length
    double k = 1.0;   // stretch of every gate (1.001: three 4.004 s cycles)
    double sec3_hz = 2000.0;  // 1500: commercial generator's BLITS2 (group 2)
};
// Tech 3304: section 2 4.8-9.9 s (+0.3 s silence), section 3 10.2-13.2 s.
constexpr Variant kStd{"Tech 3304 13.40 s", 13.4, 9.9, 10.2, 3.0};
// The 12 s ring variant, as the commercial generator's clock ring maps it (valid/blits_ring.hpp):
// sections 1-2 as Tech 3304, 0.2 s silence, 2 kHz 10.1-11.8 s, 0.2 s
// silence; three VALID cycles long, so x1.001 at 59.94.
constexpr Variant kRing{"Ring 12.012 s (ring map)", 12.012, 9.9, 10.1, 1.7, 1.001};
constexpr Variant kRing2{"Ring BLITS2 (1.5 kHz)", 12.012, 9.9, 10.1, 1.7, 1.001, 1500.0};

// One sample of BLITS role `role` (0..5 = L R C LFE Ls Rs) at time t.
double blits(const Variant& v, int role, double t, double amp) {
    t = std::fmod(t, v.period);
    if (t < 0) t += v.period;
    t /= v.k;  // gates in nominal seconds
    static const double hz[] = {880, 880, 1320, 82.5, 660, 660};
    const double b0 = 0.8 * role;
    if (t >= b0 && t < b0 + 0.6) return amp * std::sin(2 * std::numbers::pi * hz[role] * (t - b0));
    if (role == 1 && t >= 4.8 && t < v.sec2_end) return amp * std::sin(2 * std::numbers::pi * 1000 * t);
    if (role == 0 && t >= 4.8 && t < v.sec2_end) {
        const double u = t - 4.8;
        const bool on = u < 1.0 || (u >= 1.3 && u < 1.6) || (u >= 1.9 && u < 2.2) || (u >= 2.5 && u < 2.8) || u >= 3.1;
        return on ? amp * std::sin(2 * std::numbers::pi * 1000 * t) : 0.0;
    }
    if (t >= v.sec3 && t < v.sec3 + v.sec3_len) return amp * 0.5 * std::sin(2 * std::numbers::pi * v.sec3_hz * (t - v.sec3));
    return 0.0;
}

// A VALID-like channel: steady tone with a 375 ms gap every 4 s.
double valid_tone(double hz, double t, double amp) {
    return std::fmod(t, 4.004) < 0.375 ? 0.0 : amp * std::sin(2 * std::numbers::pi * hz * t);
}

// A downmix of BLITS roles: sum of the listed roles at 0.707 (C and
// surrounds) or 1.0 (fronts), as an Lo/Ro or mono fold-down would. The
// shared 1 kHz and 2 kHz sections add up in phase, as in a real fold-down.
double mix(const Variant& v, unsigned mask, double t, double amp) {
    double x = 0;
    for (int r = 0; r < 6; ++r)
        if (mask & (1u << r)) x += (r < 2 ? 1.0 : 0.707) * blits(v, r, t, amp);
    return x;
}

struct Route { int kind; int role; double stagger; };  // kind 0 = BLITS, 1 = VALID, 2 = noise, 3 = mix (role = mask)

struct Extra {
    std::vector<std::string> want_mix;    // per channel, roles joined by "+" ("" = none)
    std::vector<double> want_level;       // per channel dBFS (NaN = don't check)
    int want_variant = 0;                 // every BLITS channel's group (0 = don't check)
    bool edges = false;                   // check section-3 end timing
};

bool run(const Variant& v, const std::vector<Route>& routes, const std::vector<std::string>& want,
         const std::vector<int>& want_set, double seconds, const Extra& ex = {}) {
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
                double x = r.kind == 3 ? mix(v, unsigned(r.role), t - r.stagger, amp)
                         : r.kind == 0 ? blits(v, r.role, t - r.stagger, amp)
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
    // Section-3 ends: each must sit on the true end (stagger + sec3 end,
    // modulo the period) to well under a sample.
    if (ex.edges) {
        const auto edges = det.take_edges();
        double worst = 0;
        int n = 0;
        for (const auto& e : edges) {
            const auto& r = routes[size_t(e.channel - 1)];
            const double end = (v.sec3 + v.sec3_len) * v.k + r.stagger;
            const double k = std::round((e.t_end - end) / v.period);
            const double err = (e.t_end - end - k * v.period) * kFs;
            if (getenv("EDGES")) std::printf("    ch%d t_end %.6f len %.4f err %.3f\n", e.channel, e.t_end, e.length, err);
            worst = std::max(worst, std::abs(err));
            ++n;
            if (std::abs(e.length - v.sec3_len * v.k) > 0.05) { ok = false; std::printf("  edge length %.3f s FAIL\n", e.length); }
        }
        std::printf("  %d section-3 ends, worst error %.4f samples\n", n, worst);
        if (n < 2 * nch - 2 || worst > 1.0) { ok = false; std::printf("  edges FAIL\n"); }
    }
    for (int c = 0; c < nch; ++c) {
        const std::string got = res[c].role.value_or("-");
        bool pass = got == want[c] && res[c].set == want_set[c];
        std::string mx;
        for (const auto& x : res[c].roles) mx += (mx.empty() ? "" : "+") + x;
        if (!ex.want_mix.empty()) pass = pass && mx == ex.want_mix[c];
        if (!ex.want_level.empty() && !std::isnan(ex.want_level[c]))
            pass = pass && res[c].level_dbfs && std::abs(*res[c].level_dbfs - ex.want_level[c]) < 0.005;
        if (ex.want_variant && res[c].set) pass = pass && res[c].variant == ex.want_variant;
        ok = ok && pass;
        std::printf("  ch%-2d %-6s mix %-12s grp %d level %s set %d  period %s  %s\n", c + 1, got.c_str(), mx.c_str(),
                    res[c].variant, res[c].level_dbfs ? std::to_string(*res[c].level_dbfs).substr(0, 7).c_str() : "-", res[c].set,
                    res[c].period_s ? (std::to_string(*res[c].period_s).substr(0, 6) + " s").c_str() : "-",
                    pass ? "ok" : ("FAIL, want " + want[c] + " set " + std::to_string(want_set[c])).c_str());
    }
    return ok;
}

}  // namespace

int main() {
    bool ok = true;
    for (const Variant* v : {&kStd, &kRing}) {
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
    const double n = NAN, l18 = -18.0;
    std::printf("Ring: levels and section-3 timing, staggered by a fraction of a sample:\n");
    ok &= run(kRing, {{0, 0, 0}, {0, 1, 1.3e-5}, {0, 2, 0.5 / kFs}, {0, 3, 0}, {0, 4, 7.3 / kFs}, {0, 5, 0}},
              {"L", "R", "C", "LFE", "Ls", "Rs"}, {1, 1, 1, 1, 1, 1}, 3 * kRing.period,
              {{}, {l18, l18, l18, l18, l18, l18}, 1, true});
    std::printf("Ring BLITS2 next to BLITS1, same timing: two groups, two sets:\n");
    {
        // Run the two variants on separate channels by rendering each.
        bool pass = true;
        valid::blits::Detector det(kFs);
        const double amp = std::pow(10.0, -20.0 / 20.0);
        std::vector<double> block;
        const int chunk = 1920, nch = 4;
        for (long long n0 = 0; n0 < static_cast<long long>(3 * kRing.period * kFs); n0 += chunk) {
            block.assign(size_t(chunk) * nch, 0.0);
            for (int f = 0; f < chunk; ++f) {
                const double t = double(n0 + f) / kFs;
                block[size_t(f) * nch + 0] = blits(kRing, 0, t, amp);
                block[size_t(f) * nch + 1] = blits(kRing, 1, t, amp);
                block[size_t(f) * nch + 2] = blits(kRing2, 0, t, amp);
                block[size_t(f) * nch + 3] = blits(kRing2, 1, t, amp);
            }
            det.push(block, nch);
        }
        const auto r = det.results();
        const int want_v[] = {1, 1, 2, 2};
        const char* want_r[] = {"L", "R", "L", "R"};
        for (int c = 0; c < nch; ++c) {
            const bool p = r[c].variant == want_v[c] && r[c].role.value_or("-") == want_r[c] && r[c].level_dbfs &&
                           std::abs(*r[c].level_dbfs + 20.0) < 0.005;
            std::printf("  ch%d %s grp %d set %d level %.4f %s\n", c + 1, r[c].role.value_or("-").c_str(), r[c].variant, r[c].set,
                        r[c].level_dbfs.value_or(NAN), p ? "ok" : "FAIL");
            pass = pass && p;
        }
        pass = pass && r[0].set == r[1].set && r[2].set == r[3].set && r[0].set != r[2].set;
        ok &= pass;
    }
    std::printf("Ring: downmixes (Lo/Ro, mono, L+Ls) beside single stems:\n");
    ok &= run(kRing, {{0, 0, 0}, {0, 1, 0}, {3, 0b010101, 0}, {3, 0b101010, 0}, {3, 0b111111, 0}, {3, 0b010001, 0}, {3, 0b000011, 0}},
              {"L", "R", "-", "-", "-", "-", "-"}, {1, 1, 1, 1, 1, 1, 1}, 3 * kRing.period,
              {{"", "", "L+C+Ls", "R+LFE+Rs", "L+R+C+LFE+Ls+Rs", "L+Ls", "L+R"}, {l18, l18, n, n, n, n, l18}, 1, false});
    std::printf("%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
