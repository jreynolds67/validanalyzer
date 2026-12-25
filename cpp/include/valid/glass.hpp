// Glass mode (spec 4, 6.7, 6.8): lip-sync from a Hitomi MatchBox Glass
// phone held in front of a camera.
//
// The app, once per ~4 s cycle (measured, never assumed):
//   video -- the whole phone screen blends toward ~26 % grey along a
//            raised-cosine (Hann) pulse 133.3 ms wide, peak ~0.8;
//   audio -- 7 clicks 25 ms apart starting at the fade centre, then an
//            800 ms multitone burst from +200 ms.
// The video epoch is the fitted fade centre; the audio epoch is the first
// click's onset (the train's robust mean, referred to click 1). Nothing in
// the QR code or the burst's content is read: only that the burst exists.
//
// Through a camera the phone is a small, moving, unevenly lit object, so:
//   - fades are found from the contrast spread (p97 - p3) of the picture,
//     not mean luma, then the phone is located from the blocks that drop
//     at the fade and the fade re-timed inside that region;
//   - the fit uses frame timestamps only and a template widened by the
//     camera's shutter;
//   - clicks are found with an on-lag / off-lag comb (bursts and reverb
//     fill the gaps between clicks, a click train does not), and must be
//     followed by the burst.
//
// The analyzer reads the same units as live::Analyzer and produces the
// same display model, so the service, log and web UI need no Glass paths.
#pragma once

#include "valid/live.hpp"
#include "valid/profile.hpp"

#include <array>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace valid::glass {

// Design constants of the app's signal, measured from recordings
// (docs/FINDINGS.md, Glass). Timing is measured live; these only shape
// templates and gates.
inline constexpr double kFadeWidthS = 0.1341;     // Hann pulse, full width
inline constexpr double kClickSpacingS = 0.025;   // click train spacing
inline constexpr int kClicks = 7;
inline constexpr double kBurstStartS = 0.200;     // after the first click
inline constexpr double kBurstLengthS = 0.800;
inline constexpr double kSpeedOfSound = 343.0;    // m/s

struct Config {
    profile::InputFormat format;
    // Camera shutter as a fraction of the frame period (template widening).
    double shutter_fraction = 0.5;
    // Phone-to-microphone distance; its acoustic delay is removed from the
    // audio epoch. 0 = report the acoustic path as part of the offset.
    double distance_m = 0.0;
    // Operator ROI in source pixels {x, y, w, h}; empty = find the phone.
    std::optional<std::array<int, 4>> roi;
    int filter_window = 3;              // rolling median length (cycles)
    double pair_window_s = 1.0;         // |audio - video| accepted for a pair
    double step_floor_ms = 10.0;        // step reset floor: hand-held cycles scatter by several ms; a real step is >= 1 frame
    double step_sigma_factor = 3.0;
};

// One detected fade (exposed for tests and diagnostics).
struct Fade {
    double centre_s = 0;
    double peak = 0;       // fitted peak blend toward grey, 0..1
    double rms = 0;        // fit residual
    std::array<int, 4> roi{};  // region it was timed in, source pixels
    bool roi_found = false;    // false: timed on the whole picture
};

// One detected click train.
struct Train {
    int channel = 0;         // 1-based
    double first_click_s = 0;
    int clicks = 0;          // clicks found of 7
    double spread_ms = 0;    // max |click - train| of the kept clicks
    double burst_db = 0;     // burst level over the pre-train floor
};

class Analyzer final : public live::Reader {
public:
    explicit Analyzer(Config cfg);

    void push_frame(const video::Frame& f, double t_s) override;
    void push_audio(std::span<const double> interleaved, int channels, double t_s) override;
    void sound_missing(double t0_s, double t1_s) override { missing_.add(t0_s, t1_s); }
    void discontinuity(const std::string& why, double t_s) override { reset(why, t_s); }
    void restart(const std::string& why, double t_s) override { reset(why, t_s); }
    void flush() override;

    live::Snapshot snapshot() const override;
    std::vector<live::Measurement> take_measurements() override;
    std::vector<live::Event> take_events() override;

    const std::deque<Fade>& fades() const { return fades_; }
    const std::vector<Train>& trains() const { return trains_log_; }

private:
    struct SmallFrame {
        double t = 0;
        std::vector<std::uint8_t> px;  // downscaled luma, sw_ x sh_
        double spread_full = 0;
        double spread_roi = 0;     // for roi_ at roi_version
        int roi_version = -1;
    };
    struct Channel {
        // High-pass state (two biquads) and envelope.
        std::array<double, 4> z{};
        std::vector<double> sq_hist;   // last kEnvLen squared samples (ring)
        std::size_t sq_pos = 0;
        double sq_sum = 0;
        std::vector<float> env;        // envelope, absolute index env_base + i
        std::int64_t env_base = 0;
        std::int64_t searched = 0;     // absolute index searched to
        std::deque<double> pending;    // trains awaiting video, audio time (s)
        std::deque<double> window;     // filter, ms
        std::optional<double> instant;
        long long n_total = 0;
        double last_train = -1e300;
        int unpaired_run = 0;
    };

    void reset(const std::string& why, double t_s);
    void scan_video();
    void time_fade(std::size_t j, bool use_roi_metric);
    std::optional<std::array<int, 4>> locate(std::size_t j) const;
    double roi_spread(const SmallFrame& f, const std::array<int, 4>& r) const;
    void scan_audio(int ci, bool final);
    void pair(bool final);
    double audio_time(std::int64_t i) const { return *audio_t0_ + static_cast<double>(i) / fs_; }
    void emit(double t, std::string text) { events_.push_back(live::Event{t, std::move(text)}); }

    Config cfg_;
    int fs_ = 48000;
    double fps_ = 60.0;
    int scale_ = 1, sw_ = 0, sh_ = 0;
    std::vector<double> fade_template_;   // shutter-widened Hann, sampled
    double template_step_ = 0;

    std::deque<SmallFrame> frames_;       // last ~1.2 s
    std::optional<std::array<int, 4>> roi_;  // small-frame pixels, current phone region
    int roi_version_ = 0;
    bool roi_told_ = false;  // "phone found" has been reported
    double scanned_t_ = -1e300;           // video scanned through this time
    std::optional<double> last_frame_t_;
    std::deque<Fade> fades_;              // recent, absolute seconds
    double video_now_ = -1e300;

    std::vector<Channel> ch_;
    std::optional<double> audio_t0_;
    std::int64_t audio_next_ = 0;
    live::MissingSound missing_;
    double audio_now_ = -1e300;

    std::vector<Train> trains_log_;
    std::vector<live::Measurement> measurements_;
    std::vector<live::Event> events_;
    long long discontinuities_ = 0;
};

}  // namespace valid::glass
