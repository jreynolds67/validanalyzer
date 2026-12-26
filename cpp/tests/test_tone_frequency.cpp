// A tone's frequency with old sound packets in it (the DeckLink IP HD
// Optical's fault that repeat_repair.hpp repairs, where it could not): one
// short upset must not shift the estimate.
#include "valid/audio.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>
#include <vector>

namespace {
constexpr int kFs = 48000;
constexpr double kPi = 3.14159265358979323846;
constexpr std::size_t kN = std::size_t(1) << 18;  // what live.cpp gives it
int failures = 0;

// A left leg's tone: a 375 ms gap each 4.004 s cycle.
std::vector<double> leg(double f, double t0) {
    std::vector<double> x(kN);
    for (std::size_t i = 0; i < kN; ++i) {
        const double t = t0 + double(i) / kFs;
        x[i] = std::fmod(t, 4.004) < 0.375 ? 0.0 : 0.1 * std::sin(2 * kPi * f * t);
    }
    return x;
}
}  // namespace

int main() {
    std::mt19937 rng(3);
    for (int packets : {0, 1, 8}) {
        double worst = 0;
        for (double f : {979.52, 432.567, 1005.245})
            for (double t0 : {0.6, 2.3}) {
                const auto x = leg(f, t0);
                auto y = x;
                for (int k = 0; k < packets; ++k) {
                    // The first one always lands in the longest stretch of tone.
                    const std::size_t p = k ? 6 * (600 + rng() % (kN / 6 - 700)) : std::size_t((4.004 * std::ceil(t0 / 4.004) - t0 < 2.0 ? 3.0 : 1.5) * kFs);
                    std::copy_n(x.begin() + std::ptrdiff_t(p) - 3072, 6, y.begin() + std::ptrdiff_t(p));
                }
                worst = std::max(worst, std::abs(valid::audio::estimate_frequency(y, kFs).f0_hz - f));
            }
        const bool ok = worst < 0.005;
        std::printf("  %s %d old packets: frequency within %.4f Hz\n", ok ? "ok  " : "FAIL", packets, worst);
        if (!ok) ++failures;
    }
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
