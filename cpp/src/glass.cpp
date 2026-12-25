#include "valid/glass.hpp"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <numeric>

namespace valid::glass {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kFrameKeepS = 1.3;        // video ring length
constexpr double kScanLagS = 0.25;         // a frame is judged once this much follows it
constexpr double kBaseInnerS = 0.12;       // baseline excludes |dt| < this (the fade)
constexpr double kBaseOuterS = 0.5;
constexpr double kPeakHoldS = 0.08;        // candidate must be the max within this
constexpr double kFadeCooldownS = 2.0;     // one fade per cycle
constexpr double kThrFull = 0.12;          // candidate alpha, whole picture
constexpr double kThrRoi = 0.20;           // candidate alpha, in the phone region
constexpr double kMinPeak = 0.25;          // fitted peak gate
constexpr double kMaxRms = 0.12;           // fit residual gate
constexpr double kHpHz = 2000.0;
constexpr double kEnvS = 0.0005;           // envelope window
constexpr double kClickTolS = 0.0006;      // click position tolerance
constexpr double kOffHalfS = 0.003;        // off-lag window half width
constexpr double kNoToneS = 9.0;           // no train for this long: NO_TONE
constexpr double kAudioTolS = 0.005;       // audio timestamp jump = discontinuity

std::string fmt(const char* f, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}

double median(std::vector<double> v) {
    if (v.empty()) return 0;
    const auto m = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(m), v.end());
    double x = v[m];
    if (v.size() % 2 == 0) x = 0.5 * (x + *std::max_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(m)));
    return x;
}

// p3..p97 spread from a 256-bin histogram.
double spread(const std::array<int, 256>& h, int n) {
    if (n <= 0) return 0;
    const int lo_n = std::max(1, n * 3 / 100), hi_n = std::max(1, n * 97 / 100);
    int acc = 0, lo = -1, hi = 255;
    for (int i = 0; i < 256; ++i) {
        acc += h[static_cast<std::size_t>(i)];
        if (lo < 0 && acc >= lo_n) lo = i;
        if (acc >= hi_n) { hi = i; break; }
    }
    return static_cast<double>(hi - std::max(lo, 0));
}

struct Biquad {
    double b0, b1, b2, a1, a2;
};

Biquad highpass(double f, double fs, double q) {
    const double w = 2 * kPi * f / fs, c = std::cos(w), al = std::sin(w) / (2 * q), a0 = 1 + al;
    return {(1 + c) / 2 / a0, -(1 + c) / a0, (1 + c) / 2 / a0, -2 * c / a0, (1 - al) / a0};
}

}  // namespace

Analyzer::Analyzer(Config cfg) : cfg_(std::move(cfg)) {
    fs_ = cfg_.format.sample_rate > 0 ? cfg_.format.sample_rate : 48000;
    fps_ = cfg_.format.fps() > 0 ? cfg_.format.fps() : 60.0;
    ch_.resize(static_cast<std::size_t>(std::max(1, cfg_.format.audio_channels)));
    // Shutter-widened Hann, sampled every 0.25 ms (symmetric about 0).
    const double S = std::clamp(cfg_.shutter_fraction, 0.0, 1.0) / fps_;
    template_step_ = 0.00025;
    const double half = kFadeWidthS / 2 + S / 2;
    const int n = static_cast<int>(std::ceil(half / template_step_));
    fade_template_.assign(static_cast<std::size_t>(2 * n + 1), 0.0);
    auto hann = [](double x) {
        return std::abs(x) < kFadeWidthS / 2 ? std::pow(std::cos(kPi * x / kFadeWidthS), 2) : 0.0;
    };
    for (int i = -n; i <= n; ++i) {
        const double x = i * template_step_;
        double v = 0;
        if (S <= 0) {
            v = hann(x);
        } else {
            constexpr int kSub = 41;
            for (int k = 0; k < kSub; ++k) v += hann(x - S / 2 + S * k / (kSub - 1));
            v /= kSub;
        }
        fade_template_[static_cast<std::size_t>(i + n)] = v;
    }
    const double peak = *std::max_element(fade_template_.begin(), fade_template_.end());
    for (auto& v : fade_template_) v /= peak;  // unit peak: the fitted peak is the blend seen
}

// ---------------------------------------------------------------- video

void Analyzer::push_frame(const video::Frame& f, double t_s) {
    if (!f.data || f.width <= 0 || f.height <= 0) return;
    if (last_frame_t_ && (t_s <= *last_frame_t_ || t_s - *last_frame_t_ > 0.5))
        reset(fmt("video frame at %.6f s after %.6f s", t_s, *last_frame_t_), t_s);
    last_frame_t_ = t_s;
    video_now_ = t_s;

    const int scale = std::max(1, static_cast<int>(std::lround(f.width / 480.0)));
    if (scale != scale_ || f.width / scale != sw_ || f.height / scale != sh_) {
        frames_.clear();
        scale_ = scale;
        sw_ = f.width / scale;
        sh_ = f.height / scale;
        if (!cfg_.roi) roi_.reset();
    }
    if (cfg_.roi && !roi_) {
        const auto& r = *cfg_.roi;
        std::array<int, 4> s{r[0] / scale_, r[1] / scale_, std::max(1, r[2] / scale_), std::max(1, r[3] / scale_)};
        s[0] = std::clamp(s[0], 0, sw_ - 1);
        s[1] = std::clamp(s[1], 0, sh_ - 1);
        s[2] = std::min(s[2], sw_ - s[0]);
        s[3] = std::min(s[3], sh_ - s[1]);
        roi_ = s;
        ++roi_version_;
    }

    SmallFrame sf;
    sf.t = t_s;
    sf.px.resize(static_cast<std::size_t>(sw_) * static_cast<std::size_t>(sh_));
    std::array<int, 256> h{};
    const int area = scale_ * scale_;
    for (int y = 0; y < sh_; ++y) {
        for (int x = 0; x < sw_; ++x) {
            int sum = 0;
            for (int dy = 0; dy < scale_; ++dy) {
                const std::uint8_t* row = f.data + (y * scale_ + dy) * f.stride + x * scale_;
                for (int dx = 0; dx < scale_; ++dx) sum += row[dx];
            }
            const auto v = static_cast<std::uint8_t>((sum + area / 2) / area);
            sf.px[static_cast<std::size_t>(y) * static_cast<std::size_t>(sw_) + static_cast<std::size_t>(x)] = v;
            ++h[v];
        }
    }
    sf.spread_full = spread(h, sw_ * sh_);
    if (roi_) {
        sf.spread_roi = roi_spread(sf, *roi_);
        sf.roi_version = roi_version_;
    }
    frames_.push_back(std::move(sf));
    while (!frames_.empty() && frames_.front().t < t_s - kFrameKeepS) frames_.pop_front();
    scan_video();
    pair(false);
}

double Analyzer::roi_spread(const SmallFrame& f, const std::array<int, 4>& r) const {
    std::array<int, 256> h{};
    for (int y = r[1]; y < r[1] + r[3]; ++y)
        for (int x = r[0]; x < r[0] + r[2]; ++x)
            ++h[f.px[static_cast<std::size_t>(y) * static_cast<std::size_t>(sw_) + static_cast<std::size_t>(x)]];
    return spread(h, r[2] * r[3]);
}

void Analyzer::scan_video() {
    if (frames_.size() < 8) return;
    const double now = frames_.back().t;
    auto metric = [&](std::size_t i) {
        const auto& f = frames_[i];
        return (roi_ && f.roi_version == roi_version_) ? f.spread_roi : f.spread_full;
    };
    const bool use_roi = roi_.has_value();
    auto alpha_at = [&](std::size_t j) -> std::optional<double> {
        std::vector<double> base;
        for (std::size_t i = 0; i < frames_.size(); ++i) {
            const double d = std::abs(frames_[i].t - frames_[j].t);
            if (d >= kBaseInnerS && d <= kBaseOuterS) base.push_back(metric(i));
        }
        if (base.size() < 3) return std::nullopt;
        const double b = median(base);
        if (b < 4) return std::nullopt;  // nothing on screen with contrast
        return 1.0 - metric(j) / b;
    };
    for (std::size_t j = 0; j < frames_.size(); ++j) {
        const double t = frames_[j].t;
        if (t <= scanned_t_ || t > now - kScanLagS) continue;
        scanned_t_ = t;
        if (!fades_.empty() && t - fades_.back().centre_s < kFadeCooldownS) continue;
        const auto a = alpha_at(j);
        if (!a || *a < (use_roi ? kThrRoi : kThrFull)) continue;
        bool is_max = true;
        for (std::size_t i = 0; i < frames_.size() && is_max; ++i) {
            if (i == j || std::abs(frames_[i].t - t) > kPeakHoldS) continue;
            if (const auto b = alpha_at(i); b && *b > *a) is_max = false;
        }
        if (is_max) time_fade(j, use_roi);
    }
}

std::optional<std::array<int, 4>> Analyzer::locate(std::size_t j) const {
    // Frames ~0.12 s either side of the candidate: the phone is not fading there.
    auto nearest = [&](double t) {
        std::size_t best = j;
        double bd = 1e9;
        for (std::size_t i = 0; i < frames_.size(); ++i)
            if (const double d = std::abs(frames_[i].t - t); d < bd) { bd = d; best = i; }
        return best;
    };
    const std::size_t kp = nearest(frames_[j].t - kBaseInnerS), kn = nearest(frames_[j].t + kBaseInnerS);
    if (kp == j || kn == j) return std::nullopt;
    constexpr int B = 8;
    const int bw = sw_ / B, bh = sh_ / B;
    if (bw < 2 || bh < 2) return std::nullopt;
    auto block_mean = [&](const SmallFrame& f, int bx, int by) {
        int s = 0;
        for (int y = by * B; y < by * B + B; ++y)
            for (int x = bx * B; x < bx * B + B; ++x)
                s += f.px[static_cast<std::size_t>(y) * static_cast<std::size_t>(sw_) + static_cast<std::size_t>(x)];
        return s / double(B * B);
    };
    std::vector<double> drop(static_cast<std::size_t>(bw * bh));
    for (int by = 0; by < bh; ++by)
        for (int bx = 0; bx < bw; ++bx)
        {
            // A fade dips and comes back: the candidate differs from both
            // sides the same way. A step (burned-in text appearing or
            // going, a cut) differs from one side only and is not a phone.
            const double c = block_mean(frames_[j], bx, by);
            const double dp = block_mean(frames_[kp], bx, by) - c, dn = block_mean(frames_[kn], bx, by) - c;
            drop[static_cast<std::size_t>(by * bw + bx)] = (dp > 0) == (dn > 0) ? std::min(std::abs(dp), std::abs(dn)) : 0.0;
        }
    std::vector<double> sorted = drop;
    std::sort(sorted.begin(), sorted.end());
    const double p99 = sorted[static_cast<std::size_t>(0.99 * static_cast<double>(sorted.size() - 1))];
    const double thr = std::max(4.0, 0.5 * p99);
    // Largest 8-connected cluster of dropping blocks.
    std::vector<int> label(drop.size(), -1);
    int best_n = 0;
    std::array<int, 4> best{};
    std::vector<int> stack;
    for (int s = 0; s < bw * bh; ++s) {
        if (drop[static_cast<std::size_t>(s)] < thr || label[static_cast<std::size_t>(s)] >= 0) continue;
        int n = 0, x0 = bw, y0 = bh, x1 = -1, y1 = -1;
        stack.assign(1, s);
        label[static_cast<std::size_t>(s)] = s;
        while (!stack.empty()) {
            const int c = stack.back();
            stack.pop_back();
            ++n;
            const int cx = c % bw, cy = c / bw;
            x0 = std::min(x0, cx); x1 = std::max(x1, cx); y0 = std::min(y0, cy); y1 = std::max(y1, cy);
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    const int nx = cx + dx, ny = cy + dy;
                    if (nx < 0 || ny < 0 || nx >= bw || ny >= bh) continue;
                    const int q = ny * bw + nx;
                    if (label[static_cast<std::size_t>(q)] >= 0 || drop[static_cast<std::size_t>(q)] < thr) continue;
                    label[static_cast<std::size_t>(q)] = s;
                    stack.push_back(q);
                }
        }
        if (n > best_n) { best_n = n; best = {x0, y0, x1, y1}; }
    }
    if (best_n < 4) return std::nullopt;
    const double frac = static_cast<double>(best_n) / static_cast<double>(bw * bh);
    if (frac < 0.002 || frac > 0.9) return std::nullopt;
    // Grow by one block: the phone's edges fade too, if less.
    const int x0 = std::max(0, best[0] - 1), y0 = std::max(0, best[1] - 1);
    const int x1 = std::min(bw - 1, best[2] + 1), y1 = std::min(bh - 1, best[3] + 1);
    return std::array<int, 4>{x0 * B, y0 * B, (x1 - x0 + 1) * B, (y1 - y0 + 1) * B};
}

void Analyzer::time_fade(std::size_t j, bool was_roi) {
    bool found = false;
    if (!cfg_.roi) {
        if (const auto r = locate(j)) {
            if (!roi_ || *roi_ != *r) {
                roi_ = r;
                ++roi_version_;
            }
            found = true;
        }
    } else {
        found = true;
    }
    (void)was_roi;
    if (roi_)
        for (auto& f : frames_)
            if (f.roi_version != roi_version_) {
                f.spread_roi = roi_spread(f, *roi_);
                f.roi_version = roi_version_;
            }
    const bool in_roi = found && roi_.has_value();
    const double tj = frames_[j].t;
    std::vector<double> base;
    for (const auto& f : frames_) {
        const double d = std::abs(f.t - tj);
        if (d >= kBaseInnerS && d <= kBaseOuterS) base.push_back(in_roi ? f.spread_roi : f.spread_full);
    }
    if (base.size() < 3) return;
    const double b = median(base);
    if (b < 4) return;
    std::vector<double> ts, al;
    for (const auto& f : frames_)
        if (std::abs(f.t - tj) <= 0.2) {
            ts.push_back(f.t);
            al.push_back(1.0 - (in_roi ? f.spread_roi : f.spread_full) / b);
        }
    const int half = static_cast<int>(fade_template_.size() / 2);
    auto tmpl = [&](double x) {
        const double u = x / template_step_ + half;
        if (u <= 0 || u >= static_cast<double>(fade_template_.size() - 1)) return 0.0;
        const auto i = static_cast<std::size_t>(u);
        const double fr = u - static_cast<double>(i);
        return fade_template_[i] * (1 - fr) + fade_template_[i + 1] * fr;
    };
    struct Fit { double c, a, rss; int on; };
    auto fit = [&](double c) {
        double sxy = 0, sxx = 0;
        int on = 0;
        for (std::size_t i = 0; i < ts.size(); ++i) {
            const double x = tmpl(ts[i] - c);
            sxy += x * al[i];
            sxx += x * x;
            if (x > 0.05) ++on;
        }
        const double a = sxx > 0 ? sxy / sxx : 0;
        double rss = 0;
        for (std::size_t i = 0; i < ts.size(); ++i) {
            const double r = al[i] - a * tmpl(ts[i] - c);
            rss += r * r;
        }
        return Fit{c, a, rss, on};
    };
    constexpr double kStep = 0.0002;
    std::vector<Fit> grid;
    for (double c = tj - 0.07; c <= tj + 0.07 + 1e-12; c += kStep) grid.push_back(fit(c));
    std::size_t k = 0;
    for (std::size_t i = 1; i < grid.size(); ++i)
        if (grid[i].a > 0 && grid[i].rss < grid[k].rss) k = i;
    double c = grid[k].c;
    if (k > 0 && k + 1 < grid.size()) {
        const double y0 = grid[k - 1].rss, y1 = grid[k].rss, y2 = grid[k + 1].rss, den = y0 - 2 * y1 + y2;
        if (den > 0) c += 0.5 * (y0 - y2) / den * kStep;
    }
    const Fit best = fit(c);
    const double rms = std::sqrt(best.rss / static_cast<double>(ts.size()));
    if (best.a < kMinPeak || rms > kMaxRms || best.on < 2) return;
    Fade fd;
    fd.centre_s = c;
    fd.peak = best.a;
    fd.rms = rms;
    fd.roi_found = in_roi;
    if (roi_) fd.roi = {(*roi_)[0] * scale_, (*roi_)[1] * scale_, (*roi_)[2] * scale_, (*roi_)[3] * scale_};
    // Only now is it a phone: a brief black, or a code hidden for a moment,
    // dips and comes back too but does not have the fade's shape.
    if (in_roi && !cfg_.roi && !roi_told_) {
        roi_told_ = true;
        emit(tj, fmt("glass: phone found at %d,%d %dx%d", fd.roi[0], fd.roi[1], fd.roi[2], fd.roi[3]));
    }
    if (fades_.empty()) emit(c, fmt("glass: first fade at %.4f s (peak %.2f)", c, best.a));
    fades_.push_back(fd);
    while (fades_.size() > 16) fades_.pop_front();
}

// ---------------------------------------------------------------- audio

void Analyzer::push_audio(std::span<const double> interleaved, int channels, double t_s) {
    if (channels <= 0) return;
    const std::size_t n = interleaved.size() / static_cast<std::size_t>(channels);
    if (audio_t0_) {
        const double predicted = audio_time(audio_next_);
        if (std::abs(t_s - predicted) > kAudioTolS)
            reset(fmt("audio packet at %.6f s, expected %.6f s", t_s, predicted), t_s);
    }
    if (!audio_t0_) {
        audio_t0_ = t_s;
        audio_next_ = 0;
    }
    if (ch_.size() < static_cast<std::size_t>(channels)) ch_.resize(static_cast<std::size_t>(channels));
    const Biquad s1 = highpass(kHpHz, fs_, 0.54119610), s2 = highpass(kHpHz, fs_, 1.30656296);
    const std::size_t L = static_cast<std::size_t>(std::max(1L, std::lround(kEnvS * fs_)));
    for (std::size_t c = 0; c < static_cast<std::size_t>(channels); ++c) {
        auto& ch = ch_[c];
        if (ch.sq_hist.size() != L) {
            ch.sq_hist.assign(L, 0.0);
            ch.sq_pos = 0;
            ch.sq_sum = 0;
        }
        if (ch.env.empty()) ch.env_base = audio_next_;
        ch.env.reserve(ch.env.size() + n);
        for (std::size_t i = 0; i < n; ++i) {
            double x = interleaved[i * static_cast<std::size_t>(channels) + c];
            // Two transposed direct-form II biquads: 4th-order Butterworth high-pass.
            double y = s1.b0 * x + ch.z[0];
            ch.z[0] = s1.b1 * x - s1.a1 * y + ch.z[1];
            ch.z[1] = s1.b2 * x - s1.a2 * y;
            x = y;
            y = s2.b0 * x + ch.z[2];
            ch.z[2] = s2.b1 * x - s2.a1 * y + ch.z[3];
            ch.z[3] = s2.b2 * x - s2.a2 * y;
            const double sq = y * y;
            ch.sq_sum += sq - ch.sq_hist[ch.sq_pos];
            ch.sq_hist[ch.sq_pos] = sq;
            ch.sq_pos = (ch.sq_pos + 1) % L;
            ch.env.push_back(static_cast<float>(std::sqrt(std::max(0.0, ch.sq_sum) / static_cast<double>(L))));
        }
    }
    audio_next_ += static_cast<std::int64_t>(n);
    audio_now_ = audio_time(audio_next_);
    for (int c = 0; c < channels; ++c) scan_audio(c, false);
    pair(false);
}

void Analyzer::scan_audio(int ci, bool final) {
    auto& ch = ch_[static_cast<std::size_t>(ci)];
    if (ch.env.empty()) return;
    const std::int64_t end = ch.env_base + static_cast<std::int64_t>(ch.env.size());
    const double fs = fs_;
    const std::int64_t need_after = static_cast<std::int64_t>((kBurstStartS + kBurstLengthS + 0.05) * fs);
    const std::int64_t need_before = static_cast<std::int64_t>(0.45 * fs);
    const std::int64_t lo = std::max(ch.searched, ch.env_base + need_before);
    const std::int64_t hi = final ? end - static_cast<std::int64_t>(0.2 * fs) : end - need_after;
    auto E = [&](std::int64_t i) -> double {
        if (i < ch.env_base || i >= end) return 0.0;
        return ch.env[static_cast<std::size_t>(i - ch.env_base)];
    };
    auto max_in = [&](double a, double b) {  // absolute sample positions
        double m = 0;
        for (auto i = static_cast<std::int64_t>(std::floor(a)); i <= static_cast<std::int64_t>(std::ceil(b)); ++i)
            m = std::max(m, E(i));
        return m;
    };
    if (hi > lo) {
        const auto blk = std::max<std::int64_t>(1, std::lround(0.001 * fs));
        const std::int64_t b0 = lo - need_before;
        const auto nb = static_cast<std::size_t>((std::min(end, hi + 6 * blk) - b0) / blk);
        std::vector<double> bm(nb, 0.0);
        std::vector<std::int64_t> bi(nb, 0);
        for (std::size_t b = 0; b < nb; ++b) {
            const std::int64_t s = b0 + static_cast<std::int64_t>(b) * blk;
            double m = -1;
            for (std::int64_t i = s; i < s + blk; ++i)
                if (E(i) > m) { m = E(i); bi[b] = i; }
            bm[b] = m;
        }
        const std::size_t first_b = static_cast<std::size_t>((lo - b0) / blk);
        const double S = kClickSpacingS * fs;
        for (std::size_t b = first_b; b + 5 < nb; ++b) {
            const std::int64_t p = bi[b];
            if (p >= hi) break;
            bool is_max = true;
            for (std::size_t k = b - 5; k <= b + 5 && is_max; ++k)
                if (k != b && bm[k] > bm[b]) is_max = false;
            if (!is_max || bm[b] <= 0) continue;
            // Floor: 20th percentile of block maxima 50..400 ms before.
            std::vector<double> fl;
            for (std::size_t k = (b >= 400 ? b - 400 : 0); k + 50 < b; ++k) fl.push_back(bm[k]);
            if (fl.size() < 100) continue;
            std::nth_element(fl.begin(), fl.begin() + static_cast<std::ptrdiff_t>(fl.size() / 5), fl.end());
            const double floor = std::max(fl[fl.size() / 5], 1e-5);  // -100 dBFS: digital silence is not a floor
            const double ep = E(p);
            if (ep < 5 * floor) continue;
            const double tol = kClickTolS * fs, offw = kOffHalfS * fs;
            // Must be the first click: nothing click-like 25 ms before.
            if (max_in(p - S - tol, p - S + tol) >= 0.3 * ep) continue;
            int found = 0;
            std::vector<int> ks{0};
            for (int k = 1; k < kClicks; ++k) {
                const double on = max_in(p + k * S - tol, p + k * S + tol);
                const double off = max_in(p + (k - 0.5) * S - offw, p + (k - 0.5) * S + offw);
                if (on >= 0.3 * ep && on >= 4 * floor && off <= 0.35 * on) {
                    ++found;
                    ks.push_back(k);
                }
            }
            if (found < 4) continue;
            // The burst: >= 10 dB over the floor through most of its length.
            double bs = 0;
            int bn = 0;
            for (auto i = p + static_cast<std::int64_t>(0.30 * fs); i < p + static_cast<std::int64_t>(0.90 * fs) && i < end;
                 i += 8) {
                bs += E(i);
                ++bn;
            }
            const double burst = bn ? bs / bn : 0;
            if (burst < 3.16 * floor) continue;
            // Fine timing: each click's leading-edge 50 % crossing.
            const double env_delay = (std::lround(kEnvS * fs) - 1) / 2.0;
            std::vector<double> t1;
            for (int k : ks) {
                const double c = p + k * S;
                std::int64_t m = static_cast<std::int64_t>(std::floor(c - 0.002 * fs));
                for (auto i = m; i <= static_cast<std::int64_t>(std::ceil(c + 0.002 * fs)); ++i)
                    if (E(i) > E(m)) m = i;
                const double thr = 0.5 * E(m);
                std::int64_t i = m;
                while (i > m - static_cast<std::int64_t>(0.003 * fs) && E(i) > thr) --i;
                const double e0 = E(i), e1 = E(i + 1);
                const double frac = e1 > e0 ? (thr - e0) / (e1 - e0) : 0.0;
                t1.push_back(audio_time(i) + (frac - env_delay) / fs - k * kClickSpacingS);
            }
            const double med = median(t1);
            double sum = 0, spread_s = 0;
            int kept = 0;
            for (double x : t1)
                if (std::abs(x - med) <= 0.0003) {
                    sum += x;
                    ++kept;
                    spread_s = std::max(spread_s, std::abs(x - med));
                }
            const double tr = sum / kept;
            // Sound the card left out can hide the first click or a part of
            // the train: not timed.
            if (missing_.touches(tr - 0.1, tr + kClicks * kClickSpacingS)) continue;
            Train t;
            t.channel = ci + 1;
            t.first_click_s = tr;
            t.clicks = found + 1;
            t.spread_ms = spread_s * 1000;
            t.burst_db = 20 * std::log10(burst / floor);
            trains_log_.push_back(t);
            if (trains_log_.size() > 256) trains_log_.erase(trains_log_.begin());
            if (ch.n_total == 0 && ch.last_train < -1e299)
                emit(tr, fmt("ch%d: Glass click train found (%d/7 clicks)", ci + 1, t.clicks));
            ch.last_train = tr;
            ch.pending.push_back(tr);
            // Skip the rest of this cycle (train + burst).
            b += static_cast<std::size_t>((kBurstStartS + kBurstLengthS) * 1000.0);
        }
        ch.searched = hi;
    }
    // Keep ~3 s of envelope behind the search point.
    const std::int64_t keep = ch.searched - static_cast<std::int64_t>(3.0 * fs);
    if (keep > ch.env_base + static_cast<std::int64_t>(fs)) {
        ch.env.erase(ch.env.begin(), ch.env.begin() + (keep - ch.env_base));
        ch.env_base = keep;
    }
}

// ---------------------------------------------------------------- pairing

void Analyzer::pair(bool final) {
    for (std::size_t ci = 0; ci < ch_.size(); ++ci) {
        auto& ch = ch_[ci];
        while (!ch.pending.empty()) {
            const double ta = ch.pending.front();
            const double t_audio = ta - cfg_.distance_m / kSpeedOfSound;
            if (!final && video_now_ < ta + cfg_.pair_window_s + kScanLagS) break;
            ch.pending.pop_front();
            const Fade* best = nullptr;
            for (const auto& f : fades_)
                if (std::abs(f.centre_s - t_audio) <= cfg_.pair_window_s &&
                    (!best || std::abs(f.centre_s - t_audio) < std::abs(best->centre_s - t_audio)))
                    best = &f;
            if (!best) {
                if (++ch.unpaired_run == 2)
                    emit(ta, fmt("ch%d: Glass clicks without a fade in the picture", static_cast<int>(ci) + 1));
                continue;
            }
            ch.unpaired_run = 0;
            const double delta = (t_audio - best->centre_s) * 1000.0;
            if (ch.window.size() >= 2) {
                const double med = median({ch.window.begin(), ch.window.end()});
                double m = 0, v = 0;
                for (double x : ch.window) m += x;
                m /= static_cast<double>(ch.window.size());
                for (double x : ch.window) v += (x - m) * (x - m);
                const double sd = std::sqrt(v / static_cast<double>(ch.window.size() - 1));
                if (std::abs(delta - med) > std::max(cfg_.step_sigma_factor * sd, cfg_.step_floor_ms)) {
                    emit(ta, fmt("ch%d: step %+.1f -> %+.1f ms; filter window reset", static_cast<int>(ci) + 1, med, delta));
                    ch.window.clear();
                }
            }
            ch.window.push_back(delta);
            while (static_cast<int>(ch.window.size()) > std::max(1, cfg_.filter_window)) ch.window.pop_front();
            ch.instant = delta;
            ++ch.n_total;
            live::Measurement m;
            m.mode = "GLASS";
            m.channel = static_cast<int>(ci) + 1;
            m.audio_epoch_s = t_audio;
            m.video_epoch_s = best->centre_s;
            m.delta_ms = delta;
            m.headline_ms = median({ch.window.begin(), ch.window.end()});
            m.status = static_cast<int>(ch.window.size()) >= std::min(3, std::max(1, cfg_.filter_window))
                           ? analysis::Status::Locked
                           : analysis::Status::Acquiring;
            measurements_.push_back(m);
        }
    }
}

void Analyzer::flush() {
    for (std::size_t c = 0; c < ch_.size(); ++c) scan_audio(static_cast<int>(c), true);
    pair(true);
}

void Analyzer::reset(const std::string& why, double t_s) {
    emit(t_s, "discontinuity: " + why + "; Glass measurement reset");
    ++discontinuities_;
    frames_.clear();
    fades_.clear();
    if (!cfg_.roi) roi_.reset();
    roi_told_ = false;
    ++roi_version_;
    scanned_t_ = -1e300;
    last_frame_t_.reset();
    for (auto& c : ch_) c = Channel{};
    audio_t0_.reset();
    audio_next_ = 0;
    missing_.clear();
    // Stream time may restart lower after a discontinuity (a card's
    // streams restarted): nothing may wait for the old timeline.
    video_now_ = audio_now_ = t_s;
}

std::vector<live::Measurement> Analyzer::take_measurements() { return std::exchange(measurements_, {}); }
std::vector<live::Event> Analyzer::take_events() { return std::exchange(events_, {}); }

live::Snapshot Analyzer::snapshot() const {
    live::Snapshot s;
    s.mode = "GLASS";
    s.format = cfg_.format.describe();
    s.profile_name = "glass";
    const double now = std::max(video_now_, audio_now_);
    s.stream_time_s = now;
    s.discontinuities = discontinuities_;
    bool any_train = false;
    for (const auto& c : ch_) any_train = any_train || c.last_train > -1e299;
    s.state = (!fades_.empty() || any_train) ? live::State::Running : live::State::Acquiring;
    s.video_method = fades_.empty() ? "" : "glass fade";
    std::vector<double> d;
    for (std::size_t i = 1; i < fades_.size(); ++i) {
        const double x = fades_[i].centre_s - fades_[i - 1].centre_s;
        if (x > 3.5 && x < 4.6) d.push_back(x);
    }
    if (!d.empty()) s.cycle_period_s = median(d);
    if (!fades_.empty()) {
        if (fades_.back().roi_found) s.glass_roi = fades_.back().roi;
        s.glass_fade_peak = fades_.back().peak;
    }
    for (std::size_t i = 0; i < ch_.size(); ++i) {
        const auto& c = ch_[i];
        live::ChannelView v;
        v.channel = static_cast<int>(i) + 1;
        const bool recent = c.last_train > now - kNoToneS;
        if (!recent) v.status = analysis::Status::NoTone;
        else if (c.unpaired_run >= 2) v.status = analysis::Status::NoVideoEvent;
        else if (c.window.size() >= 3 || (cfg_.filter_window < 3 && !c.window.empty())) v.status = analysis::Status::Locked;
        else v.status = analysis::Status::Acquiring;
        if (!c.window.empty() && recent) {
            std::vector<double> w(c.window.begin(), c.window.end());
            v.headline_ms = median(w);
            v.instant_ms = c.instant;
            v.min_ms = *std::min_element(w.begin(), w.end());
            v.max_ms = *std::max_element(w.begin(), w.end());
            if (w.size() >= 2) {
                double m = std::accumulate(w.begin(), w.end(), 0.0) / static_cast<double>(w.size()), q = 0;
                for (double x : w) q += (x - m) * (x - m);
                v.std_ms = std::sqrt(q / static_cast<double>(w.size() - 1));
            }
            v.n_window = static_cast<int>(w.size());
        }
        v.n_total = c.n_total;
        s.channels.push_back(v);
    }
    return s;
}

}  // namespace valid::glass
