// Centre clock: pie sweep, inner-disc flash, static outer ring (spec 3.4,
// 15.2; geometry and apertures as measured in FINDINGS.md 3).
//
// Luma only: the clock is rendered with neutral chroma, since every timing
// element lives in luma (spec 3.6) and colour does not survive all paths.
#pragma once

#include <cstdint>
#include <vector>

#include "generator/format.h"
#include "generator/frame.h"

namespace va::gen {

struct ClockConfig {
    // Radii as fractions of the ring radius R.
    double ring_radius_fraction = 0.1896;  // R / picture height (spec 3.4)
    double inner_disc = 0.40;              // flash aperture (FINDINGS 3.4)
    double sweep_inner = 0.85;             // sweep annulus (FINDINGS 3.3)
    double sweep_outer = 1.00;
    double ring_outer = 1.06;              // segmented ring band 1.00-1.06 R
    int ring_segments = 12;                // static; the real one is opaque data

    // Levels in 8-bit full-range luma, the unit the spec quotes.
    double inner_level = 133.0;     // inner disc at rest (FINDINGS 3.4)
    double flash_floor = 6.0;       // vertex level (spec 15.2: Y ~ 6)
    double flash_half_width = 4.0;  // frames; ~8-frame raised-cosine dip
    double mid_level = 150.0;       // static zone between disc and sweep
    double sweep_lit = 197.0;       // pie light state (spec 15.2)
    double sweep_dark = 71.0;
    double ring_light = 241.0;
    double ring_dark = 71.0;

    int supersample = 4;            // per axis (spec 15.2: 4x)
};

class ClockRenderer {
public:
    ClockRenderer(const VideoFormat& fmt, const ClockConfig& cfg);

    // Render the clock for sequence frame `phase` in [0, frames_per_cycle),
    // where phase 0 is the epoch frame: hand at 12 o'clock exactly, flash
    // vertex. Returns an overlay to composite over the background.
    Overlay render(int phase) const;

    double center_x() const { return cx_; }
    double center_y() const { return cy_; }
    double ring_radius() const { return R_; }
    // Radius outside which the clock writes nothing.
    double outer_radius() const { return R_ * cfg_.ring_outer; }

    // Flash depth in [0, 1] at a phase (1 = full dip, at the vertex).
    double flash_dip(int phase) const;
    // Clockwise sweep from 12 o'clock, degrees, at a phase.
    double sweep_deg(int phase) const;

private:
    // Geometry of every sub-sample, computed once: which zone it falls in,
    // its clockwise angle from 12 o'clock, and the angular-AA gain. Each
    // frame is then a table walk with no trigonometry.
    enum Zone : uint8_t { kOutside, kInner, kMid, kSweep, kRingLight, kRingDark };
    struct Sub { uint8_t zone; float angle; float k; };

    VideoFormat fmt_;
    ClockConfig cfg_;
    double cx_, cy_, R_;
    int x0_ = 0, y0_ = 0, w_ = 0, h_ = 0;
    std::vector<Sub> subs_;  // (h_ * w_) pixels x ss^2 sub-samples
};

}  // namespace va::gen
