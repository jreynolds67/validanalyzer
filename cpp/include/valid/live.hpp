// Live measurement loop (spec 5.3, 7): continuous analysis of a capture
// stream, one measurement per channel per cycle.
//
// Input arrives as it would from the DeckLink: luma frames and interleaved
// audio blocks, each with a hardware timestamp in seconds on one clock
// (spec 5.4). Nothing here reads a host clock.
//
// Lifecycle:
//   ProfileMismatch -- the input format does not match the profile; no
//                      readings are produced (explicit override available)
//   Acquiring       -- accumulating motion to locate the clock (240 frames)
//   MeasuringBand   -- measuring the hand's radial band (120 frames)
//   Running         -- per-frame features; audio gaps fitted as they
//                      complete; every analysis interval the video epochs
//                      are refitted over a sliding window and each new
//                      audio epoch is paired and filtered (spec 7.3)
//
// Any timestamp discontinuity (dropped/repeated frame, audio gap) resets
// all measurement state and re-locks; readings are never blended across a
// discontinuity (spec 5.4 rule 5). Clock geometry is kept across a
// discontinuity of the same format.
//
// A switcher's output has no discontinuity at a cut: the programme changes
// on a continuous timeline. A cut in the picture shows as a jump in the
// hand's phase (or frames with no hand): the video fit restarts from it
// (video::hand_track_break), and frames that do not follow a hand give no
// epochs. A cut in the sound shows as gaps off the leg's grid: the gaps
// before it are dropped. With no hand where the clock was for a cycle, the
// clock is looked for again in the background and followed if it moved.
#pragma once

#include "valid/estimate_pool.hpp"
#include "valid/workpool.hpp"
#include "valid/analysis.hpp"
#include "valid/audio.hpp"
#include "valid/blits.hpp"
#include "valid/profile.hpp"
#include "valid/qr.hpp"
#include "valid/video.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace valid::live {

struct Config {
    profile::SourceProfile profile;
    profile::InputFormat format;
    // Measure even if the format check fails. Readings are then labelled
    // as such in every snapshot; for bench work only.
    bool allow_profile_mismatch = false;

    double analysis_interval_s = 1.0;  // how often epochs are refitted
    double video_window_cycles = 4.0;  // hand fit window
    double audio_history_s = 12.0;     // per-channel audio kept (spec 5.2: >= 10 s)
    int filter_window = 5;             // rolling median length (spec 7.3)
    // Step reset: a cycle further than max(factor*sigma, floor) from the
    // window median restarts the window there at once (shown on its first
    // cycle, settling as cycles follow); a one-cycle glitch shows for that
    // cycle and the next steps back. Below three cycles the floor alone.
    double step_sigma_factor = 3.0;
    double step_sigma_floor_ms = 0.5;
    int analysis_threads = 0;          // channels analysed in parallel; 0: one per core, up to 8
    // Tone frequency estimates on threads of their own, picked up on a
    // later pass: for a live input, which cannot wait for them. Off (files,
    // tests), they run inside the pass, so a run is repeatable bit for bit.
    bool background_estimates = false;
    int estimate_threads = 0;          // for background_estimates; 0: half the machine's
};

enum class State { ProfileMismatch, Acquiring, MeasuringBand, Running };
const char* state_name(State s);

// One paired audio/video epoch on one channel.
struct Measurement {
    const char* mode = "VALID";  // "VALID" | "PHONE": the reader that made it
    // The tone it was timed on: "VALID" (GLITS gaps, one per 4 s cycle) or
    // "BLITS" (the 12 s BLITS sequence, timed by its section-3 end against
    // the clock ring's BLITS turn: +/-6 s).
    const char* family = "VALID";
    int channel = 0;
    double audio_epoch_s = 0, video_epoch_s = 0;
    double delta_ms = 0;     // this cycle's raw offset, + = audio late
    double headline_ms = 0;  // rolling median after this measurement
    analysis::Status status = analysis::Status::Acquiring;
};

struct ChannelView {
    int channel = 0;
    analysis::Status status = analysis::Status::NoTone;
    audio::Leg leg = audio::Leg::None;
    std::optional<double> f0_hz;
    std::optional<double> headline_ms, instant_ms, min_ms, max_ms, std_ms;
    int n_window = 0;
    long long n_total = 0;

    // Coherence (spec 3.6, 6.5): this channel's tone timing against the
    // coherence reference channel, in samples, + = this channel later.
    // Each cycle the channel's carrier zero (the gate edge picks the
    // cycle, the carrier phase the fraction) is compared with the
    // reference's carrier zero in the same cycle, so a whole-signal delay
    // shows here as well as in the ms column (1 sample = 0.021 ms at
    // 48 kHz, below the ms column's step) and a phase shift without an
    // envelope shift shows too. It never wraps. The reference itself reads
    // 0. Median over the last kCoherenceCycles shared cycles. Absent when
    // the channel or the reference has no carrier reading yet.
    std::optional<double> coherence_samples;
    // Polarity: true if most recent cycles read the carrier inverted.
    std::optional<bool> inverted;
    // Carrier zero minus gate-edge epoch, samples (median). A diagnostic:
    // ~0 when gate and carrier agree; a steady non-zero value is a gate
    // placement or edge-estimator bias, not a path delay.
    std::optional<double> carrier_minus_edge_samples;
    // Carrier phase at the edge epoch after the polarity flip, degrees
    // (median). Beyond +/-45 the polarity call is unreliable (heavy phase
    // shift in the plant) and is reported as such.
    std::optional<double> carrier_residual_deg;

    // "VALID" (timed on GLITS gaps), "BLITS" (BLITS idents heard; timed on
    // the BLITS sequence when the ms fields are set) or "" (neither yet).
    std::string family;
    // Tone level, true peak in dBFS: the fitted carrier amplitude (VALID),
    // or the ident burst's (BLITS). Not a meter: gaps and idents excluded.
    std::optional<double> level_dbfs;
};

// Cycles each channel's coherence and polarity readings are taken over.
inline constexpr std::size_t kCoherenceCycles = 5;
// The coherence reference is checked against the median of channels 1-6
// (all measuring channels when fewer than 3 of those measure). Further off
// than this it is flagged; an automatic reference then moves after
// kCoherenceRefHoldCycles cycles, and back to the preferred channel once
// that one has been within half this for as long.
inline constexpr double kCoherenceRefToleranceSamples = 0.1;
inline constexpr double kCoherenceRefHoldCycles = 2.0;
// The coherence reference prefers these channels (the 5.1 programme).
inline constexpr int kCoherenceRefPreferred = 6;

// Which channel coherence is measured against, and how sure we are of it.
struct CoherenceRef {
    std::optional<int> channel;      // 1-based; absent: nothing to measure against
    bool pinned = false;             // the operator chose it (never moved automatically)
    bool fallback = false;           // channel 7 or later: none of 1-6 measures
    // Reference minus the median of the comparison group, samples (absent
    // when fewer than 3 channels can be compared).
    std::optional<double> deviation_samples;
    int compared = 0;                // channels in the comparison group
    bool flagged = false;            // deviation beyond kCoherenceRefToleranceSamples
    std::string warning;             // operator-facing, empty when all is well
};

// The display model (spec 7 step 6): what the web UI and the log show.
struct Snapshot {
    State state = State::Acquiring;
    std::string mode = "VALID";  // "VALID" | "PHONE"
    std::string format, profile_name;
    std::vector<std::string> profile_problems;
    bool profile_overridden = false;
    std::optional<double> cycle_period_s, event_angle_deg, hand_fit_rms_deg;
    std::string event_angle_source;
    std::string video_method;  // "hand" | "flash" | "none" | "" (not yet)
    std::optional<video::ClockGeometry> geometry;
    std::optional<video::PolarBand> band;
    std::vector<ChannelView> channels;
    CoherenceRef coherence_ref;
    // Phone mode: the region the last fade was timed in, source pixels
    // {x, y, w, h} (absent: whole picture), and its fitted peak blend.
    std::optional<std::array<int, 4>> phone_roi;
    std::optional<double> phone_fade_peak;
    // The clock ring's BLITS map (valid/blits_ring.hpp), read from video
    // alone: the turn (1..3; 1 = the ident blocks) and the position in the
    // 12 s BLITS sequence at the last analysed frame, real seconds. Absent
    // when the ring carries no map. Display only.
    std::optional<int> ring_turn;
    std::optional<double> ring_phase_s, ring_score;
    double stream_time_s = 0;
    long long discontinuities = 0;
    // BLITS roles, group and downmixes read from the audio, per channel
    // (valid/blits.hpp).
    std::vector<blits::ChannelResult> blits;
};

struct Event {
    double t_s = 0;
    std::string text;
};

// What the service drives: one reader per measurement mode (VALID, phone).
// The stretches of sound a card left out lately.
class MissingSound {
public:
    void add(double t0_s, double t1_s) {
        at_.emplace_back(t0_s, t1_s);
        if (at_.size() > 16) at_.pop_front();
    }
    void clear() { at_.clear(); }
    bool touches(double t0_s, double t1_s) const {
        return std::any_of(at_.begin(), at_.end(), [&](const auto& m) { return m.first < t1_s && m.second > t0_s; });
    }
private:
    std::deque<std::pair<double, double>> at_;
};

class Reader {
public:
    virtual ~Reader() = default;
    virtual void push_frame(const video::Frame& f, double t_s) = 0;
    virtual void push_audio(std::span<const double> interleaved, int channels, double t_s) = 0;
    // The sound from t0_s to t1_s never came; what push_audio() is about to
    // bring for it is silence. The reading goes on, without a cycle it touches.
    virtual void sound_missing(double t0_s, double t1_s) = 0;
    virtual void discontinuity(const std::string& why, double t_s) = 0;
    virtual void restart(const std::string& why, double t_s) = 0;
    virtual void flush() = 0;
    virtual Snapshot snapshot() const = 0;
    virtual std::vector<Measurement> take_measurements() = 0;
    virtual std::vector<Event> take_events() = 0;
};

class Analyzer final : public Reader {
public:
    explicit Analyzer(Config cfg);

    // A luma frame and its hardware timestamp.
    void push_frame(const video::Frame& f, double t_s) override;
    // Pre-extracted features for one frame (sources that compute features
    // themselves, and replay tests). Requires set_clock() first.
    void push_features(double flash_metric, std::span<const float> polar, double t_s);
    // Interleaved audio, `frames` samples per channel, first sample at t_s.
    void push_audio(std::span<const double> interleaved, int channels, double t_s) override;
    void sound_missing(double t0_s, double t1_s) override { missing_.add(t0_s, t1_s); }

    // Skip acquisition with known clock geometry.
    void set_clock(const video::ClockGeometry& g, video::PolarBand band);

    // A discontinuity the source knows about (input lost, format change,
    // file looped): resets measurement state exactly as a detected one.
    void discontinuity(const std::string& why, double t_s) override { reset_measurement(why, t_s); }

    // Operator restart: a discontinuity that also discards the acquired
    // clock geometry and hand band, so both are found again from the
    // picture (a set_clock() geometry is discarded too).
    void restart(const std::string& why, double t_s) override;

    // End of stream: process everything still pending with whatever video
    // coverage exists.
    void flush() override;

    Snapshot snapshot() const override;
    std::vector<Measurement> take_measurements() override;
    std::vector<Event> take_events() override;

    // Coherence reference chosen by the operator (1-based), or nullopt for
    // automatic (channel 1, checked against the median of 1-6). Kept across
    // restarts and discontinuities.
    void set_coherence_ref(std::optional<int> channel);
    std::optional<int> coherence_ref_pin() const { return ref_pin_; }

    // Audio samples held for one channel (diagnostics and tests: bounded
    // by audio_history_s plus one search window, whatever the input).
    std::size_t buffered_samples(int channel) const { return ch_.at(static_cast<std::size_t>(channel - 1)).ring.size(); }

private:
    struct VideoSample {
        double t;
        double flash;
        std::vector<float> polar, strips;   // strips: of the flash, empty when only features are pushed
    };

    struct Channel {
        std::vector<double> ring;       // audio samples
        std::int64_t ring_base = 0;     // absolute index of ring[0]
        std::optional<double> f0;
        std::int64_t searched_until = 0;  // absolute index gaps were searched to
        std::deque<double> starts;      // fitted gap starts, absolute seconds
        std::optional<audio::Leg> leg;
        // The leg is a guess from one or two gaps (see early_left_leg in
        // live.cpp), not yet confirmed by three. A wrong guess is withdrawn.
        bool leg_provisional = false;
        // The leg is remembered from before a pause (see pause_of): the
        // sides of a pair share a tone and may have been swapped meanwhile,
        // so nothing is read until the gaps since then show which it is.
        bool leg_unsure = false;
        // Starts of other drops in the tone: dropouts, cut-short or
        // stretched gaps. Never timed; kept because a gap that belongs to
        // the leg may be hidden under one.
        std::deque<double> bad_gaps;
        std::deque<double> bad_lengths;  // of the newest ones near a VALID gap's length
        double gap_length = 0.375;       // this channel's gaps, s
        std::int64_t search_from = 0;    // absolute index the first gap search began at
        double last_pair = -1e300;       // newest R1-R2 pair seen on a channel held to be a left leg
        double last_stray = -1e300;      // newest gap that fitted none of the others
        int strays = 0;                  // such gaps in a row
        double last_reported = -1e300;  // last paired audio epoch time
        std::deque<double> window;      // filter window, ms
        std::optional<double> instant;
        long long n_total = 0;
        bool silent = false;            // true once the last second measured silent
        struct Carrier { double t, edge; bool inverted; double residual_deg; double amplitude; };
        std::deque<Carrier> carriers;   // most recent cycles, absolute seconds
        double last_carrier = -1e300;   // edge epoch of the last carrier fit
        int carrier_rejects = 0;        // carrier fits in a row too rough to use (see kF0RefitRejects)
        // Family gate (spec 7.1). These survive the silence reset, because
        // a non-VALID signal such as BLITS has silences longer than 1 s.
        bool family_mismatch = false;   // gaps seen, not VALID-shaped
        std::optional<double> tone_since;  // tone present, no VALID evidence (leg or measurement) since
        double last_tone = -1e300;      // last time tone was present
        std::int64_t presence_checked = 0;  // absolute index scanned for tone
        int f0_failures = 0;            // first-f0 estimates that found no tone
        int f0_incoherent = 0;          // passes in a row with little energy at f0
        double f0_power = 0;            // power at f0 when first checked (after classification)
        // First sample of the current run of signal (-1: none since the
        // last silence or tone change). The first f0 estimate only looks
        // at audio from here on: a window straddling a silence or the old
        // tone reads a nonsense frequency (0.4 Hz after a 5 s mute).
        std::int64_t signal_from = -1;
        double noise_share = 0;         // broadband share of the last 2 s of power (see kNoisyShare)
        int f0_unclassified = 0;        // passes in a row an unclassified f0 held little of the energy
        bool stepped = false;           // window restarted by a step
        bool doubted = false;           // ...a big one after a picture cut: LOCKED from the second cycle on
        bool mono_sum = false;          // dips, not breaks: legs mixed (spec 6.3)
        int dip_run = 0;                // gaps in a row that were dips, not breaks
        double mono_checked = -1e300;   // stream time of the last mono-sum check
        bool video_missing = false;     // the last classified cycle found no video epoch
        double last_measured = -1e300;  // stream time of the last paired measurement
        // A classified channel's state when its tone stopped (see
        // kPauseMemoryS in live.cpp); survives the silence and tone-change
        // resets, and is restored when the same tone comes back.
        struct Paused {
            double f0 = 0;
            audio::Leg leg = audio::Leg::None;
            std::deque<double> window;
            bool stepped = false;
            double at = 0;  // stream time the tone stopped
        };
        std::optional<Paused> paused;
        // An estimate in progress (Config::background_estimates): the first
        // f0 when there is none, else a re-measurement of it.
        std::shared_ptr<EstimatePool::Job> f0_job;
    };
    // What to keep of a channel whose tone has stopped: its own state if it
    // was classified, else whatever pause it was already holding.
    std::optional<Channel::Paused> pause_of(const Channel& c) const;
    // An unclassified channel's gaps are already a left leg's (live.cpp).
    bool early_left_leg(const Channel& c) const;
    // The gap at g stands alone: nothing else, readable or not, where a
    // right leg's other gap would be on either side of it.
    bool lone_gap(const Channel& c, double g) const;
    bool near_bad_gap(const Channel& c, double g) const;

    void reset_measurement(const std::string& why, double t_s);
    // One frame of clock acquisition (motion map, QR boxes kept out); every
    // kAcquireFrames a located, plausible clock, else nullopt. anywhere: see
    // implausible_clock.
    video::ClockGeometry snap_to_ring(const video::Frame& f, const video::ClockGeometry& g, double t_s);
    std::optional<video::ClockGeometry> locate_step(const video::Frame& f, double t_s, bool anywhere);
    // Forget the picture's timing (a moved clock); audio state is kept.
    void drop_video(double t_s);
    void video_clock(double t_s);
    void video_feature(double flash, std::span<const float> polar, std::span<const float> strips, double t_s);
    void maybe_analyze(bool final);
    void analyze_video(bool final);
    struct ChannelOutput {
        std::vector<Event> events;
        std::vector<Measurement> measurements;
    };
    void analyze_channel(int ci, bool final, bool allow_f0, ChannelOutput& out);
    double audio_time(std::int64_t abs_index) const;
    double period() const;
    bool flash_train_on_cycle() const;
    void emit(double t, std::string text);
    // Why a located clock cannot be the VALID clock (off the picture, or
    // far from the profile's geometry); nullopt when plausible.
    // anywhere: skip the profile's centre (re-locating a moved clock).
    std::optional<std::string> implausible_clock(const video::ClockGeometry& g, bool anywhere = false) const;
    void coherence(Snapshot& s) const;
    // Coherence reference (see CoherenceRef): tone timing of channel a
    // minus channel b, samples, median over shared cycles.
    std::optional<double> tone_diff(std::size_t a, std::size_t b) const;
    bool carrier_usable(std::size_t i) const;
    // Reference minus the median of its comparison group (and that group's
    // size); nullopt below 3 channels.
    std::optional<double> ref_deviation(std::size_t ref, int* compared) const;
    void update_coherence_ref();
    std::optional<int> ref_pin_;     // operator's reference, 0-based
    int ref_auto_ = -1;              // automatic reference, 0-based; -1: none yet
    double ref_bad_since_ = NAN;     // automatic reference off the median since
    double ref_home_since_ = NAN;    // preferred channel back within tolerance since
    double ref_since_ = NAN;         // when the automatic reference was first chosen (or last moved)
    // BLITS A/V timing: section-3 ends from blits_ paired with the
    // picture's BLITS turn (ring_seq_).
    void analyze_blits(bool final);
    // Rolling median with immediate step reset (see analyze_channel).
    void filter_push(std::deque<double>& window, bool& stepped, double delta, int ci, double t,
                     std::vector<Event>& events) const;

    Config cfg_;
    State state_ = State::Acquiring;
    profile::FormatCheck check_;
    double fps_ = 0;
    int lag_ = 1;   // pictures back that motion is measured over, see video::kFieldLag
    int fs_ = 48000;

    // Acquisition
    video::MotionAccumulator motion_;
    // QR beacons in the picture (a generator's is top left), found during
    // acquisition and left out of the motion map: [x0, y0, x1, y1].
    std::unique_ptr<qr::Finder> qr_finder_;
    std::vector<std::array<int, 4>> qr_boxes_;
    std::optional<video::PolarBandMeter> band_meter_;
    std::optional<video::ClockGeometry> geom_;
    std::optional<video::FeatureExtractor> extractor_;
    std::optional<video::PolarBand> band_;
    bool acquire_failed_ = false;        // "clock not found" already reported
    // Stream time of the last window that gave hand epochs (NaN: none yet
    // since running began); long without one, the clock is looked for again.
    double hand_good_t_ = NAN;
    bool hand_seen_here_ = false;  // a hand was read at the current clock geometry

    // Video ring and its analysis
    std::deque<VideoSample> video_;
    std::optional<double> last_frame_t_;
    std::vector<double> video_epochs_;   // absolute seconds, current fit
    // Video epochs as first fitted, frozen once kVideoSettleS inside the
    // window: every channel pairs a cycle with the same video epoch (else
    // the two legs of a pair could see different window fits).
    std::deque<double> paired_video_;
    double video_cut_ = -1e300;  // stream time of the last picture cut (analyze_video)
    std::deque<double> flash_times_;     // absolute, deduplicated
    std::deque<double> flash_intervals_;
    std::optional<double> event_angle_, hand_rms_;
    // Event angles calibrated from the flash, one per window that saw a new
    // flash (newest last; see analyze_video).
    std::deque<double> flash_angles_;
    // The event angle two flashes agreed on. Kept over a cut and a reset of
    // the measurement, but not when the clock is looked for again.
    std::optional<double> flash_angle_known_;
    // Those of the window's flashes (window-relative, s) that are the clock's.
    std::vector<double> clock_flashes(const video::Polar& polar, const std::vector<double>& flash_rel, double per);
    std::optional<double> learn_since_;  // stream time learning began
    std::string event_angle_source_ = "none";
    std::string video_method_;
    std::optional<video::RingTurn> ring_;
    // Stream time of the BLITS sequence start (ring turn 1, hand at 12
    // o'clock) seen in the last window that read the ring, frame-accurate;
    // the hand epoch nearest it is the exact time.
    std::optional<double> ring_seq_;

    // BLITS: roles from the audio, and A/V timing per channel.
    blits::Detector blits_;
    struct BlitsTiming {
        std::deque<double> pending;     // sequence starts heard, absolute s, not yet paired
        std::deque<double> window;      // filter window, ms
        std::optional<double> instant;
        long long n_total = 0;
        bool stepped = false;
        bool video_missing = false;
        double last_measured = -1e300;  // stream time of the last paired measurement
    };
    std::vector<BlitsTiming> bt_;

    // Audio
    std::vector<Channel> ch_;
    std::optional<double> audio_t0_;     // time of absolute sample index 0
    std::int64_t audio_next_ = 0;        // absolute index of the next sample
    MissingSound missing_;
    double last_analysis_t_ = -1e300;

    std::size_t f0_window_ = 0;       // samples an f0 estimate reads (see kF0EstimateMaxS)
    std::size_t workers_ = 1;
    std::unique_ptr<WorkPool> pool_;  // workers_ - 1 helpers, kept across passes
    std::unique_ptr<EstimatePool> f0_pool_;  // background_estimates only
    // Audio has stopped while frames keep coming (a lost audio flow): the
    // channels were reset to NO_TONE, reported once.
    bool audio_stalled_ = false;
    std::vector<Measurement> measurements_;
    std::vector<Event> events_;
    long long discontinuities_ = 0;
    double now_ = 0;
};

}  // namespace valid::live
