#include "valid/live.hpp"

#include "valid/blits_ring.hpp"
#include "valid/dsp.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <climits>
#include <cmath>
#include <cstdio>
#include <exception>
#include <stdexcept>
#include <thread>

namespace valid::live {

namespace {

constexpr double kNominalPeriod = 4.004;
// Event angle learned from the flash (analyze_video).
constexpr std::size_t kFlashAngleHistory = 5;  // ~20 s of flashes
// Flashes of the same clock find the hand at the same angle, to 0.001 deg on
// the generator; a dip in brightness that is not its flash, anywhere. 2 deg
// are 22 ms.
constexpr double kSameFlashDeg = 2.0;
// A jump in a playing clip can fall inside a gap in the tone, whose start is
// then worked out to lie before the jump: up to a right leg's R1 to R2 and a
// bit. Such a mark belongs to neither picture.
constexpr double kCutMarkBeforeS = 0.8, kCutMarkAfterS = 0.1;
// So long after a cut a step this big needs a second cycle to be LOCKED.
constexpr double kCutDoubtS = 12.0, kCutDoubtMs = 100.0;
// Until a flash has taught the angle no video epochs are taken (one taken
// on the profile's angle would differ by the profile-vs-flash bias, ~0.1 ms
// on the loopback, and step when the learned angle arrives). A picture
// whose flash never teaches it (no flash found, or a mirrored clock) falls
// back to the profile's angle after this long.
constexpr double kLearnGiveUpS = 24.0;
// How far a flash interval may sit from the profile's cycle and still count
// (Jack, Dec 18: 25 %): a reading on any VALID matters more than refusing
// every dip a camera might make. A missed flash (2x) stays out.
constexpr double kFlashCycleTolerance = 0.25;
// The drawn-ring fit replaces the motion map's clock only when it moves the
// centre or radius by more than this fraction of the radius.
constexpr double kSnapMinFraction = 0.04;
// Moving areas that are not the clock and are left out before giving up, and
// how far round each: the reach of locate_clock's smoothing (4 sigma, 8 px)
// and a little more.
constexpr int kLocateTries = 4;
constexpr int kLeaveOutMargin = 12;
constexpr double kFrameTolerance = 0.5;   // fraction of a frame period
constexpr double kAudioTolerance = 1e-3;  // s; packet time vs sample count
// An f0 estimate reads the largest power of two of samples within this
// (5.46 s at 48 kHz): its transform of the whole window then costs half
// what 6 s did.
constexpr double kF0EstimateMaxS = 6.0;
constexpr std::size_t kFirstEstimatesPerPass = 4;  // first f0 estimates run inside one analysis pass
constexpr double kSearchOverlapS = 1.0;   // > gap length (375 ms) + fit context
constexpr double kMinSearchS = 1.0;
constexpr double kDedupS = 0.05;          // two gap starts closer are one gap
constexpr std::size_t kKeepStarts = 8;    // ~3-4 cycles of starts per channel
// Below this peak a channel is silent (-60 dBFS, spec 6.1). A dead
// channel's noise floor must read NO_TONE, not "tone of another family".
constexpr double kSilenceLevel = 1e-3;
// A channel whose tone has changed (router take without a silence) no
// longer has its energy at f0. Checked over the last kF0CheckS each pass:
// the share of the window's power at f0 below kF0Share AND the power at f0
// below kF0Drop of its level when the channel was classified, on two
// passes in a row, re-acquires the channel. A VALID tone keeps a share of
// >= 0.62 over 2 s (at most 0.75 s of gaps in any 2 s); added noise lowers
// the share but not the power at f0, and a fader lowers the power but not
// the share, so neither alone re-acquires.
constexpr double kF0CheckS = 2.0;
constexpr double kF0Share = 0.25;
// Broadband noise share of a channel's power above which it is too noisy
// to find VALID gaps (about 6 dB SNR; audit 3 measured 7 dB LOCKED, 3 dB
// unreadable). Such a channel reads LOW_SNR rather than FAMILY_MISMATCH.
constexpr double kNoisyShare = 0.2;
constexpr double kF0Drop = 0.1;  // -10 dB
// A first f0 estimate outside this range is not a tone this reader can
// time (VALID carriers are 370-1070 Hz, BLITS idents 880 Hz-2 kHz).
constexpr double kMinF0Hz = 50.0, kMaxF0Hz = 8000.0;
// Family gate timers. A VALID channel classifies within ~3 cycles of tone
// appearing; tone for longer with no VALID leg is another signal. Silences
// shorter than kToneMemoryS (> one 13.4 s BLITS loop) keep that verdict.
constexpr double kNoValidS = 16.0;
constexpr double kToneMemoryS = 15.0;
// A VALID channel whose tone stops (a voice ident block, a router take
// away and back) keeps its f0, leg and filter window this long. When tone
// at that f0 is back (kF0Share of the last kF0CheckS), the channel resumes
// at once: no new f0 estimate, and the window carries on (a changed offset
// still steps it). Gaps longer than kMaxGapS are breaks in the tone, not
// VALID gaps (375 ms), and are never timed.
constexpr double kPauseMemoryS = 20.0;
constexpr double kMaxGapS = 1.0;
// A gap must follow tone: at least this share of the kGapLeadInS before it
// at f0. A VALID tone gives ~1 (0.8 at the 7 dB SNR the reader still
// locks at); speech gives well under it.
constexpr double kGapLeadInS = 0.25;
constexpr double kGapToneShare = 0.5;
// One leg's gaps lie on a grid: a whole number of periods apart (within
// kGridTolS), and on a right leg also R1 -> R2 (kRightIntraS, the 0.70-0.80 s
// that epochs_from_starts accepts) apart.
constexpr double kGridTolS = 0.05;
constexpr double kRightIntraS = 0.75, kRightIntraTolS = 0.06;
// A gap is timed only if it is as long as this channel's gaps are (375 ms
// nominal; 374.5-375.8 measured on the reference recording): a dropout, or
// a gap that a dropout or a change of source has cut short or stretched,
// has at least one edge that is not the signal's. A path whose gaps are all
// another length (within kGapNominalTolS, the spec's gate) is learned from
// kGapLearn of them in a row that agree.
constexpr double kGapNominalS = 0.375, kGapNominalTolS = 0.040, kGapLengthTolS = 0.005;
constexpr std::size_t kGapLearn = 3;
// Sound left out by the card (sound_missing): this near an edge it can move
// it, and a break this short is the missing sound itself.
constexpr double kMissingNearS = 0.05, kMissingAloneS = 0.1;
constexpr double kBadGapMemoryS = 34.0;  // as long as kKeepStarts gaps of a left leg last
constexpr int kMaxStrays = 4;            // gaps in a row fitting no other: not VALID
// Early left-leg guess (see early_left_leg): a single gap, with clean tone
// from before it to after the time a right leg's second gap would have
// ended. R1 -> R2 is at most 0.80 s (epochs_from_starts), so its gap ends
// by 0.80 + 0.375 s (kEarlyAfterS adds margin); the R1 of a right leg
// joined at R2 lies up to 0.80 s before, so the audio must reach
// kEarlyBeforeS back from the gap.
constexpr double kEarlyAfterS = 1.3, kEarlyBeforeS = 0.95;
constexpr double kEarlyToneShare = 0.65;  // of the power, at f0, over the tone checked
constexpr int kFlashEdgeFrames = 6;       // ignore pulses cut by the window edge
constexpr double kCarrierHalfWindowS = 1.5; // carrier fit: +/- this about the epoch
// The first f0 estimate is kept for good, but one taken across a jump in
// the tone (a delay or polarity change upstream, a splice) can be off by
// a few tenths of a hertz: still close enough to find the gaps, yet over
// the +/-1.5 s carrier fit the phase walks far enough that every fit is
// rejected, and the channel never shows polarity or coherence. After this
// many rejected fits in a row the f0 is measured again on current audio.
constexpr int kF0RefitRejects = 3;
// A video epoch is frozen for pairing once this far inside the fit window,
// and a cycle is paired once the window reaches this far past its pairing
// range, so every epoch it could pair with is already frozen.
constexpr double kVideoSettleS = 0.5;
constexpr std::size_t kKeepPairedVideo = 32;
// A cycle pairs early (before the whole +/-half-period range has been
// seen) when a frozen video epoch lies within this fraction of a period.
constexpr double kEarlyPairFraction = 0.4;
constexpr double kHandSupportS = 0.5;  // <= kVideoSettleS: a settled epoch has its support
// Mono-sum check (spec 6.3): over the last kMonoWindowS, every
// kMonoIntervalS, on a channel with tone but no VALID leg.
constexpr double kMonoWindowS = 8.0;
constexpr double kMonoIntervalS = 2.0;
// A gap whose envelope floor stays above this (about -10 dB) is a dip, not
// a break; this many dips in a row with no break is a mono sum.
constexpr double kDipFloor = 0.3;
constexpr int kMonoDips = 3;
// Clock acquisition plausibility against the profile (see implausible_clock).
// A channel whose last measurement is older than this many cycles is no
// longer shown LOCKED (its window holds only old readings).
constexpr double kStaleCycles = 3.0;
// Audio or video this far behind the other stream has stopped (a lost
// flow); nothing measured before is shown as current after that.
constexpr double kStreamStallS = 1.0;
constexpr double kClockRadiusTolerance = 0.20;
// Running with no hand epochs for this many cycles: look for the clock
// again (in the background), and move to it if its centre or radius has
// changed by more than this fraction of the ring radius.
constexpr double kRelocateCycles = 1.0;
constexpr double kRelocateMoveFraction = 0.03;
constexpr double kClockCenterTolerance = 0.25;  // of the expected ring radius
// BLITS timing. The 12 s ring sequence is three VALID cycles; its
// section-3 tone ends at 11.8 s nominal (x period/4 s) and lasts 1.7 s.
// Tech 3304's 13.4 s sequence does not repeat with the ring and is not
// timed.
constexpr double kBlitsSec3LenTol = 0.1;     // s
constexpr double kBlitsPairFraction = 0.4;   // of a cycle: ring's sequence start to the hand epoch
constexpr std::size_t kBlitsLockCycles = 2;  // 24 s; one reading per 12 s
constexpr double kBlitsStaleSeqs = 2.5;      // sequences without a reading: no longer shown

bool locked(const std::deque<double>& window, bool stepped) {
    return window.size() >= 3 || (stepped && !window.empty());
}

std::string fmt(const char* f, double a, double b = 0, double c = 0) {
    char buf[256];
    std::snprintf(buf, sizeof buf, f, a, b, c);
    return buf;
}

bool one_cycle(double d) { return d >= 3.9 && d <= 4.1; }
bool is_right_pair(double d) { return d >= 0.70 && d <= 0.80; }  // R1 -> R2

bool whole_periods(double d, double per, double tol = kGridTolS) {
    return std::abs(d - std::round(d / per) * per) < tol;
}

// The leg most of the gaps agree on. `seen` counts every gap, timed or not,
// over the members' span: a VALID signal's own gaps are most of them.
struct LegFit {
    audio::Leg leg = audio::Leg::None;
    std::vector<double> members;
    std::size_t seen = 0;
};
LegFit classify_leg(const std::deque<double>& starts, const std::deque<double>& bad, double per) {
    LegFit best;
    auto seen_over = [&](double t0, double t1) {
        std::size_t n = 0;
        for (double t : starts) n += t >= t0 && t <= t1;
        for (double t : bad) n += t >= t0 && t <= t1;
        return n;
    };
    for (const double a : starts) {
        std::vector<double> one, both;
        std::size_t n1 = 0, n2 = 0, pairs = 0;
        for (const double t : starts) {
            const bool r1 = whole_periods(t - a, per), r2 = whole_periods(t - a - kRightIntraS, per, kRightIntraTolS);
            if (r1) one.push_back(t);
            if (!r1 && !r2) continue;
            pairs += r2 && !both.empty() && is_right_pair(t - both.back());
            both.push_back(t);
            n1 += r1;
            n2 += r2 && !r1;
        }
        bool close = true;  // no two members more than two cycles apart
        for (std::size_t i = 1; i < one.size(); ++i) close = close && one[i] - one[i - 1] < 2.1 * per;
        // One pair can be a left gap and a dropout as long as a gap, unless
        // the rest are as many of the one as of the other.
        const bool right = both.size() >= 3 && (pairs >= 2 || (pairs == 1 && (n1 > n2 ? n1 - n2 : n2 - n1) <= 1));
        const auto& m = right ? both : one;
        if (m.size() <= best.members.size()) continue;
        best.members = m;
        best.leg = right ? audio::Leg::Right : m.size() >= 3 && close ? audio::Leg::Left : audio::Leg::None;
    }
    if (best.members.empty()) return best;
    best.seen = seen_over(best.members.front(), best.members.back());
    if (best.leg == audio::Leg::None) best.seen = seen_over(-1e300, 1e300);
    else if (2 * best.members.size() <= best.seen) best.leg = audio::Leg::None;
    return best;
}

// Cycle epochs of a known leg. As audio::epochs_from_starts on an unbroken
// run; with a gap missing, a right leg's starts are still told apart (that
// function alternates them, and would read 750 ms off from there on).
std::vector<double> leg_epochs(const std::vector<double>& starts, audio::Leg leg, double per, double lead_s) {
    std::vector<double> out;
    if (leg == audio::Leg::Left) {
        for (double t : starts) out.push_back(t + lead_s);
        return out;
    }
    std::vector<double> intra, first;
    for (std::size_t i = 1; i < starts.size(); ++i)
        if (is_right_pair(starts[i] - starts[i - 1])) {
            intra.push_back(starts[i] - starts[i - 1]);
            first.push_back(starts[i - 1]);
        }
    if (intra.empty()) return out;
    const double d = dsp::median(intra);
    for (double t : starts)
        if (std::any_of(first.begin(), first.end(), [&](double f) { return whole_periods(t - f, per); })) out.push_back(t - d);
    return out;
}

}  // namespace

const char* state_name(State s) {
    switch (s) {
        case State::ProfileMismatch: return "PROFILE_MISMATCH";
        case State::Acquiring: return "ACQUIRING";
        case State::MeasuringBand: return "MEASURING_BAND";
        case State::Running: return "RUNNING";
    }
    return "?";
}

Analyzer::Analyzer(Config cfg) : cfg_(std::move(cfg)), blits_(cfg_.format.sample_rate > 0 ? cfg_.format.sample_rate : 48000) {
    fps_ = cfg_.format.fps();
    if (cfg_.format.by_field) lag_ = video::kFieldLag;
    motion_ = video::MotionAccumulator(lag_);
    fs_ = cfg_.format.sample_rate;
    bt_.resize(static_cast<std::size_t>(std::max(0, cfg_.format.audio_channels)));
    workers_ = cfg_.analysis_threads > 0 ? static_cast<std::size_t>(cfg_.analysis_threads)
                                         : std::clamp<std::size_t>(std::thread::hardware_concurrency(), 1, 8);
    f0_window_ = std::bit_floor(static_cast<std::size_t>(kF0EstimateMaxS * std::max(fs_, 1)));
    // Half the machine's threads: the estimates are bound by memory, not by
    // arithmetic, and the capture and analysis threads need the rest.
    if (cfg_.background_estimates)
        f0_pool_ = std::make_unique<EstimatePool>(
            cfg_.estimate_threads > 0 ? static_cast<std::size_t>(cfg_.estimate_threads)
                                      : std::clamp<std::size_t>(std::thread::hardware_concurrency() / 2, 1, 16));
    ch_.resize(static_cast<std::size_t>(std::max(0, cfg_.format.audio_channels)));
    check_ = profile::check(cfg_.profile, cfg_.format);
    for (const auto& w : check_.warnings) emit(0, "profile warning: " + w);
    if (!check_.ok) {
        for (const auto& p : check_.problems) emit(0, "profile mismatch: " + p);
        if (cfg_.allow_profile_mismatch) {
            emit(0, "profile mismatch OVERRIDDEN by configuration; readings are not trustworthy");
        } else {
            state_ = State::ProfileMismatch;
            emit(0, "refusing to measure: profile '" + cfg_.profile.name + "' does not match input " +
                        cfg_.format.describe());
        }
    }
}

void Analyzer::emit(double t, std::string text) { events_.push_back({t, std::move(text)}); }

std::optional<std::string> Analyzer::implausible_clock(const video::ClockGeometry& g, bool anywhere) const {
    char buf[256];
    // The ring must lie inside the picture. Sensor noise over a whole
    // camera picture otherwise "locates" a clock the size of the frame.
    if (!(g.ring_radius > 0) || g.center_x - g.ring_radius < 0 || g.center_y - g.ring_radius < 0 ||
        g.center_x + g.ring_radius > g.width || g.center_y + g.ring_radius > g.height) {
        std::snprintf(buf, sizeof buf, "candidate at (%.0f, %.0f) radius %.0f px does not fit the picture", g.center_x,
                      g.center_y, g.ring_radius);
        return std::string(buf);
    }
    const auto& p = cfg_.profile;
    if (!p.ring_radius_fraction) return std::nullopt;
    // The profile's ring, with room for generators that draw the clock at
    // other sizes (kClockRadiusTolerance) and a centre within a quarter of
    // that radius of the profile's.
    const double r = *p.ring_radius_fraction * g.height;
    bool ok = std::abs(g.ring_radius - r) <= kClockRadiusTolerance * r;
    double cx = g.width / 2.0, cy = g.height / 2.0;
    if (p.clock_center_x_fraction && p.clock_center_y_fraction && !anywhere) {
        cx = *p.clock_center_x_fraction * g.width;
        cy = *p.clock_center_y_fraction * g.height;
        ok = ok && std::hypot(g.center_x - cx, g.center_y - cy) <= kClockCenterTolerance * r;
    }
    if (ok) return std::nullopt;
    std::snprintf(buf, sizeof buf,
                  "candidate at (%.0f, %.0f) radius %.0f px; the profile expects (%.0f, %.0f) radius %.0f px +/-%.0f%%",
                  g.center_x, g.center_y, g.ring_radius, cx, cy, r, kClockRadiusTolerance * 100);
    return std::string(buf);
}

double Analyzer::period() const {
    if (!flash_intervals_.empty())
        return dsp::median(std::vector<double>(flash_intervals_.begin(), flash_intervals_.end()));
    return cfg_.profile.cycle_period_s.value_or(kNominalPeriod);
}

bool Analyzer::flash_train_on_cycle() const {
    // The last two flashes one cycle apart, within kFlashCycleTolerance (the
    // same band the flash period is learned in).
    if (flash_times_.size() < 2) return false;
    const double nominal = cfg_.profile.cycle_period_s.value_or(kNominalPeriod);
    const std::size_t n = flash_times_.size();
    if (std::abs(flash_times_[n - 1] - flash_times_[n - 2] - nominal) > kFlashCycleTolerance * nominal) return false;
    // ...and still flashing: the newest within one and a half cycles.
    return !video_.empty() && video_.back().t - flash_times_.back() < 1.5 * nominal;
}

double Analyzer::audio_time(std::int64_t abs_index) const {
    return audio_t0_.value_or(0.0) + static_cast<double>(abs_index) / fs_;
}

void Analyzer::reset_measurement(const std::string& why, double t_s) {
    ++discontinuities_;
    emit(t_s, "discontinuity: " + why + "; measurement state reset");
    video_.clear();
    video_epochs_.clear();
    paired_video_.clear();
    video_cut_ = -1e300;
    flash_times_.clear();
    flash_angles_.clear();
    learn_since_.reset();
    ring_.reset();
    ring_seq_.reset();
    for (auto& c : ch_) c = Channel{};
    ref_auto_ = -1;  // an operator's reference is kept
    ref_bad_since_ = ref_home_since_ = NAN;
    for (auto& b : bt_) b = BlitsTiming{};
    audio_t0_.reset();
    audio_next_ = 0;
    missing_.clear();
    last_analysis_t_ = -1e300;
    audio_stalled_ = false;
    // Stream time may restart lower after a discontinuity (a card's streams
    // restarted, a PTP step): the reader's clock follows it, or analysis
    // would wait for the old timeline to come round again.
    now_ = t_s;
    last_frame_t_.reset();
    hand_good_t_ = NAN;
    motion_ = video::MotionAccumulator(lag_);  // and any background re-locate
    qr_boxes_.clear();
    if (state_ == State::Acquiring || state_ == State::MeasuringBand) {
        band_meter_.reset();
        if (!band_) geom_.reset();
        state_ = State::Acquiring;
    }
}

void Analyzer::restart(const std::string& why, double t_s) {
    reset_measurement(why, t_s);
    if (state_ == State::ProfileMismatch) return;
    motion_ = video::MotionAccumulator(lag_);
    band_meter_.reset();
    geom_.reset();
    band_.reset();
    extractor_.reset();
    hand_rms_.reset();
    video_method_.clear();
    flash_intervals_.clear();  // the period is re-measured with the clock
    flash_angle_known_.reset();
    acquire_failed_ = false;
    state_ = State::Acquiring;
}

void Analyzer::set_clock(const video::ClockGeometry& g, video::PolarBand band) {
    if (state_ == State::ProfileMismatch) return;
    geom_ = g;
    band_ = band;
    extractor_.emplace(g, band);
    state_ = State::Running;
    hand_good_t_ = NAN;  // first frame starts the clock (see video_feature)
    hand_seen_here_ = false;
}

void Analyzer::video_clock(double t_s) {
    // The reader's clock follows video as well as audio, so a stream that
    // stops shows as stopped instead of holding its last readings.
    now_ = std::max(now_, t_s);
    if (audio_t0_ && !audio_stalled_ && t_s - audio_time(audio_next_) > kStreamStallS) {
        audio_stalled_ = true;
        emit(t_s, fmt("no audio for %.1f s while video continues; channels reset", t_s - audio_time(audio_next_)));
        for (auto& c : ch_) {
            c = Channel{};
            c.ring_base = audio_next_;
            c.presence_checked = audio_next_;
            c.searched_until = audio_next_;
            c.silent = true;
        }
    }
}

void Analyzer::push_frame(const video::Frame& f, double t_s) {
    if (state_ == State::ProfileMismatch) return;
    if (f.width != cfg_.format.width || f.height != cfg_.format.height) {
        emit(t_s, fmt("frame %.0fx%.0f does not match the configured format; ignored", f.width, f.height));
        return;
    }
    if (last_frame_t_) {
        const double expected = 1.0 / fps_;
        if (std::abs(t_s - *last_frame_t_ - expected) > kFrameTolerance * expected)
            reset_measurement(fmt("frame interval %.3f ms, expected %.3f ms", (t_s - *last_frame_t_) * 1e3, expected * 1e3), t_s);
    }
    last_frame_t_ = t_s;
    video_clock(t_s);

    switch (state_) {
        case State::Acquiring:
            if (const auto g = locate_step(f, t_s, false)) {
                geom_ = snap_to_ring(f, *g, t_s);
                band_meter_.emplace(*geom_, lag_);
                state_ = State::MeasuringBand;
                emit(t_s, fmt("clock located at (%.1f, %.1f), radius %.1f px", geom_->center_x,
                              geom_->center_y, geom_->ring_radius));
            }
            break;
        case State::MeasuringBand:
            band_meter_->add(f);
            if (band_meter_->frames() >= video::kBandFrames) {
                band_ = band_meter_->result();
                band_meter_.reset();
                extractor_.emplace(*geom_, *band_);
                state_ = State::Running;
                hand_good_t_ = t_s;
                hand_seen_here_ = false;
                emit(t_s, fmt("hand band %.0f-%.0f px; running", band_->lo, band_->hi));
            }
            break;
        case State::Running: {
            std::vector<float> polar(video::kAngularBins), strips(video::kFlashStrips);
            const double flash = extractor_->extract(f, polar, strips);
            video_feature(flash, polar, strips, t_s);
            // No hand where the clock was for a while: the picture may have
            // moved (a DVE, another source's framing). Look for the clock
            // again in the background; move only if it is somewhere else.
            if (!std::isnan(hand_good_t_) && t_s - hand_good_t_ > kRelocateCycles * period()) {
                // Anywhere in the picture: a DVE can put it far from where
                // the profile expects; the hand fit then checks it is one.
                if (auto g = locate_step(f, t_s, true)) {
                    g = snap_to_ring(f, *g, t_s);
                    const double r = geom_->ring_radius;
                    const bool moved = std::hypot(g->center_x - geom_->center_x, g->center_y - geom_->center_y) > kRelocateMoveFraction * r ||
                                       std::abs(g->ring_radius - r) > kRelocateMoveFraction * r;
                    // The picture may have changed back while the map was
                    // made (a camera, then the programme): look at the
                    // frames as they are now before moving.
                    if (moved && state_ == State::Running) analyze_video(false);
                    if (moved && t_s - hand_good_t_ > kRelocateCycles * period()) {
                        emit(t_s, fmt("clock moved to (%.1f, %.1f), radius %.1f px; measuring the hand band", g->center_x,
                                      g->center_y, g->ring_radius));
                        geom_ = *g;
                        band_meter_.emplace(*geom_, lag_);
                        extractor_.reset();
                        drop_video(t_s);
                        state_ = State::MeasuringBand;
                    }
                }
            }
            break;
        }
        case State::ProfileMismatch: break;
    }
}

video::ClockGeometry Analyzer::snap_to_ring(const video::Frame& f, const video::ClockGeometry& g, double t_s) {
    // The motion map is right on the VALID8 clock (its hand turns about the
    // centre) and is kept as it is there; it is only replaced when the drawn
    // ring is clearly elsewhere, as on a card whose marker is an arc
    // travelling round the ring (the motion then sits off centre).
    const auto r = video::refine_ring(f, g);
    if (!r) return g;
    const double shift = std::hypot(r->center_x - g.center_x, r->center_y - g.center_y);
    // The same centre with another radius is no reason: a drawn ring has an
    // inner and an outer edge, and which one stands out more depends on where
    // the hand is just then.
    if (shift < kSnapMinFraction * g.ring_radius) return g;
    char buf[200];
    std::snprintf(buf, sizeof buf, "clock fitted to the drawn ring: (%.1f, %.1f), radius %.1f px (motion map gave (%.1f, %.1f), %.1f px)",
                  r->center_x, r->center_y, r->ring_radius, g.center_x, g.center_y, g.ring_radius);
    emit(t_s, buf);
    return *r;
}

// " 1200x130 px at (230, 122)": the size and top left corner of a set area.
static std::string area_text(const std::vector<std::uint8_t>& area, int width) {
    int x0 = width, y0 = INT_MAX, x1 = -1, y1 = -1;
    for (std::size_t i = 0; i < area.size(); ++i) {
        if (!area[i]) continue;
        const int x = static_cast<int>(i % width), y = static_cast<int>(i / width);
        x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
    }
    if (x1 < 0) return " nothing";
    char buf[80];
    std::snprintf(buf, sizeof buf, " %dx%d px at (%d, %d)", x1 - x0 + 1, y1 - y0 + 1, x0, y0);
    return buf;
}

std::optional<video::ClockGeometry> Analyzer::locate_step(const video::Frame& f, double t_s, bool anywhere) {
    motion_.add(f);
    // A QR code changes every second: find it now and then (a code may be
    // mid-change on any one frame) and keep it out of the map.
    if (motion_.frames() % 20 == 1) {
        if (!qr_finder_) qr_finder_ = std::make_unique<qr::Finder>();
        for (const auto& q : qr_finder_->find(f.data, f.width, f.height, static_cast<int>(f.stride))) {
            int x0 = f.width, y0 = f.height, x1 = 0, y1 = 0;
            for (const auto& c : q.corners) {
                x0 = std::min(x0, c[0]);
                y0 = std::min(y0, c[1]);
                x1 = std::max(x1, c[0]);
                y1 = std::max(y1, c[1]);
            }
            // Quiet zone and outline: a quarter of the code each side.
            const int m = std::max(x1 - x0, y1 - y0) / 4 + 2;
            const std::array<int, 4> box{x0 - m, y0 - m, x1 + m, y1 + m};
            if (std::find(qr_boxes_.begin(), qr_boxes_.end(), box) == qr_boxes_.end() && qr_boxes_.size() < 16)
                qr_boxes_.push_back(box);
        }
    }
    if (motion_.frames() < video::kAcquireFrames) return std::nullopt;
    for (const auto& b : qr_boxes_) motion_.clear(b[0], b[1], b[2], b[3]);
    qr_boxes_.clear();
    std::optional<video::ClockGeometry> out;
    try {
        std::vector<std::uint8_t> area;
        std::string left_out;
        auto g = video::locate_clock(motion_.activity(), f.width, f.height, &area);
        // Something else moved more than the clock (a QR code the finder
        // could not read, a damaged part of one picture): leave it out and look
        // again, a few times at most. Only what moved is left out, not a
        // square round the circle fitted to it: round a title line above the
        // clock that square took the top of the ring with it, and the clock
        // was found 8 px too low (1080i, 2026-12-25).
        for (int tries = 0; tries < kLocateTries && implausible_clock(g, anywhere); ++tries) {
            left_out += area_text(area, f.width);
            motion_.clear(area, kLeaveOutMargin);
            try {
                g = video::locate_clock(motion_.activity(), f.width, f.height, &area);
            } catch (const std::exception&) {
                break;
            }
        }
        if (const auto why = implausible_clock(g, anywhere)) throw std::runtime_error(*why);
        if (!left_out.empty()) emit(t_s, "clock search: left out what else moved," + left_out);
        out = g;
        acquire_failed_ = false;
    } catch (const std::exception& ex) {
        // Reported once per run of failures: a picture with no clock (the phone app
        // in AUTO mode, a camera) would repeat it every cycle.
        if (!acquire_failed_) emit(t_s, std::string("clock not found (") + ex.what() + "); retrying");
        acquire_failed_ = true;
    }
    motion_ = video::MotionAccumulator(lag_);
    return out;
}

void Analyzer::drop_video(double t_s) {
    // Everything learned from the picture before t_s; audio state is kept.
    flash_angle_known_.reset();
    video_.clear();
    video_epochs_.clear();
    paired_video_.erase(std::remove_if(paired_video_.begin(), paired_video_.end(),
                                       [&](double e) { return e > t_s - kHandSupportS; }),
                        paired_video_.end());
    flash_times_.clear();
    flash_angles_.clear();
    learn_since_.reset();
    ring_.reset();
    ring_seq_.reset();
    hand_good_t_ = NAN;
}

void Analyzer::push_features(double flash_metric, std::span<const float> polar, double t_s) {
    if (state_ != State::Running) return;
    if (last_frame_t_) {
        const double expected = 1.0 / fps_;
        if (std::abs(t_s - *last_frame_t_ - expected) > kFrameTolerance * expected)
            reset_measurement(fmt("frame interval %.3f ms, expected %.3f ms", (t_s - *last_frame_t_) * 1e3, expected * 1e3), t_s);
    }
    last_frame_t_ = t_s;
    video_clock(t_s);
    video_feature(flash_metric, polar, {}, t_s);
}

void Analyzer::video_feature(double flash, std::span<const float> polar, std::span<const float> strips, double t_s) {
    if (std::isnan(hand_good_t_)) hand_good_t_ = t_s;
    video_.push_back({t_s, flash, std::vector<float>(polar.begin(), polar.end()), std::vector<float>(strips.begin(), strips.end())});
    const double keep = cfg_.video_window_cycles * period();
    while (!video_.empty() && video_.front().t < t_s - keep) video_.pop_front();
}

void Analyzer::push_audio(std::span<const double> interleaved, int channels, double t_s) {
    if (channels <= 0) return;
    if (state_ == State::ProfileMismatch) {  // roles are still read; nothing is timed
        blits_.push(interleaved, channels);
        return;
    }
    const std::size_t n = interleaved.size() / static_cast<std::size_t>(channels);
    if (audio_t0_) {
        const double predicted = audio_time(audio_next_);
        if (std::abs(t_s - predicted) > kAudioTolerance)
            reset_measurement(fmt("audio packet at %.6f s, expected %.6f s", t_s, predicted), t_s);
    }
    if (!audio_t0_) {
        audio_t0_ = t_s;
        audio_next_ = 0;
        blits_.restart();  // its clock counts samples from audio_t0_, as audio_next_ does
    }
    blits_.push(interleaved, channels);
    const std::size_t nch = std::min<std::size_t>(ch_.size(), static_cast<std::size_t>(channels));
    for (std::size_t c = 0; c < nch; ++c) {
        auto& r = ch_[c].ring;  // geometric growth: no exact-size reserve per packet
        for (std::size_t i = 0; i < n; ++i) r.push_back(interleaved[i * channels + c]);
    }
    audio_next_ += static_cast<std::int64_t>(n);
    now_ = std::max(now_, audio_time(audio_next_));
    // Audio caught up with the picture again (hysteresis: half the stall).
    if (audio_stalled_ && (!last_frame_t_ || audio_time(audio_next_) >= *last_frame_t_ - kStreamStallS / 2))
        audio_stalled_ = false;

    // Trim history, keeping what the next gap search needs.
    const auto keep_from = audio_next_ - static_cast<std::int64_t>(cfg_.audio_history_s * fs_);
    for (auto& c : ch_) {
        // A channel with no f0 yet has searched nothing: keep only the
        // history (the f0 estimate needs the last f0_window_ of it).
        const std::int64_t need = c.f0 ? std::min<std::int64_t>(keep_from, c.searched_until - static_cast<std::int64_t>(kSearchOverlapS * fs_))
                                       : keep_from;
        if (need > c.ring_base + static_cast<std::int64_t>(fs_)) {  // trim in >= 1 s steps
            c.ring.erase(c.ring.begin(), c.ring.begin() + (need - c.ring_base));
            c.ring_base = need;
        }
    }
    maybe_analyze(false);
}

void Analyzer::flush() { maybe_analyze(true); }

void Analyzer::maybe_analyze(bool final) {
    if (state_ != State::Running) return;
    if (!final && now_ - last_analysis_t_ < cfg_.analysis_interval_s) return;
    last_analysis_t_ = now_;
    analyze_video(final);
    // Channels are independent (spec 5.3, thread 2: audio worker pool): each
    // writes only its own state and output, merged afterwards in channel
    // order, so the result is identical to a sequential pass.
    std::vector<ChannelOutput> outs(ch_.size());
    std::vector<std::exception_ptr> errors(ch_.size());
    // A channel's first f0 estimate is the costliest step (two Hilbert
    // transforms over 6 s). All 16 at once made a multi-second burst after
    // every discontinuity, longer than a live capture can buffer, so the
    // queue overflowed, reset the reader and the burst came again. Allow
    // kFirstEstimatesPerPass per pass, in channel order; a constant, not the
    // worker count, so the result does not depend on the machine. The rest
    // follow on the next passes and still search everything buffered, so no
    // cycle is lost. With background_estimates none runs in the pass: every
    // candidate's goes to f0_pool_ at once.
    // Candidates are channels with signal in the last second: a silent
    // channel cannot be estimated, and letting it take a slot starved every
    // channel after it (channels 1-4 silent left 5-16 with no f0 at all).
    // Channels whose estimates keep failing go to the back of the queue.
    std::vector<char> allow_f0(ch_.size(), 0);
    {
        const std::size_t budget = final ? ch_.size() : kFirstEstimatesPerPass;
        const auto need = f0_window_;
        std::vector<std::size_t> cand;
        for (std::size_t i = 0; i < ch_.size(); ++i) {
            const Channel& c = ch_[i];
            if (c.f0) continue;
            if (final) ch_[i].f0_job.reset();  // no later pass to pick it up: estimate now
            if (c.f0_job) continue;
            if (c.signal_from < 0) continue;
            if (audio_next_ - std::max(c.ring_base, c.signal_from) < static_cast<std::int64_t>(need) && !final) continue;
            const std::size_t n = std::min<std::size_t>(c.ring.size(), static_cast<std::size_t>(fs_));
            double peak = 0;
            for (std::size_t k = c.ring.size() - n; k < c.ring.size(); ++k) peak = std::max(peak, std::abs(c.ring[k]));
            if (peak < kSilenceLevel) continue;
            cand.push_back(i);
        }
        std::stable_sort(cand.begin(), cand.end(),
                         [&](std::size_t a, std::size_t b) { return ch_[a].f0_failures < ch_[b].f0_failures; });
        if (f0_pool_ && !final) {
            for (const std::size_t i : cand) {
                Channel& c = ch_[i];
                c.f0_job = f0_pool_->submit(std::vector<double>(c.ring.end() - static_cast<std::ptrdiff_t>(need), c.ring.end()), fs_);
            }
        } else {
            for (std::size_t k = 0; k < cand.size() && k < budget; ++k) allow_f0[cand[k]] = 1;
        }
    }
    std::atomic<std::size_t> next{0};
    auto work = [&] {
        for (std::size_t i; (i = next.fetch_add(1)) < ch_.size();) {
            try {
                analyze_channel(static_cast<int>(i), final, allow_f0[i] != 0, outs[i]);
            } catch (...) {
                errors[i] = std::current_exception();
            }
        }
    };
    if (!pool_) pool_ = std::make_unique<WorkPool>(std::max<std::size_t>(std::min(workers_, ch_.size()), 1) - 1);
    pool_->run(work);
    for (std::size_t i = 0; i < ch_.size(); ++i) {
        if (errors[i]) std::rethrow_exception(errors[i]);
        for (auto& e : outs[i].events) events_.push_back(std::move(e));
        for (const auto& m : outs[i].measurements) measurements_.push_back(m);
    }
    update_coherence_ref();
    analyze_blits(final);
}

void Analyzer::filter_push(std::deque<double>& window, bool& stepped, double delta, int ci, double t,
                           std::vector<Event>& events) const {
    // Rolling median with immediate step reset: a cycle further than
    // max(factor*sigma, floor) from the window median restarts the window
    // at that cycle, so a change shows on its first cycle and the median
    // settles as cycles follow (Jack, Dec 14: no hold-back, no provisional
    // marker). A one-cycle glitch shows for one cycle and the next cycle
    // steps back. Below three cycles sigma means nothing, so the floor
    // alone is the limit.
    if (!window.empty()) {
        const std::vector<double> w(window.begin(), window.end());
        const double med = dsp::median(w);
        double limit = cfg_.step_sigma_floor_ms;
        if (w.size() >= 3) {
            double mean = 0, var = 0;
            for (double x : w) mean += x;
            mean /= w.size();
            for (double x : w) var += (x - mean) * (x - mean);
            limit = std::max(cfg_.step_sigma_factor * std::sqrt(var / w.size()), limit);
        }
        if (std::abs(delta - med) > limit) {
            events.push_back(Event{t, fmt("ch%.0f: step %+.3f -> %+.3f ms; filter window reset", ci + 1, med, delta)});
            window.clear();
            stepped = true;
        }
    }
    window.push_back(delta);
    while (static_cast<int>(window.size()) > cfg_.filter_window) window.pop_front();
}

void Analyzer::analyze_blits(bool final) {
    if (!audio_t0_) return;
    const double per = period();
    const double scale = per / blits::kTurnNominalS;  // 1.001 on the 59.94 family
    const double seq = blits::kRingTurns * per;
    for (const auto& e : blits_.take_edges()) {
        const auto ci = static_cast<std::size_t>(e.channel - 1);
        if (ci >= bt_.size()) continue;
        // A tone with a piece missing, or one that ends or begins there.
        const double ended = *audio_t0_ + e.t_end;
        if (missing_.touches(ended - e.length - kMissingNearS, ended + kMissingNearS)) continue;
        // The 12 s sequence only (1.7 s section 3): Tech 3304's 13.4 s
        // loop drifts against the ring.
        if (std::abs(e.length - (blits::kSec3EndS - blits::kSec3StartS) * scale) > kBlitsSec3LenTol) continue;
        bt_[ci].pending.push_back(*audio_t0_ + e.t_end - blits::kSec3EndS * scale);
    }
    const double video_latest = video_.empty() ? -1e300 : video_.back().t;
    for (std::size_t ci = 0; ci < bt_.size(); ++ci) {
        BlitsTiming& b = bt_[ci];
        while (!b.pending.empty()) {
            const double a = b.pending.front();
            // The picture's sequence start nearest this one (the ring's
            // turn 1): +/-1.5 cycles = +/-6 s. With no ring map in the
            // picture, any hand epoch could be the start: +/-half a cycle.
            double want = a, reach = per / 2.0;
            if (ring_seq_) {
                want = *ring_seq_ + std::round((a - *ring_seq_) / seq) * seq;
                reach = kBlitsPairFraction * per;
            }
            const double* v = nullptr;
            for (const double& p : paired_video_)
                if (std::abs(p - want) < reach && (!v || std::abs(p - want) < std::abs(*v - want))) v = &p;
            if (!v) {
                if (!final && video_latest < want + reach + kVideoSettleS) break;  // not settled yet
                b.video_missing = true;
                b.pending.pop_front();
                continue;
            }
            b.pending.pop_front();
            b.video_missing = false;
            b.last_measured = now_;
            const double delta = (a - *v) * 1000.0;
            filter_push(b.window, b.stepped, delta, static_cast<int>(ci), a, events_);
            if (b.window.size() >= kBlitsLockCycles) b.stepped = false;
            b.instant = delta;
            ++b.n_total;
            Measurement m;
            m.family = "BLITS";
            m.channel = static_cast<int>(ci) + 1;
            m.audio_epoch_s = a;
            m.video_epoch_s = *v;
            m.delta_ms = delta;
            m.headline_ms = dsp::median(std::vector<double>(b.window.begin(), b.window.end()));
            m.status = b.window.size() >= kBlitsLockCycles || b.stepped ? analysis::Status::Locked : analysis::Status::Acquiring;
            if (std::abs(m.headline_ms) > 0.8 * (ring_seq_ ? seq : per) / 2.0 * 1000.0) m.status = analysis::Status::RangeWarning;
            measurements_.push_back(m);
        }
    }
}

std::vector<double> Analyzer::clock_flashes(const video::Polar& polar, const std::vector<double>& flash_rel, double per) {
    if (flash_rel.empty()) return flash_rel;
    const auto apart = [](double a, double b) { return std::abs(std::remainder(a - b, 360.0)); };
    // All of them as they should be: nothing to sort out.
    if (flash_angle_known_ && flash_rel.size() > 2)
        if (const auto all = video::calibrate_event_angle(polar, fps_, flash_rel, per); all && apart(*all, *flash_angle_known_) < 0.01) return flash_rel;
    std::vector<double> angle;
    for (double t : flash_rel) {
        const auto a = video::calibrate_event_angle(polar, fps_, std::vector<double>{t}, per);
        if (!a) return flash_rel;   // no hand to go by
        angle.push_back(*a);
    }
    const auto near = [&](double a) {
        std::vector<double> out;
        for (std::size_t i = 0; i < angle.size(); ++i)
            if (apart(angle[i], a) <= kSameFlashDeg) out.push_back(flash_rel[i]);
        return out;
    };
    if (flash_angle_known_)
        if (auto same = near(*flash_angle_known_); !same.empty()) return same;
    // Not the clock known from before, or none is: two that agree are one.
    std::vector<double> most;
    double at = 0;
    for (double a : angle)
        if (auto s = near(a); s.size() > most.size()) { most = std::move(s); at = a; }
    if (most.size() >= 2) {
        flash_angle_known_ = at;
        std::erase_if(flash_angles_, [&](double a) { return apart(a, at) > kSameFlashDeg; });
        return most;
    }
    // One alone teaches the angle only where nothing is known yet.
    if (!flash_angle_known_ && flash_rel.size() == 1) return flash_rel;
    return {};
}

void Analyzer::analyze_video(bool final) {
    if (video_.size() < 60) { video_epochs_.clear(); return; }
    auto polar_of = [&] {
        video::Polar p;
        p.frames = video_.size();
        p.bins = video::kAngularBins;
        p.lag = lag_;
        p.data.reserve(p.frames * video::kAngularBins);
        for (const auto& v : video_) p.data.insert(p.data.end(), v.polar.begin(), v.polar.end());
        return p;
    };
    video::Polar polar = polar_of();
    // A cut to a picture whose hand is at another phase (a switcher, a
    // frame synchroniser's dropped or repeated frame): one line fitted
    // across it blends the two phases, and the epochs it gives read wrong
    // for the 16 s the old frames stay in the window. Fit only the frames
    // after the cut, and drop what was learned or frozen from across it.
    if (const auto b = video::hand_track_break(polar, fps_, period()); b && *b > 0) {
        const double tb = video_[*b].t;
        video_cut_ = tb;
        emit(tb, fmt("picture cut at %.2f s: the clock hand changed phase; video fit restarted", tb));
        video_.erase(video_.begin(), video_.begin() + static_cast<std::ptrdiff_t>(*b));
        paired_video_.erase(std::remove_if(paired_video_.begin(), paired_video_.end(),
                                           [&](double e) { return e > tb - kHandSupportS; }),
                            paired_video_.end());
        flash_times_.clear();
        flash_angles_.clear();
        learn_since_ = tb;
        ring_.reset();
        ring_seq_.reset();
        // A new picture: give it time to show its hand before looking for
        // the clock elsewhere, and look only at it when that starts.
        hand_good_t_ = tb;
        motion_ = video::MotionAccumulator(lag_);
        qr_boxes_.clear();
        if (video_.size() < 60) { video_epochs_.clear(); video_method_ = "none"; return; }
        polar = polar_of();
    }
    const std::size_t n = video_.size();
    std::vector<double> flash(n);
    for (std::size_t i = 0; i < n; ++i) flash[i] = video_[i].flash;
    auto frame_time = [&](double idx) {
        const double lo = std::clamp(std::floor(idx), 0.0, static_cast<double>(n - 2));
        const std::size_t i0 = static_cast<std::size_t>(lo);
        return video_[i0].t + (idx - lo) * (video_[i0 + 1].t - video_[i0].t);
    };

    // Flashes: window-relative epochs for calibration; absolute, deduplicated
    // times for the session's cycle-period estimate.
    std::vector<double> flash_rel;
    bool new_flash = false;
    // A flash the picture was missing from for even one frame (a black, a
    // fade) has lost part of its dip, and its middle is somewhere else.
    const auto present = video::picture_present(polar);
    std::vector<float> strips;
    for (const auto& v : video_) strips.insert(strips.end(), v.strips.begin(), v.strips.end());
    if (strips.size() != n * video::kFlashStrips) strips.clear();
    for (auto& e : video::detect_flashes(flash)) {
        if (!strips.empty()) e.vertex_frame = video::flash_vertex(e, strips);
        if (e.vertex_frame < kFlashEdgeFrames || e.vertex_frame > static_cast<double>(n) - 1 - kFlashEdgeFrames) continue;
        if (std::find(present.begin() + static_cast<std::ptrdiff_t>(e.first),
                      present.begin() + static_cast<std::ptrdiff_t>(e.last) + 1, char{0}) !=
            present.begin() + static_cast<std::ptrdiff_t>(e.last) + 1)
            continue;
        flash_rel.push_back(e.vertex_frame / fps_);
        const double t = frame_time(e.vertex_frame);
        const bool seen = std::any_of(flash_times_.begin(), flash_times_.end(),
                                      [&](double x) { return std::abs(x - t) < 0.5; });
        if (seen) continue;
        new_flash = true;
        if (!flash_times_.empty() && t > flash_times_.back()) {
            const double d = t - flash_times_.back();
            const double nominal = cfg_.profile.cycle_period_s.value_or(kNominalPeriod);
            if (std::abs(d - nominal) < kFlashCycleTolerance * nominal) {
                flash_intervals_.push_back(d);
                if (flash_intervals_.size() > 16) flash_intervals_.pop_front();
            }
        }
        flash_times_.push_back(t);
        if (flash_times_.size() > 8) flash_times_.pop_front();
    }

    const double per = period();
    std::optional<double> from_flash;
    if (const auto ours = clock_flashes(polar, flash_rel, per); !ours.empty()) {
        from_flash = video::calibrate_event_angle(polar, fps_, ours, per);
        if (from_flash && flash_angle_known_) flash_angle_known_ = from_flash;
    } else if (!flash_rel.empty() && video::hand_epochs_from_polar(polar, fps_, -90.0, per, video::HandModel::Eccentric, kHandSupportS).rejected) {
        from_flash = video::calibrate_event_angle(polar, fps_, flash_rel, per);   // no hand: they are not sorted by its angle
    }
    if (from_flash && new_flash) {
        flash_angles_.push_back(*from_flash);
        if (flash_angles_.size() > kFlashAngleHistory) flash_angles_.pop_front();
    }
    // The event angle is learned from the flash whenever it can be: the
    // flash's timing does not depend on how the picture is turned, while the
    // hand's angle at the event moves by any rotation (11 ms per degree;
    // upside down, ~2 s). Measured on the reference media, the learned
    // angle wobbles ~0.001 deg (0.01 ms) window to window and holds under
    // gamma, where the profile's fixed angle drifted 0.3-0.7 ms. The
    // profile's angle is only a fallback for a flash that never teaches it.
    if (!learn_since_) learn_since_ = video_.back().t;
    // The window's own flash comes first: the angle and the epochs then
    // come from the same hand fit, so a fit's bias (a short first window,
    // the eccentric terms) cancels. A window without a whole flash uses the
    // recent windows' angles.
    if (from_flash) {
        event_angle_ = from_flash;
        event_angle_source_ = "calibrated from flash";
    } else if (auto learned = video::robust_circular_mean_deg(flash_angles_)) {
        event_angle_ = learned;
        event_angle_source_ = "calibrated from flash";
    } else if (video_.back().t - *learn_since_ < kLearnGiveUpS && !final) {
        if (auto r = video::read_ring_turn(polar)) ring_ = r;
        video_epochs_.clear();
        video_method_ = "none";
        return;
    } else if (cfg_.profile.event_hand_angle_deg) {
        event_angle_ = cfg_.profile.event_hand_angle_deg;
        event_angle_source_ = "profile";
    }

    // The ring's BLITS map: keep the last good read through a window that
    // has none (e.g. right after a re-lock), but not across a discontinuity.
    if (auto r = video::read_ring_turn(polar)) {
        ring_ = r;
        ring_seq_ = video_.back().t - (r->turn + r->hand_deg / 360.0) * per;
    }

    // Each epoch needs the hand seen around it (kHandSupportS each side):
    // a picture that loses its clock must not get epochs extrapolated from
    // the line fitted over the frames before (they read 0.6 ms off).
    // At end of stream (final) the last epochs keep whatever coverage exists.
    const auto hand = video::hand_epochs_from_polar(polar, fps_, event_angle_.value_or(-90.0), per,
                                                    video::HandModel::Eccentric, final ? 0.0 : kHandSupportS);
    hand_rms_ = std::isfinite(hand.rms_deg) ? std::optional<double>(hand.rms_deg) : std::nullopt;
    video_epochs_.clear();
    if (hand.ok && !hand.epochs_s.empty()) {
        for (double e : hand.epochs_s) video_epochs_.push_back(frame_time(e * fps_));
        video_method_ = "hand";
        hand_good_t_ = video_.back().t;
        hand_seen_here_ = true;
        if (motion_.frames() > 0) {  // the clock is back where it was: stop looking
            motion_ = video::MotionAccumulator(lag_);
            qr_boxes_.clear();
        }
    } else if (hand.rejected && !flash_train_on_cycle()) {
        // Frames that move but do not follow a hand (a camera, graphics):
        // no clock in the picture, and its "flashes" are not the flash.
        // A flash that repeats on the profile's cycle is the clock's own,
        // though, whatever else moves (an older card whose marker is an arc
        // on the ring, not a hand): that case falls through to the flash.
        video_method_ = "none";
    } else {
        for (double r : flash_rel) video_epochs_.push_back(frame_time(r * fps_));
        video_method_ = flash_rel.empty() ? "none" : "flash";
        // On a card with no hand (an arc marker), a flash on the VALID cycle
        // shows the clock is where it was: no looking for it elsewhere, or
        // it would be re-located every few cycles, dropping its video each
        // time. Where a hand has been read, losing it still means the
        // picture may have moved (a DVE), and the flash does not hold it.
        if (hand.rejected && !flash_rel.empty() && !hand_seen_here_) hand_good_t_ = video_.back().t;
    }

    // Freeze each epoch the first time it is settled in the window.
    const double settled = video_.back().t - kVideoSettleS;
    const double half = per / 2.0;
    for (double e : video_epochs_) {
        if (e > settled && !final) continue;
        const bool have = std::any_of(paired_video_.begin(), paired_video_.end(),
                                      [&](double p) { return std::abs(p - e) < half; });
        if (!have) paired_video_.insert(std::upper_bound(paired_video_.begin(), paired_video_.end(), e), e);
    }
    while (paired_video_.size() > kKeepPairedVideo) paired_video_.pop_front();
}

bool Analyzer::near_bad_gap(const Channel& c, double g) const {
    return std::any_of(c.bad_gaps.begin(), c.bad_gaps.end(),
                       [&](double b) { return b > g - kEarlyBeforeS - kGapNominalS && b < g + kEarlyAfterS; });
}

bool Analyzer::lone_gap(const Channel& c, double g) const {
    if (audio_time(c.search_from) > g - kEarlyBeforeS || audio_time(c.searched_until) < g + kEarlyAfterS) return false;
    if (near_bad_gap(c, g)) return false;
    return std::none_of(c.starts.begin(), c.starts.end(),
                        [&](double x) { return x != g && x > g - kEarlyBeforeS && x < g + kEarlyAfterS; });
}

std::optional<Analyzer::Channel::Paused> Analyzer::pause_of(const Channel& c) const {
    if (c.f0 && c.leg && !c.leg_provisional && !c.window.empty())
        return Channel::Paused{*c.f0, *c.leg, c.window, c.stepped, now_};
    return c.paused;
}

// A left leg has one gap per 4 s cycle, a right leg two (0.70-0.80 s apart,
// then 3.2-3.3 s). Three gaps tell them apart for sure; this decides sooner
// when the audio itself rules a right leg out:
//  - two gaps one cycle (3.9-4.1 s) apart: a right leg's neighbours are
//    never that far apart (unless a gap was missed);
//  - one gap, with clean tone from kEarlyBeforeS before it (no R1 ahead of a
//    gap that would be an R2) to kEarlyAfterS after it (no R2 behind a gap
//    that would be an R1), both already searched.
// The guess is provisional: analyze_channel withdraws it if the next gaps
// do not fit a left leg.
bool Analyzer::early_left_leg(const Channel& c) const {
    if (!c.f0 || c.starts.empty() || c.starts.size() > 2) return false;
    if (c.starts.size() == 2)
        return one_cycle(c.starts[1] - c.starts[0]) && !near_bad_gap(c, c.starts[0]) && !near_bad_gap(c, c.starts[1]);
    if (near_bad_gap(c, c.starts.front())) return false;
    const double g = c.starts.front();
    const std::int64_t first = std::max(c.ring_base, c.signal_from < 0 ? c.ring_base : c.signal_from);
    if (audio_time(first) > g - kEarlyBeforeS) return false;            // joined too close to this gap
    if (audio_time(c.searched_until) < g + kEarlyAfterS) return false;  // an R2 would not be found yet
    auto sample = [&](double t) {
        return static_cast<std::int64_t>(std::llround((t - audio_time(0)) * fs_));
    };
    auto clean = [&](double t0, double t1) {
        const std::int64_t i0 = sample(t0), i1 = sample(t1);
        if (i0 < c.ring_base || i1 > audio_next_ || i1 <= i0) return false;
        const auto e = audio::tone_energy(std::span<const double>(c.ring.data() + (i0 - c.ring_base),
                                                                  static_cast<std::size_t>(i1 - i0)), fs_, *c.f0);
        return e.at_f0 >= kEarlyToneShare * e.total;
    };
    return clean(g - kEarlyBeforeS, g - 0.1) && clean(g + 0.45, g + kEarlyAfterS - 0.05);
}

void Analyzer::analyze_channel(int ci, bool final, bool allow_f0, ChannelOutput& out) {
    Channel& c = ch_[static_cast<std::size_t>(ci)];
    const std::int64_t avail = static_cast<std::int64_t>(c.ring.size());
    if (avail == 0) return;
    auto span_of = [&](std::int64_t from_abs, std::int64_t to_abs) {
        return std::span<const double>(c.ring.data() + (from_abs - c.ring_base),
                                       static_cast<std::size_t>(to_abs - from_abs));
    };

    // Family-gate timers watch for tone anywhere since the last call, so a
    // short burst between calls (BLITS idents are 600 ms) is not missed.
    {
        const std::int64_t from = std::max(c.ring_base, c.presence_checked);
        double p = 0;
        const auto scan = span_of(from, audio_next_);
        for (std::size_t k = 0; k < scan.size(); ++k) {
            const double a = std::abs(scan[k]);
            if (a >= kSilenceLevel && c.signal_from < 0) c.signal_from = from + static_cast<std::int64_t>(k);
            p = std::max(p, a);
        }
        if (p >= kSilenceLevel) {
            if (!c.tone_since) c.tone_since = audio_time(from);
            c.last_tone = now_;
        }
        c.presence_checked = audio_next_;
    }

    // Signal presence over the last second; not decided on less (right
    // after a reset the first packet can fall inside a gap).
    if (audio_next_ < fs_ && !final) return;
    const std::int64_t recent = std::max(c.ring_base, audio_next_ - fs_);
    double peak = 0;
    for (double v : span_of(recent, audio_next_)) peak = std::max(peak, std::abs(v));
    if (peak < kSilenceLevel) {
        // Only a VALID channel's loss is news: a BLITS or other non-VALID
        // tone goes silent every loop (it was ~50 events a minute).
        if (!c.silent && c.f0 && c.leg) out.events.push_back(Event{now_, fmt("ch%.0f: tone lost", ci + 1)});
        // The silent audio is dropped with the rest: the next f0 estimate
        // must see only the tone that comes back (see signal_from).
        auto ring = std::move(c.ring);  // reuse the allocation
        ring.clear();
        const bool mismatch = c.family_mismatch;
        const auto since = c.tone_since;
        const double last = c.last_tone;
        const auto paused = pause_of(c);
        c = Channel{};
        c.paused = paused;
        c.ring = std::move(ring);
        c.ring_base = audio_next_;
        c.presence_checked = audio_next_;
        if (now_ - last <= kToneMemoryS) {
            c.family_mismatch = mismatch;
            c.tone_since = since;
            c.last_tone = last;
        }
        c.searched_until = audio_next_;
        c.silent = true;
        return;
    }
    c.silent = false;

    // Broadband noise share of the last 2 s: E[(x[n] - x[n-1])^2] / 2 E[x^2]
    // is 1 for white noise and under 0.08 for tones up to 3 kHz, so it is
    // about the noise's share of the power. A channel that cannot find
    // its gaps under that much noise reads LOW_SNR, not "not VALID".
    if (audio_next_ - std::max(c.ring_base, c.signal_from < 0 ? c.ring_base : c.signal_from) >=
        static_cast<std::int64_t>(kF0CheckS * fs_)) {
        const auto w = span_of(audio_next_ - static_cast<std::int64_t>(kF0CheckS * fs_), audio_next_);
        double e = 0, d = 0;
        for (std::size_t i = 1; i < w.size(); ++i) {
            e += w[i] * w[i];
            d += (w[i] - w[i - 1]) * (w[i] - w[i - 1]);
        }
        c.noise_share = e > 0 ? d / (2.0 * e) : 0.0;
    }

    // The tone this channel had before a pause, back at the same f0:
    // resume where it left off.
    if (!c.leg && c.paused) {
        if (now_ - c.paused->at > kPauseMemoryS) {
            c.paused.reset();
        } else if (audio_next_ - std::max(c.ring_base, c.signal_from) >= static_cast<std::int64_t>(kF0CheckS * fs_)) {
            const auto e = audio::tone_energy(span_of(audio_next_ - static_cast<std::int64_t>(kF0CheckS * fs_), audio_next_), fs_, c.paused->f0);
            if (e.at_f0 >= kF0Share * e.total) {
                out.events.push_back(Event{now_, fmt("ch%.0f: tone back at %.0f Hz; resuming", ci + 1, c.paused->f0)});
                c.f0 = c.paused->f0;
                c.leg = c.paused->leg;
                c.leg_unsure = true;
                c.window = std::move(c.paused->window);
                c.stepped = c.paused->stepped;
                c.paused.reset();
                c.f0_job.reset();
                c.f0_power = 0;
                c.f0_incoherent = c.f0_unclassified = 0;
                c.family_mismatch = false;
                c.starts.clear();
                c.bad_gaps.clear();
                c.carriers.clear();
                c.searched_until = audio_next_ - static_cast<std::int64_t>(kF0CheckS * fs_);
                c.search_from = c.searched_until;
                c.tone_since = now_;
            }
        }
    }

    if (!c.f0) {
        const std::int64_t from = std::max({c.ring_base, c.signal_from < 0 ? c.ring_base : c.signal_from,
                                            audio_next_ - static_cast<std::int64_t>(f0_window_)});
        double f0 = 0;
        if (c.f0_job) {
            // From an earlier pass; checked below on the audio as it is now.
            if (!c.f0_job->done.load(std::memory_order_acquire)) return;
            if (audio_next_ - from < static_cast<std::int64_t>(kF0CheckS * fs_)) return;
            f0 = c.f0_job->f0_hz;
            c.f0_job.reset();
        } else {
            if (avail < static_cast<std::int64_t>(f0_window_) && !final) return;
            if (!allow_f0) return;  // budgeted per pass; see maybe_analyze
            if (audio_next_ - from < fs_ / 2) return;  // final flush with too little tone
            f0 = audio::estimate_frequency(span_of(from, audio_next_), fs_).f0_hz;
        }
        // Implausible, or not where the window's energy is (an estimate
        // across a change of tone): no f0, try again on later audio.
        bool ok = std::isfinite(f0) && f0 >= kMinF0Hz && f0 <= kMaxF0Hz;
        if (ok) {
            const auto e = audio::tone_energy(span_of(std::max(from, audio_next_ - static_cast<std::int64_t>(kF0CheckS * fs_)), audio_next_), fs_, f0);
            ok = e.at_f0 >= kF0Share * e.total;
        }
        if (!ok) {
            ++c.f0_failures;  // no tone segment (impulsive audio): try others first next time
            return;
        }
        c.f0 = f0;
        c.f0_incoherent = 0;
        c.searched_until = c.ring_base;  // search everything already buffered
        c.search_from = c.ring_base;
    }

    // An f0 on a channel with no VALID leg yet must keep most of the
    // energy too: a tone that changed (a router take, BLITS -> VALID)
    // before the channel classified would otherwise keep its old f0, find
    // no VALID gaps and read FAMILY_MISMATCH for good. Re-estimated from
    // the audio after the change.
    if (!c.leg && audio_next_ - std::max(c.ring_base, c.signal_from) >= static_cast<std::int64_t>(kF0CheckS * fs_)) {
        const auto e = audio::tone_energy(span_of(audio_next_ - static_cast<std::int64_t>(kF0CheckS * fs_), audio_next_), fs_, *c.f0);
        c.f0_unclassified = e.at_f0 < kF0Share * e.total ? c.f0_unclassified + 1 : 0;
        if (c.f0_unclassified >= 2) {
            c.f0.reset();
            c.f0_job.reset();
            c.f0_unclassified = 0;
            c.starts.clear();
            c.bad_gaps.clear();
            c.signal_from = audio_next_ - static_cast<std::int64_t>(kF0CheckS * fs_);
            return;
        }
    }

    // Has the tone changed under us? Only for a channel already classified
    // VALID: its energy must still be at f0 (see kF0Share, kF0Drop).
    if (c.leg && audio_next_ - c.ring_base >= static_cast<std::int64_t>(kF0CheckS * fs_)) {
        const auto w = span_of(audio_next_ - static_cast<std::int64_t>(kF0CheckS * fs_), audio_next_);
        const auto e = audio::tone_energy(w, fs_, *c.f0);
        if (!(c.f0_power > 0)) c.f0_power = e.at_f0;  // first check after classification
        const bool gone = e.at_f0 < kF0Share * e.total && e.at_f0 < kF0Drop * c.f0_power;
        c.f0_incoherent = gone ? c.f0_incoherent + 1 : 0;
        if (c.f0_incoherent >= 2) {
            out.events.push_back(Event{now_, fmt("ch%.0f: tone changed (%.0f Hz no longer present); re-acquiring", ci + 1, *c.f0)});
            // Drop the buffered audio too: it holds the old tone, and an f0
            // estimate across the change reads neither (1011.7 Hz for a
            // 1014 -> 1005 Hz take, then locked 0.085 ms off).
            const auto since = c.tone_since;
            const double last = c.last_tone;
            const auto paused = pause_of(c);
            c = Channel{};
            c.paused = paused;
            c.ring_base = audio_next_;
            c.presence_checked = audio_next_;
            c.searched_until = audio_next_;
            c.tone_since = since;
            c.last_tone = last;
            return;
        }
    }

    // Mono-sum diagnostic (spec 6.3): tone at f0 but no VALID leg yet, and
    // its drops are dips, not breaks.
    // A classified leg whose breaks have stopped while its tone goes on is
    // checked too: a pair summed downstream (or switched to a sum) only
    // dips to half level, which the gap search never sees.
    const bool breaks_stopped = c.leg && !c.starts.empty() && audio_time(audio_next_) - c.starts.back() > 1.5 * period();
    if ((!c.leg || breaks_stopped) && c.dip_run < kMonoDips && (now_ - c.mono_checked >= kMonoIntervalS &&
             audio_next_ - c.ring_base >= static_cast<std::int64_t>(kMonoWindowS * fs_))) {
        c.mono_checked = now_;
        const auto d = audio::gap_depths(span_of(audio_next_ - static_cast<std::int64_t>(kMonoWindowS * fs_), audio_next_), fs_, *c.f0);
        const bool mono = d.dips >= 2 && d.breaks == 0;
        if (mono && !c.mono_sum)
            out.events.push_back(Event{now_, fmt("ch%.0f: tone dips (%.1f dB) instead of breaking; legs look mono-summed", ci + 1, d.dip_db)});
        c.mono_sum = mono;
        if (mono && c.leg) {  // was a leg: now a sum
            c.leg.reset();
            c.window.clear();
            c.starts.clear();
        }
    }

    // Fit the gaps that have completed since the last search. The window
    // reaches back kSearchOverlapS so a gap straddling the previous search's
    // end is found whole now.
    const std::int64_t from = std::max(c.ring_base, c.searched_until - static_cast<std::int64_t>(kSearchOverlapS * fs_));
    if (audio_next_ - from >= static_cast<std::int64_t>(kMinSearchS * fs_) || final) {
        const double t_from = audio_time(from);
        const std::int64_t pre = static_cast<std::int64_t>(kGapLeadInS * fs_);
        for (const auto& gap : audio::fitted_gaps(span_of(from, audio_next_), fs_, *c.f0)) {
            const double s = gap.start_s;
            const double t = t_from + s;
            auto reject = [&] {
                const bool known = std::any_of(c.starts.begin(), c.starts.end(), [&](double x) { return std::abs(x - t) < kGapNominalS; }) ||
                                   std::any_of(c.bad_gaps.begin(), c.bad_gaps.end(), [&](double x) { return std::abs(x - t) < kDedupS; });
                if (!known) c.bad_gaps.insert(std::upper_bound(c.bad_gaps.begin(), c.bad_gaps.end(), t), t);
                return !known;
            };
            // Sound the card left out is a break too: no gap of the tone's,
            // unless it hides one or one of its edges.
            const double ends = t + gap.length_s;
            if (missing_.touches(t - kMissingNearS, t + kMissingNearS) || missing_.touches(ends - kMissingNearS, ends + kMissingNearS)) {
                if (gap.length_s > kMissingAloneS) reject();
                continue;
            }
            if (gap.length_s > kMaxGapS) {
                reject();
                continue;
            }
            // Tone at f0 right before the gap, or it is not a VALID gap
            // (a dip between words of a voice ident, say).
            const std::int64_t at = from + static_cast<std::int64_t>(s * fs_);
            if (at - pre >= c.ring_base) {
                const auto e = audio::tone_energy(span_of(at - pre, at), fs_, *c.f0);
                if (e.at_f0 < kGapToneShare * e.total) {
                    reject();
                    continue;
                }
            }
            // Not this channel's gap length (see kGapLengthTolS). A dip that
            // does not break is judged by its depth instead, below.
            if (gap.floor <= kDipFloor && std::abs(gap.length_s - c.gap_length) > kGapLengthTolS) {
                if (!reject()) continue;
                if (std::abs(gap.length_s - kGapNominalS) > kGapNominalTolS) {
                    c.bad_lengths.clear();
                    continue;
                }
                c.bad_lengths.push_back(gap.length_s);
                while (c.bad_lengths.size() > kGapLearn) c.bad_lengths.pop_front();
                const auto [lo, hi] = std::minmax_element(c.bad_lengths.begin(), c.bad_lengths.end());
                if (c.bad_lengths.size() == kGapLearn && *hi - *lo <= kGapLengthTolS) {
                    c.gap_length = dsp::median(std::vector<double>(c.bad_lengths.begin(), c.bad_lengths.end()));
                    c.bad_lengths.clear();
                    out.events.push_back(Event{now_, fmt("ch%.0f: this channel's gaps are %.1f ms long (375 nominal)", ci + 1, c.gap_length * 1e3)});
                }
                continue;
            }
            const bool dup = std::any_of(c.starts.begin(), c.starts.end(),
                                         [&](double x) { return std::abs(x - t) < kDedupS; });
            if (dup) continue;
            c.bad_lengths.clear();
            c.starts.insert(std::upper_bound(c.starts.begin(), c.starts.end(), t), t);
            // A dip that only just crosses half level is a mono-summed
            // pair's (one leg still sounding), not a VALID break.
            c.dip_run = gap.floor > kDipFloor ? c.dip_run + 1 : 0;
        }
        while (c.starts.size() > kKeepStarts) c.starts.pop_front();
        while (!c.bad_gaps.empty() && c.bad_gaps.front() < audio_time(audio_next_) - kBadGapMemoryS) c.bad_gaps.pop_front();
        c.searched_until = audio_next_;
    }

    // Every recent gap only a dip: the legs are summed (spec 6.3). No leg,
    // no reading: either leg's timing is ambiguous in a sum.
    if (c.dip_run >= kMonoDips) {
        if (!c.mono_sum)
            out.events.push_back(Event{now_, fmt("ch%.0f: tone dips instead of breaking; legs look mono-summed", ci + 1)});
        c.mono_sum = true;
        c.leg.reset();
        c.window.clear();
        c.tone_since = now_;  // VALID tone, summed: not another family
        return;
    }
    if (c.leg) c.mono_sum = false;

    // Leg classification needs three starts (two spacings), as the batch
    // reference; until then the channel is acquiring.
    // A channel resumed after a pause remembers its leg; the gaps since
    // then must bear it out first (leg_unsure, below).
    // A jump in the tone's timing (a switcher cut between VALID sources, an
    // audio breakaway): gaps from before and after it do not fit one leg's
    // grid, and together they read "not VALID-shaped" until the old ones
    // age out of c.starts (32 s on a left leg). On a classified channel the
    // newest gaps that fit each other win; a newest gap that fits none of
    // the others waits for the next one (a glitch, or the first gap after
    // a jump).
    bool hold_newest = false;
    // A provisional left leg (see early_left_leg) is confirmed or withdrawn
    // by the gaps that follow, before anything else is trusted: until
    // three starts agree it has no grid to fit them to.
    if (c.leg_provisional) {
        bool withdraw = false;
        if (c.starts.size() == 2) {
            withdraw = !one_cycle(c.starts[1] - c.starts[0]);
        } else if (c.starts.size() >= 3) {
            if (classify_leg(c.starts, c.bad_gaps, period()).leg == audio::Leg::Left) c.leg_provisional = false;  // confirmed
            else withdraw = true;
        }
        if (withdraw) {
            out.events.push_back(Event{now_, fmt("ch%.0f: early left-leg guess was wrong; reading withdrawn, acquiring", ci + 1)});
            c.leg.reset();
            c.leg_provisional = false;
            c.window.clear();
            c.stepped = false;
            c.instant.reset();
            c.n_total = 0;
            c.last_reported = -1e300;
            c.last_carrier = -1e300;
            c.carriers.clear();
            c.video_missing = false;
        }
    }
    // Which side is it? A left leg has no gap 0.75 s from another; a right
    // leg has no gap that stands alone. Checked on a channel resumed after
    // a pause before anything is read, and watched from then on: the two
    // sides of a pair share a tone, so a swap shows in nothing else.
    if (c.leg && !c.leg_provisional && !c.starts.empty()) {
        const double per = period();
        const double newest = c.starts.back();
        auto take_leg = [&](audio::Leg leg, double from_t) {
            out.events.push_back(Event{now_, fmt(leg == audio::Leg::Right ? "ch%.0f: gaps are a right leg's, was left; re-acquiring"
                                                                          : "ch%.0f: gaps are a left leg's, was right; re-acquiring", ci + 1)});
            c.leg = leg;
            c.leg_unsure = false;
            c.window.clear();
            c.stepped = false;
            c.instant.reset();
            c.carriers.clear();
            c.last_pair = -1e300;
            while (c.starts.front() < from_t) c.starts.pop_front();
        };
        const bool pair = c.starts.size() >= 2 && is_right_pair(newest - c.starts[c.starts.size() - 2]);
        if (*c.leg == audio::Leg::Left) {
            if (pair && newest != c.last_pair) {
                const double r1 = c.starts[c.starts.size() - 2];
                // One gap of the pair on the grid of most gaps before it: the
                // other may be a dropout of a gap's length, so nothing is
                // read from the two until another gap, or a second pair.
                std::size_t on_grid = 0;
                for (std::size_t i = 0; i + 2 < c.starts.size(); ++i)
                    on_grid += whole_periods(r1 - c.starts[i], per) || whole_periods(newest - c.starts[i], per);
                if (2 * on_grid <= c.starts.size() - 2 || newest - c.last_pair < 1.2 * per) take_leg(audio::Leg::Right, r1);
                else c.last_pair = newest;
            } else if (c.leg_unsure) {
                for (const double g : c.starts) if (lone_gap(c, g)) c.leg_unsure = false;
                if (c.starts.size() >= 2 && one_cycle(newest - c.starts[c.starts.size() - 2]) &&
                    !near_bad_gap(c, newest) && !near_bad_gap(c, c.starts[c.starts.size() - 2]))
                    c.leg_unsure = false;
            }
        } else if (pair) {
            c.leg_unsure = false;
        } else if (c.starts.size() >= 2 && one_cycle(newest - c.starts[c.starts.size() - 2]) && lone_gap(c, newest) &&
                   lone_gap(c, c.starts[c.starts.size() - 2])) {
            take_leg(audio::Leg::Left, c.starts[c.starts.size() - 2]);
        } else if (c.leg_unsure && lone_gap(c, newest)) {
            take_leg(audio::Leg::Left, newest);
        }
        if (c.leg_unsure || newest == c.last_pair) return;
    }
    if (c.leg && !c.leg_provisional && c.starts.size() >= 2) {
        const double per = period();
        const bool right = *c.leg == audio::Leg::Right;
        auto fits = [&](double a, double b) {
            return whole_periods(b - a, per) ||
                   (right && (whole_periods(b - a - kRightIntraS, per, kRightIntraTolS) ||
                              whole_periods(b - a + kRightIntraS, per, kRightIntraTolS)));
        };
        const double newest = c.starts.back();
        std::size_t fit = 0;
        for (double t : c.starts) fit += fits(t, newest);
        if (fit >= 2 || c.starts.size() < 2) c.strays = 0;
        if (fit < c.starts.size()) {
            if (fit >= 2) {
                const std::size_t dropped = c.starts.size() - fit;
                c.starts.erase(std::remove_if(c.starts.begin(), c.starts.end(), [&](double t) { return !fits(t, newest); }),
                               c.starts.end());
                if (dropped >= 2)
                    out.events.push_back(Event{now_, fmt("ch%.0f: tone timing jumped; %.0f earlier gaps dropped", ci + 1, double(dropped))});
                const double from_t = c.starts.front() - kVideoSettleS;
                while (!c.carriers.empty() && c.carriers.front().edge < from_t) c.carriers.pop_front();
            } else {
                hold_newest = true;
                if (newest != c.last_stray) ++c.strays;
                c.last_stray = newest;
            }
        }
        // Gap after gap that fits no other: the tone is no longer VALID's.
        if (c.strays >= kMaxStrays) {
            if (!c.family_mismatch)
                out.events.push_back(Event{now_, fmt("ch%.0f: tone is not VALID-shaped (family mismatch)", ci + 1)});
            c.family_mismatch = true;
            c.leg.reset();
            c.window.clear();
            c.strays = 0;
            return;
        }
    }
    if (!c.leg && !c.family_mismatch && !c.mono_sum && early_left_leg(c)) {
        out.events.push_back(Event{now_, c.starts.size() == 1
                                             ? fmt("ch%.0f: left leg identified early from one gap (provisional)", ci + 1)
                                             : fmt("ch%.0f: left leg identified early from two gaps (provisional)", ci + 1)});
        c.leg = audio::Leg::Left;
        c.leg_provisional = true;
    }
    if (!c.leg) {
        // Three gaps (two spacings) that agree, whatever else is among them.
        const LegFit f = classify_leg(c.starts, c.bad_gaps, period());
        if (f.leg == audio::Leg::Left) {
            int clean = 0;
            for (double t : f.members)
                clean += !near_bad_gap(c, t) && std::none_of(c.starts.begin(), c.starts.end(), [&](double x) { return is_right_pair(std::abs(x - t)); });
            if (clean < 2) return;  // a right leg's other gap may be hidden
        }
        if (f.leg == audio::Leg::None) {
            if (f.seen >= 4 ? 2 * f.members.size() <= f.seen : c.starts.size() >= 3 && f.members.size() < 2) {
                if (!c.family_mismatch)
                    out.events.push_back(Event{now_, fmt("ch%.0f: tone is not VALID-shaped (family mismatch)", ci + 1)});
                c.family_mismatch = true;
                c.window.clear();
            }
            return;
        }
        c.leg = f.leg;
        c.starts.assign(f.members.begin(), f.members.end());
    }
    audio::ChannelEpochs ep;
    ep.leg = *c.leg;
    ep.epochs_s = leg_epochs(std::vector<double>(c.starts.begin(), c.starts.end() - (hold_newest ? 1 : 0)), *c.leg, period(),
                             static_cast<double>(cfg_.profile.left_gate_lead_samples) / fs_);
    if (ep.epochs_s.empty()) return;
    if (c.family_mismatch) {
        out.events.push_back(Event{now_, fmt("ch%.0f: VALID tone found; acquiring", ci + 1)});
        c.family_mismatch = false;
    }
    // VALID-shaped gaps are VALID evidence from the audio alone: restart
    // the no-VALID timer here, not only on a paired measurement, or a lost
    // picture would read as "tone of another family" after kNoValidS.
    c.tone_since = now_;

    const double per = period();
    const double half = per / 2.0;

    // Carrier phase at each new epoch (coherence and polarity). Needs only
    // audio: the fit window must be buffered on both sides of the epoch.
    const double ring_t0 = audio_time(c.ring_base);
    const double ring_t1 = audio_time(audio_next_);
    for (double a : ep.epochs_s) {
        if (a <= c.last_carrier + half) continue;
        if (a + kCarrierHalfWindowS > ring_t1) break;
        c.last_carrier = a;
        if (a - kCarrierHalfWindowS < ring_t0) continue;
        const auto ce = audio::carrier_epoch(c.ring, fs_, *c.f0, a - ring_t0, kCarrierHalfWindowS);
        if (!ce || ce->fit_rms > 0.1 * ce->amplitude) {
            ++c.carrier_rejects;
            continue;
        }
        c.carrier_rejects = 0;
        c.carriers.push_back({ring_t0 + ce->t_s, a, ce->inverted, ce->residual_deg, ce->amplitude});
        while (c.carriers.size() > kCoherenceCycles) c.carriers.pop_front();
    }
    std::optional<double> refit;
    if (c.f0_job && c.f0_job->done.load(std::memory_order_acquire)) {
        refit = c.f0_job->f0_hz;
        c.f0_job.reset();
        c.carrier_rejects = 0;
    } else if (!c.f0_job && c.carrier_rejects >= kF0RefitRejects &&
               audio_next_ - c.ring_base >= static_cast<std::int64_t>(f0_window_)) {
        c.carrier_rejects = 0;
        const auto w = span_of(audio_next_ - static_cast<std::int64_t>(f0_window_), audio_next_);
        if (f0_pool_ && !final) c.f0_job = f0_pool_->submit(std::vector<double>(w.begin(), w.end()), fs_);
        else refit = audio::estimate_frequency(w, fs_).f0_hz;
    }
    if (refit) {
        const double f0 = *refit;
        bool ok = std::isfinite(f0) && f0 >= kMinF0Hz && f0 <= kMaxF0Hz && std::abs(f0 - *c.f0) > 0.01 &&
                  std::abs(f0 - *c.f0) < 0.01 * *c.f0;  // a refinement, not a new tone
        if (ok) {
            const auto e = audio::tone_energy(span_of(audio_next_ - static_cast<std::int64_t>(kF0CheckS * fs_), audio_next_), fs_, f0);
            ok = e.at_f0 >= kF0Share * e.total;
        }
        if (ok) {
            out.events.push_back(Event{now_, fmt("ch%.0f: tone frequency re-measured, %.3f -> %.3f Hz", ci + 1, *c.f0, f0)});
            c.f0 = f0;
            c.f0_power = 0;  // re-baselined at the next tone check
            c.carriers.clear();
        }
    }
    const double video_latest = video_.empty() ? -1e300 : video_.back().t;
    for (double a : ep.epochs_s) {
        if (a <= c.last_reported + half) continue;
        // Pair as soon as the matching video epoch is frozen. Video epochs
        // are a period apart, so one frozen within kEarlyPairFraction of a
        // period is the only candidate: any other is at least
        // (1 - kEarlyPairFraction) away. Otherwise (a large offset, or the
        // picture has lost its clock) wait until every video epoch in the
        // pairing range is frozen.
        // Never across a picture cut: the sound after it goes with the
        // picture after it, and an epoch from before belongs to the other.
        const auto usable = [&](double e) { return (a < video_cut_) == (e < video_cut_); };
        const bool early = std::any_of(paired_video_.begin(), paired_video_.end(),
                                       [&](double e) { return usable(e) && std::abs(a - e) < kEarlyPairFraction * per; });
        if (!final && !early && video_latest < a + half + kVideoSettleS) break;
        c.last_reported = a;
        // Its gap was cut into: neither picture's (see kCutMarkBeforeS).
        if (a > video_cut_ - kCutMarkBeforeS && a < video_cut_ + kCutMarkAfterS) continue;
        // An audio epoch with no video epoch to pair: the picture has lost
        // its clock (or not found it yet). Shown as NO_VIDEO_EVENT until a
        // cycle pairs again, so an old reading is not shown as LOCKED.
        // At end of stream the last cycle can outrun the video: that is not
        // a missing event.
        const bool covered = video_latest >= a + half;
        double v = 1e300;
        for (double e : paired_video_) if (usable(e) && std::abs(a - e) < std::abs(a - v)) v = e;
        if (std::abs(a - v) > half) { c.video_missing = c.video_missing || covered; continue; }
        c.video_missing = false;
        c.last_measured = now_;
        const double delta = (a - v) * 1000.0;

        const std::optional<double> before = c.window.empty() ? std::nullopt : std::optional(dsp::median(std::vector<double>(c.window.begin(), c.window.end())));
        filter_push(c.window, c.stepped, delta, ci, a, out.events);
        if (c.window.size() == 1) c.doubted = before && std::abs(delta - *before) > kCutDoubtMs && a - video_cut_ < kCutDoubtS;
        if (c.window.size() >= 3) c.stepped = false;
        c.tone_since = now_;  // a VALID measurement: restart the no-VALID timer
        c.instant = delta;
        ++c.n_total;

        Measurement m;
        m.channel = ci + 1;
        m.audio_epoch_s = a;
        m.video_epoch_s = v;
        m.delta_ms = delta;
        m.headline_ms = dsp::median(std::vector<double>(c.window.begin(), c.window.end()));
        m.status = locked(c.window, c.stepped && !(c.doubted && c.window.size() < 2)) ? analysis::Status::Locked : analysis::Status::Acquiring;
        if (std::abs(m.headline_ms) > 0.8 * half * 1000.0) m.status = analysis::Status::RangeWarning;
        out.measurements.push_back(m);
    }
}

Snapshot Analyzer::snapshot() const {
    Snapshot s;
    s.state = state_;
    s.format = cfg_.format.describe();
    s.profile_name = cfg_.profile.name;
    s.profile_problems = check_.problems;
    s.profile_overridden = !check_.ok && cfg_.allow_profile_mismatch;
    if (state_ == State::Running) s.cycle_period_s = period();
    s.event_angle_deg = event_angle_;
    s.event_angle_source = event_angle_source_;
    s.video_method = video_method_;
    s.hand_fit_rms_deg = hand_rms_;
    s.geometry = geom_;
    s.band = band_;
    if (ring_ && state_ == State::Running) {
        s.ring_turn = ring_->turn + 1;
        s.ring_phase_s = (ring_->turn + ring_->hand_deg / 360.0) * period();
        s.ring_score = ring_->score;
    }
    s.stream_time_s = now_;
    s.discontinuities = discontinuities_;
    s.blits = blits_.results();
    const double half = period() / 2.0;
    // Frames have stopped while audio continues.
    const bool video_stalled = state_ == State::Running && last_frame_t_ && now_ - *last_frame_t_ > kStreamStallS;
    for (std::size_t i = 0; i < ch_.size(); ++i) {
        const Channel& c = ch_[i];
        ChannelView v;
        v.channel = static_cast<int>(i) + 1;
        v.leg = c.leg.value_or(audio::Leg::None);
        v.f0_hz = c.f0;
        v.n_window = static_cast<int>(c.window.size());
        v.n_total = c.n_total;
        v.instant_ms = c.instant;
        if (!c.window.empty()) {
            const std::vector<double> w(c.window.begin(), c.window.end());
            v.headline_ms = dsp::median(w);
            v.min_ms = *std::min_element(w.begin(), w.end());
            v.max_ms = *std::max_element(w.begin(), w.end());
            double mean = 0, var = 0;
            for (double x : w) mean += x;
            mean /= w.size();
            for (double x : w) var += (x - mean) * (x - mean);
            v.std_ms = std::sqrt(var / w.size());
        }
        if (state_ != State::Running) v.status = analysis::Status::Acquiring;
        else if (c.mono_sum && !c.silent) v.status = analysis::Status::MonoSumSuspect;
        else if (c.family_mismatch ||
                 (c.tone_since && now_ - *c.tone_since > kNoValidS))
            v.status = analysis::Status::FamilyMismatch;
        else if (c.silent) v.status = analysis::Status::NoTone;
        else if ((c.leg && c.video_missing) || (video_epochs_.empty() && !video_.empty() && video_.size() >= 60) ||
                 (c.leg && video_stalled))
            v.status = analysis::Status::NoVideoEvent;
        else if (!c.window.empty() && now_ - c.last_measured > kStaleCycles * period())
            v.status = analysis::Status::Acquiring;  // no new cycle for a while: the window is old
        else if (locked(c.window, c.stepped && !(c.doubted && c.window.size() < 2))) v.status = analysis::Status::Locked;
        else v.status = analysis::Status::Acquiring;
        if (v.headline_ms && std::abs(*v.headline_ms) > 0.8 * half * 1000.0) v.status = analysis::Status::RangeWarning;
        if (v.status == analysis::Status::FamilyMismatch && !c.leg && c.noise_share > kNoisyShare)
            v.status = analysis::Status::LowSnr;
        if (c.leg) v.family = "VALID";
        // Tone level: the carrier fit's amplitude is the tone's true peak.
        if (c.leg && !c.silent && !c.carriers.empty()) {
            std::vector<double> db;
            for (const auto& k : c.carriers)
                if (k.amplitude > 0) db.push_back(20.0 * std::log10(k.amplitude));
            if (!db.empty()) v.level_dbfs = dsp::median(db);
        }
        // A BLITS channel: roles and level from the BLITS reader; timed on
        // the BLITS sequence when it has paired recently.
        const blits::ChannelResult* br = i < s.blits.size() ? &s.blits[i] : nullptr;
        if (!c.leg && br && (br->set || !br->family.empty())) {
            v.family = "BLITS";
            v.level_dbfs = br->level_dbfs;
            const BlitsTiming& b = i < bt_.size() ? bt_[i] : BlitsTiming{};
            const double seq = blits::kRingTurns * period();
            if (state_ == State::Running && !b.window.empty() && now_ - b.last_measured < kBlitsStaleSeqs * seq) {
                const std::vector<double> w(b.window.begin(), b.window.end());
                v.headline_ms = dsp::median(w);
                v.instant_ms = b.instant;
                v.min_ms = *std::min_element(w.begin(), w.end());
                v.max_ms = *std::max_element(w.begin(), w.end());
                double mean = 0, var = 0;
                for (double x : w) mean += x;
                mean /= w.size();
                for (double x : w) var += (x - mean) * (x - mean);
                v.std_ms = std::sqrt(var / w.size());
                v.n_window = static_cast<int>(w.size());
                v.n_total = b.n_total;
                v.status = b.video_missing || video_stalled ? analysis::Status::NoVideoEvent
                         : w.size() >= kBlitsLockCycles || b.stepped ? analysis::Status::Locked
                                                                     : analysis::Status::Acquiring;
                if (std::abs(*v.headline_ms) > 0.8 * (ring_seq_ ? seq : period()) / 2.0 * 1000.0)
                    v.status = analysis::Status::RangeWarning;
            }
        }
        s.channels.push_back(v);
    }
    coherence(s);
    return s;
}

bool Analyzer::carrier_usable(std::size_t i) const {
    const Channel& c = ch_[i];
    if (c.silent || c.carriers.empty()) return false;
    // A carrier fit needs 1.5 s of tone after its epoch, so the newest one
    // always lags; older than this the channel has stopped giving them.
    return now_ - c.carriers.back().edge < kStaleCycles * period();
}

std::optional<double> Analyzer::tone_diff(std::size_t a, std::size_t b) const {
    if (a == b) return 0.0;
    // The gate edge picks the cycle: a's carrier is compared with b's from
    // the cycle whose edge is nearest, within half a period (the ms
    // column's own range). The carrier zeros then give the difference to a
    // small fraction of a sample, whatever the size of the delay.
    const double half = period() / 2.0;
    std::vector<double> d;
    for (const auto& ka : ch_[a].carriers) {
        const Channel::Carrier* best = nullptr;
        double bd = half;
        for (const auto& kb : ch_[b].carriers) {
            const double e = std::abs(ka.edge - kb.edge);
            if (e < bd) { bd = e; best = &kb; }
        }
        if (best) d.push_back((ka.t - best->t) * fs_);
    }
    if (d.empty()) return std::nullopt;
    return dsp::median(std::move(d));
}

std::optional<double> Analyzer::ref_deviation(std::size_t ref, int* compared) const {
    // Channels 1-6, or every measuring channel when fewer than 3 of those
    // measure. The reference counts itself.
    std::vector<std::size_t> group, all;
    for (std::size_t i = 0; i < ch_.size(); ++i) {
        if (!carrier_usable(i)) continue;
        all.push_back(i);
        if (i < static_cast<std::size_t>(kCoherenceRefPreferred)) group.push_back(i);
    }
    if (group.size() < 3) group = all;
    std::vector<double> d;
    for (std::size_t g : group)
        if (const auto v = tone_diff(g, ref)) d.push_back(*v);
    if (compared) *compared = static_cast<int>(d.size());
    if (d.size() < 3) return std::nullopt;
    return -dsp::median(std::move(d));  // ref minus the group's median
}

void Analyzer::set_coherence_ref(std::optional<int> channel) {
    if (channel && (*channel < 1 || *channel > static_cast<int>(ch_.size())))
        throw std::invalid_argument("coherence reference channel out of range");
    ref_pin_ = channel ? std::optional<int>(*channel - 1) : std::nullopt;
    ref_bad_since_ = ref_home_since_ = NAN;
    emit(now_, channel ? fmt("coherence reference set to ch%.0f by the operator", double(*channel))
                       : std::string("coherence reference set to automatic"));
    update_coherence_ref();
}

void Analyzer::update_coherence_ref() {
    // Default channel 1, kept within 1-6 (the 5.1 programme), checked each
    // pass against the median of 1-6. An automatic reference that stays
    // off the median moves to the first good channel in 1-6; it comes back
    // to the lowest measuring one in 1-6 (channel 1 normally) once that is
    // good again. Holding each move for kCoherenceRefHoldCycles stops it
    // hopping. With none of 1-6 measuring, the same rules run over
    // channels 7 and up (a marked fallback). An operator's reference never
    // moves (the snapshot warns instead).
    std::vector<std::size_t> usable, prog;
    for (std::size_t i = 0; i < ch_.size(); ++i) {
        if (!carrier_usable(i)) continue;
        usable.push_back(i);
        if (i < static_cast<std::size_t>(kCoherenceRefPreferred)) prog.push_back(i);
    }
    if (usable.empty()) {
        ref_auto_ = -1;
        ref_bad_since_ = ref_home_since_ = NAN;
        return;
    }
    const std::vector<std::size_t>& cand = prog.empty() ? usable : prog;
    const double hold = kCoherenceRefHoldCycles * period();
    auto move_to = [&](std::size_t to, const std::string& why) {
        // Channels come up one by one after a start: moves while the first
        // choice settles are not news.
        if (ref_auto_ >= 0 && now_ - ref_since_ >= hold)
            emit(now_, fmt("coherence reference ch%.0f -> ", ref_auto_ + 1.0) + fmt("ch%.0f", to + 1.0) + " (" + why + ")");
        if (ref_auto_ < 0) ref_since_ = now_;
        else if (now_ - ref_since_ >= hold) ref_since_ = now_;
        ref_auto_ = static_cast<int>(to);
        ref_bad_since_ = ref_home_since_ = NAN;
    };
    auto good = [&](std::size_t i, double tol) {
        const auto d = ref_deviation(i, nullptr);
        return !d || std::abs(*d) <= tol;  // unverifiable counts as good
    };
    auto first_good = [&](std::optional<std::size_t> skip) -> std::optional<std::size_t> {
        for (std::size_t i : cand)
            if (i != skip && good(i, kCoherenceRefToleranceSamples)) return i;
        return std::nullopt;
    };
    const bool current_ok = ref_auto_ >= 0 && std::find(cand.begin(), cand.end(), std::size_t(ref_auto_)) != cand.end();
    if (!current_ok) {
        // First choice, the reference stopped measuring, or a fallback
        // while 1-6 measure again (or the reverse): choose at once.
        const std::size_t pick = first_good(std::nullopt).value_or(cand.front());
        move_to(pick, prog.empty() ? "none of ch1-6 measures"
                      : ref_auto_ >= kCoherenceRefPreferred ? "ch1-6 measure again" : "reference stopped measuring");
        return;
    }
    const std::size_t cur = static_cast<std::size_t>(ref_auto_);
    if (!good(cur, kCoherenceRefToleranceSamples)) {
        if (std::isnan(ref_bad_since_)) ref_bad_since_ = now_;
        if (now_ - ref_bad_since_ >= hold)
            if (const auto to = first_good(cur)) {
                const auto d = ref_deviation(cur, nullptr);
                move_to(*to, fmt("ch%.0f", cur + 1.0) + fmt(" is %+.2f samples off the median", d.value_or(0)));
                return;
            }
    } else {
        ref_bad_since_ = NAN;
    }
    const std::size_t home = cand.front();
    if (home != cur && ref_deviation(home, nullptr) && good(home, 0.5 * kCoherenceRefToleranceSamples)) {
        if (std::isnan(ref_home_since_)) ref_home_since_ = now_;
        // While the first choice settles, the preferred channel takes over
        // as soon as it is seen to be good.
        if (now_ - ref_home_since_ >= hold || now_ - ref_since_ < hold)
            move_to(home, fmt("ch%.0f is good again", home + 1.0));
    } else {
        ref_home_since_ = NAN;
    }
}

void Analyzer::coherence(Snapshot& s) const {
    // Coherence is each channel's tone timing against the reference channel
    // in samples (Jack, Dec 15; commercial generator's manual: relative delay between
    // stems in samples, reference 0.00). Polarity and the carrier-minus-
    // edge diagnostic are per channel.
    for (std::size_t i = 0; i < ch_.size(); ++i) {
        const Channel& c = ch_[i];
        if (c.silent || c.carriers.empty()) continue;
        std::vector<double> edge, res;
        int inv = 0;
        for (const auto& k : c.carriers) {
            edge.push_back((k.t - k.edge) * fs_);
            res.push_back(k.residual_deg);
            inv += k.inverted ? 1 : -1;
        }
        auto& v = s.channels[i];
        v.inverted = inv > 0;
        v.carrier_minus_edge_samples = dsp::median(edge);
        v.carrier_residual_deg = dsp::median(res);
    }
    CoherenceRef& r = s.coherence_ref;
    std::optional<std::size_t> ref;
    const bool pin_ok = ref_pin_ && carrier_usable(static_cast<std::size_t>(*ref_pin_));
    if (pin_ok) ref = static_cast<std::size_t>(*ref_pin_);
    else if (ref_auto_ >= 0 && carrier_usable(static_cast<std::size_t>(ref_auto_))) ref = static_cast<std::size_t>(ref_auto_);
    if (ref_pin_ && !pin_ok)
        r.warning = fmt("Ref ch%.0f (chosen) has no tone reading", *ref_pin_ + 1.0) +
                    (ref ? fmt("; measuring against ch%.0f meanwhile", *ref + 1.0) : std::string());
    if (!ref) return;
    r.channel = static_cast<int>(*ref) + 1;
    r.pinned = pin_ok;
    r.fallback = !pin_ok && *ref >= static_cast<std::size_t>(kCoherenceRefPreferred);
    r.deviation_samples = ref_deviation(*ref, &r.compared);
    r.flagged = r.deviation_samples && std::abs(*r.deviation_samples) > kCoherenceRefToleranceSamples;
    auto add = [&](const std::string& w) { r.warning += (r.warning.empty() ? "" : "; ") + w; };
    if (r.fallback) add("none of ch1-6 measures: reference is ch" + std::to_string(*r.channel));
    if (r.flagged)
        add(fmt("Ref ch%.0f", double(*r.channel)) + fmt(" is %+.2f samples off the median", *r.deviation_samples) +
            (r.pinned ? std::string(" (kept: chosen by the operator)") : std::string()));
    else if (r.compared == 2)
        add("only 2 channels measure: the reference can't be checked");
    for (std::size_t i = 0; i < ch_.size(); ++i)
        if (carrier_usable(i)) s.channels[i].coherence_samples = tone_diff(i, *ref);
}

std::vector<Measurement> Analyzer::take_measurements() {
    std::vector<Measurement> out;
    out.swap(measurements_);
    return out;
}

std::vector<Event> Analyzer::take_events() {
    std::vector<Event> out;
    out.swap(events_);
    return out;
}

}  // namespace valid::live
