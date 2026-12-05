// VALID video decoder: clock acquisition, per-frame features, flash
// vertices, hand tracking and hand epochs (spec 3.4, 6.6).
//
// C++ port of the frozen Python reference (tools/characterize/video.py and
// the video half of tools/decode/pipeline.py at commit 61b5f13).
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
inline constexpr int kAcquireFrames = 240; // one 4 s cycle at 59.94
inline constexpr int kBandFrames = 120;

// A luma frame: width*height bytes, row stride in bytes.
struct Frame {
    const std::uint8_t* data = nullptr;
    int width = 0, height = 0;
    std::ptrdiff_t stride = 0;
    std::uint8_t at(int x, int y) const { return data[y * stride + x]; }
};

struct ClockGeometry {
    double center_x = 0, center_y = 0, ring_radius = 0;
    int width = 0, height = 0;
};

struct PolarBand { double lo = 0, hi = 0; };

// Sum of |frame[i] - frame[i-1]| (spec 6.6 step 1). The rotating hand
// writes a disc of activity; static content contributes nothing.
std::vector<float> motion_activity(std::span<const Frame> frames);

// Clock centre and radius from the activity map: Gaussian smoothing,
// threshold, vertical opening (separates thin text idents), closing,
// largest 4-connected component, iterated Kasa circle fit to its outer
// edge. Throws std::runtime_error if no clock is found.
ClockGeometry locate_clock(std::span<const float> activity, int width, int height);

// Radial band where the hand's motion lives, from the median per-frame
// difference profile across radii.
PolarBand measure_polar_band(std::span<const Frame> frames, const ClockGeometry& geom);

// Per-frame features. Construct once per acquisition; call extract() on
// every frame (this is the live, per-frame form of the reference's
// extract_features).
class FeatureExtractor {
public:
    FeatureExtractor(const ClockGeometry& geom, PolarBand band);
    // Flash metric: mean luma of the inner disc / mean of the surround
    // annulus (a ratio, so plant gain/lift cancels). Polar: kAngularBins
    // samples, each the mean over kPolarRadii radii.
    double extract(const Frame& f, std::span<float> polar_out) const;

private:
    std::vector<std::int32_t> polar_index_;   // [radius][bin] -> y*width+x
    std::vector<std::int32_t> pie_index_, surround_index_;
    int width_ = 0;
};

struct FlashEvent { double vertex_frame, depth, width_frames; };

// Symmetric darkening pulses; vertex by centroid of the whole dip.
std::vector<FlashEvent> detect_flashes(std::span<const double> metric,
                                       double min_prominence = 0.25);

// Polar features as a frames x bins matrix (row-major float32, as in the
// reference).
struct Polar {
    std::vector<float> data;
    std::size_t frames = 0;
    int bins = kAngularBins;
    std::span<const float> row(std::size_t i) const {
        return {data.data() + i * static_cast<std::size_t>(bins), static_cast<std::size_t>(bins)};
    }
};

// Per-frame hand angle (degrees, NaN where untracked) from the leading
// edge: the bin that brightens most since the previous frame.
std::vector<double> hand_angles_from_polar(const Polar& polar);

// Hand angle at the flash epochs (circular mean), using the same
// rate-constrained fit the epochs come from. nullopt if not computable.
std::optional<double> calibrate_event_angle(const Polar& polar, double fps,
                                            std::span<const double> flash_epochs_s,
                                            std::optional<double> cycle_period_s);

struct HandFit {
    std::vector<double> epochs_s;
    double rate_deg_per_frame = 0;
    double rms_deg = 0;
    bool ok = false;
};

// Epochs where the fitted hand crosses event_angle_deg. With a known cycle
// period the rate is constrained to 360/period and only phase is fitted.
HandFit hand_epochs_from_polar(const Polar& polar, double fps, double event_angle_deg,
                               std::optional<double> cycle_period_s);

}  // namespace valid::video
