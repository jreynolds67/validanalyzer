// The FIR filter (dsp::fir_filter) works block by block. It must give the
// first x.size() samples of the full convolution, whatever the lengths, and
// for the reader's own filter differ from a single transform over the whole
// input by rounding only.

#include "valid/dsp.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numbers>
#include <random>
#include <string>
#include <utility>
#include <vector>

using namespace valid;
using dsp::cplx;

namespace {

int failures = 0;
void expect(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}

std::vector<cplx> direct(const std::vector<double>& h, const std::vector<cplx>& x) {
    std::vector<cplx> y(x.size());
    for (std::size_t i = 0; i < x.size(); ++i)
        for (std::size_t k = 0; k < h.size() && k <= i; ++k) y[i] += h[k] * x[i - k];
    return y;
}

std::vector<cplx> one_transform(const std::vector<double>& h, const std::vector<cplx>& x) {
    std::size_t m = 1;
    while (m < x.size() + h.size() - 1) m <<= 1;
    std::vector<cplx> a(m), b(m);
    std::copy(x.begin(), x.end(), a.begin());
    std::copy(h.begin(), h.end(), b.begin());
    dsp::fft(a);
    dsp::fft(b);
    for (std::size_t k = 0; k < m; ++k) a[k] *= b[k];
    dsp::fft(a, true);
    a.resize(x.size());
    for (auto& v : a) v /= static_cast<double>(m);
    return a;
}

double worst(const std::vector<cplx>& a, const std::vector<cplx>& b) {
    double w = 0;
    for (std::size_t i = 0; i < a.size(); ++i) w = std::max(w, std::abs(a[i] - b[i]));
    return w;
}

}  // namespace

int main() {
    std::mt19937 rng(7);
    std::uniform_real_distribution<double> u(-1, 1);
    std::printf("against the direct sum\n");
    // Shorter than the filter, one block exactly, a sample either side of a
    // block's edge, several blocks. 65 taps: blocks of 512, 448 outputs.
    for (const auto& [l, n] : std::vector<std::pair<std::size_t, std::size_t>>{
             {1, 1}, {1, 100}, {5, 3}, {65, 1}, {65, 64}, {65, 447}, {65, 448}, {65, 449}, {65, 896}, {65, 897}, {65, 3000}, {64, 1234}}) {
        std::vector<double> h(l);
        std::vector<cplx> x(n);
        for (auto& v : h) v = u(rng);
        for (auto& v : x) v = {u(rng), u(rng)};
        const auto y = dsp::fir_filter(h, x);
        const double w = y.size() == n ? worst(y, direct(h, x)) : INFINITY;
        char b[120];
        std::snprintf(b, sizeof b, "%zu taps, %zu samples: worst difference %.1e", l, n, w);
        expect(w < 1e-12, b);
    }
    expect(dsp::fir_filter(std::vector<double>{1.0, 2.0}, std::vector<cplx>{}).empty(), "no samples, no output");

    std::printf("the reader's filter (1921 taps) on a tone with a gap\n");
    const auto h = dsp::firwin_lowpass(1921, 100.0, 48000);
    for (std::size_t n : {std::size_t(48000), std::size_t(96000), std::size_t(96801), std::size_t(384000)}) {
        std::vector<cplx> x(n);
        for (std::size_t i = 0; i < n; ++i) {
            const bool gap = i % 48000 > 20000 && i % 48000 < 38000;
            const double p = 2 * std::numbers::pi * 2 * 979.52 * static_cast<double>(i) / 48000;
            if (!gap) x[i] = {0.05 + 0.05 * std::cos(p), 0.05 * std::sin(p)};
        }
        const double w = worst(dsp::fir_filter(h, x), one_transform(h, x));
        char b[120];
        std::snprintf(b, sizeof b, "%zu samples: worst difference %.1e of a 0.05 tone", n, w);
        expect(w < 1e-15, b);
    }
    std::printf("%s\n", failures ? "FAILED" : "all ok");
    return failures ? 1 : 0;
}
