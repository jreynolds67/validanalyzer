// DSP primitives for the VALID decoder.
//
// Self-contained (no third-party libraries) so the appliance build has no
// dependencies beyond the DeckLink SDK. Each function documents the NumPy /
// SciPy behaviour it reproduces, because the frozen Python reference
// (spec 5.2c) is the acceptance oracle for this code.
#pragma once

#include <complex>
#include <cstddef>
#include <functional>
#include <span>
#include <vector>

namespace valid::dsp {

using cplx = std::complex<double>;

// In-place forward (inverse=false) or unnormalised inverse DFT, any length.
// Power-of-two lengths use iterative radix-2; others use Bluestein.
void fft(std::vector<cplx>& a, bool inverse = false);

// numpy.fft.rfft(x) magnitudes, length n/2+1.
std::vector<double> rfft_magnitude(std::span<const double> x);

// scipy.signal.hilbert(x): the analytic signal, same length, no padding.
std::vector<cplx> hilbert(std::span<const double> x);

// scipy.signal.firwin(numtaps, cutoff_hz, fs=fs): Hamming-windowed sinc
// low-pass, scaled to unity gain at DC.
std::vector<double> firwin_lowpass(int numtaps, double cutoff_hz, double fs);

// scipy.signal.lfilter(taps, 1.0, x) for complex x: the first x.size()
// samples of the full convolution (computed by FFT, block by block).
std::vector<cplx> fir_filter(std::span<const double> taps, std::span<const cplx> x);

// numpy.convolve(x, ones(k)/k, mode="same") for x.size() >= k.
std::vector<double> moving_average_same(std::span<const double> x, int k);

// numpy.median (mean of the two middle values for even counts).
double median(std::vector<double> v);

// numpy.unwrap (period 2*pi) in place.
void unwrap(std::vector<double>& phase);

// numpy.polyfit(x, y, 1) -> {slope, intercept}.
struct Line { double slope, intercept; };
Line polyfit1(std::span<const double> x, std::span<const double> y);

// numpy.sinc: sin(pi x)/(pi x), 1 at 0.
double sinc(double x);

// numpy.hanning(n): symmetric Hann window.
std::vector<double> hanning(std::size_t n);

// Python's round() for floats: round half to even.
long long round_half_even(double x);

// scipy.optimize.minimize_scalar(method="bounded"): Brent's bounded
// minimiser (fminbound), same iteration so results match the reference.
struct Minimum { double x, fx; };
Minimum fminbound(const std::function<double(double)>& f, double lo, double hi,
                  double xatol = 1e-5, int maxiter = 500);

// Least squares for 3 unknowns via normal equations (well-conditioned
// bases only, e.g. sin/cos/1 over several carrier periods).
bool solve_least_squares3(const std::vector<double>& c0, const std::vector<double>& c1,
                          const std::vector<double>& c2, std::span<const double> y,
                          double out[3]);

}  // namespace valid::dsp
