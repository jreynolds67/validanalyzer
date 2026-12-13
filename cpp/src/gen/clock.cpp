#include "valid/gen/clock.hpp"

#include "valid/blits_ring.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <numbers>

namespace valid::gen {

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
                        s.kind = kKey;
                        s.value = float(cfg_.keyline);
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

double ClockRenderer::key_tail_alpha(double behind) const {
    const auto& k = cfg_.key_tail;
    constexpr int n = int(std::size(ClockConfig{}.key_tail));
    if (behind <= k[0].deg) return k[0].alpha;
    for (int i = 1; i < n; ++i)
        if (behind <= k[i].deg)
            return k[i - 1].alpha + (k[i].alpha - k[i - 1].alpha) * (behind - k[i - 1].deg) / (k[i].deg - k[i - 1].deg);
    // Last knot to zero at key_tail_end_deg.
    const double end = cfg_.key_tail_end_deg;
    if (behind >= end) return 0.0;
    return k[n - 1].alpha * (end - behind) / (end - k[n - 1].deg);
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

int ClockRenderer::turns() const { return cfg_.blits_ring ? blits::kRingTurns : 1; }

Overlay ClockRenderer::render(int phase, int turn) const {
    Overlay ov(x0_, y0_, w_, h_);

    const double hand = hand_deg(phase);
    const int ss2 = std::max(1, cfg_.supersample) * std::max(1, cfg_.supersample);
    // Nominal BLITS-map time at the hand's leading edge.
    const int T = turns();
    const double s_hand = blits::kTurnNominalS * (((turn % T) + T) % T + hand / 360.0);
    const double white10 = y10_from_full8(cfg_.white);
    const double plain10 = y10_from_full8(cfg_.band_base);
    const double ring_white10 = y10_from_full8(cfg_.ring_white);

    size_t n = 0;
    for (int i = 0; i < w_ * h_; ++i) {
        double cover = 0.0, acc = 0.0, acb = 0.0, acr = 0.0;
        for (int j = 0; j < ss2; ++j, ++n) {
            const Sub& s = subs_[n];
            if (s.kind == kOutside) continue;
            double v, cb = 512.0, cr = 512.0, a;
            if (s.kind == kStatic) {
                v = y10_from_full8(s.value);
                a = s.alpha;
            } else if (s.kind == kKey) {
                // Keyline, whitened by the tail near the hand.
                const double behind = std::fmod(hand - s.angle + 30.0 + 720.0, 360.0) - 30.0;
                const double edge = clamp01(0.5 + behind * s.k);
                const double w = edge * key_tail_alpha(std::max(behind, 0.0));
                const double top = cfg_.blits_ring ? ring_white10 : white10;
                const double key10 = y10_from_full8(s.value);
                v = key10 + (top - key10) * w;
                a = 1.0;
            } else {
                // Degrees behind the hand, in [-30, 330): negative is just
                // ahead of it. The leading edge gets analytic angular
                // anti-aliasing (coverage from the sub-sample's arc
                // distance to the edge) so it moves continuously; the tail
                // dissolves linearly behind it.
                const double behind = std::fmod(hand - s.angle + 30.0 + 720.0, 360.0) - 30.0;
                const double edge = clamp01(0.5 + behind * s.k);
                if (!cfg_.blits_ring) {
                    const double lit = edge * std::max(0.0, 1.0 - behind / cfg_.tail_deg);
                    v = plain10 + (white10 - plain10) * lit;
                } else {
                    // Behind the hand: this turn's block under the tail.
                    // Ahead of it (and in the edge's anti-aliasing): the
                    // block the last turn left, fully revealed.
                    const double b = std::max(behind, 0.0);
                    const auto now = blits::ring_ycc(
                        blits::ring_colour(s_hand - blits::kTurnNominalS * b / 360.0));
                    const auto old = blits::ring_ycc(
                        blits::ring_colour(s_hand - blits::kTurnNominalS * (behind + 360.0) / 360.0));
                    const double f = clamp01((b - cfg_.ring_reveal_from_deg) /
                                             (cfg_.ring_reveal_to_deg - cfg_.ring_reveal_from_deg));
                    const double ramp = ring_white10 + (64.0 - ring_white10) * std::min(1.0, b / cfg_.ring_fade_deg);
                    const double ty = f * now.y + (1.0 - f) * ramp;
                    const double tcb = f * now.cb + (1.0 - f) * 512.0;
                    const double tcr = f * now.cr + (1.0 - f) * 512.0;
                    v = edge * ty + (1.0 - edge) * old.y;
                    cb = edge * tcb + (1.0 - edge) * old.cb;
                    cr = edge * tcr + (1.0 - edge) * old.cr;
                }
                a = 1.0;
            }
            cover += a;
            acc += a * v;
            acb += a * cb;
            acr += a * cr;
        }
        if (cover <= 0.0) continue;
        ov.alpha[size_t(i)] = float(cover / ss2);
        ov.y[size_t(i)] = float(acc / cover);
        ov.cb[size_t(i)] = float(acb / cover);
        ov.cr[size_t(i)] = float(acr / cover);
    }
    return ov;
}

Overlay ClockRenderer::make_crosshair(const ClockConfig::CrosshairStep& st) const {
    // Parameters are in 1080-line pixels; scale to this raster.
    const double sc = fmt_.height / 1080.0;
    struct Arm { double A, L, p, k, d0, s; };
    const Arm h{st.h.A, st.h.L * sc, st.h.p, st.h.k * sc * sc, st.h.d0 * sc, st.h.s};
    const Arm v{st.v.A, st.v.L * sc, st.v.p, st.v.k * sc * sc, st.v.d0 * sc, st.v.s};
    const double half_line = 0.5 * st.line * sc;

    auto arm = [](const Arm& a, double d, double t) {
        if (d >= a.L) return 0.0;
        const double w = a.k / (d + a.d0);
        if (t >= w) return 0.0;
        const double T = a.A * (1.0 - std::pow(d / a.L, a.p));
        return clamp01(T * std::pow(1.0 - t / w, a.s));
    };

    // Rows the star or line can reach: the vertical arm's length, the
    // horizontal arm's widest point (at its centre) and the line.
    const double reach = std::max({half_line + 1.0, v.L, h.k / h.d0}) + 2.0;
    const int y0 = std::max(0, int(std::floor(cy_ - reach)));
    const int y1 = std::min(fmt_.height, int(std::ceil(cy_ + reach)));
    Overlay ov(0, y0, fmt_.width, y1 - y0);

    const int ss = std::max(1, cfg_.supersample);
    const double pitch = 1.0 / ss;
    const float level = float(y10_from_full8(cfg_.crosshair_level));
    for (int py = y0; py < y1; ++py)
        for (int px = 0; px < fmt_.width; ++px) {
            double acc = 0.0;
            for (int sy = 0; sy < ss; ++sy) {
                const double dy = std::abs(py + (sy + 0.5) * pitch - cy_);
                for (int sx = 0; sx < ss; ++sx) {
                    const double dx = std::abs(px + (sx + 0.5) * pitch - cx_);
                    // The line: a box with a one-pixel soft edge.
                    double a = half_line > 0.0 ? clamp01(half_line + 0.5 - dy) : 0.0;
                    a = std::max(a, arm(h, dx, dy));
                    a = std::max(a, arm(v, dy, dx));
                    acc += a;
                }
            }
            if (acc <= 0.0) continue;
            const size_t i = ov.at(px, py - y0);
            ov.alpha[i] = float(acc / (ss * ss));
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

}  // namespace valid::gen
