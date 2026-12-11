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
    const double g0 = cfg_.inner_glow * R_, b0 = cfg_.inner_border * R_;
    const double k0 = (cfg_.inner_border + 0.020) * R_;  // inner border ends
    const double n0 = cfg_.band_inner * R_, n1 = cfg_.band_outer * R_;
    const double o0 = cfg_.outer_border * R_, o1 = (cfg_.outer_border + 0.018) * R_;
    const double g1 = cfg_.outer_glow * R_;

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
                    Sub s{kOutside, 0.f, 0.f, float(a), float((r * kPi / 180.0) / pitch)};
                    if (r < g0 || r >= g1) {
                        s.kind = kOutside;
                    } else if (r < b0) {  // inner glow, fading inward
                        s = {kStatic, float(cfg_.white), float((r - g0) / (b0 - g0)), 0, 0};
                    } else if (r < k0) {
                        s = {kStatic, float(cfg_.white), 1.f, 0, 0};
                    } else if (r < n0 || (r >= n1 && r < o0)) {
                        s = {kStatic, float(cfg_.keyline), 1.f, 0, 0};
                    } else if (r < n1) {
                        s.kind = kBand;
                    } else if (r < o1) {
                        s = {kStatic, float(cfg_.white), 1.f, 0, 0};
                    } else {  // outer glow, fading outward
                        s = {kStatic, float(cfg_.white), float((g1 - r) / (g1 - o1)), 0, 0};
                    }
                    subs_[n++] = s;
                }
            }

    for (const auto& step : cfg_.crosshair_steps) cross_.push_back(make_crosshair(step));
}

double ClockRenderer::hand_deg(int phase) const {
    return 360.0 * double(phase) / double(fmt_.frames_per_cycle);
}

int ClockRenderer::frames_from_epoch(int phase) const {
    const int F = fmt_.frames_per_cycle;
    int dt = ((phase % F) + F) % F;
    if (dt > F / 2) dt -= F;
    return dt;
}

Overlay ClockRenderer::render(int phase) const {
    Overlay ov(x0_, y0_, w_, h_);

    const double hand = hand_deg(phase);
    const int ss2 = std::max(1, cfg_.supersample) * std::max(1, cfg_.supersample);

    size_t n = 0;
    for (int i = 0; i < w_ * h_; ++i) {
        double cover = 0.0, acc = 0.0;
        for (int j = 0; j < ss2; ++j, ++n) {
            const Sub& s = subs_[n];
            if (s.kind == kOutside) continue;
            double v, a;
            if (s.kind == kStatic) {
                v = s.value;
                a = s.alpha;
            } else {
                // Degrees behind the hand, in [-30, 330): negative is just
                // ahead of it. The leading edge gets analytic angular
                // anti-aliasing (coverage from the sub-sample's arc
                // distance to the edge) so it moves continuously; the tail
                // dissolves linearly behind it.
                const double behind = std::fmod(hand - s.angle + 30.0 + 720.0, 360.0) - 30.0;
                const double lit = clamp01(0.5 + behind * s.k) *
                                   std::max(0.0, 1.0 - behind / cfg_.tail_deg);
                v = cfg_.band_base + (cfg_.white - cfg_.band_base) * lit;
                a = 1.0;
            }
            cover += a;
            acc += a * v;
        }
        if (cover <= 0.0) continue;
        ov.alpha[size_t(i)] = float(cover / ss2);
        ov.y[size_t(i)] = float(y10_from_full8(acc / cover));
    }
    return ov;
}

Overlay ClockRenderer::make_crosshair(const ClockConfig::CrosshairStep& st) const {
    const double H = fmt_.height;
    const double half_line = 0.5 * st.line * H;
    const double hl = st.h_len * R_, hw = st.h_width * H;
    const double vl = st.v_len * R_, vw = st.v_width * H;
    // Half-thickness of an arm at distance d from the centre.
    auto arm = [](double d, double len, double width) {
        if (d >= len) return 0.0;
        const double t = 1.0 - d / len;
        return 0.5 * width * t * t;
    };

    const double reach = std::max({half_line, vl, 0.5 * hw}) + 2.0;
    const int y0 = std::max(0, int(std::floor(cy_ - reach)));
    const int y1 = std::min(fmt_.height, int(std::ceil(cy_ + reach)));
    Overlay ov(0, y0, fmt_.width, y1 - y0);

    const int ss = std::max(1, cfg_.supersample);
    const double pitch = 1.0 / ss;
    const float level = float(y10_from_full8(cfg_.crosshair_level));
    for (int py = y0; py < y1; ++py)
        for (int px = 0; px < fmt_.width; ++px) {
            const double ddy = std::abs(py + 0.5 - cy_);
            const double ddx = std::abs(px + 0.5 - cx_);
            // Fast path: clear of the line and of both arms.
            if (ddy > half_line + 1.0 && ddy > arm(std::max(0.0, ddx - 1.0), hl, hw) + 1.0 &&
                ddx > arm(std::max(0.0, ddy - 1.0), vl, vw) + 1.0)
                continue;
            int hits = 0;
            for (int sy = 0; sy < ss; ++sy) {
                const double dy = std::abs(py + (sy + 0.5) * pitch - cy_);
                for (int sx = 0; sx < ss; ++sx) {
                    const double dx = std::abs(px + (sx + 0.5) * pitch - cx_);
                    if (dy < half_line || dy < arm(dx, hl, hw) || dx < arm(dy, vl, vw)) ++hits;
                }
            }
            if (!hits) continue;
            const size_t i = ov.at(px, py - y0);
            ov.alpha[i] = float(hits) / float(ss * ss);
            ov.y[i] = level;
        }
    return ov;
}

std::optional<Overlay> ClockRenderer::crosshair(int phase) const {
    if (!cfg_.crosshair) return std::nullopt;
    const int dt = std::abs(frames_from_epoch(phase));
    if (dt < int(cross_.size())) return cross_[size_t(dt)];
    return std::nullopt;
}

}  // namespace va::gen
