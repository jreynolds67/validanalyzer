#include "valid/gen/audio.hpp"

#include "valid/blits_ring.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <iterator>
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

// One BLITS loop for a role, per EBU Tech 3304 figure 2, in nominal
// seconds stretched onto a loop of `period` samples (`nominal_s` long
// nominally): gate positions scale, frequencies do not. Phase is taken
// from each section's start, so the 1 kHz and 2 kHz sections are coherent
// across channels.
void render_blits(ToneRole role, BlitsVariant variant, double amp, int fs, int64_t period,
                  std::vector<double>& buf);

// A downmix: the weighted sum of the stems' own loops.
void render_blits_mix(ToneRole role, BlitsVariant variant, double amp, int fs, int64_t period,
                      std::vector<double>& buf) {
    constexpr double k = 0.70710678118654752;
    std::vector<std::pair<ToneRole, double>> parts;
    if (role == ToneRole::BlitsLo || role == ToneRole::BlitsMono)
        parts.insert(parts.end(), {{ToneRole::BlitsL, 1.0}, {ToneRole::BlitsC, k}, {ToneRole::BlitsLs, k}});
    if (role == ToneRole::BlitsRo || role == ToneRole::BlitsMono)
        parts.insert(parts.end(), {{ToneRole::BlitsR, 1.0}, {ToneRole::BlitsC, k}, {ToneRole::BlitsRs, k}});
    const double scale = role == ToneRole::BlitsMono ? 0.5 : 1.0;
    std::vector<double> one(buf.size());
    for (const auto& [r, w] : parts) {
        std::fill(one.begin(), one.end(), 0.0);
        render_blits(r, variant, amp, fs, period, one);
        for (std::size_t i = 0; i < buf.size(); ++i) buf[i] += scale * w * one[i];
    }
}

void render_blits(ToneRole role, BlitsVariant variant, double amp, int fs, int64_t period,
                  std::vector<double>& buf) {
    if (role == ToneRole::BlitsLo || role == ToneRole::BlitsRo || role == ToneRole::BlitsMono) {
        render_blits_mix(role, variant, amp, fs, period, buf);
        return;
    }
    const bool hitomi = variant == BlitsVariant::Hitomi12;
    const double nominal_s = hitomi ? blits::kRingSeqNominalS : kBlitsPeriodS;
    const double scale = double(period) / (nominal_s * fs);  // samples per nominal sample
    auto at = [&](double t) { return int64_t(std::llround(t * fs * scale)); };
    auto put = [&](double t0, double t1, double ref, double hz, double a) {
        const int64_t n0 = at(t0), n1 = std::min<int64_t>(at(t1), period), r = at(ref);
        for (int64_t n = n0; n < n1; ++n)
            buf[size_t(n)] = a * std::sin(2.0 * kPi * hz * double(n - r) / fs);
    };
    struct Ident { ToneRole role; double hz; };
    static const Ident idents[] = {
        {ToneRole::BlitsL, 880.0}, {ToneRole::BlitsR, 880.0}, {ToneRole::BlitsC, 1320.0},
        {ToneRole::BlitsLFE, 82.5}, {ToneRole::BlitsLs, 660.0}, {ToneRole::BlitsRs, 660.0}};
    // BLITS2 differs only in the last section: fold it onto BLITS1's roles.
    const int set = blits_variant_of(role);
    role = idents[blits_slot_of(role)].role;
    // Section 1, 0-4.8 s: one 600 ms burst per channel, 800 ms apart.
    for (int i = 0; i < 6; ++i)
        if (idents[i].role == role) put(0.8 * i, 0.8 * i + 0.6, 0.8 * i, idents[i].hz, amp);
    // Section 2, 4.8-9.9 s: 1 kHz on L and R only. R is steady for 5.1 s;
    // L breaks at 1 s for 300 ms, then on/off 300 ms three more times,
    // then 2 s steady. Both variants agree here.
    if (role == ToneRole::BlitsR) put(4.8, 9.9, 4.8, 1000.0, amp);
    if (role == ToneRole::BlitsL) {
        put(4.8, 5.8, 4.8, 1000.0, amp);
        for (int j = 0; j < 3; ++j) put(6.1 + 0.6 * j, 6.4 + 0.6 * j, 4.8, 1000.0, amp);
        put(7.9, 9.9, 4.8, 1000.0, amp);
    }
    // Section 3: in-phase 2 kHz (BLITS2: 1.5 kHz) on all channels at 6 dB
    // below the ident level (-24 vs -18 dBFS in the standard). Tech 3304:
    // 0.3 s silence, 10.2-13.2 s, then 0.2 s silence. Hitomi12 (the ring):
    // 0.2 s silence, 10.1-11.8 s, 0.2 s silence.
    const double g = std::pow(10.0, -6.0 / 20.0);
    const double end_hz = set == 2 ? kBlits2EndHz : kBlits1EndHz;
    if (hitomi) put(blits::kSec3StartS, blits::kSec3EndS, blits::kSec3StartS, end_hz, amp * g);
    else put(10.2, 13.2, 10.2, end_hz, amp * g);
}

}  // namespace

int blits_variant_of(ToneRole r) {
    if (!is_blits(r)) return 0;
    return int(r) >= int(ToneRole::Blits2L) ? 2 : 1;
}

int blits_slot_of(ToneRole r) {
    if (int(r) >= int(ToneRole::Blits2L)) return int(r) - int(ToneRole::Blits2L);
    if (int(r) >= int(ToneRole::BlitsL) && int(r) <= int(ToneRole::BlitsRs)) return int(r) - int(ToneRole::BlitsL);
    return -1;
}

ToneRole parse_tone_role(const std::string& in) {
    std::string s;
    for (char c : in) s += char(std::tolower(static_cast<unsigned char>(c)));
    if (s == "valid") return ToneRole::Valid;
    if (s == "lo") return ToneRole::BlitsLo;
    if (s == "ro") return ToneRole::BlitsRo;
    if (s == "mono") return ToneRole::BlitsMono;
    if (s == "validmono") return ToneRole::ValidMono;
    int base = int(ToneRole::BlitsL);
    if (s.size() > 1 && s.back() == '2') {
        base = int(ToneRole::Blits2L);
        s.pop_back();
    }
    static const char* slots[] = {"l", "r", "c", "lfe", "ls", "rs"};
    for (int i = 0; i < 6; ++i)
        if (s == slots[i]) return ToneRole(base + i);
    throw std::invalid_argument("tone role must be valid, L, R, C, LFE, Ls, Rs, L2 .. Rs2, Lo, Ro, Mono or validmono: " + in);
}

const char* tone_role_name(ToneRole r) {
    static const char* names[] = {"valid", "L", "R", "C", "LFE", "Ls", "Rs", "Lo", "Ro", "Mono", "validmono",
                                  "L2", "R2", "C2", "LFE2", "Ls2", "Rs2"};
    const int i = int(r);
    return i >= 0 && i < int(std::size(names)) ? names[i] : "?";
}

BlitsVariant parse_blits_variant(const std::string& in) {
    std::string s;
    for (char c : in) s += char(std::tolower(static_cast<unsigned char>(c)));
    if (s == "hitomi" || s == "hitomi12" || s == "12") return BlitsVariant::Hitomi12;
    if (s == "ebu" || s == "ebu13.4" || s == "13.4" || s == "tech3304") return BlitsVariant::Ebu13_4;
    throw std::invalid_argument("BLITS variant must be hitomi or ebu: " + in);
}

std::array<ToneRole, 16> tone_preset(const std::string& name) {
    std::array<ToneRole, 16> t{};
    if (name == "valid") return t;
    if (name == "blits") {
        t[0] = ToneRole::BlitsL; t[1] = ToneRole::BlitsR; t[2] = ToneRole::BlitsC;
        t[3] = ToneRole::BlitsLFE; t[4] = ToneRole::BlitsLs; t[5] = ToneRole::BlitsRs;
        return t;
    }
    if (name == "blits2") {
        for (int i = 0; i < 6; ++i) {
            t[i] = ToneRole(int(ToneRole::BlitsL) + i);
            t[6 + i] = ToneRole(int(ToneRole::Blits2L) + i);
        }
        return t;
    }
    if (name == "downmix") {  // BLITS 5.1 on 1-6, its Lo/Ro/mono fold-downs on 7-9, a GLITS mono sum on 10
        t = tone_preset("blits");
        t[6] = ToneRole::BlitsLo; t[7] = ToneRole::BlitsRo; t[8] = ToneRole::BlitsMono; t[9] = ToneRole::ValidMono;
        return t;
    }
    throw std::invalid_argument("tone preset must be valid, blits, blits2 or downmix: " + name);
}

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

    raw_.resize(kChannels);
    period_.resize(kChannels);
    delayed_.resize(kChannels);
    const int64_t blits_period = cfg.blits == BlitsVariant::Hitomi12
                                     ? int64_t(blits::kRingTurns) * spc_
                                     : to_samples(kBlitsPeriodS, fs);

    for (int ch = 1; ch <= kChannels; ++ch) {
        const ToneRole role = cfg.tone[ch - 1];
        period_[ch - 1] = is_blits(role) ? blits_period : spc_;
        auto& buf = raw_[ch - 1];
        buf.assign(size_t(period_[ch - 1]), 0.0);
        if (cfg.enabled[ch - 1] && is_blits(role)) {
            render_blits(role, cfg.blits, amp, fs, blits_period, buf);
        } else if (cfg.enabled[ch - 1]) {
          // ValidMono: both legs of this channel's group, summed and halved.
          const int first = role == ToneRole::ValidMono ? (ch - 1) / 2 * 2 + 1 : ch;
          const int last = role == ToneRole::ValidMono ? first + 1 : ch;
          std::vector<double> sum(static_cast<std::size_t>(spc_), 0.0);
          for (int leg = first; leg <= last; ++leg) {
            std::vector<double> one(static_cast<std::size_t>(spc_));
            const int64_t cycles = carrier_cycles(fmt, ch, fs);
            // Test impairment: the carrier's phase moved by `shift`
            // samples, gates untouched. Reduced mod spc like m below.
            const double shift = std::fmod(double(cycles) * cfg.carrier_shift_samples[ch - 1], double(spc_));
            for (int64_t n = 0; n < spc_; ++n) {
                // Rational increment N/spc, never a rounded frequency. The
                // product is reduced mod spc first so the phase argument
                // stays small and exact in double precision.
                const int64_t m = (cycles * n) % spc_;
                one[n] = amp * std::sin(2.0 * kPi * (double(m) - shift) / double(spc_));
            }
            std::vector<int64_t> starts;
            // Spec 3.3 / 15: the reference mutes left legs one sample
            // *before* the epoch-locked carrier's zero (the decoder's
            // left_gate_lead_samples = 1 assumes it). Muting on the zero
            // itself silences a sample that is already 0, which leaves the
            // edge fit free to read anywhere within that sample.
            if (is_left_leg(leg)) starts = {spc_ - 1};
            else starts = {r1, r2};
            for (int64_t s : starts)
                for (int64_t n = s; n < s + gap; ++n) one[n % spc_] = 0.0;  // wraps for s = spc - 1
            for (int64_t n = 0; n < spc_; ++n) sum[n] += one[n] / double(last - first + 1);
          }
          buf = sum;
        }
        if (cfg.invert[ch - 1])
            for (auto& v : buf) v = -v;  // polarity inversion, any tone family
        delayed_[ch - 1] = circular_delay(buf, delay_samples(ch));
    }

    if (cfg.voice.enabled) {
        // Speech RMS 7 dB under the tone's, so its peaks sit about 4 dB
        // over the tone's peak, as in the MatchBox manual's figure 9. The
        // ident block and the tone gate move with the channel's offset, to
        // the nearest sample.
        voice_ = plan_voice(cfg.voice, spc_, fs, amp / std::sqrt(2.0) * std::pow(10.0, -7.0 / 20.0), cfg.enabled);
        voice_on_ = true;
        for (int ch = 1; ch <= kChannels; ++ch) {
            voice_shift_[ch - 1] = std::llround(delay_samples(ch));
            if (cfg.invert[ch - 1])
                for (auto& c : voice_.clips[ch - 1])
                    for (auto& v : c.samples) v = -v;
        }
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
        for (int ch = 0; ch < kChannels; ++ch) {
            const int64_t p = period_[ch];
            const int64_t rel = s - epoch_sample;
            const int64_t pos = ((rel % p) + p) % p;
            double v;
            if (!voice_on_) {
                v = delayed_[ch][pos] * full;
            } else {
                const int64_t L = voice_.loop();
                const int64_t q = (((rel - voice_shift_[ch]) % L) + L) % L;
                if (q < voice_.tone_len) {
                    v = delayed_[ch][pos] * full;
                } else {
                    const int64_t b = q - voice_.tone_len;
                    v = 0.0;
                    for (const auto& c : voice_.clips[ch])
                        if (b >= c.start && b < c.start + int64_t(c.samples.size()))
                            v += double(c.samples[size_t(b - c.start)]);
                    v *= full;
                }
            }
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
