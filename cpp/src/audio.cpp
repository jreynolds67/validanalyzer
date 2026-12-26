#include "valid/audio.hpp"

#include "valid/dsp.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <numeric>

namespace valid::audio {

namespace {

constexpr double kPi = std::numbers::pi;
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kInf = std::numeric_limits<double>::infinity();

// numpy evaluates exp(-2j*pi*f*t) as exp(i * ((-2*pi*f) * t)); keep the
// same association so phases agree to the last bit where it matters.
dsp::cplx demod(double f, double t) {
    const double theta = (-2.0 * kPi * f) * t;
    return {std::cos(theta), std::sin(theta)};
}

// Interpolation kernel for fit_gap_start: flat, then raised-cosine roll-off.
std::vector<double> taper(int flat, int roll) {
    std::vector<double> w(flat + roll, 1.0);
    for (int i = 0; i < roll; ++i) w[flat + i] = 0.5 * (1.0 + std::cos(kPi * i / roll));
    return w;
}

constexpr int kScanFlat = 256, kScanRoll = 256;    // coarse scan kernel
constexpr int kFineFlat = 2048, kFineRoll = 2048;  // final refinement kernel

}  // namespace

std::pair<std::size_t, std::size_t> longest_tone_segment(std::span<const double> x, int fs) {
    const auto analytic = dsp::hilbert(x);
    std::vector<double> envelope(x.size());
    for (std::size_t i = 0; i < x.size(); ++i) envelope[i] = std::abs(analytic[i]);
    const int kernel = std::max(1, static_cast<int>(0.005 * fs));
    const auto smoothed = dsp::moving_average_same(envelope, kernel);

    std::vector<double> positive;
    for (double v : smoothed) if (v > 0) positive.push_back(v);
    const double threshold = 0.5 * dsp::median(positive);

    std::size_t best_start = 0, best_end = 0, best_len = 0;
    bool found = false;
    std::size_t i = 0;
    while (i < smoothed.size()) {
        if (smoothed[i] > threshold) {
            const std::size_t s = i;
            while (i < smoothed.size() && smoothed[i] > threshold) ++i;
            if (!found || i - s > best_len) {  // first longest, like argmax
                best_start = s; best_end = i; best_len = i - s; found = true;
            }
        } else {
            ++i;
        }
    }
    if (!found) return {0, x.size()};

    const long long guard = static_cast<long long>(0.040 * fs);
    const long long lo = static_cast<long long>(best_start) + guard;
    const long long hi = static_cast<long long>(best_end) - guard;
    if (hi - lo > fs / 10) return {static_cast<std::size_t>(lo), static_cast<std::size_t>(hi)};
    return {best_start, best_end};
}

FrequencyEstimate estimate_frequency(std::span<const double> x, int fs) {
    const auto [lo, hi] = longest_tone_segment(x, fs);
    const auto seg = x.subspan(lo, hi - lo);
    const std::size_t n = seg.size();
    if (static_cast<long long>(n) < fs / 10) return {kNaN, kInf};

    const auto window = dsp::hanning(n);
    std::vector<double> windowed(n);
    for (std::size_t k = 0; k < n; ++k) windowed[k] = seg[k] * window[k];
    const auto spectrum = dsp::rfft_magnitude(windowed);
    const std::size_t peak = static_cast<std::size_t>(
        std::max_element(spectrum.begin() + 1, spectrum.end()) - spectrum.begin());

    double delta = 0.0;
    if (peak > 0 && peak < spectrum.size() - 1) {
        const double a = std::log(spectrum[peak - 1] + 1e-30);
        const double b = std::log(spectrum[peak] + 1e-30);
        const double c = std::log(spectrum[peak + 1] + 1e-30);
        const double denom = a - 2 * b + c;
        delta = denom != 0 ? 0.5 * (a - c) / denom : 0.0;
    }
    const double f_coarse = (static_cast<double>(peak) + delta) * fs / static_cast<double>(n);

    const auto analytic = dsp::hilbert(seg);
    // The phase follows the mean of each 5 ms, not the sample before: a
    // single bad sound packet (0.125 ms) can turn the phase the long way
    // round, and unwrapped sample by sample every one after it is then a
    // whole turn out, which reads up to 0.4 Hz wrong.
    const std::size_t block = std::max<std::size_t>(1, static_cast<std::size_t>(fs / 200));
    std::vector<double> track(n / block + 1);
    for (std::size_t b = 0; b < track.size(); ++b) {
        const std::size_t from = std::min(b * block, n - std::min(block, n)), to = std::min(from + block, n);
        dsp::cplx sum{};
        for (std::size_t k = from; k < to; ++k) sum += analytic[k] * demod(f_coarse, static_cast<double>(k) / fs);
        track[b] = std::arg(sum);
    }
    dsp::unwrap(track);
    std::vector<double> t(n), residual(n);
    for (std::size_t k = 0; k < n; ++k) {
        t[k] = static_cast<double>(k) / fs;
        residual[k] = std::arg(analytic[k] * demod(f_coarse, t[k]));
        residual[k] += 2 * kPi * std::round((track[k / block] - residual[k]) / (2 * kPi));
    }
    const auto line = dsp::polyfit1(t, residual);
    const double f_fine = f_coarse + line.slope / (2 * kPi);

    double mean = 0, sq = 0;
    std::vector<double> r(n);
    for (std::size_t k = 0; k < n; ++k) { r[k] = residual[k] - (line.slope * t[k] + line.intercept); mean += r[k]; }
    mean /= n;
    for (double v : r) sq += (v - mean) * (v - mean);
    const double resid_std = std::sqrt(sq / n);
    const double span = t[n - 1] - t[0];
    const double stderr_hz = span > 0 ? resid_std / (2 * kPi * span * std::sqrt(static_cast<double>(n))) : kInf;
    return {f_fine, stderr_hz};
}

std::vector<double> narrowband_envelope(std::span<const double> x, int fs, double f0, double bw_hz) {
    const std::size_t n = x.size();
    std::vector<dsp::cplx> iq(n);
    for (std::size_t k = 0; k < n; ++k) iq[k] = x[k] * demod(f0, static_cast<double>(k) / fs);

    const int ntaps = static_cast<int>(4 * fs / bw_hz) | 1;  // odd => integer group delay
    const auto taps = dsp::firwin_lowpass(ntaps, bw_hz, fs);
    const auto filtered = dsp::fir_filter(taps, iq);

    // Remove the exact group delay rather than filtering forward-backward,
    // which would smear the gate edge in both directions.
    const std::size_t delay = static_cast<std::size_t>((ntaps - 1) / 2);
    std::vector<double> env(n);
    for (std::size_t k = 0; k + delay < n; ++k) env[k] = 2.0 * std::abs(filtered[k + delay]);
    const double last = env[n - delay - 1];
    for (std::size_t k = n - delay; k < n; ++k) env[k] = last;

    const double peak = *std::max_element(env.begin(), env.end());
    std::vector<double> loud;
    for (double v : env) if (v > 0.2 * peak) loud.push_back(v);
    const double tone_level = dsp::median(loud);
    if (tone_level > 0) for (auto& v : env) v /= tone_level;
    return env;
}

std::vector<Gap> find_gaps(std::span<const double> env, int fs) {
    std::vector<std::size_t> starts, ends;
    for (std::size_t i = 0; i + 1 < env.size(); ++i) {
        const bool b0 = env[i] < kGapThreshold, b1 = env[i + 1] < kGapThreshold;
        if (!b0 && b1) starts.push_back(i + 1);
        if (b0 && !b1) ends.push_back(i + 1);
    }
    if (starts.empty() || ends.empty()) return {};
    if (ends.front() < starts.front()) ends.erase(ends.begin());  // gap in progress at t=0
    if (ends.size() < starts.size()) starts.resize(ends.size());

    auto crossing = [&](std::size_t idx) {
        const double y0 = env[idx - 1], y1 = env[idx];
        if (y1 == y0) return static_cast<double>(idx) / fs;
        return (static_cast<double>(idx) - 1 + (kGapThreshold - y0) / (y1 - y0)) / fs;
    };

    std::vector<Gap> gaps;
    const std::size_t m = std::min(starts.size(), ends.size());
    for (std::size_t i = 0; i < m; ++i) {
        const double t0 = crossing(starts[i]), t1 = crossing(ends[i]);
        if (t1 - t0 >= kMinGapS) gaps.push_back({t0, t1});
    }
    return gaps;
}

double refine_gap_start(std::span<const double> x, int fs, double coarse_s, double f0, double search_ms) {
    const double period = fs / f0;
    const int win = std::max(8, static_cast<int>(dsp::round_half_even(2.0 * period)));
    const long long span = static_cast<long long>(search_ms / 1000.0 * fs);
    const long long center = dsp::round_half_even(coarse_s * fs);
    const long long lo = std::max(0LL, center - span);
    const long long hi = std::min(static_cast<long long>(x.size()), center + span);
    if (hi - lo < 4 * win) return coarse_s;

    std::vector<double> sq(static_cast<std::size_t>(hi - lo));
    for (long long i = lo; i < hi; ++i) sq[i - lo] = x[i] * x[i];
    const auto power = dsp::moving_average_same(sq, win);

    const long long edge_rel = center - lo;
    const long long p0 = std::max(0LL, edge_rel - 6 * win);
    const long long p1 = std::min(static_cast<long long>(power.size()), std::max(1LL, edge_rel - win));
    if (p1 - p0 < win) return coarse_s;
    const double ref = dsp::median(std::vector<double>(power.begin() + p0, power.begin() + p1));
    if (!(ref > 0)) return coarse_s;

    std::vector<double> norm(power.size());
    for (std::size_t i = 0; i < power.size(); ++i) norm[i] = power[i] / ref;

    long long best = -1;
    long long best_dist = std::numeric_limits<long long>::max();
    for (std::size_t i = 0; i + 1 < norm.size(); ++i) {
        if (!(norm[i] < 0.5) && norm[i + 1] < 0.5) {
            const long long d = std::llabs(static_cast<long long>(i) - edge_rel);
            if (d < best_dist) { best_dist = d; best = static_cast<long long>(i); }
        }
    }
    if (best < 0) return coarse_s;

    const double y0 = norm[best], y1 = norm[best + 1];
    const double frac = (y1 == y0) ? 0.0 : (0.5 - y0) / (y1 - y0);
    return (static_cast<double>(lo + best) + std::clamp(frac, 0.0, 1.0)) / fs;
}

namespace {
// The noise's rms against the tone's amplitude (0.1: 17 dB below the tone):
// from here the coarse start is not good enough to search round, and from
// there on (6 dB) the tone cannot be told from it.
constexpr double kNoisy = 0.05, kUnusableNoise = 0.35;
constexpr double kNoisyReachS = 0.003;
}  // namespace

double fit_gap_start(std::span<const double> x, int fs, double t_init_s, double f0,
                     int half_window, double fit_ms, double search_samples) {
    const double period = fs / f0;
    const double w = 2.0 * kPi * f0 / fs;
    const double t = t_init_s * fs;
    long long c = dsp::round_half_even(t);
    const long long k = half_window + static_cast<long long>(std::ceil(2 * search_samples));
    const long long guard = static_cast<long long>(std::ceil(period)) + k;
    const long long fit_len = std::max(static_cast<long long>(fit_ms / 1000.0 * fs),
                                       static_cast<long long>(4 * period));
    if (c - guard - fit_len < 0 || c + k + 1 > static_cast<long long>(x.size())) return t_init_s;

    // Carrier (sin, cos, DC) fitted on clean tone ending one period + window
    // before the edge.
    const std::size_t nf = static_cast<std::size_t>(fit_len);
    std::vector<double> bs(nf), bc(nf), b1(nf, 1.0), yf(nf);
    for (std::size_t i = 0; i < nf; ++i) {
        const double n = static_cast<double>(c - guard - fit_len + static_cast<long long>(i));
        bs[i] = std::sin(w * n);
        bc[i] = std::cos(w * n);
        yf[i] = x[static_cast<std::size_t>(c - guard - fit_len) + i];
    }
    double coef[3];
    if (!dsp::solve_least_squares3(bs, bc, b1, yf, coef)) return t_init_s;
    // Declared here so that a noisy tone can move it, below.
    double at = t;
    const double a = coef[0], b = coef[1], dc = coef[2];
    const double amp = std::hypot(a, b);
    double ss = 0;
    for (std::size_t i = 0; i < nf; ++i) {
        const double r = yf[i] - (a * bs[i] + b * bc[i] + dc);
        ss += r * r;
    }
    const double fit_rms = std::sqrt(ss / nf);
    if (amp <= 0 || fit_rms > kUnusableNoise * amp) return t_init_s;
    if (fit_rms > kNoisy * amp) {
        // Noise moves the start this was given by up to a millisecond, more
        // than the search below covers. The likeliest sample for a tone known
        // by now to end: what is left with the tone taken off before it and
        // nothing after it is least.
        const long long reach = static_cast<long long>(kNoisyReachS * fs);
        const long long from = std::max(c - guard, c - reach);
        const long long to = std::min(static_cast<long long>(x.size()) - k - 1, c + reach);
        double sum = 0, least = 0;
        long long found = from;
        for (long long n = from; n < to; ++n) {
            const double v = x[static_cast<std::size_t>(n)] - dc;
            const double tone = a * std::sin(w * static_cast<double>(n)) + b * std::cos(w * static_cast<double>(n));
            sum += (v - tone) * (v - tone) - v * v;
            if (sum < least) { least = sum; found = n + 1; }
        }
        at = static_cast<double>(found) - 0.5;
        c = dsp::round_half_even(at);
        if (c - k < 0 || c + k + 1 > static_cast<long long>(x.size())) return t_init_s;
    }

    const std::size_t nw = static_cast<std::size_t>(2 * k + 1);
    std::vector<double> n_win(nw), x_win(nw), full(nw);
    for (std::size_t j = 0; j < nw; ++j) {
        const long long n = c - k + static_cast<long long>(j);
        n_win[j] = static_cast<double>(n);
        x_win[j] = x[static_cast<std::size_t>(n)] - dc;
        full[j] = a * std::sin(w * n_win[j]) + b * std::cos(w * n_win[j]);
    }

    // Per-call tables so each cost evaluation needs no trig in its inner
    // loop: the carrier at p0 + i by angle addition, and
    // sinc(d - i) = (-1)^i sin(pi d) / (pi (d - i)).
    const auto fine_taper = taper(kFineFlat, kFineRoll);
    const auto scan_taper = taper(kScanFlat, kScanRoll);
    const std::size_t L = fine_taper.size();
    std::vector<double> sin_wi(L), cos_wi(L);
    for (std::size_t i = 0; i < L; ++i) {
        sin_wi[i] = std::sin(w * static_cast<double>(i));
        cos_wi[i] = std::cos(w * static_cast<double>(i));
    }
    std::vector<double> muted(L);

    auto cost = [&](double t0, const std::vector<double>& tap) {
        const double p0 = t0 + 0.5;
        const double s0 = std::sin(w * p0), c0 = std::cos(w * p0);
        const std::size_t m = tap.size();
        for (std::size_t i = 0; i < m; ++i) {
            const double sp = s0 * cos_wi[i] + c0 * sin_wi[i];
            const double cp = c0 * cos_wi[i] - s0 * sin_wi[i];
            muted[i] = (a * sp + b * cp) * tap[i];
        }
        double total = 0;
        for (std::size_t j = 0; j < nw; ++j) {
            const double d = n_win[j] - p0;
            const double s = std::sin(kPi * d);
            double acc = 0;
            double alt = 1.0;
            for (std::size_t i = 0; i < m; ++i, alt = -alt) {
                const double di = d - static_cast<double>(i);
                acc += (di == 0.0 ? 1.0 : alt * s / (kPi * di)) * muted[i];
            }
            const double r = x_win[j] - (full[j] - acc);
            total += r * r;
        }
        return total;
    };

    auto search = [&](double center) {
        const double step = 0.1;
        const std::size_t count = static_cast<std::size_t>(
            std::ceil((search_samples + step / 2 + search_samples) / step));
        std::vector<double> grid(count), costs(count);
        for (std::size_t j = 0; j < count; ++j) {
            grid[j] = center + (-search_samples + static_cast<double>(j) * step);
            costs[j] = cost(grid[j], scan_taper);
        }
        double best_t = center, best_cost = kInf;
        for (std::size_t j = 0; j < count; ++j) {
            const bool left_ok = j == 0 || costs[j] <= costs[j - 1];
            const bool right_ok = j == count - 1 || costs[j] <= costs[j + 1];
            if (!(left_ok && right_ok)) continue;
            const auto r = dsp::fminbound([&](double v) { return cost(v, fine_taper); },
                                          grid[j] - step, grid[j] + step, 1e-5);
            if (r.fx < best_cost) { best_t = r.x; best_cost = r.fx; }
        }
        return best_t;
    };

    double best = search(at);
    if (std::abs(best - at) > search_samples - 1.0) best = search(best);
    return best / fs;
}

const char* leg_name(Leg leg) {
    switch (leg) {
        case Leg::Left: return "left";
        case Leg::Right: return "right";
        default: return "none";
    }
}

ToneEnergy tone_energy(std::span<const double> x, int fs, double f0) {
    ToneEnergy e;
    const std::size_t n = x.size();
    if (n == 0) return e;
    // e^{-j w k} by rotation, renormalised every block against drift.
    const double w = 2 * kPi * f0 / fs;
    const dsp::cplx step(std::cos(w), -std::sin(w));
    dsp::cplx rot(1.0, 0.0), acc(0.0, 0.0);
    double sq = 0;
    for (std::size_t k = 0; k < n; ++k) {
        acc += x[k] * rot;
        sq += x[k] * x[k];
        rot *= step;
        if ((k & 1023) == 1023) rot /= std::abs(rot);
    }
    const double nd = static_cast<double>(n);
    e.at_f0 = 2.0 * std::norm(acc) / (nd * nd);
    e.total = sq / nd;
    return e;
}

const char* valid8_role(double f0_hz, Leg leg) {
    if (leg == Leg::None || !(f0_hz > 0)) return nullptr;
    struct Pair { double hz; const char* left; const char* right; };
    static constexpr Pair pairs[] = {
        {979.520, "L", "R"}, {432.567, "C", "LFE"}, {989.510, "Ls", "Rs"}, {436.563, "Lo", "Ro"}};
    constexpr double tol_hz = 1.5;  // nearest other pair is 4 Hz away; 1.001 scale moves <= 1 Hz
    for (const auto& p : pairs)
        if (std::abs(f0_hz - p.hz) <= tol_hz) return leg == Leg::Left ? p.left : p.right;
    return nullptr;
}

char glits_group(double f0_hz) {
    static constexpr double hz[] = {979.520, 432.568, 989.510, 436.564, 1005.245, 444.306, 1013.986, 448.552};
    constexpr double tol_hz = 1.5;  // nearest two groups are 4 Hz apart; x1.001 moves <= 1 Hz
    if (!(f0_hz > 0)) return 0;
    for (int i = 0; i < 8; ++i)
        if (std::abs(f0_hz - hz[i]) <= tol_hz) return static_cast<char>('A' + i);
    return 0;
}

GapDepths gap_depths(std::span<const double> x, int fs, double f0) {
    GapDepths out;
    if (x.size() < static_cast<std::size_t>(fs)) return out;
    const auto env = narrowband_envelope(x, fs, f0);
    constexpr double kDrop = 0.79;    // -2 dB: a drop starts
    constexpr double kBreak = 0.1;    // -20 dB
    constexpr double kDip = 0.6;      // -4.4 dB
    std::vector<double> floors;
    std::size_t i = 0;
    const std::size_t n = env.size();
    while (i < n && env[i] < kDrop) ++i;  // skip a drop in progress at the start
    while (i < n) {
        while (i < n && env[i] >= kDrop) ++i;
        const std::size_t a = i;
        double lo = 1e300;
        while (i < n && env[i] < kDrop) lo = std::min(lo, env[i++]);
        if (i >= n) break;  // cut by the window end
        const double len = static_cast<double>(i - a) / fs;
        if (len < 0.25 || len > 0.5) continue;
        if (lo < kBreak) ++out.breaks;
        else if (lo <= kDip) { ++out.dips; floors.push_back(lo); }
    }
    if (!floors.empty()) out.dip_db = 20.0 * std::log10(dsp::median(floors));
    return out;
}

std::vector<double> gap_starts(std::span<const double> x, int fs, double f0, double max_gap_s) {
    std::vector<double> floors;
    return gap_starts(x, fs, f0, floors, max_gap_s);
}

std::vector<double> gap_starts(std::span<const double> x, int fs, double f0, std::vector<double>& floors,
                               double max_gap_s) {
    std::vector<double> starts;
    floors.clear();
    for (const auto& g : fitted_gaps(x, fs, f0)) {
        if (g.length_s > max_gap_s) continue;
        starts.push_back(g.start_s);
        floors.push_back(g.floor);
    }
    return starts;
}

std::vector<FittedGap> fitted_gaps(std::span<const double> x, int fs, double f0) {
    const auto env = narrowband_envelope(x, fs, f0);
    std::vector<FittedGap> out;
    for (const auto& g : find_gaps(env, fs)) {
        const auto i0 = static_cast<std::size_t>(std::max(0.0, g.start_s * fs));
        const auto i1 = std::min(env.size(), static_cast<std::size_t>(g.end_s * fs) + 1);
        double lo = 1e300;
        for (std::size_t i = i0; i < i1; ++i) lo = std::min(lo, env[i]);
        out.push_back({fit_gap_start(x, fs, refine_gap_start(x, fs, g.start_s, f0), f0), g.end_s - g.start_s, lo});
    }
    return out;
}

ChannelEpochs epochs_from_starts(std::span<const double> starts, int fs, int left_gate_lead_samples) {
    ChannelEpochs out;
    if (starts.empty()) return out;
    std::vector<double> diffs;
    for (std::size_t i = 1; i < starts.size(); ++i) diffs.push_back(starts[i] - starts[i - 1]);

    bool right = false;
    if (diffs.size() >= 2) {
        double mean = std::accumulate(diffs.begin(), diffs.end(), 0.0) / diffs.size();
        double var = 0;
        for (double d : diffs) var += (d - mean) * (d - mean);
        right = std::sqrt(var / diffs.size()) > 0.05 * mean;
    }

    auto in_cycle = [](double d) { return d >= 3.9 && d <= 4.1; };
    if (diffs.size() == 1) {
        const double d = diffs[0];
        const bool plausible = in_cycle(d) || (d >= 0.70 && d <= 0.80) || (d >= 3.1 && d <= 3.4);
        if (!plausible) {
            out.family_mismatch = true;
            return out;
        }
    }
    if (diffs.size() >= 2 && !right && !in_cycle(dsp::median(diffs))) {
        out.family_mismatch = true;
        return out;
    }
    if (right) {
        out.leg = Leg::Right;
        // Two gaps per cycle. Which parity of diffs holds the short
        // (intra-cycle) spacing depends on where the capture starts, so it
        // is chosen by magnitude.
        std::vector<double> even, odd;
        for (std::size_t i = 0; i < diffs.size(); ++i) (i % 2 ? odd : even).push_back(diffs[i]);
        const double d0 = even.empty() ? kInf : dsp::median(even);
        const double d1 = odd.empty() ? kInf : dsp::median(odd);
        const std::size_t first = d0 <= d1 ? 0 : 1;
        const double intra = d0 <= d1 ? d0 : d1;
        if (!(intra >= 0.70 && intra <= 0.80) || !in_cycle(d0 + d1)) {
            out = {};
            out.family_mismatch = true;
            return out;
        }
        for (std::size_t i = first; i < starts.size(); i += 2) out.epochs_s.push_back(starts[i] - intra);
    } else {
        out.leg = Leg::Left;
        for (double s : starts)
            out.epochs_s.push_back(s + static_cast<double>(left_gate_lead_samples) / fs);
    }
    return out;
}

ChannelEpochs audio_epochs(std::span<const double> x, int fs, int left_gate_lead_samples) {
    double peak = 0;
    for (double v : x) peak = std::max(peak, std::abs(v));
    if (peak < 1e-6) return {};

    const double f0 = estimate_frequency(x, fs).f0_hz;
    if (!std::isfinite(f0)) return {};

    const auto starts = gap_starts(x, fs, f0);
    ChannelEpochs out = epochs_from_starts(starts, fs, left_gate_lead_samples);
    out.f0_hz = f0;
    return out;
}

std::optional<CarrierEpoch> carrier_epoch(std::span<const double> x, int fs, double f0, double epoch_s,
                                          double half_window_s) {
    if (!(f0 > 0) || !std::isfinite(epoch_s)) return std::nullopt;
    const double n_e = epoch_s * fs;
    const long long half = static_cast<long long>(std::ceil(half_window_s * fs));
    const long long lo = std::max(0LL, static_cast<long long>(std::floor(n_e)) - half);
    const long long hi = std::min(static_cast<long long>(x.size()), static_cast<long long>(std::ceil(n_e)) + half + 1);
    if (hi - lo < fs / 4) return std::nullopt;
    const auto win = x.subspan(static_cast<std::size_t>(lo), static_cast<std::size_t>(hi - lo));

    // Clean tone only: the narrowband envelope within 10 % of tone level,
    // then 5 ms more trimmed from every excluded run (gate edges, a
    // fractionally delayed mute's ringing, the filter's warm-up).
    const auto env = narrowband_envelope(win, fs, f0);
    const std::size_t m = env.size();
    std::vector<char> keep(m);
    for (std::size_t i = 0; i < m; ++i) keep[i] = env[i] > 0.9 && env[i] < 1.1;
    const std::size_t guard = static_cast<std::size_t>(0.005 * fs);
    std::vector<char> clean(keep);
    for (std::size_t i = 0; i < m; ++i) {
        if (keep[i]) continue;
        const std::size_t a = i > guard ? i - guard : 0;
        const std::size_t b = std::min(m, i + guard + 1);
        for (std::size_t j = a; j < b; ++j) clean[j] = 0;
    }

    // Normal equations for sin, cos, 1 accumulated directly (the window is
    // up to ~150 k samples). Phase is referred to the epoch itself, so a
    // small f0 error barely moves it.
    const double w = 2.0 * kPi * f0 / fs;
    double S[3][3] = {}, r[3] = {};
    std::size_t used = 0;
    for (std::size_t i = 0; i < m; ++i) {
        if (!clean[i]) continue;
        const double th = w * (static_cast<double>(lo + static_cast<long long>(i)) - n_e);
        const double v[3] = {std::sin(th), std::cos(th), 1.0};
        for (int p = 0; p < 3; ++p) {
            r[p] += v[p] * win[i];
            for (int q = 0; q < 3; ++q) S[p][q] += v[p] * v[q];
        }
        ++used;
    }
    if (static_cast<long long>(used) < fs / 10) return std::nullopt;

    // 3x3 solve by Cramer's rule (well conditioned over many periods).
    auto det3 = [](const double A[3][3]) {
        return A[0][0] * (A[1][1] * A[2][2] - A[1][2] * A[2][1]) -
               A[0][1] * (A[1][0] * A[2][2] - A[1][2] * A[2][0]) +
               A[0][2] * (A[1][0] * A[2][1] - A[1][1] * A[2][0]);
    };
    const double d = det3(S);
    if (!(std::abs(d) > 0)) return std::nullopt;
    double coef[3];
    for (int k = 0; k < 3; ++k) {
        double T[3][3];
        for (int p = 0; p < 3; ++p)
            for (int q = 0; q < 3; ++q) T[p][q] = q == k ? r[p] : S[p][q];
        coef[k] = det3(T) / d;
    }
    const double a = coef[0], b = coef[1], dc = coef[2];
    const double amp = std::hypot(a, b);
    if (!(amp > 0)) return std::nullopt;

    double ss = 0;
    for (std::size_t i = 0; i < m; ++i) {
        if (!clean[i]) continue;
        const double th = w * (static_cast<double>(lo + static_cast<long long>(i)) - n_e);
        const double e = win[i] - (a * std::sin(th) + b * std::cos(th) + dc);
        ss += e * e;
    }

    // a sin(th) + b cos(th) = amp sin(th + phi).
    double phi = std::atan2(b, a);
    CarrierEpoch out;
    if (std::abs(phi) > kPi / 2) {
        out.inverted = true;
        phi = phi > 0 ? phi - kPi : phi + kPi;
    }
    out.residual_deg = phi * 180.0 / kPi;
    out.t_s = (n_e - phi / w) / fs;
    out.amplitude = amp;
    out.fit_rms = std::sqrt(ss / static_cast<double>(used));
    out.samples = used;
    return out;
}

}  // namespace valid::audio
