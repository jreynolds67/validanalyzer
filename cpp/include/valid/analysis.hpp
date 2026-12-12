// Measurement assembly (spec 7): pair audio epochs with video epochs and
// produce the per-channel offset. + = audio late. No K_cal is applied:
// these are raw readings (calibration is the timing engine's job, 8.1).
//
// Port of python_deprecated/tools/decode/analysis.py:analyze_features (frozen reference).
// This batch path is the acceptance path against the Python oracle (the
// vector tests); the product's live loop is valid::live::Analyzer.
#pragma once

#include "valid/audio.hpp"
#include "valid/video.hpp"

#include <optional>
#include <string>
#include <vector>

namespace valid::analysis {

inline constexpr double kGreenMs = 5.0;   // |offset| <= 5 ms
inline constexpr double kAmberMs = 15.0;  // <= 15 ms; above is red

// Per-source constants from the profile (spec 14).
struct Profile {
    std::optional<double> event_hand_angle_deg;  // nullopt => calibrate from flash
    int left_gate_lead_samples = 0;
    // The hand model the angle was calibrated with; epochs are fitted with
    // the same one. Line only for checking against the Python reference.
    video::HandModel hand_model = video::HandModel::Eccentric;
};

// What a source delivers after per-frame feature extraction.
struct Features {
    std::vector<std::vector<double>> samples;  // [channel][n]
    int sample_rate = 48000;
    video::Polar polar;
    std::vector<double> flash_metric;
    double fps = 60000.0 / 1001.0;
};

enum class Method { Hand, Flash };

enum class Status { Locked, Acquiring, NoTone, NoVideoEvent, RangeWarning, FamilyMismatch, MonoSumSuspect, LowSnr };
const char* status_name(Status s);

struct ChannelResult {
    int channel = 0;
    std::optional<double> offset_ms;
    Status status = Status::NoTone;
    audio::Leg leg = audio::Leg::None;
    std::optional<double> freq_hz;
    std::optional<double> level_dbfs;
    std::vector<double> deltas_ms;
};

struct Result {
    std::vector<ChannelResult> channels;
    std::vector<video::FlashEvent> flashes;
    std::vector<double> flash_epochs_s;
    std::vector<double> video_epochs_s;
    std::optional<double> cycle_period_s;
    std::optional<double> event_angle_deg;
    std::string event_angle_source;  // "profile" | "calibrated from flash" | "none"
    double hand_rate_deg_per_frame = 0;
    double hand_fit_rms_deg = 0;
    double hand_eccentricity_deg = 0;
    std::vector<std::string> warnings;
};

Result analyze(const Features& feats, const Profile& profile, Method method = Method::Hand);

}  // namespace valid::analysis
