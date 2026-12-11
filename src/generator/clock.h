// Centre clock and epoch crosshair (spec 3.4, 15.2), modelled on the
// 1080p59.94 VALID reference (media/VALID 1080P 16 channels.mov).
//
// What the reference shows, and what is drawn here:
//  - The clock is a ring only; its interior is open and shows the
//    background (and idents) through it.
//  - The ring band is framed by white borders on both edges, each with a
//    soft glow away from the band and a thin black keyline against it.
//  - A white hand with a dissolving tail circles the band continuously:
//    full white at the leading edge, fading linearly over ~105 degrees
//    behind it, with no reset at the epoch.
//  - The epoch is marked by a black crosshair: a four-point star at the
//    clock centre that grows and shrinks over seven frames, peaking on the
//    epoch frame, where (and one frame either side) a horizontal line also
//    crosses the entire picture. Symmetric about the epoch frame, so the
//    decoder's flash centroid lands on it.
//
// Luma only: rendered with neutral chroma, since every timing element
// lives in luma (spec 3.6).
#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "generator/format.h"
#include "generator/frame.h"

namespace va::gen {

struct ClockConfig {
    // R: radius of the outer white border, as a fraction of picture
    // height (spec 3.4: 0.1896; 204 px measured at 1080).
    double ring_radius_fraction = 0.1896;

    // Radial structure, fractions of R (measured at 1080p).
    double inner_glow = 0.845;     // inner glow starts
    double inner_border = 0.885;   // inner white border 0.885-0.905
    double band_inner = 0.918;     // keyline 0.905-0.918, band from here
    double band_outer = 0.978;     // band to here, keyline to 0.990
    double outer_border = 0.990;   // outer white border 0.990-1.008
    double outer_glow = 1.050;     // outer glow ends

    // Levels, 8-bit full-range luma (the unit the spec quotes).
    double white = 250.0;
    double keyline = 12.0;
    double band_base = 40.0;       // band where the tail is not
    // Hand: white at the leading edge, fading to band_base over tail_deg
    // behind it (measured ~105 deg). Must be < 330.
    double tail_deg = 105.0;

    // Epoch crosshair: a black four-point star at the clock centre that
    // grows over three frames, peaks on the epoch frame and shrinks over
    // three more, plus a horizontal line across the entire picture on the
    // epoch frame and the frames either side. One entry per |frames from
    // epoch| = 0..3, measured from the 1080p reference. Arm lengths are
    // fractions of R, widths and the line fractions of picture height;
    // arm thickness tapers quadratically from `*_width` at the centre to
    // zero at `*_len`.
    struct CrosshairStep {
        double line;     // full-width horizontal line thickness (0 = none)
        double h_len, h_width;
        double v_len, v_width;
    };
    bool crosshair = true;
    double crosshair_level = 0.0;  // black
    CrosshairStep crosshair_steps[4] = {
        {0.0074, 1.00, 0.026, 0.75, 0.019},
        {0.0037, 1.00, 0.017, 0.39, 0.017},
        {0.0, 1.04, 0.014, 0.25, 0.014},
        {0.0, 0.42, 0.012, 0.14, 0.012},
    };

    int supersample = 4;            // per axis (spec 15.2: 4x)
};

class ClockRenderer {
public:
    ClockRenderer(const VideoFormat& fmt, const ClockConfig& cfg);

    // Ring overlay for sequence frame `phase` in [0, frames_per_cycle);
    // phase 0 is the epoch frame, with the hand's leading edge exactly at
    // 12 o'clock.
    Overlay render(int phase) const;

    // Crosshair overlay for a phase, if that frame carries one (the seven
    // frames centred on the epoch).
    std::optional<Overlay> crosshair(int phase) const;

    double center_x() const { return cx_; }
    double center_y() const { return cy_; }
    double ring_radius() const { return R_; }
    // Radius outside which the ring writes nothing.
    double outer_radius() const { return R_ * cfg_.outer_glow; }

    // Clockwise position of the hand from 12 o'clock, degrees.
    double hand_deg(int phase) const;
    // Signed frames from the nearest epoch.
    int frames_from_epoch(int phase) const;

private:
    enum Kind : uint8_t { kOutside, kStatic, kBand };
    struct Sub { uint8_t kind; float value; float alpha; float angle; float k; };

    Overlay make_crosshair(const ClockConfig::CrosshairStep& step) const;

    VideoFormat fmt_;
    ClockConfig cfg_;
    double cx_, cy_, R_;
    int x0_ = 0, y0_ = 0, w_ = 0, h_ = 0;
    std::vector<Sub> subs_;  // (h_ * w_) pixels x ss^2 sub-samples
    std::vector<Overlay> cross_;  // by |frames from epoch|
};

}  // namespace va::gen
