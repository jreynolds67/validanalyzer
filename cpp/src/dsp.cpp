#include "valid/dsp.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <numeric>
#include <stdexcept>

namespace valid::dsp {

namespace {

constexpr double kPi = std::numbers::pi;

bool is_pow2(std::size_t n) { return n && !(n & (n - 1)); }

std::size_t next_pow2(std::size_t n) {
    std::size_t p = 1;
    while (p < n) p <<= 1;
    return p;
}

// Iterative radix-2 Cooley-Tukey. Twiddles are computed directly with
// cos/sin per stage (not by recurrence) to keep errors at ~1e-16 relative.
void fft_pow2(std::vector<cplx>& a, bool inverse) {
    const std::size_t n = a.size();
    if (n <= 1) return;
    for (std::size_t i = 1, j = 0; i < n; ++i) {
        std::size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    const double sign = inverse ? 1.0 : -1.0;
    std::vector<cplx> tw(n / 2);
    for (std::size_t k = 0; k < n / 2; ++k) {
        const double ang = sign * 2.0 * kPi * static_cast<double>(k) / static_cast<double>(n);
        tw[k] = {std::cos(ang), std::sin(ang)};
    }
    for (std::size_t len = 2; len <= n; len <<= 1) {
        const std::size_t half = len / 2, stride = n / len;
        for (std::size_t i = 0; i < n; i += len) {
            for (std::size_t k = 0; k < half; ++k) {
                const cplx u = a[i + k];
                const cplx v = a[i + k + half] * tw[k * stride];
                a[i + k] = u + v;
                a[i + k + half] = u - v;
            }
        }
    }
}

// Bluestein chirp-z for arbitrary n. The chirp exponent k^2 is reduced
// modulo 2n in integer arithmetic first: for n ~ 1e6, pi*k^2/n in double
// would lose most of its precision.
void fft_bluestein(std::vector<cplx>& a, bool inverse) {
    const std::size_t n = a.size();
    const std::size_t m = next_pow2(2 * n - 1);
    const double sign = inverse ? 1.0 : -1.0;
    std::vector<cplx> chirp(n);
    const std::uint64_t two_n = 2 * static_cast<std::uint64_t>(n);
    for (std::size_t k = 0; k < n; ++k) {
        const std::uint64_t kk = (static_cast<std::uint64_t>(k) * k) % two_n;
        const double ang = sign * kPi * static_cast<double>(kk) / static_cast<double>(n);
        chirp[k] = {std::cos(ang), std::sin(ang)};
    }
    std::vector<cplx> u(m), v(m);
    for (std::size_t k = 0; k < n; ++k) u[k] = a[k] * chirp[k];
    v[0] = std::conj(chirp[0]);
    for (std::size_t k = 1; k < n; ++k) v[k] = v[m - k] = std::conj(chirp[k]);
    fft_pow2(u, false);
    fft_pow2(v, false);
    for (std::size_t k = 0; k < m; ++k) u[k] *= v[k];
    fft_pow2(u, true);
    const double scale = 1.0 / static_cast<double>(m);
    for (std::size_t k = 0; k < n; ++k) a[k] = u[k] * scale * chirp[k];
}

}  // namespace

void fft(std::vector<cplx>& a, bool inverse) {
    if (a.size() <= 1) return;
    if (is_pow2(a.size())) fft_pow2(a, inverse);
    else fft_bluestein(a, inverse);
}

std::vector<double> rfft_magnitude(std::span<const double> x) {
    std::vector<cplx> a(x.begin(), x.end());
    fft(a);
    std::vector<double> mag(x.size() / 2 + 1);
    for (std::size_t k = 0; k < mag.size(); ++k) mag[k] = std::abs(a[k]);
    return mag;
}

std::vector<cplx> hilbert(std::span<const double> x) {
    const std::size_t n = x.size();
    std::vector<cplx> a(x.begin(), x.end());
    if (n == 0) return a;
    fft(a);
    // scipy: h[0] = 1; h[1:n/2] = 2; h[n/2] = 1 (even n); h[1:(n+1)/2] = 2 (odd n).
    std::vector<double> h(n, 0.0);
    h[0] = 1.0;
    if (n % 2 == 0) {
        h[n / 2] = 1.0;
        for (std::size_t k = 1; k < n / 2; ++k) h[k] = 2.0;
    } else {
        for (std::size_t k = 1; k < (n + 1) / 2; ++k) h[k] = 2.0;
    }
    for (std::size_t k = 0; k < n; ++k) a[k] *= h[k];
    fft(a, true);
    const double scale = 1.0 / static_cast<double>(n);
    for (auto& v : a) v *= scale;
    return a;
}

std::vector<double> firwin_lowpass(int numtaps, double cutoff_hz, double fs) {
    const double c = cutoff_hz / (0.5 * fs);  // normalised to Nyquist
    const double alpha = 0.5 * (numtaps - 1);
    std::vector<double> h(numtaps);
    double sum = 0.0;
    for (int i = 0; i < numtaps; ++i) {
        const double m = i - alpha;
        const double win = 0.54 - 0.46 * std::cos(2.0 * kPi * i / (numtaps - 1));
        h[i] = c * sinc(c * m) * win;
        sum += h[i];
    }
    for (auto& v : h) v /= sum;
    return h;
}

std::vector<cplx> fir_filter(std::span<const double> taps, std::span<const cplx> x) {
    const std::size_t n = x.size(), l = taps.size();
    const std::size_t m = next_pow2(n + l - 1);
    std::vector<cplx> a(m), b(m);
    std::copy(x.begin(), x.end(), a.begin());
    std::copy(taps.begin(), taps.end(), b.begin());
    fft_pow2(a, false);
    fft_pow2(b, false);
    for (std::size_t k = 0; k < m; ++k) a[k] *= b[k];
    fft_pow2(a, true);
    const double scale = 1.0 / static_cast<double>(m);
    std::vector<cplx> y(n);
    for (std::size_t k = 0; k < n; ++k) y[k] = a[k] * scale;
    return y;
}

std::vector<double> moving_average_same(std::span<const double> x, int k) {
    // numpy 'same' takes full-convolution samples starting at (k-1)/2, so
    // output i averages x[i - k/2 .. i + (k-1)/2] (zeros outside).
    const long long n = static_cast<long long>(x.size());
    const double w = 1.0 / k;
    std::vector<double> out(x.size());
    // Prefix sums of x*w in long double: sliding sums over ~1e6 samples
    // would otherwise accumulate rounding drift.
    std::vector<long double> pre(x.size() + 1, 0.0L);
    for (long long i = 0; i < n; ++i) pre[i + 1] = pre[i] + static_cast<long double>(x[i]) * w;
    const long long left = k / 2, right = (k - 1) / 2;
    for (long long i = 0; i < n; ++i) {
        const long long lo = std::max(0LL, i - left);
        const long long hi = std::min(n - 1, i + right);
        out[i] = static_cast<double>(pre[hi + 1] - pre[lo]);
    }
    return out;
}

double median(std::vector<double> v) {
    if (v.empty()) return std::numeric_limits<double>::quiet_NaN();
    const std::size_t mid = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + mid, v.end());
    const double hi = v[mid];
    if (v.size() % 2) return hi;
    const double lo = *std::max_element(v.begin(), v.begin() + mid);
    return 0.5 * (lo + hi);
}

void unwrap(std::vector<double>& p) {
    // numpy: ddmod = mod(dd + pi, 2pi) - pi, with -pi mapped to +pi when
    // dd > 0; corrections only where |dd| >= pi; cumulative.
    double correction = 0.0;
    double prev = p.empty() ? 0.0 : p[0];
    for (std::size_t i = 1; i < p.size(); ++i) {
        const double raw = p[i];
        const double dd = raw - prev;
        prev = raw;
        double ddmod = dd + kPi;
        ddmod = ddmod - 2.0 * kPi * std::floor(ddmod / (2.0 * kPi)) - kPi;
        if (ddmod == -kPi && dd > 0) ddmod = kPi;
        double ph = ddmod - dd;
        if (std::abs(dd) < kPi) ph = 0.0;
        correction += ph;
        p[i] = raw + correction;
    }
}

Line polyfit1(std::span<const double> x, std::span<const double> y) {
    const std::size_t n = x.size();
    long double mx = 0, my = 0;
    for (std::size_t i = 0; i < n; ++i) { mx += x[i]; my += y[i]; }
    mx /= n; my /= n;
    long double sxx = 0, sxy = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const long double dx = x[i] - mx;
        sxx += dx * dx;
        sxy += dx * (y[i] - my);
    }
    const double slope = static_cast<double>(sxy / sxx);
    return {slope, static_cast<double>(my - slope * mx)};
}

double sinc(double x) {
    if (x == 0.0) return 1.0;
    const double px = kPi * x;
    return std::sin(px) / px;
}

std::vector<double> hanning(std::size_t n) {
    std::vector<double> w(n, 1.0);
    if (n < 2) return w;
    for (std::size_t k = 0; k < n; ++k)
        w[k] = 0.5 - 0.5 * std::cos(2.0 * kPi * k / static_cast<double>(n - 1));
    return w;
}

long long round_half_even(double x) {
    const double r = std::round(x);  // half away from zero
    if (std::abs(x - std::trunc(x)) == 0.5) {
        const double even = 2.0 * std::round(x / 2.0);
        return static_cast<long long>(even);
    }
    return static_cast<long long>(r);
}

Minimum fminbound(const std::function<double(double)>& func, double lo, double hi,
                  double xatol, int maxiter) {
    // Line-for-line port of scipy.optimize._optimize._minimize_scalar_bounded.
    const double sqrt_eps = std::sqrt(2.2e-16);
    const double golden_mean = 0.5 * (3.0 - std::sqrt(5.0));
    double a = lo, b = hi;
    double fulc = a + golden_mean * (b - a);
    double nfc = fulc, xf = fulc;
    double rat = 0.0, e = 0.0;
    double x = xf;
    double fx = func(x);
    int num = 1;
    double ffulc = fx, fnfc = fx;
    double xm = 0.5 * (a + b);
    double tol1 = sqrt_eps * std::abs(xf) + xatol / 3.0;
    double tol2 = 2.0 * tol1;

    auto sign = [](double v) { return v > 0 ? 1.0 : (v < 0 ? -1.0 : 0.0); };

    while (std::abs(xf - xm) > (tol2 - 0.5 * (b - a))) {
        bool golden = true;
        if (std::abs(e) > tol1) {
            golden = false;
            double r = (xf - nfc) * (fx - ffulc);
            double q = (xf - fulc) * (fx - fnfc);
            double p = (xf - fulc) * q - (xf - nfc) * r;
            q = 2.0 * (q - r);
            if (q > 0.0) p = -p;
            q = std::abs(q);
            r = e;
            e = rat;
            if (std::abs(p) < std::abs(0.5 * q * r) && p > q * (a - xf) && p < q * (b - xf)) {
                rat = (p + 0.0) / q;
                x = xf + rat;
                if ((x - a) < tol2 || (b - x) < tol2) {
                    const double si = sign(xm - xf) + ((xm - xf) == 0 ? 1.0 : 0.0);
                    rat = tol1 * si;
                }
            } else {
                golden = true;
            }
        }
        if (golden) {
            e = (xf >= xm) ? a - xf : b - xf;
            rat = golden_mean * e;
        }
        const double si = sign(rat) + (rat == 0 ? 1.0 : 0.0);
        x = xf + si * std::max(std::abs(rat), tol1);
        const double fu = func(x);
        ++num;
        if (fu <= fx) {
            if (x >= xf) a = xf; else b = xf;
            fulc = nfc; ffulc = fnfc;
            nfc = xf; fnfc = fx;
            xf = x; fx = fu;
        } else {
            if (x < xf) a = x; else b = x;
            if (fu <= fnfc || nfc == xf) {
                fulc = nfc; ffulc = fnfc;
                nfc = x; fnfc = fu;
            } else if (fu <= ffulc || fulc == xf || fulc == nfc) {
                fulc = x; ffulc = fu;
            }
        }
        xm = 0.5 * (a + b);
        tol1 = sqrt_eps * std::abs(xf) + xatol / 3.0;
        tol2 = 2.0 * tol1;
        if (num >= maxiter) break;
    }
    return {xf, fx};
}

bool solve_least_squares3(const std::vector<double>& c0, const std::vector<double>& c1,
                          const std::vector<double>& c2, std::span<const double> y,
                          double out[3]) {
    const std::vector<double>* cols[3] = {&c0, &c1, &c2};
    long double ata[3][3] = {}, aty[3] = {};
    for (std::size_t i = 0; i < y.size(); ++i) {
        for (int r = 0; r < 3; ++r) {
            const long double vr = (*cols[r])[i];
            aty[r] += vr * y[i];
            for (int c = 0; c < 3; ++c) ata[r][c] += vr * (*cols[c])[i];
        }
    }
    // Gaussian elimination with partial pivoting.
    for (int col = 0; col < 3; ++col) {
        int piv = col;
        for (int r = col + 1; r < 3; ++r)
            if (std::abs(static_cast<double>(ata[r][col])) > std::abs(static_cast<double>(ata[piv][col]))) piv = r;
        if (ata[piv][col] == 0) return false;
        if (piv != col) {
            for (int c = 0; c < 3; ++c) std::swap(ata[col][c], ata[piv][c]);
            std::swap(aty[col], aty[piv]);
        }
        for (int r = col + 1; r < 3; ++r) {
            const long double f = ata[r][col] / ata[col][col];
            for (int c = col; c < 3; ++c) ata[r][c] -= f * ata[col][c];
            aty[r] -= f * aty[col];
        }
    }
    for (int r = 2; r >= 0; --r) {
        long double s = aty[r];
        for (int c = r + 1; c < 3; ++c) s -= ata[r][c] * out[c];
        out[r] = static_cast<double>(s / ata[r][r]);
    }
    return true;
}

}  // namespace valid::dsp
