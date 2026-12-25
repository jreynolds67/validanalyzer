// VALID video decoder: clock acquisition, per-frame features, flash
// vertices, hand tracking and hand epochs (spec 3.4, 6.6).
//
// C++ port of the frozen Python reference (python_deprecated/tools/characterize/video.py and
// the video half of python_deprecated/tools/decode/pipeline.py at commit 61b5f13).
//
// Input is full-range 8-bit luma on the coded raster, the same as the
// reference. Conversion from the DeckLink's 10-bit v210 belongs to the
// capture layer, not here.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace valid::video {

inline constexpr int kAngularBins = 720;   // polar samples per frame
inline constexpr int kPolarRadii = 24;     // radii averaged per bin
inline constexpr int kFlashStrips = 512;   // parts of the inner disc the flash is timed in: half a row each, up to 1080 lines
inline constexpr int kAcquireFrames = 240; // one 4 s cycle at 59.94
inline constexpr int kBandFrames = 120;

// A luma frame: width*height bytes, row stride in bytes.
//
// Sources may also attach colour for display (the web preview) when asked
// to (source::Source::set_want_color): full-range 8-bit Cb and Cr planes,
// 128 neutral, chroma_width x chroma_height (subsampled), in the source's
// own matrix (BT.709 for HD). Measurement never reads them, and they are
// not copied into the analysis queue.
struct Frame {
    const std::uint8_t* data = nullptr;
    int width = 0, height = 0;
    std::ptrdiff_t stride = 0;
    const std::uint8_t* cb = nullptr;
    const std::uint8_t* cr = nullptr;
    int chroma_width = 0, chroma_height = 0;
    std::ptrdiff_t chroma_stride = 0;
    bool has_color() const { return cb && cr && chroma_width > 0 && chroma_height > 0; }
    std::uint8_t at(int x, int y) const { return data[y * stride + x]; }
};

// Makes one field of an interlaced picture (0: the upper lines, 1: the
// lower) a whole one, in place: each line of the other field becomes the
// mean of the two around it, so nothing in the picture moves up or down.
inline void fill_other_field(std::uint8_t* luma, int width, int height, int field) {
    const std::size_t w = static_cast<std::size_t>(width);
    for (int y = 1 - field; y < height; y += 2) {
        std::uint8_t* o = luma + static_cast<std::size_t>(y) * w;
        const std::uint8_t* above = y > 0 ? o - w : o + w;
        const std::uint8_t* below = y + 1 < height ? o + w : o - w;
        for (std::size_t x = 0; x < w; ++x) o[x] = static_cast<std::uint8_t>((above[x] + below[x] + 1) / 2);
    }
}

struct ClockGeometry {
    double center_x = 0, center_y = 0, ring_radius = 0;
    int width = 0, height = 0;
};

struct PolarBand { double lo = 0, hi = 0; };

// Sum of |frame[i] - frame[i-1]| (spec 6.6 step 1). The rotating hand
// writes a disc of activity; static content contributes nothing.
std::vector<float> motion_activity(std::span<const Frame> frames);

// How far back a picture is compared with to see what moved: the previous
// one, or for the fields of an interlaced input the one before that. Fields
// in a row show different lines, so fine still detail differs between them
// as if it moved; two back is the same lines.
inline constexpr int kFieldLag = 2;

// Streaming form of motion_activity: holds `lag` previous frames, not all.
class MotionAccumulator {
public:
    explicit MotionAccumulator(int lag = 1) : prev_(static_cast<std::size_t>(lag)) {}
    void add(const Frame& f);
    int frames() const { return count_; }
    int width() const { return width_; }
    int height() const { return height_; }
    const std::vector<float>& activity() const { return activity_; }
    // Zeroes the activity in [x0, x1) x [y0, y1), clipped to the picture:
    // a QR beacon changes every second and is not the clock.
    void clear(int x0, int y0, int x1, int y1);
    // Zeroes the activity where `area` (width x height) is set, and `margin`
    // pixels round it.
    void clear(const std::vector<std::uint8_t>& area, int margin);
private:
    std::vector<float> activity_;
    std::vector<std::vector<std::uint8_t>> prev_;   // the last frames, a ring by count_
    int width_ = 0, height_ = 0, count_ = 0;
};

// Clock centre and radius from the activity map: Gaussian smoothing,
// threshold, vertical opening (separates thin text idents), closing,
// largest 4-connected component, iterated Kasa circle fit to its outer
// edge. Throws std::runtime_error if no clock is found. `component`, when
// given, gets the pixels of that component (1 where it is).
ClockGeometry locate_clock(std::span<const float> activity, int width, int height,
                           std::vector<std::uint8_t>* component = nullptr);

// Snaps a located clock onto the ring drawn in the picture: on rays from
// the located centre, the strongest radial luma edge between 0.7 and 1.4
// radii; the edges of the most common radius (one concentric edge of the
// ring) are circle-fitted, with outliers dropped. nullopt when the picture
// shows no clean circle there (fewer than half the rays agree, or the fit
// is loose or far from the located clock). The motion map finds the clock
// on any card; this puts the centre and radius on its drawn ring when the
// motion is not a centred hand (an arc travelling round the ring).
std::optional<ClockGeometry> refine_ring(const Frame& f, const ClockGeometry& g);

// Radial band where the hand's motion lives, from the median per-frame
// difference profile across radii.
PolarBand measure_polar_band(std::span<const Frame> frames, const ClockGeometry& geom);

// Streaming form of measure_polar_band: keeps only the sampled ring
// differences per frame, not the frames.
class PolarBandMeter {
public:
    explicit PolarBandMeter(const ClockGeometry& geom, int lag = 1);
    void add(const Frame& f);
    int frames() const { return count_; }
    PolarBand result() const;  // throws without two frames to compare
private:
    std::vector<int> radii_, gx_, gy_;
    std::size_t nt_ = 0;
    std::vector<std::vector<std::uint8_t>> prev_;   // the last frames, a ring by count_
    std::vector<std::vector<float>> per_radius_;
    int count_ = 0;
};

// Per-frame features. Construct once per acquisition; call extract() on
// every frame (this is the live, per-frame form of the reference's
// extract_features).
class FeatureExtractor {
public:
    FeatureExtractor(const ClockGeometry& geom, PolarBand band);
    // Flash metric: mean luma of the inner disc / mean of the surround
    // annulus (a ratio, so plant gain/lift cancels). Polar: kAngularBins
    // samples, each the mean over kPolarRadii radii.
    // strips_out, when given: kFlashStrips values that add up to the metric,
    // one for each row, left and right of the centre (packets carry less than half a row).
    double extract(const Frame& f, std::span<float> polar_out, std::span<float> strips_out = {}) const;

private:
    std::vector<std::int32_t> polar_index_;   // [radius][bin] -> y*width+x
    std::vector<std::int32_t> pie_index_, surround_index_;
    std::vector<std::uint16_t> pie_strip_;    // the strip of each pie_index_
    int width_ = 0;
};

struct FlashEvent {
    double vertex_frame, depth, width_frames;
    std::size_t first = 0, last = 0;  // the frames the vertex was taken from
};

// A window whose deepest dip is less than this part of its baseline has no
// flash in it. The shallowest real one seen is 0.085 (Old Valid.mov),
// compression ripple reaches 0.0002.
constexpr double kMinFlashDepth = 0.01;

// Symmetric darkening pulses; vertex by centroid of the whole dip.
std::vector<FlashEvent> detect_flashes(std::span<const double> metric,
                                       double min_prominence = 0.25);

// The vertex of a flash with damaged parts of the picture left out. An ST 2110
// card can hand over a few rows from one or two pictures earlier (docs/
// FINDINGS.md 6.19): invisible in a still picture, but during the flash they
// pull the centroid of the whole disc up to 1.5 ms late. Each strip of the
// disc is timed on its own; those that disagree with the rest are left out,
// and the vertex is taken from what remains as detect_flashes takes it. With
// none to leave out it is e.vertex_frame, unchanged. strips: frames x
// kFlashStrips, from FeatureExtractor::extract.
double flash_vertex(const FlashEvent& e, std::span<const float> strips);

// Polar features as a frames x bins matrix (row-major float32, as in the
// reference).
struct Polar {
    std::vector<float> data;
    std::size_t frames = 0;
    int bins = kAngularBins;
    int lag = 1;   // what each frame is compared with (kFieldLag for fields)
    std::span<const float> row(std::size_t i) const {
        return {data.data() + i * static_cast<std::size_t>(bins), static_cast<std::size_t>(bins)};
    }
};

// Per-frame hand angle (degrees, NaN where untracked) from the leading
// edge: the bin that brightens most since the frame polar.lag back. With a
// lag of 2 the edge is seen half a frame earlier in its travel than with 1;
// the fits allow for it, so the hand angle at an event is the same in both.
std::vector<double> hand_angles_from_polar(const Polar& polar);

// Per frame: the ring and hand are on screen (1), or the picture has gone
// (0): the frame's light-to-dark range round the ring is under half the
// window's median. The clock's own flash does not touch the ring.
std::vector<char> picture_present(const Polar& polar);

// How the hand's phase is fitted (rate is constrained either way).
//   Eccentric -- line plus a once-per-revolution sin/cos term, which absorbs
//                the angle error of a slightly off-centre clock; the phase
//                is then independent of where the window falls. Product
//                default.
//   Line      -- the frozen Python reference's model, kept to check the
//                port against it. Its phase is biased by any partial
//                revolution in the window (0.15 ms on the reference
//                recording), so event angles calibrated with it are only
//                valid for the exact window they came from.
enum class HandModel { Eccentric, Line };

// Hand angle at the flash epochs (circular mean), using the same
// rate-constrained fit the epochs come from. nullopt if not computable.
// An angle in degrees wrapped to [-180, 180).
double wrap_deg(double a);
// Mean direction of angles in degrees, robust to a few strays: the circular
// mean, then the median of the angles about it. Empty input gives nullopt.
std::optional<double> robust_circular_mean_deg(std::span<const double> deg);
template <class C>
std::optional<double> robust_circular_mean_deg(const C& c) {
    std::vector<double> v(c.begin(), c.end());
    return robust_circular_mean_deg(std::span<const double>(v));
}

std::optional<double> calibrate_event_angle(const Polar& polar, double fps,
                                            std::span<const double> flash_epochs_s,
                                            std::optional<double> cycle_period_s,
                                            HandModel model = HandModel::Eccentric);

struct HandFit {
    std::vector<double> epochs_s;
    double rate_deg_per_frame = 0;
    double rms_deg = 0;          // residual against the full model
    double eccentricity_deg = 0; // amplitude of the once-per-rev term
    bool ok = false;
    // support_s > 0 only: the frames do not follow the fitted line (under
    // half within kHandGoodDeg of it): no clock hand in the picture, only
    // things that move (a camera, graphics). No epochs are given, and the
    // caller should not fall back to the flash either.
    bool rejected = false;
};

// A tracked frame is on the fitted line when its residual is within
// max(kHandGoodMinDeg, kHandGoodSigmas x the robust residual sigma),
// capped at kHandGoodMaxDeg. A clean clock's residuals are ~0.02 deg; one
// frame of hand phase is 1.5 deg at 59.94 (3.6 at 25p); a picture with no
// clock gives angles spread over the circle.
inline constexpr double kHandGoodMinDeg = 0.5;
inline constexpr double kHandGoodMaxDeg = 3.0;
inline constexpr double kHandGoodSigmas = 6.0;

// The newest break in the hand track: a switcher cut to a picture whose
// hand is at another phase or that has no clock, or a frame synchroniser
// dropping or repeating a frame. Returns the index of the first frame of
// the newest run that tracks a hand cleanly, when kHandBreakFrames tracked
// frames in a row before it do not follow it. nullopt: no break, or the
// newest frames do not track a hand cleanly (nothing to anchor on).
inline constexpr int kHandBreakFrames = 12;
std::optional<std::size_t> hand_track_break(const Polar& polar, double fps, double cycle_period_s);

// Epochs where the fitted hand crosses event_angle_deg. With a known cycle
// period the rate is constrained to 360/period and only phase is fitted.
// support_s > 0: an epoch is returned only if the hand was tracked (and
// kept by the fit) in at least half the frames within support_s on each
// side of it, so the line is never extrapolated over a picture that has
// lost its clock; and those frames must lie on the fitted line (see
// kHandGoodMinDeg), so a moving picture with no clock gives no epochs.
// 0 (the batch reference) returns every crossing.
HandFit hand_epochs_from_polar(const Polar& polar, double fps, double event_angle_deg,
                               std::optional<double> cycle_period_s,
                               HandModel model = HandModel::Eccentric, double support_s = 0);

// Which turn of the clock ring's three-turn BLITS map (valid/blits_ring.hpp)
// the picture is on, read from the ring band's luma alone. Each frame, the
// band well behind the hand's tail shows this turn's blocks and the band
// ahead of the hand shows the previous turn's; the three hypotheses for the
// first frame's turn are scored by correlation against the map's luma, so
// plant gain and lift cancel.
struct RingTurn {
    int turn = 0;            // 0..2 for the last frame; 0 = the ident blocks (BLITS 0-4 s)
    double hand_deg = 0;     // last frame's hand, clockwise from 12 o'clock
    double score = 0;        // correlation of the winning hypothesis
    double margin = 0;       // winning minus runner-up correlation
    std::size_t samples = 0; // band samples compared
};

// nullopt when the hand is not tracked, too few samples, or no hypothesis
// wins clearly (a ring without the map: plain band, or another pattern).
std::optional<RingTurn> read_ring_turn(const Polar& polar);

}  // namespace valid::video
