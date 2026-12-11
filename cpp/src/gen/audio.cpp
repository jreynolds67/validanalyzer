#include "valid/gen/audio.hpp"

#include <cmath>
#include <numbers>
#include <stdexcept>

namespace valid::gen {

namespace {

constexpr double kPi = std::numbers::pi;

double bessel_i0(double x) {
    double sum = 1.0, term = 1.0;
    for (int k = 1; k < 50; ++k) {
        term *= (x / (2.0 * k)) * (x / (2.0 * k));
        sum += term;
        if (term < 1e-17 * sum) break;
    }
    return sum;
}

int64_t to_samples(double s, int fs) {
    const double exact = s * fs;
    const int64_t n = std::llround(exact);
    if (std::abs(exact - double(n)) > 1e-6)
        throw std::invalid_argument("gate time is not a whole number of samples");
    return n;
}

}  // namespace

int carrier_cycles(const VideoFormat& fmt, int channel, int sample_rate) {
    const int group = (channel - 1) / 2;
    const int base = kCyclesPerSeq5994[group % kCyclesPerSeq5994.size()];
    const int64_t spc = fmt.samples_per_cycle(sample_rate);
    const int64_t ref = 192192;  // 4.004 s at 48 kHz
    if (spc == ref) return base;
    return int(std::llround(double(base) * double(spc) / double(ref)));
}

std::vector<double> circular_delay(const std::vector<double>& x, double d) {
    const int64_t n = int64_t(x.size());
    const double fl = std::floor(d);
    const int64_t d_int = int64_t(fl);
    const double frac = d - fl;
    auto idx = [n](int64_t i) { return ((i % n) + n) % n; };

    std::vector<double> y(x.size());
    if (frac < 1e-12) {
        for (int64_t i = 0; i < n; ++i) y[i] = x[idx(i - d_int)];
        return y;
    }

    // y[i] = sum_k x[i - d_int - k] * h(k - frac), k in [-M+1, M].
    constexpr int M = 32;
    constexpr double beta = 8.6;
    const double i0b = bessel_i0(beta);
    std::vector<double> h(2 * M);
    double hsum = 0.0;
    for (int j = 0; j < 2 * M; ++j) {
        const int k = j - M + 1;
        const double t = k - frac;  // in (-M, M)
        const double sinc = std::abs(t) < 1e-12 ? 1.0 : std::sin(kPi * t) / (kPi * t);
        const double r = t / M;
        const double w = std::abs(r) >= 1.0 ? 0.0 : bessel_i0(beta * std::sqrt(1.0 - r * r)) / i0b;
        h[j] = sinc * w;
        hsum += h[j];
    }
    for (auto& v : h) v /= hsum;  // unity DC gain

    for (int64_t i = 0; i < n; ++i) {
        double acc = 0.0;
        for (int j = 0; j < 2 * M; ++j) {
            const int k = j - M + 1;
            acc += x[idx(i - d_int - k)] * h[j];
        }
        y[i] = acc;
    }
    return y;
}

AudioSequence::AudioSequence(const VideoFormat& fmt, const AudioConfig& cfg)
    : fmt_(fmt), cfg_(cfg), spc_(fmt.samples_per_cycle(cfg.sample_rate)),
      rng_(cfg.dither_seed ? cfg.dither_seed : 1) {
    const int fs = cfg.sample_rate;
    const double amp = std::pow(10.0, cfg.tone_dbfs / 20.0);
    const int64_t gap = to_samples(cfg.gap_s, fs);
    const int64_t r1 = to_samples(cfg.right_leg_gap1_s, fs);
    const int64_t r2 = to_samples(cfg.right_leg_gap2_s, fs);

    raw_.assign(kChannels, std::vector<double>(spc_, 0.0));
    delayed_.resize(kChannels);

    for (int ch = 1; ch <= kChannels; ++ch) {
        auto& buf = raw_[ch - 1];
        if (cfg.enabled[ch - 1]) {
            const int64_t cycles = carrier_cycles(fmt, ch, fs);
            for (int64_t n = 0; n < spc_; ++n) {
                // Rational increment N/spc, never a rounded frequency. The
                // product is reduced mod spc first so the phase argument
                // stays small and exact in double precision.
                const int64_t m = (cycles * n) % spc_;
                buf[n] = (cfg.invert[ch - 1] ? -amp : amp) * std::sin(2.0 * kPi * double(m) / double(spc_));
            }
            std::vector<int64_t> starts;
            // Spec 3.3 / 15: the reference mutes left legs one sample
            // *before* the epoch-locked carrier's zero (the decoder's
            // left_gate_lead_samples = 1 assumes it). Muting on the zero
            // itself silences a sample that is already 0, which leaves the
            // edge fit free to read anywhere within that sample.
            if (is_left_leg(ch)) starts = {spc_ - 1};
            else starts = {r1, r2};
            for (int64_t s : starts)
                for (int64_t n = s; n < s + gap; ++n) buf[n % spc_] = 0.0;  // wraps for s = spc - 1
        }
        delayed_[ch - 1] = circular_delay(buf, delay_samples(ch));
    }
}

double AudioSequence::delay_samples(int channel) const {
    const double ms = cfg_.global_offset_ms + cfg_.channel_offset_ms[channel - 1];
    return ms * 1e-3 * cfg_.sample_rate;
}

void AudioSequence::render_s32(int64_t first, int64_t count, int64_t epoch_sample,
                               int32_t* out) {
    constexpr double full = 8388607.0;  // 2^23 - 1
    for (int64_t i = 0; i < count; ++i) {
        const int64_t s = first + i;
        const int64_t pos = (((s - epoch_sample) % spc_) + spc_) % spc_;
        for (int ch = 0; ch < kChannels; ++ch) {
            double v = delayed_[ch][pos] * full;
            if (cfg_.dither) {
                // TPDF: sum of two uniform [-0.5, 0.5) LSB variates.
                auto uni = [this] {
                    rng_ ^= rng_ << 13; rng_ ^= rng_ >> 7; rng_ ^= rng_ << 17;
                    return double(rng_ >> 11) / double(1ULL << 53) - 0.5;
                };
                v += uni() + uni();
            }
            long q = std::lround(v);
            if (q > 8388607) q = 8388607;
            if (q < -8388608) q = -8388608;
            out[i * kChannels + ch] = int32_t(q) * 256;  // 24-bit, left-justified
        }
    }
}

}  // namespace valid::gen
