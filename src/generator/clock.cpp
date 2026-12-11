#include "generator/clock.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace va::gen {

namespace {
constexpr double kPi = std::numbers::pi;
double clamp01(double v) { return std::clamp(v, 0.0, 1.0); }
}  // namespace

ClockRenderer::ClockRenderer(const VideoFormat& fmt, const ClockConfig& cfg)
    : fmt_(fmt), cfg_(cfg) {
    // Picture centre on the coded raster, in continuous coordinates where
    // pixel (x, y) covers [x, x+1). Equals the measured (639.5, 359.5) in
    // pixel-index terms at 720p (spec 3.4, amended).
    cx_ = fmt.width / 2.0;
    cy_ = fmt.height / 2.0;
    R_ = cfg.ring_radius_fraction * fmt.height;

    const double rmax = outer_radius() + 1.0;
    x0_ = std::max(0, int(std::floor(cx_ - rmax)) & ~1);
    y0_ = std::max(0, int(std::floor(cy_ - rmax)));
    const int x1 = std::min(fmt.width, int(std::ceil(cx_ + rmax)) + 1);
    const int y1 = std::min(fmt.height, int(std::ceil(cy_ + rmax)));
    w_ = x1 - x0_;
    h_ = y1 - y0_;

    const int ss = std::max(1, cfg_.supersample);
    const double pitch = 1.0 / ss;
    const double seg_deg = 360.0 / std::max(1, cfg_.ring_segments);
    const double r_in = cfg_.inner_disc * R_, s_in = cfg_.sweep_inner * R_;
    const double s_out = cfg_.sweep_outer * R_, r_out = cfg_.ring_outer * R_;

    subs_.resize(size_t(w_) * h_ * ss * ss);
    size_t n = 0;
    for (int py = y0_; py < y1; ++py)
        for (int px = x0_; px < x1; ++px)
            for (int sy = 0; sy < ss; ++sy) {
                const double dy = py + (sy + 0.5) * pitch - cy_;
                for (int sx = 0; sx < ss; ++sx) {
                    const double dx = px + (sx + 0.5) * pitch - cx_;
                    const double r = std::hypot(dx, dy);
                    // Clockwise angle from 12 o'clock with +y down.
                    double a = std::atan2(dy, dx) * 180.0 / kPi + 90.0;
                    if (a < 0) a += 360.0;
                    Sub s{kOutside, float(a), float((r * kPi / 180.0) / pitch)};
                    if (r >= r_out) s.zone = kOutside;
                    else if (r < r_in) s.zone = kInner;
                    else if (r < s_in) s.zone = kMid;
                    else if (r < s_out) s.zone = kSweep;
                    else s.zone = (int(a / seg_deg) % 2 == 0) ? kRingLight : kRingDark;
                    subs_[n++] = s;
                }
            }
}

double ClockRenderer::sweep_deg(int phase) const {
    return 360.0 * double(phase) / double(fmt_.frames_per_cycle);
}

double ClockRenderer::flash_dip(int phase) const {
    const int F = fmt_.frames_per_cycle;
    int dt = phase % F;
    if (dt > F / 2) dt -= F;
    const double w = cfg_.flash_half_width;
    if (std::abs(dt) >= w) return 0.0;
    return 0.5 * (1.0 + std::cos(kPi * dt / w));
}

Overlay ClockRenderer::render(int phase) const {
    Overlay ov(x0_, y0_, w_, h_);

    const double dip = flash_dip(phase);
    const double inner = cfg_.inner_level * (1.0 - dip) + cfg_.flash_floor * dip;
    const double sweep = sweep_deg(phase);
    const int ss2 = std::max(1, cfg_.supersample) * std::max(1, cfg_.supersample);

    size_t n = 0;
    for (int i = 0; i < w_ * h_; ++i) {
        double cover = 0.0, acc = 0.0;
        for (int j = 0; j < ss2; ++j, ++n) {
            const Sub& s = subs_[n];
            double v;
            switch (s.zone) {
                case kOutside: continue;
                case kInner: v = inner; break;
                case kMid: v = cfg_.mid_level; break;
                case kSweep: {
                    // Analytic angular anti-aliasing of the sweep's leading
                    // edge (the hand) and its 12 o'clock start: coverage
                    // from the sub-sample's arc distance to the edge, so
                    // the edge moves continuously, not in sub-pixel steps.
                    const double lit = clamp01(0.5 + (sweep - s.angle) * s.k) *
                                       clamp01(0.5 + s.angle * s.k);
                    v = cfg_.sweep_dark + (cfg_.sweep_lit - cfg_.sweep_dark) * lit;
                    break;
                }
                case kRingLight: v = cfg_.ring_light; break;
                default: v = cfg_.ring_dark; break;
            }
            cover += 1.0;
            acc += v;
        }
        if (cover <= 0.0) continue;
        ov.alpha[size_t(i)] = float(cover / ss2);
        ov.y[size_t(i)] = float(y10_from_full8(acc / cover));
    }
    return ov;
}

}  // namespace va::gen
