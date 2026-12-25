// The gap-start edge estimator must not depend on carrier phase (spec 6.4).
// C++ counterpart of python_deprecated/tests/test_gap_edge.py; needs no exported vectors.
//
// Each edge has an exactly known position, at random carrier phase and a
// random fractional delay (what a resampler or delay line downstream of
// the generator produces), with and without noise.

#include "valid/audio.hpp"
#include "valid/dsp.hpp"

#include <cmath>
#include <cstdio>
#include <numbers>
#include <random>
#include <string>
#include <vector>

using namespace valid;

namespace {

constexpr int kFs = 48000;
constexpr double kPi = std::numbers::pi;

// Exact band-limited fractional delay: phase ramp in the frequency domain
// on a zero-padded power-of-two buffer (same idea as the Python fixture).
std::vector<double> fractional_delay(const std::vector<double>& x, double delay) {
    std::size_t size = 1;
    const std::size_t pad = static_cast<std::size_t>(std::abs(delay)) + 64;
    while (size < x.size() + 2 * pad) size <<= 1;
    std::vector<dsp::cplx> a(size);
    for (std::size_t i = 0; i < x.size(); ++i) a[pad + i] = x[i];
    dsp::fft(a);
    for (std::size_t k = 0; k < size; ++k) {
        double f = static_cast<double>(k) / size;
        if (k > size / 2) f -= 1.0;
        if (k == size / 2) {  // Nyquist: keep the result real
            a[k] *= std::cos(kPi * delay);
            continue;
        }
        a[k] *= std::polar(1.0, -2.0 * kPi * f * delay);
    }
    dsp::fft(a, true);
    std::vector<double> out(x.size());
    for (std::size_t i = 0; i < x.size(); ++i) out[i] = a[pad + i].real() / size;
    return out;
}

struct Stats { double mean, rms, worst; };

Stats edge_errors_us(double f0, int n, double noise_dbfs, bool noisy, unsigned seed) {
    std::mt19937_64 rng(seed);
    std::uniform_real_distribution<double> uphase(0.0, 2 * kPi), udelay(-3.0, 3.0), ucoarse(-1e-3, 1e-3);
    std::normal_distribution<double> noise(0.0, std::pow(10.0, noise_dbfs / 20.0));
    double sum = 0, sum2 = 0, worst = 0;
    for (int k = 0; k < n; ++k) {
        const int n0 = 6000;
        const double phase = uphase(rng);
        const double delay = (k % 2) ? udelay(rng) : 0.0;
        std::vector<double> x(12000);
        for (int i = 0; i < 12000; ++i)
            x[i] = i < n0 ? 0.1 * std::sin(2 * kPi * f0 / kFs * (i - n0) + phase) : 0.0;
        if (delay != 0.0) x = fractional_delay(x, delay);
        if (noisy) for (auto& v : x) v += noise(rng);
        const double truth = (n0 - 0.5 + delay) / kFs;
        const double coarse = truth + ucoarse(rng);
        const double t = audio::fit_gap_start(x, kFs, audio::refine_gap_start(x, kFs, coarse, f0), f0);
        const double e = (t - truth) * 1e6;
        sum += e; sum2 += e * e; worst = std::max(worst, std::abs(e));
    }
    const double mean = sum / n;
    return {mean, std::sqrt(std::max(0.0, sum2 / n - mean * mean)), worst};
}

}  // namespace

int main() {
    const double freqs[] = {432.5674, 1013.986};
    struct Cond { const char* label; bool noisy; double dbfs; double limit_us; };
    const Cond conds[] = {{"clean", false, 0, 0.05}, {"-100 dBFS", true, -100, 1.0}, {"-80 dBFS", true, -80, 2.0},
                          // The tone is -23 dBFS rms: noise 17, 12 and 9 dB below it. The
                          // coarse start alone is up to 1 ms off there.
                          {"-40 dBFS", true, -40, 300}, {"-35 dBFS", true, -35, 500}, {"-32 dBFS", true, -32, 700}};
    bool ok = true;
    unsigned seed = 1;
    for (const auto& c : conds) {
        for (double f0 : freqs) {
            const auto s = edge_errors_us(f0, 60, c.dbfs, c.noisy, seed++);
            const bool pass = s.worst < c.limit_us;
            ok = ok && pass;
            std::printf("%-10s f0 %9.4f  mean %+.3f  rms %.3f  worst %.3f us (limit %.2f)  %s\n",
                        c.label, f0, s.mean, s.rms, s.worst, c.limit_us, pass ? "ok" : "FAIL");
        }
    }
    // VALID8 roles from frequency + leg.
    struct R { double f; valid::audio::Leg leg; const char* want; };
    using L = valid::audio::Leg;
    const R roles[] = {{979.520, L::Left, "L"}, {979.520, L::Right, "R"}, {432.567, L::Left, "C"},
                       {432.567 * 1.001, L::Right, "LFE"}, {989.510, L::Left, "Ls"}, {989.510, L::Right, "Rs"},
                       {436.563, L::Left, "Lo"}, {436.563, L::Right, "Ro"}, {1005.245, L::Left, nullptr},
                       {979.520, L::None, nullptr}, {880.0, L::Left, nullptr}};
    for (const auto& r : roles) {
        const char* got = valid::audio::valid8_role(r.f, r.leg);
        const bool pass = (got == nullptr) == (r.want == nullptr) && (!got || std::string(got) == r.want);
        ok = ok && pass;
        if (!pass) std::printf("role %.3f Hz leg %d: got %s, want %s  FAIL\n", r.f, int(r.leg), got ? got : "none", r.want ? r.want : "none");
    }
    std::printf("%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
