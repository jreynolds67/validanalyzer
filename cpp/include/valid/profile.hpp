// Source profiles (spec 14) and the profile/format guard.
//
// A profile carries per-generator, per-format constants: cycle geometry,
// the hand angle at the epoch, the left-gate lead. Applying one measured on
// a different raster or frame rate gives readings that look authoritative
// and are wrong, so the analyzer refuses unless the input format matches
// what the profile declares (or the operator explicitly overrides).
#pragma once

#include "valid/analysis.hpp"

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace valid::profile {

// What the input actually is (from the DeckLink's format detection, or a
// file's metadata).
struct InputFormat {
    int width = 0, height = 0;
    // Pictures a second as they are measured. An interlaced input that is
    // measured by field (by_field) counts fields: 1080i59.94 is 60000/1001.
    int fps_num = 0, fps_den = 1;
    bool progressive = true;
    bool by_field = false;   // the source hands out each field as a picture
    int sample_rate = 48000;
    int audio_channels = 16;
    double fps() const { return static_cast<double>(fps_num) / fps_den; }
    std::string describe() const;   // e.g. "1280x720p59.94, 16 ch @ 48000 Hz"
    std::string video_key() const;  // e.g. "1280x720p59.94" (calibration key)
};

struct SourceProfile {
    std::string path, name, mode;
    bool verified = false;
    std::optional<double> cycle_period_s;
    std::optional<int> sample_rate;
    int channels = 0;                  // channels with an assigned leg
    // Group letter per channel ('A' = the profile's first group), from
    // "groups"; empty where the profile does not group channels.
    std::map<int, char> group_of;
    int left_gate_lead_samples = 0;
    // Declared video format. A profile without these cannot be verified
    // against an input and is refused.
    std::optional<int> raster_width, raster_height;
    std::optional<double> fps;
    // Calibrated with the eccentric hand model (key
    // video.event_hand_angle_deg_eccentric). A profile carrying only the
    // Python reference's line-model angle (video.event_hand_angle_deg) is
    // used as-is with a warning: it is off by its calibration window's
    // partial-revolution bias (0.17 ms on the 720p reference).
    std::optional<double> event_hand_angle_deg;
    bool event_angle_line_model = false;
    // Where the clock is expected (video.clock_center_fraction, x of the
    // width and y of the height; video.ring_radius_fraction, of the
    // height). Used only to refuse an implausible acquisition (a picture
    // with no clock), never to place the clock.
    std::optional<double> clock_center_x_fraction, clock_center_y_fraction, ring_radius_fraction;
};

// Throws json::ParseError / std::runtime_error on unreadable profiles.
SourceProfile load(const std::string& path);

struct FormatCheck {
    bool ok = false;
    std::vector<std::string> problems;  // any => refuse
    std::vector<std::string> warnings;  // informational
};

// Relative frame-rate tolerance. Profiles store fps rounded (59.9401);
// 59.94 vs 60 differ by 1e-3, so 1e-4 separates them with margin.
inline constexpr double kFpsTolerance = 1e-4;

FormatCheck check(const SourceProfile& p, const InputFormat& f);

// Pick the profile in `dir` (*.json) that matches the input. nullopt if
// none does; `report` lists why each candidate was rejected.
std::optional<SourceProfile> select(const std::string& dir, const InputFormat& f,
                                    std::vector<std::string>* report = nullptr);

}  // namespace valid::profile
