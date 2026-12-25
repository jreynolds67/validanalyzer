#include "valid/video.hpp"

#include "valid/blits_ring.hpp"
#include "valid/dsp.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <limits>
#include <numbers>
#include <numeric>
#include <stdexcept>

namespace valid::video {

namespace {

constexpr double kPi = std::numbers::pi;
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

// numpy.linspace(start, stop, num, endpoint=False): k*step + start.
std::vector<double> linspace_open(double start, double stop, int num) {
    const double step = (stop - start) / num;
    std::vector<double> v(num);
    for (int k = 0; k < num; ++k) v[k] = static_cast<double>(k) * step + start;
    return v;
}

// numpy.linspace(start, stop, num) with endpoint: last value is exactly stop.
std::vector<double> linspace_closed(double start, double stop, int num) {
    std::vector<double> v(num);
    if (num == 1) { v[0] = start; return v; }
    const double step = (stop - start) / (num - 1);
    for (int k = 0; k < num; ++k) v[k] = static_cast<double>(k) * step + start;
    v[num - 1] = stop;
    return v;
}

// (cx + r*cos t).astype(int32) clipped to [0, w-1], as the reference
// computes its sampling grids.
int grid_coord(double c, double r, double trig, int limit) {
    const double v = c + r * trig;
    long long i = static_cast<long long>(v);  // truncation toward zero, like astype
    return static_cast<int>(std::clamp<long long>(i, 0, limit - 1));
}

// Python's float %: result takes the divisor's sign.
double pymod(double a, double b) {
    double r = std::fmod(a, b);
    if (r != 0 && ((r < 0) != (b < 0))) r += b;
    return r;
}

// numpy.percentile(v, q) with the default 'linear' method, including
// numpy's two-sided lerp.
double percentile_linear(std::vector<double> v, double q) {
    std::sort(v.begin(), v.end());
    const double virtual_index = (static_cast<double>(v.size()) - 1) * (q / 100.0);
    const double prev = std::floor(virtual_index);
    const std::size_t i0 = static_cast<std::size_t>(prev);
    const std::size_t i1 = std::min(i0 + 1, v.size() - 1);
    const double t = virtual_index - prev;
    const double a = v[i0], b = v[i1];
    const double diff = b - a;
    return t >= 0.5 ? b - diff * (1.0 - t) : a + diff * t;
}

// scipy.ndimage.gaussian_filter1d along one axis of a float32 image,
// mode='reflect', truncate=4.0: double accumulation in scipy's symmetric
// order, result cast back to float32.
void gaussian_axis(std::vector<float>& img, int width, int height, double sigma, bool vertical) {
    const int radius = static_cast<int>(4.0 * sigma + 0.5);
    std::vector<double> w(radius + 1);
    {
        std::vector<double> full(2 * radius + 1);
        double sum = 0;
        for (int x = -radius; x <= radius; ++x) {
            full[x + radius] = std::exp(-0.5 / (sigma * sigma) * static_cast<double>(x * x));
        }
        for (double v : full) sum += v;  // numpy sum order is immaterial at this size
        for (int j = 0; j <= radius; ++j) w[j] = full[radius + j] / sum;
    }
    const int len = vertical ? height : width;
    const int lines = vertical ? width : height;
    std::vector<double> buf(len + 2 * radius);
    std::vector<float> out(img.size());
    for (int line = 0; line < lines; ++line) {
        auto idx = [&](int i) {
            return vertical ? static_cast<std::size_t>(i) * width + line
                            : static_cast<std::size_t>(line) * width + i;
        };
        for (int i = -radius; i < len + radius; ++i) {
            int s = i;
            if (s < 0) s = -s - 1;                 // reflect: d c b a | a b c d
            else if (s >= len) s = 2 * len - s - 1;
            buf[i + radius] = img[idx(s)];
        }
        for (int i = 0; i < len; ++i) {
            const double* c = &buf[i + radius];
            double acc = c[0] * w[0];
            for (int j = radius; j >= 1; --j) acc += (c[-j] + c[j]) * w[j];
            out[idx(i)] = static_cast<float>(acc);
        }
    }
    img.swap(out);
}

// Binary erosion/dilation by a rectangle, with scipy's border_value=0
// (pixels outside the image count as 0). Rectangles are separable.
using Mask = std::vector<std::uint8_t>;

Mask morph_1d(const Mask& m, int width, int height, int half, bool vertical, bool erode) {
    Mask out(m.size());
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            bool r = erode;
            for (int d = -half; d <= half; ++d) {
                const int xx = vertical ? x : x + d, yy = vertical ? y + d : y;
                const bool inside = xx >= 0 && xx < width && yy >= 0 && yy < height;
                const bool v = inside && m[static_cast<std::size_t>(yy) * width + xx];
                if (erode && !v) { r = false; break; }
                if (!erode && v) { r = true; break; }
            }
            out[static_cast<std::size_t>(y) * width + x] = r;
        }
    }
    return out;
}

Mask morph_rect(const Mask& m, int width, int height, int half_y, int half_x, bool erode) {
    Mask t = half_y > 0 ? morph_1d(m, width, height, half_y, true, erode) : m;
    return half_x > 0 ? morph_1d(t, width, height, half_x, false, erode) : t;
}

}  // namespace

void MotionAccumulator::add(const Frame& f) {
    if (count_ == 0) {
        width_ = f.width;
        height_ = f.height;
        activity_.assign(static_cast<std::size_t>(width_) * height_, 0.0f);
    }
    std::vector<std::uint8_t>& prev = prev_[static_cast<std::size_t>(count_) % prev_.size()];   // the oldest
    prev.resize(activity_.size());
    if (count_ >= static_cast<int>(prev_.size())) {
        for (int y = 0; y < height_; ++y) {
            const std::uint8_t* row = f.data + y * f.stride;
            const std::uint8_t* prow = prev.data() + static_cast<std::size_t>(y) * width_;
            float* arow = activity_.data() + static_cast<std::size_t>(y) * width_;
            for (int x = 0; x < width_; ++x)
                arow[x] += static_cast<float>(std::abs(static_cast<int>(row[x]) - static_cast<int>(prow[x])));
        }
    }
    for (int y = 0; y < height_; ++y)
        std::copy(f.data + y * f.stride, f.data + y * f.stride + width_, prev.data() + static_cast<std::size_t>(y) * width_);
    ++count_;
}

void MotionAccumulator::clear(int x0, int y0, int x1, int y1) {
    x0 = std::max(0, x0);
    y0 = std::max(0, y0);
    x1 = std::min(width_, x1);
    y1 = std::min(height_, y1);
    for (int y = y0; y < y1; ++y)
        std::fill(activity_.begin() + static_cast<std::ptrdiff_t>(y) * width_ + x0,
                  activity_.begin() + static_cast<std::ptrdiff_t>(y) * width_ + std::max(x0, x1), 0.0f);
}

void MotionAccumulator::clear(const std::vector<std::uint8_t>& area, int margin) {
    if (area.size() != activity_.size()) return;
    const Mask wide = morph_rect(area, width_, height_, margin, margin, false);
    for (std::size_t i = 0; i < wide.size(); ++i)
        if (wide[i]) activity_[i] = 0.0f;
}

std::vector<float> motion_activity(std::span<const Frame> frames) {
    if (frames.empty()) throw std::runtime_error("no frames decoded");
    MotionAccumulator acc;
    for (const auto& f : frames) acc.add(f);
    return acc.activity();
}

namespace {

// Kasa circle fit: x^2 + y^2 = a x + b y + c, on centred coordinates.
bool fit_circle(const std::vector<double>& xs, const std::vector<double>& ys, double& cx, double& cy, double& r) {
    const std::size_t n = xs.size();
    if (n < 3) return false;
    double mx = 0, my = 0;
    for (std::size_t i = 0; i < n; ++i) { mx += xs[i]; my += ys[i]; }
    mx /= static_cast<double>(n);
    my /= static_cast<double>(n);
    double suu = 0, svv = 0, suv = 0, suuu = 0, svvv = 0, suvv = 0, svuu = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const double u = xs[i] - mx, v = ys[i] - my;
        suu += u * u; svv += v * v; suv += u * v;
        suuu += u * u * u; svvv += v * v * v; suvv += u * v * v; svuu += v * u * u;
    }
    const double det = suu * svv - suv * suv;
    if (std::abs(det) < 1e-9) return false;
    const double bu = 0.5 * (suuu + suvv), bv = 0.5 * (svvv + svuu);
    const double uc = (bu * svv - bv * suv) / det, vc = (bv * suu - bu * suv) / det;
    cx = uc + mx;
    cy = vc + my;
    r = std::sqrt(uc * uc + vc * vc + (suu + svv) / static_cast<double>(n));
    return std::isfinite(r);
}

}  // namespace

std::optional<ClockGeometry> refine_ring(const Frame& f, const ClockGeometry& g) {
    constexpr int kRays = 720;
    const double r0 = 0.7 * g.ring_radius, r1 = 1.4 * g.ring_radius;
    if (!f.data || g.ring_radius < 8) return std::nullopt;
    auto luma = [&](double x, double y) {  // bilinear, nan outside the picture
        const int x0 = static_cast<int>(std::floor(x)), y0 = static_cast<int>(std::floor(y));
        if (x0 < 0 || y0 < 0 || x0 + 1 >= f.width || y0 + 1 >= f.height) return kNaN;
        const double fx = x - x0, fy = y - y0;
        return (1 - fy) * ((1 - fx) * f.at(x0, y0) + fx * f.at(x0 + 1, y0)) +
               fy * ((1 - fx) * f.at(x0, y0 + 1) + fx * f.at(x0 + 1, y0 + 1));
    };
    // Strongest radial edge on each ray (half-pixel steps, a 3-step difference).
    std::vector<double> edge_r(kRays, kNaN), ang(kRays);
    const int steps = static_cast<int>((r1 - r0) * 2) + 1;
    std::vector<double> prof(static_cast<std::size_t>(steps));
    for (int k = 0; k < kRays; ++k) {
        const double a = 2 * std::numbers::pi * k / kRays, c = std::cos(a), s = std::sin(a);
        ang[k] = a;
        bool ok = true;
        for (int j = 0; j < steps && ok; ++j) {
            const double rr = r0 + 0.5 * j;
            prof[j] = luma(g.center_x + rr * c, g.center_y + rr * s);
            ok = std::isfinite(prof[j]);
        }
        if (!ok) continue;
        double best = 0;
        for (int j = 3; j + 3 < steps; ++j) {
            const double d = std::abs(prof[j + 3] - prof[j - 3]);
            if (d > best) { best = d; edge_r[k] = r0 + 0.5 * j; }
        }
        if (best < 24) edge_r[k] = kNaN;  // no real edge on this ray
    }
    // The most common edge radius (2 px bins) picks one concentric edge.
    std::vector<int> hist(static_cast<std::size_t>(r1 / 2) + 2, 0);
    for (double e : edge_r) if (std::isfinite(e)) ++hist[static_cast<std::size_t>(e / 2)];
    std::size_t mode = 0;
    for (std::size_t i = 0; i < hist.size(); ++i) {
        const int w = hist[i] + (i ? hist[i - 1] : 0) + (i + 1 < hist.size() ? hist[i + 1] : 0);
        const int wb = hist[mode] + (mode ? hist[mode - 1] : 0) + (mode + 1 < hist.size() ? hist[mode + 1] : 0);
        if (w > wb) mode = i;
    }
    std::vector<double> xs, ys;
    auto collect = [&](double cx, double cy, double r, double tol) {
        xs.clear();
        ys.clear();
        for (int k = 0; k < kRays; ++k) {
            if (!std::isfinite(edge_r[k])) continue;
            const double x = g.center_x + edge_r[k] * std::cos(ang[k]), y = g.center_y + edge_r[k] * std::sin(ang[k]);
            if (std::abs(std::hypot(x - cx, y - cy) - r) <= tol) { xs.push_back(x); ys.push_back(y); }
        }
    };
    double cx = g.center_x, cy = g.center_y, r = static_cast<double>(mode) * 2 + 1;
    // The located centre may be off, so the first pass takes a wide band
    // round the common radius; each refit tightens it.
    for (const double tol : {0.12 * g.ring_radius, 0.05 * g.ring_radius, 3.0, 2.0}) {
        collect(cx, cy, r, tol);
        if (!fit_circle(xs, ys, cx, cy, r)) return std::nullopt;
    }
    collect(cx, cy, r, 2.0);
    if (xs.size() < kRays / 2) return std::nullopt;
    double ss = 0;
    for (std::size_t i = 0; i < xs.size(); ++i) {
        const double d = std::hypot(xs[i] - cx, ys[i] - cy) - r;
        ss += d * d;
    }
    const double rms = std::sqrt(ss / static_cast<double>(xs.size()));
    if (rms > 2.5 || std::hypot(cx - g.center_x, cy - g.center_y) > 0.25 * g.ring_radius ||
        std::abs(r - g.ring_radius) > 0.25 * g.ring_radius)
        return std::nullopt;
    ClockGeometry out = g;
    out.center_x = cx;
    out.center_y = cy;
    out.ring_radius = r;
    return out;
}

ClockGeometry locate_clock(std::span<const float> activity, int width, int height, std::vector<std::uint8_t>* component) {
    if (component) component->clear();
    std::vector<float> smoothed(activity.begin(), activity.end());
    gaussian_axis(smoothed, width, height, 2.0, true);   // axis 0 first, as scipy
    gaussian_axis(smoothed, width, height, 2.0, false);

    // Threshold at 10% of the way from the noise floor to the peak. The
    // floor is the median activity: most of the picture is static, so on a
    // clean signal it is 0 and this is the oracle's peak * 0.10 exactly; on
    // a noisy picture it lifts the threshold above the noise, which would
    // otherwise fill the frame and swallow the clock (audit 3 H3).
    const float peak = *std::max_element(smoothed.begin(), smoothed.end());
    std::vector<float> sorted(smoothed);
    std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
    const float floor_level = sorted[sorted.size() / 2];
    const float threshold = floor_level + (peak - floor_level) * 0.10f;  // float32, as numpy 2
    Mask mask(smoothed.size());
    for (std::size_t i = 0; i < smoothed.size(); ++i) mask[i] = smoothed[i] > threshold;

    // Opening with a 13x1 (vertical) element removes thin horizontal text
    // idents that would otherwise merge with the clock; closing 7x7.
    mask = morph_rect(morph_rect(mask, width, height, 6, 0, true), width, height, 6, 0, false);
    mask = morph_rect(morph_rect(mask, width, height, 3, 3, false), width, height, 3, 3, true);

    // Largest 4-connected component; labels in raster order of first pixel.
    std::vector<int> label(mask.size(), 0);
    std::vector<std::size_t> sizes{0};
    std::deque<std::size_t> queue;
    for (std::size_t i = 0; i < mask.size(); ++i) {
        if (!mask[i] || label[i]) continue;
        const int id = static_cast<int>(sizes.size());
        sizes.push_back(0);
        label[i] = id;
        queue.push_back(i);
        while (!queue.empty()) {
            const std::size_t p = queue.front();
            queue.pop_front();
            ++sizes[id];
            const int px = static_cast<int>(p % width), py = static_cast<int>(p / width);
            const int nx[4] = {px - 1, px + 1, px, px}, ny[4] = {py, py, py - 1, py + 1};
            for (int k = 0; k < 4; ++k) {
                if (nx[k] < 0 || nx[k] >= width || ny[k] < 0 || ny[k] >= height) continue;
                const std::size_t q = static_cast<std::size_t>(ny[k]) * width + nx[k];
                if (mask[q] && !label[q]) { label[q] = id; queue.push_back(q); }
            }
        }
    }
    if (sizes.size() == 1) throw std::runtime_error("no motion found; cannot locate clock");
    const int best = static_cast<int>(std::max_element(sizes.begin() + 1, sizes.end()) - sizes.begin());

    std::vector<double> xs, ys;
    for (std::size_t i = 0; i < label.size(); ++i)
        if (label[i] == best) { xs.push_back(static_cast<double>(i % width)); ys.push_back(static_cast<double>(i / width)); }
    if (component) {
        component->resize(label.size());
        for (std::size_t i = 0; i < label.size(); ++i) (*component)[i] = label[i] == best;
    }
    if (xs.size() < 100) throw std::runtime_error("clock candidate too small to fit");

    double cx = std::accumulate(xs.begin(), xs.end(), 0.0) / xs.size();
    double cy = std::accumulate(ys.begin(), ys.end(), 0.0) / ys.size();
    double radius = 0;
    for (int it = 0; it < 5; ++it) {
        std::vector<double> dist(xs.size());
        for (std::size_t i = 0; i < xs.size(); ++i) dist[i] = std::hypot(xs[i] - cx, ys[i] - cy);
        const double cut = percentile_linear(dist, 80.0);
        std::vector<double> ex, ey;
        for (std::size_t i = 0; i < xs.size(); ++i)
            if (dist[i] > cut) { ex.push_back(xs[i]); ey.push_back(ys[i]); }
        // Kasa fit: x^2 + y^2 = a x + b y + c. Solved on centred columns
        // (same least-squares solution, far better conditioned).
        const double mx = std::accumulate(ex.begin(), ex.end(), 0.0) / ex.size();
        const double my = std::accumulate(ey.begin(), ey.end(), 0.0) / ey.size();
        std::vector<double> u(ex.size()), v(ex.size()), one(ex.size(), 1.0), rhs(ex.size());
        for (std::size_t i = 0; i < ex.size(); ++i) {
            u[i] = ex[i] - mx; v[i] = ey[i] - my;
            rhs[i] = ex[i] * ex[i] + ey[i] * ey[i];
        }
        double s[3];
        if (!dsp::solve_least_squares3(u, v, one, rhs, s)) throw std::runtime_error("circle fit failed");
        const double a = s[0], b = s[1], c = s[2] - s[0] * mx - s[1] * my;
        cx = a / 2.0;
        cy = b / 2.0;
        radius = std::sqrt(c + cx * cx + cy * cy);
    }
    return {cx, cy, radius, width, height};
}

PolarBandMeter::PolarBandMeter(const ClockGeometry& g, int lag) : prev_(static_cast<std::size_t>(lag)) {
    const auto theta = linspace_open(-kPi, kPi, 180);
    for (int r = 4; r < static_cast<int>(g.ring_radius * 1.35); ++r) radii_.push_back(r);
    nt_ = theta.size();
    const std::size_t nr = radii_.size();
    gx_.resize(nr * nt_);
    gy_.resize(nr * nt_);
    for (std::size_t i = 0; i < nr; ++i)
        for (std::size_t j = 0; j < nt_; ++j) {
            gx_[i * nt_ + j] = grid_coord(g.center_x, radii_[i], std::cos(theta[j]), g.width);
            gy_[i * nt_ + j] = grid_coord(g.center_y, radii_[i], std::sin(theta[j]), g.height);
        }
    per_radius_.resize(nr);
}

void PolarBandMeter::add(const Frame& f) {
    std::vector<std::uint8_t> cur(gx_.size());
    for (std::size_t k = 0; k < gx_.size(); ++k) cur[k] = f.at(gx_[k], gy_[k]);
    std::vector<std::uint8_t>& prev = prev_[static_cast<std::size_t>(count_) % prev_.size()];   // the oldest
    if (count_ >= static_cast<int>(prev_.size())) {
        // Mean over theta of |sample - prev| (float32: the sum of integers
        // is exact, one rounding in the division, as numpy).
        for (std::size_t i = 0; i < radii_.size(); ++i) {
            int sum = 0;
            for (std::size_t j = 0; j < nt_; ++j)
                sum += std::abs(static_cast<int>(cur[i * nt_ + j]) - static_cast<int>(prev[i * nt_ + j]));
            per_radius_[i].push_back(static_cast<float>(sum) / static_cast<float>(nt_));
        }
    }
    prev.swap(cur);
    ++count_;
}

PolarBand PolarBandMeter::result() const {
    const std::size_t nr = radii_.size();
    if (nr == 0 || count_ <= static_cast<int>(prev_.size())) throw std::runtime_error("not enough frames to measure the polar band");
    std::vector<float> profile(nr);
    for (std::size_t i = 0; i < nr; ++i) {
        auto v = per_radius_[i];
        const std::size_t mid = v.size() / 2;
        std::nth_element(v.begin(), v.begin() + mid, v.end());
        float m = v[mid];
        if (v.size() % 2 == 0) {
            const float lo = *std::max_element(v.begin(), v.begin() + mid);
            m = (lo + m) / 2.0f;
        }
        profile[i] = m;
    }
    const std::size_t peak = static_cast<std::size_t>(std::max_element(profile.begin(), profile.end()) - profile.begin());
    // 25% of the way from the floor to the peak. The floor (the quietest
    // radius, static picture) is 0 on a clean signal, which leaves the
    // oracle's 0.25 * peak; picture noise would otherwise exceed a bare
    // 0.25 * peak at every radius and widen the band to the whole search.
    const float floor_level = *std::min_element(profile.begin(), profile.end());
    const float threshold = floor_level + 0.25f * (profile[peak] - floor_level);
    std::size_t lo = peak, hi = peak;
    while (lo > 0 && profile[lo - 1] > threshold) --lo;
    while (hi < nr - 1 && profile[hi + 1] > threshold) ++hi;
    return {static_cast<double>(radii_[lo]), static_cast<double>(radii_[hi])};
}

PolarBand measure_polar_band(std::span<const Frame> frames, const ClockGeometry& g) {
    PolarBandMeter meter(g);
    for (const auto& f : frames) meter.add(f);
    return meter.result();
}

FeatureExtractor::FeatureExtractor(const ClockGeometry& g, PolarBand band) : width_(g.width) {
    const auto theta = linspace_open(-kPi, kPi, kAngularBins);
    const auto radii = linspace_closed(band.lo, band.hi, kPolarRadii);
    polar_index_.resize(static_cast<std::size_t>(kPolarRadii) * kAngularBins);
    for (int i = 0; i < kPolarRadii; ++i)
        for (int j = 0; j < kAngularBins; ++j) {
            const int x = grid_coord(g.center_x, radii[i], std::cos(theta[j]), g.width);
            const int y = grid_coord(g.center_y, radii[i], std::sin(theta[j]), g.height);
            polar_index_[static_cast<std::size_t>(i) * kAngularBins + j] = y * g.width + x;
        }
    // The flash darkens the inner disc (r < 0.5 R); the surround annulus
    // (1.2-1.8 R) normalises it so plant gain/lift cancel.
    for (int y = 0; y < g.height; ++y)
        for (int x = 0; x < g.width; ++x) {
            const double d = std::hypot(x - g.center_x, y - g.center_y);
            if (d < 0.50 * g.ring_radius) {
                pie_index_.push_back(y * g.width + x);
                const int band = static_cast<int>((y - g.center_y + 0.50 * g.ring_radius) / g.ring_radius * (kFlashStrips / 2));
                pie_strip_.push_back(static_cast<std::uint16_t>(2 * std::clamp(band, 0, kFlashStrips / 2 - 1) + (x > g.center_x)));
            }
            if (d > 1.20 * g.ring_radius && d < 1.8 * g.ring_radius) surround_index_.push_back(y * g.width + x);
        }
}

double FeatureExtractor::extract(const Frame& f, std::span<float> polar_out, std::span<float> strips_out) const {
    auto px = [&](std::int32_t idx) {
        return f.data[(idx / width_) * f.stride + (idx % width_)];
    };
    for (int j = 0; j < kAngularBins; ++j) {
        int sum = 0;
        for (int i = 0; i < kPolarRadii; ++i) sum += px(polar_index_[static_cast<std::size_t>(i) * kAngularBins + j]);
        polar_out[j] = static_cast<float>(sum) / static_cast<float>(kPolarRadii);
    }
    long long dark = 0, ref = 0;
    std::array<long long, kFlashStrips> strip{};
    for (std::size_t k = 0; k < pie_index_.size(); ++k) strip[pie_strip_[k]] += px(pie_index_[k]);
    for (const long long s : strip) dark += s;
    for (auto i : surround_index_) ref += px(i);
    const double ref_mean = surround_index_.empty() ? 0.0 : static_cast<double>(ref) / surround_index_.size();
    const double dark_mean = pie_index_.empty() ? 0.0 : static_cast<double>(dark) / pie_index_.size();
    if (strips_out.size() == strip.size())
        for (std::size_t k = 0; k < strip.size(); ++k)
            strips_out[k] = ref_mean > 0 ? static_cast<float>(static_cast<double>(strip[k]) / static_cast<double>(pie_index_.size()) / ref_mean)
                                         : static_cast<float>(kNaN);
    return ref_mean > 0 ? dark_mean / ref_mean : kNaN;
}

std::vector<FlashEvent> detect_flashes(std::span<const double> metric, double min_prominence) {
    std::vector<double> finite;
    for (double v : metric) if (std::isfinite(v)) finite.push_back(v);
    if (finite.empty()) return {};
    const double baseline = dsp::median(finite);
    std::vector<double> depth(metric.size());
    for (std::size_t i = 0; i < metric.size(); ++i) {
        const double d = baseline - metric[i];
        depth[i] = std::isnan(d) ? 0.0 : d;
    }
    const double med = dsp::median(depth);
    std::vector<double> dev(depth.size());
    for (std::size_t i = 0; i < depth.size(); ++i) dev[i] = std::abs(depth[i] - med);
    const double noise = 1.4826 * dsp::median(dev);
    const double dmax = *std::max_element(depth.begin(), depth.end());
    const double threshold = std::max(min_prominence * dmax, 6.0 * noise);
    if (dmax <= 0 || threshold <= 0) return {};
    // A window without a flash: its deepest dip is compression ripple, and
    // the threshold above only scales with it. One of 0.0001 of the baseline
    // was taken for a flash and put the first cycle 1138 ms off (2026-12-25).
    if (dmax < kMinFlashDepth * std::abs(baseline)) return {};

    std::vector<std::size_t> cand;
    for (std::size_t i = 0; i < depth.size(); ++i) if (depth[i] > threshold) cand.push_back(i);

    std::vector<FlashEvent> events;
    std::size_t g0 = 0;
    while (g0 < cand.size()) {
        std::size_t g1 = g0;
        while (g1 + 1 < cand.size() && cand[g1 + 1] - cand[g1] <= 3) ++g1;  // runs split at gaps > 3
        if (g1 > g0) {  // group size >= 2
            const std::size_t lo = cand[g0], hi = cand[g1];
            const std::size_t core = lo + static_cast<std::size_t>(
                std::max_element(depth.begin() + lo, depth.begin() + hi + 1) - (depth.begin() + lo));
            if (core > 0 && core < depth.size() - 1) {
                // Centroid of the whole dip: returns the vertex of any
                // symmetric pulse regardless of shape (robust to gamma).
                const std::size_t w_lo = lo >= 2 ? lo - 2 : 0;
                const std::size_t w_hi = std::min(depth.size() - 1, hi + 2);
                double sw = 0, swx = 0;
                for (std::size_t i = w_lo; i <= w_hi; ++i) {
                    const double wt = std::max(0.0, depth[i]);
                    sw += wt;
                    swx += wt * static_cast<double>(i);
                }
                if (sw > 0)
                    events.push_back({swx / sw, depth[core] / baseline, static_cast<double>(hi - lo + 1), w_lo, w_hi});
            }
        }
        g0 = g1 + 1;
    }
    return events;
}

double flash_vertex(const FlashEvent& e, std::span<const float> strips) {
    constexpr std::size_t S = kFlashStrips;
    constexpr std::size_t kAround = 30;     // pictures each side that give a strip's own level
    constexpr double kLeast = 0.05;         // of the deepest strip: less says nothing about when
    constexpr double kStrayFrames = 0.02;   // strips of a clean flash agree to better than this; noise widens the limit
    constexpr double kClear = 8.0;          // times the usual pull: noise pulls every strip by about as much, damage a few
    const std::size_t frames = strips.size() / S;
    if (e.last >= frames || e.first >= e.last) return e.vertex_frame;
    std::array<double, S> depth{}, at{};
    const std::size_t from = e.first > kAround ? e.first - kAround : 0, to = std::min(frames, e.last + 1 + kAround);
    std::vector<double> level;
    for (std::size_t s = 0; s < S; ++s) {
        level.clear();
        for (std::size_t i = from; i < to; ++i)
            if ((i < e.first || i > e.last) && std::isfinite(strips[i * S + s])) level.push_back(strips[i * S + s]);
        if (level.empty()) return e.vertex_frame;
        const double base = dsp::median(level);
        for (std::size_t i = e.first; i <= e.last; ++i) {
            const double d = base - strips[i * S + s];
            depth[s] += d;
            at[s] += d * static_cast<double>(i);
        }
    }
    const double least = kLeast * *std::max_element(depth.begin(), depth.end());
    if (!(least > 0)) return e.vertex_frame;
    std::vector<double> times, dev, pulls;
    for (std::size_t s = 0; s < S; ++s)
        if (depth[s] > least) times.push_back(at[s] / depth[s]);
    const double mid = dsp::median(times);
    for (double t : times) dev.push_back(std::abs(t - mid));
    const double limit = std::max(kStrayFrames, 5.0 * 1.4826 * dsp::median(dev));
    const auto pull = [&](std::size_t s) { return std::abs(at[s] - mid * depth[s]); };
    for (std::size_t s = 0; s < S; ++s)
        if (depth[s] > least) pulls.push_back(pull(s));
    const double clear = kClear * 1.4826 * dsp::median(pulls);
    std::array<bool, S> keep{};
    double all = 0, kept = 0;
    bool stray = false;
    for (std::size_t s = 0; s < S; ++s) {
        // A strip too faint to be timed can be damaged as well: it is judged by
        // how far it pulls the whole, and once anything is damaged it is not used.
        keep[s] = depth[s] > least && pull(s) <= std::max(limit * depth[s], clear);
        stray = stray || pull(s) > std::max(limit * std::max(depth[s], least), clear);
        all += std::max(0.0, depth[s]);
        if (keep[s]) kept += std::max(0.0, depth[s]);
    }
    if (!stray || kept < 0.5 * all) return e.vertex_frame;
    // The centroid of the rest, as detect_flashes takes it.
    std::vector<double> rest(frames);
    level.clear();
    for (std::size_t i = 0; i < frames; ++i) {
        for (std::size_t s = 0; s < S; ++s)
            if (keep[s]) rest[i] += strips[i * S + s];
        if (std::isfinite(rest[i])) level.push_back(rest[i]);
    }
    const double base = dsp::median(level);
    double sw = 0, swx = 0;
    for (std::size_t i = e.first; i <= e.last; ++i) {
        const double w = std::max(0.0, base - rest[i]);
        sw += w;
        swx += w * static_cast<double>(i);
    }
    return sw > 0 ? swx / sw : e.vertex_frame;
}

std::vector<char> picture_present(const Polar& polar) {
    std::vector<double> range(polar.frames, 0.0);
    for (std::size_t i = 0; i < polar.frames; ++i) {
        const auto r = polar.row(i);
        const auto [lo, hi] = std::minmax_element(r.begin(), r.end());
        if (lo != r.end()) range[i] = static_cast<double>(*hi) - static_cast<double>(*lo);
    }
    std::vector<char> out(polar.frames, 1);
    if (range.empty()) return out;
    const double usual = dsp::median(range);
    for (std::size_t i = 0; i < range.size(); ++i) out[i] = range[i] >= 0.5 * usual;
    return out;
}

std::vector<double> hand_angles_from_polar(const Polar& polar) {
    const int n_bins = polar.bins;
    const double bin_deg = 360.0 / n_bins;
    const int half = bin_deg < 3.0 ? std::max(2, static_cast<int>(dsp::round_half_even(3.0 / bin_deg))) : 2;
    std::vector<double> angles(polar.frames, kNaN);
    std::vector<float> brighten(n_bins);
    const std::size_t lag = static_cast<std::size_t>(polar.lag);
    for (std::size_t i = lag; i < polar.frames; ++i) {
        const auto cur = polar.row(i), prev = polar.row(i - lag);
        float mx = 0;
        int peak = 0;
        for (int b = 0; b < n_bins; ++b) {
            const float d = cur[b] - prev[b];  // float32, as the reference
            brighten[b] = d > 0.0f ? d : 0.0f;
            if (brighten[b] > mx) { mx = brighten[b]; peak = b; }  // first max
        }
        if (mx <= 0) continue;
        double sw = 0, swo = 0;
        for (int o = -half; o <= half; ++o) {
            const double w = brighten[((peak + o) % n_bins + n_bins) % n_bins];
            sw += w;
            swo += w * o;
        }
        if (sw <= 0) continue;
        const double centroid = peak + swo / sw;
        // Bin 0 is theta = -180 deg (the grid starts at -pi).
        angles[i] = pymod(centroid * bin_deg, 360.0) - 180.0;
    }
    return angles;
}

namespace {

struct LineFit {
    std::vector<double> x, y;   // where in the frames each angle holds, unwrapped degrees
    std::vector<std::size_t> at;  // the frame it was tracked in
    std::vector<char> keep;
    double slope = 0, intercept = 0;
    double ecc_sin = 0, ecc_cos = 0;  // eccentricity terms (Eccentric model)
    double model(std::size_t i) const {
        const double th = y[i] * (kPi / 180.0);
        return slope * x[i] + intercept + ecc_sin * std::sin(th) + ecc_cos * std::cos(th);
    }
};

// A flash this far (0.7 ms of hand travel) from the window's others is not
// averaged with them (calibrate_event_angle).
constexpr double kFlashStrayDeg = 0.06;

// Shared by calibrate_event_angle and hand_epochs_from_polar: unwrap the
// tracked angles, robust line fit, optional rate constraint.
std::optional<LineFit> fit_hand(const Polar& polar, double fps, std::optional<double> period, HandModel model) {
    const auto angles = hand_angles_from_polar(polar);
    LineFit f;
    std::vector<double> rad;
    for (std::size_t i = 0; i < angles.size(); ++i)
        if (std::isfinite(angles[i])) {
            f.at.push_back(i);
            f.x.push_back(static_cast<double>(i) - 0.5 * (polar.lag - 1));
            rad.push_back(angles[i] * (kPi / 180.0));
        }
    if (f.x.size() < 30) return std::nullopt;
    dsp::unwrap(rad);
    for (double r : rad) f.y.push_back(r * (180.0 / kPi));

    auto line = dsp::polyfit1(f.x, f.y);
    std::vector<double> resid(f.x.size());
    double mean = 0;
    for (std::size_t i = 0; i < f.x.size(); ++i) { resid[i] = f.y[i] - (line.slope * f.x[i] + line.intercept); mean += resid[i]; }
    mean /= resid.size();
    double var = 0;
    for (double r : resid) var += (r - mean) * (r - mean);
    const double lim = 3.0 * std::max(std::sqrt(var / resid.size()), 1e-9);
    f.keep.assign(f.x.size(), 0);
    std::size_t kept = 0;
    for (std::size_t i = 0; i < resid.size(); ++i) if (std::abs(resid[i]) < lim) { f.keep[i] = 1; ++kept; }
    if (kept > 30) {
        std::vector<double> kx, ky;
        for (std::size_t i = 0; i < f.x.size(); ++i) if (f.keep[i]) { kx.push_back(f.x[i]); ky.push_back(f.y[i]); }
        line = dsp::polyfit1(kx, ky);
    } else {
        std::fill(f.keep.begin(), f.keep.end(), 1);
    }
    f.slope = line.slope;
    f.intercept = line.intercept;

    if (period && *period > 0) {
        // Rate constrained to 360/cycle (spec 6.6 step 4); phase only.
        double constrained = 360.0 / (*period * fps);
        if (f.slope < 0) constrained = -constrained;
        f.slope = constrained;
        double s = 0;
        std::size_t n = 0;
        for (std::size_t i = 0; i < f.x.size(); ++i) if (f.keep[i]) { s += f.y[i] - f.slope * f.x[i]; ++n; }
        f.intercept = s / n;

        // Eccentric model: a clock centre (or hand pivot) a fraction of a
        // pixel off makes the tracked angle err by e/r * sin(angle - psi),
        // once per revolution. A line fit absorbs that error's mean over
        // the window, which is zero only over whole revolutions, so the
        // phase would depend on where the window falls. Fitting
        // [1, sin, cos] of the tracked angle removes it; the constant term
        // is the window-independent phase. Needs a full revolution in the
        // window, or the terms are not separable from the phase.
        const double span = std::abs(f.slope) * (f.x.back() - f.x.front());
        if (model == HandModel::Eccentric && span >= 360.0) {
            std::vector<double> c0, c1, c2, r;
            for (std::size_t i = 0; i < f.x.size(); ++i) {
                if (!f.keep[i]) continue;
                const double th = f.y[i] * (kPi / 180.0);
                c0.push_back(1.0);
                c1.push_back(std::sin(th));
                c2.push_back(std::cos(th));
                r.push_back(f.y[i] - f.slope * f.x[i]);
            }
            double coef[3];
            if (dsp::solve_least_squares3(c0, c1, c2, r, coef)) {
                f.intercept = coef[0];
                f.ecc_sin = coef[1];
                f.ecc_cos = coef[2];
            }
        }
    }
    return f;
}

}  // namespace

double wrap_deg(double a) { return pymod(a + 180.0, 360.0) - 180.0; }

std::optional<double> robust_circular_mean_deg(std::span<const double> deg) {
    if (deg.empty()) return std::nullopt;
    double ss = 0, sc = 0;
    for (double a : deg) {
        ss += std::sin(a * (kPi / 180.0));
        sc += std::cos(a * (kPi / 180.0));
    }
    const double mean = std::atan2(ss, sc) * (180.0 / kPi);
    std::vector<double> d;
    d.reserve(deg.size());
    for (double a : deg) d.push_back(wrap_deg(a - mean));
    return wrap_deg(mean + dsp::median(d));
}

std::optional<double> calibrate_event_angle(const Polar& polar, double fps,
                                            std::span<const double> flash_epochs_s,
                                            std::optional<double> cycle_period_s, HandModel model) {
    if (flash_epochs_s.empty()) return std::nullopt;
    const auto f = fit_hand(polar, fps, cycle_period_s, model);
    if (!f) return std::nullopt;
    std::vector<double> angles;
    for (double t : flash_epochs_s) angles.push_back(pymod(f->slope * (t * fps) + f->intercept, 360.0));
    // With three or more, one flash that disagrees with the rest (a picture
    // fault on top of it) is left out rather than averaged in.
    if (angles.size() >= 3) {
        const auto mid = robust_circular_mean_deg(angles);
        std::vector<double> dev;
        for (double a : angles) dev.push_back(std::abs(wrap_deg(a - *mid)));
        const double limit = std::max(kFlashStrayDeg, 5.0 * 1.4826 * dsp::median(dev));
        std::vector<double> kept;
        for (std::size_t i = 0; i < angles.size(); ++i) if (dev[i] <= limit) kept.push_back(angles[i]);
        if (2 * kept.size() > angles.size()) angles = std::move(kept);
    }
    double ss = 0, sc = 0;
    for (double deg : angles) {
        const double a = deg * (kPi / 180.0);
        ss += std::sin(a);
        sc += std::cos(a);
    }
    const double n = static_cast<double>(angles.size());
    const double mean = std::atan2(ss / n, sc / n) * (180.0 / kPi);
    return pymod(mean + 180.0, 360.0) - 180.0;
}

HandFit hand_epochs_from_polar(const Polar& polar, double fps, double event_angle_deg,
                               std::optional<double> cycle_period_s, HandModel model, double support_s) {
    HandFit out;
    out.rate_deg_per_frame = kNaN;
    out.rms_deg = kNaN;
    const auto f = fit_hand(polar, fps, cycle_period_s, model);
    if (!f) return out;

    double ss = 0;
    std::size_t n = 0;
    for (std::size_t i = 0; i < f->x.size(); ++i)
        if (f->keep[i]) { const double r = f->y[i] - f->model(i); ss += r * r; ++n; }
    out.rms_deg = std::sqrt(ss / n);
    out.rate_deg_per_frame = f->slope;
    out.eccentricity_deg = std::hypot(f->ecc_sin, f->ecc_cos);
    if (std::abs(f->slope) < 1e-9) return out;

    const double last = static_cast<double>(polar.frames) - 1;
    const long long support = static_cast<long long>(std::lround(support_s * fps));
    // kept[i]: frames before i whose hand angle the fit kept. With support
    // (live), a frame counts only if it also lies on the fitted line: the
    // 3-sigma cut keeps everything when the "hand" is a moving picture.
    std::vector<int> kept(polar.frames + 1, 0);
    {
        double tol = 0;
        if (support > 0) {
            std::vector<double> dev;
            for (std::size_t i = 0; i < f->x.size(); ++i) dev.push_back(std::abs(f->y[i] - f->model(i)));
            const double sigma = 1.4826 * dsp::median(dev);
            tol = std::clamp(kHandGoodSigmas * sigma, kHandGoodMinDeg, kHandGoodMaxDeg);
        }
        std::vector<char> k(polar.frames, 0);
        std::size_t good = 0;
        for (std::size_t i = 0; i < f->x.size(); ++i) {
            if (!f->keep[i]) continue;
            if (support > 0 && !(std::abs(f->y[i] - f->model(i)) < tol)) continue;
            k[f->at[i]] = 1;
            ++good;
        }
        for (std::size_t i = 0; i < polar.frames; ++i) kept[i + 1] = kept[i] + k[i];
        if (support > 0 && 2 * good < f->x.size()) {
            out.rejected = true;
            return out;
        }
    }
    auto supported = [&](double frame) {
        if (support <= 0) return true;
        const long long c = static_cast<long long>(std::floor(frame));
        const long long n = static_cast<long long>(polar.frames);
        const long long a0 = c - support + 1, b1 = c + support + 1;  // [a0, c] and [c+1, b1)
        if (a0 < 0 || b1 > n) return false;
        return 2 * (kept[c + 1] - kept[a0]) >= support && 2 * (kept[b1] - kept[c + 1]) >= support;
    };
    const long long k0 = static_cast<long long>(std::floor((f->intercept - event_angle_deg) / 360.0));
    const long long k1 = static_cast<long long>(std::ceil((f->slope * last + f->intercept - event_angle_deg) / 360.0));
    for (long long k = k0 - 1; k <= k1 + 1; ++k) {
        const double frame = (event_angle_deg + 360.0 * static_cast<double>(k) - f->intercept) / f->slope;
        if (frame >= 0 && frame <= last && supported(frame)) out.epochs_s.push_back(frame / fps);
    }
    std::sort(out.epochs_s.begin(), out.epochs_s.end());
    out.ok = true;
    return out;
}

std::optional<std::size_t> hand_track_break(const Polar& polar, double fps, double cycle_period_s) {
    if (!(cycle_period_s > 0) || !(fps > 0)) return std::nullopt;
    const auto angles = hand_angles_from_polar(polar);
    // Direction of rotation: the median step between the newest tracked
    // frames (older ones may be another picture).
    std::vector<double> steps;
    for (std::size_t i = angles.size(); i-- > 1 && steps.size() < 30;)
        if (std::isfinite(angles[i]) && std::isfinite(angles[i - 1])) steps.push_back(wrap_deg(angles[i] - angles[i - 1]));
    if (steps.size() < 30) return std::nullopt;
    double rate = 360.0 / (cycle_period_s * fps);
    if (dsp::median(steps) < 0) rate = -rate;
    // Hand phase per tracked frame: constant while the picture is one clock.
    std::vector<std::size_t> idx;
    std::vector<double> ph;
    for (std::size_t i = 0; i < angles.size(); ++i)
        if (std::isfinite(angles[i])) {
            idx.push_back(i);
            ph.push_back(wrap_deg(angles[i] - rate * static_cast<double>(i)));
        }
    // Anchor on the newest frames; they must track a hand cleanly.
    constexpr std::size_t kAnchor = 30;
    if (ph.size() < kAnchor + kHandBreakFrames) return std::nullopt;
    const std::span<const double> tail(ph.data() + ph.size() - kAnchor, kAnchor);
    const auto ref = robust_circular_mean_deg(tail);
    if (!ref) return std::nullopt;
    std::vector<double> dev;
    for (double p : tail) dev.push_back(std::abs(wrap_deg(p - *ref)));
    const double tol = std::clamp(kHandGoodSigmas * 1.4826 * dsp::median(dev), kHandGoodMinDeg, kHandGoodMaxDeg);
    std::size_t agree = 0;
    for (double d : dev) agree += d < tol;
    if (4 * agree < 3 * kAnchor) return std::nullopt;
    // Back from the newest frame, each tracked frame is compared with the
    // median of the kHandBreakFrames agreeing frames just after it (the
    // phase wobbles a few tenths of a degree once a revolution, with the
    // clock centre a fraction of a pixel off, so the reference follows
    // it). kHandBreakFrames frames in a row that disagree are the cut: to
    // another phase, or to a picture with no clock.
    const std::size_t K = kHandBreakFrames;
    std::deque<double> near(tail.end() - K, tail.end());  // newest agreeing frames
    int off = 0;
    std::size_t first_on = ph.size() - K;
    for (std::size_t j = ph.size() - K; j-- > 0;) {
        const auto ref_here = robust_circular_mean_deg(near);
        if (ref_here && std::abs(wrap_deg(ph[j] - *ref_here)) < tol) {
            off = 0;
            first_on = j;
            near.push_front(ph[j]);
            near.pop_back();
        } else if (++off >= static_cast<int>(K)) {
            return std::optional<std::size_t>(idx[first_on]);
        }
    }
    return std::nullopt;
}

std::optional<RingTurn> read_ring_turn(const Polar& polar) {
    constexpr double kTailExclDeg = 185.0;  // blocks are fully shown ~182 deg behind the hand
    constexpr double kAheadExclDeg = 10.0;  // the leading edge's anti-aliasing
    constexpr std::size_t kMaxFrames = 720; // one full map is enough
    constexpr int kFrameStep = 2, kBinStep = 4;
    constexpr double kMinScore = 0.6, kMinMargin = 0.25;
    constexpr double kMinStd = 10.0;        // 8-bit luma; the map's blocks spread ~45
    const int n_bins = polar.bins;
    if (polar.frames < 30 || n_bins <= 0) return std::nullopt;
    const auto angles = hand_angles_from_polar(polar);
    const std::size_t first = polar.frames > kMaxFrames ? polar.frames - kMaxFrames : 0;

    // Observed band luma, and for each sample its map time under hypothesis
    // 0 (the first tracked frame is in turn 0); hypothesis h adds 4 h s.
    std::vector<double> obs, s0;
    int turn = 0;
    double prev = kNaN, last_hand = kNaN;
    int last_turn = 0;
    for (std::size_t i = first; i < polar.frames; ++i) {
        if (!std::isfinite(angles[i])) continue;
        const double hand = pymod(angles[i] + 90.0, 360.0);  // clockwise from 12
        if (std::isfinite(prev) && hand < prev - 180.0) ++turn;
        prev = hand;
        last_hand = hand;
        last_turn = turn;
        if ((i - first) % kFrameStep) continue;
        const auto row = polar.row(i);
        for (int b = 0; b < n_bins; b += kBinStep) {
            // Bin b is theta = -180 + b * 360 / bins; 12 o'clock is theta -90.
            const double a = pymod(-180.0 + b * 360.0 / n_bins + 90.0, 360.0);
            const double behind = pymod(hand - a, 360.0);
            if (behind < kTailExclDeg || behind > 360.0 - kAheadExclDeg) continue;
            const int tb = a <= hand ? turn : turn - 1;
            obs.push_back(row[static_cast<std::size_t>(b)]);
            s0.push_back(blits::kTurnNominalS * (tb + a / 360.0));
        }
    }
    if (!std::isfinite(last_hand) || obs.size() < 200) return std::nullopt;

    auto corr = [&](int h) {
        const std::size_t n = obs.size();
        double mx = 0, my = 0;
        std::vector<double> y(n);
        for (std::size_t k = 0; k < n; ++k) {
            y[k] = blits::ring_luma8(blits::ring_colour(s0[k] + blits::kTurnNominalS * h));
            mx += obs[k];
            my += y[k];
        }
        mx /= n;
        my /= n;
        double sxy = 0, sxx = 0, syy = 0;
        for (std::size_t k = 0; k < n; ++k) {
            sxy += (obs[k] - mx) * (y[k] - my);
            sxx += (obs[k] - mx) * (obs[k] - mx);
            syy += (y[k] - my) * (y[k] - my);
        }
        return sxx > 0 && syy > 0 ? sxy / std::sqrt(sxx * syy) : 0.0;
    };
    {
        // A plain band (no map) has nothing to correlate: noise and
        // anti-aliasing alone must not pick a turn.
        double m = 0, v = 0;
        for (double x : obs) m += x;
        m /= obs.size();
        for (double x : obs) v += (x - m) * (x - m);
        if (std::sqrt(v / obs.size()) < kMinStd) return std::nullopt;
    }
    double r[blits::kRingTurns];
    int best = 0;
    for (int h = 0; h < blits::kRingTurns; ++h) {
        r[h] = corr(h);
        if (r[h] > r[best]) best = h;
    }
    double second = -1.0;
    for (int h = 0; h < blits::kRingTurns; ++h)
        if (h != best) second = std::max(second, r[h]);
    if (r[best] < kMinScore || r[best] - second < kMinMargin) return std::nullopt;
    RingTurn out;
    out.turn = (last_turn + best) % blits::kRingTurns;
    out.hand_deg = last_hand;
    out.score = r[best];
    out.margin = r[best] - second;
    out.samples = obs.size();
    return out;
}

}  // namespace valid::video
