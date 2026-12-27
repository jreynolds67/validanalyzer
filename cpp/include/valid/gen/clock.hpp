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
//  - The epoch is marked by a black crosshair: a soft four-point star at
//    the clock centre that grows and shrinks over seven frames, peaking on
//    the epoch frame, where (and one frame either side) a horizontal line
//    also crosses the entire picture. Symmetric about the epoch frame, so the
//    decoder's flash centroid lands on it.
//  - Under the hand the band is not plain: each turn the hand repaints it
//    with coloured blocks that map a 12 s BLITS sequence over three turns
//    (valid/blits_ring.hpp). Ahead of the hand the band still shows the
//    previous turn's blocks; the tail dissolves into this turn's.
//
// Every timing element lives in luma (spec 3.6). The ring's blocks are the
// only chroma the clock writes; in Blank mode it is neutral.
//
// Circle modes, as on the commercial generator (manual 7.1.7):
//   Off    -- no circle (the crosshair flash stays, it is separate);
//   Blits  -- the ring paints the 12 s BLITS map over three turns (default);
//   Glits  -- the ring paints the 4 s GLITS map every turn: green at the
//             L gap, red at the two R gaps, black elsewhere;
//   Blank  -- plain comet rotation, a neutral band;
//   Bounce -- no ring: a small circle bouncing round the picture, for
//             freeze-frame checks. Its path repeats every cycle.
// The analyzer times the hand, so it reads video A/V only in Blits, Glits
// and Blank.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "valid/gen/format.hpp"
#include "valid/gen/frame.hpp"

namespace valid::gen {

enum class CircleMode { Off, Blits, Glits, Blank, Bounce };
// "off", "blits", "glits", "blank", "bounce" (case-insensitive); throws
// std::invalid_argument.
CircleMode parse_circle_mode(const std::string& s);
const char* circle_mode_name(CircleMode m);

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
    double band_base = 40.0;       // band where the tail is not (Blank mode)
    // What the circle shows (see CircleMode). Blits paints the three-turn
    // BLITS block map into the band, as the reference does; Blank is a
    // plain band_base band that repeats every turn.
    CircleMode circle = CircleMode::Blits;
    // Bounce mode: the ball's radius as a fraction of picture height, and
    // how many round trips it makes across the picture per cycle on each
    // axis (coprime, so it covers the picture).
    double bounce_radius_fraction = 0.03;
    int bounce_trips_x = 2, bounce_trips_y = 3;
    // Hand, plain band: white at the leading edge, fading to band_base over
    // tail_deg behind it (the luma-only fit, ~105 deg). Must be < 330.
    double tail_deg = 105.0;
    // Hand over the BLITS map, measured on both references (black, grey
    // and red blocks fit to a few codes): a neutral ramp from ring_white at
    // the leading edge to black at ring_fade_deg behind it, and the block's
    // colour mixed in linearly from ring_reveal_from_deg (none) to
    // ring_reveal_to_deg (all) behind it:
    //     band = f * block + (1 - f) * ramp
    // So the first ~50 deg of the tail is colourless and the blocks emerge
    // through the dimming grey, fully shown half a turn behind the hand.
    double ring_white = 254.4;          // 8-bit full range (938 in 10-bit)
    double ring_fade_deg = 180.0;
    double ring_reveal_from_deg = 52.0;
    double ring_reveal_to_deg = 182.0;
    // A slight emboss on the coloured blocks (Jack, Dec 16: the real
    // inlay looks a little embossed): each block darkens towards both band
    // edges, by up to ring_emboss_depth (fraction of its level above black)
    // over the outer ring_emboss_width of the band on each side,
    // quadratically. Blits and Glits modes; 0 = flat.
    double ring_emboss_depth = 0.35;
    double ring_emboss_width = 0.35;
    // The tail also covers the keylines, so near the hand the white runs
    // flush to both borders (Jack, Dec 13; measured on the 1080p H.264 and
    // ProRes references). White over the keyline, by degrees behind the
    // leading edge; linear between knots, 0 past the last.
    struct KeyKnot { double deg, alpha; bool operator==(const KeyKnot&) const = default; };
    KeyKnot key_tail[7] = {{0, 1.00}, {2, 1.00}, {10, 0.95}, {30, 0.84},
                           {60, 0.64}, {100, 0.30}, {150, 0.06}};
    double key_tail_end_deg = 180.0;

    // Epoch crosshair: a soft black four-point star at the clock centre
    // that grows over three frames, peaks on the epoch frame and shrinks
    // over three more, plus a horizontal line across the entire picture on
    // the epoch frame and one frame either side. One step per |frames from
    // epoch| = 0..3.
    //
    // The star is a soft darkness field, not a hard shape, fitted to the
    // 1080p reference (RMS alpha error ~0.02 per step). Each arm, at
    // distance d along it and t across it:
    //     alpha = clamp01(A * (1 - (d/L)^p) * (1 - t/w)^s),  w = k / (d + d0)
    // and the star is the max of the two arms and the line. L, d0 and the
    // line thickness are pixels at 1080 lines, k is pixels^2 at 1080 lines;
    // all scale with picture height.
    struct CrosshairArm { double A, L, p, k, d0, s; bool operator==(const CrosshairArm&) const = default; };
    struct CrosshairStep {
        double line;                 // full-width line thickness (0 = none)
        CrosshairArm h, v;           // horizontal and vertical arms
        bool operator==(const CrosshairStep&) const = default;
    };
    bool crosshair = true;
    double crosshair_level = 0.0;  // black
    CrosshairStep crosshair_steps[4] = {
        {6.392, {2.719, 3000.0, 8.000, 1558.5, 133.250, 1.287},
                {3.221, 208.5, 0.300, 398.3, 0.100, 1.677}},
        {2.860, {1.552, 3000.0, 8.000, 416.1, 11.046, 1.096},
                {2.150, 96.5, 0.584, 263.7, 0.100, 1.272}},
        {0.0, {1.397, 294.8, 1.685, 290.8, 4.358, 1.084},
              {1.420, 46.5, 1.513, 209.6, 3.533, 2.681}},
        {0.0, {1.388, 105.5, 1.136, 226.2, 5.295, 1.107},
              {1.699, 22.5, 1.119, 209.2, 1.466, 1.806}},
    };

    int supersample = 4;            // per axis (spec 15.2: 4x)

    // Same settings, same rendered clock (the loopback reuses its frames).
    bool operator==(const ClockConfig&) const = default;
};

class ClockRenderer {
public:
    ClockRenderer(const VideoFormat& fmt, const ClockConfig& cfg);

    // Circle overlay for sequence frame `phase` in [0, frames_per_cycle) of
    // turn `turn` (0..2) of the BLITS ring map; phase 0 is the epoch frame,
    // with the hand's leading edge exactly at 12 o'clock. The turn only
    // matters in Blits mode. Off: an empty overlay. Bounce: the ball.
    Overlay render(int phase, int turn = 0) const;
    // Turns in one full ring sequence: 3 in Blits mode, else 1.
    int turns() const;
    // Whether the mode draws the ring and its hand (Blits, Glits, Blank).
    bool has_ring() const;
    // The box render(phase) can write, [x0, x1) x [y0, y1), x0 even;
    // empty (x0 == x1) in Off mode. The frame caches patch only this.
    struct Box { int x0 = 0, x1 = 0, y0 = 0, y1 = 0; };
    Box box(int phase) const;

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
    enum Kind : uint8_t { kOutside, kStatic, kBand, kKey };
    struct Sub { uint8_t kind; float value; float alpha; float angle; float k; };

    Overlay make_crosshair(const ClockConfig::CrosshairStep& step) const;
    Overlay render_bounce(int phase) const;
    double key_tail_alpha(double behind) const;

    VideoFormat fmt_;
    ClockConfig cfg_;
    double cx_, cy_, R_;
    int x0_ = 0, y0_ = 0, w_ = 0, h_ = 0;
    std::vector<Sub> subs_;  // (h_ * w_) pixels x ss^2 sub-samples
    std::vector<Overlay> cross_;  // by |frames from epoch|
};

}  // namespace valid::gen
