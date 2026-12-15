#include "valid/analysis.hpp"

#include "valid/dsp.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace valid::analysis {

const char* status_name(Status s) {
    switch (s) {
        case Status::Locked: return "LOCKED";
        case Status::Acquiring: return "ACQUIRING";
        case Status::NoTone: return "NO_TONE";
        case Status::NoVideoEvent: return "NO_VIDEO_EVENT";
        case Status::RangeWarning: return "RANGE_WARNING";
        case Status::FamilyMismatch: return "FAMILY_MISMATCH";
        case Status::MonoSumSuspect: return "MONO_SUM_SUSPECT";
        case Status::LowSnr: return "LOW_SNR";
    }
    return "?";
}

Result analyze(const Features& feats, const Profile& profile, Method method) {
    Result res;

    res.flashes = video::detect_flashes(feats.flash_metric);
    for (const auto& e : res.flashes) res.flash_epochs_s.push_back(e.vertex_frame / feats.fps);

    // Period first: the event-angle calibration and the epoch fit are both
    // constrained by it, and they must agree.
    if (res.flash_epochs_s.size() > 1) {
        std::vector<double> d;
        for (std::size_t i = 1; i < res.flash_epochs_s.size(); ++i)
            d.push_back(res.flash_epochs_s[i] - res.flash_epochs_s[i - 1]);
        res.cycle_period_s = dsp::median(d);
    }

    res.event_angle_deg = profile.event_hand_angle_deg;
    res.event_angle_source = res.event_angle_deg ? "profile" : "none";
    if (res.event_angle_deg) {
        // A rotated picture moves the hand's event angle by the rotation
        // (11 ms per degree) but not the flash: past 0.25 deg, learn the
        // angle from the flash instead, snapping quarter turns to the
        // profile's angle turned exactly (as live::Analyzer does).
        if (auto learned = video::calibrate_event_angle(feats.polar, feats.fps, res.flash_epochs_s,
                                                        res.cycle_period_s, profile.hand_model)) {
            const double prof = *res.event_angle_deg;
            const double off = video::wrap_deg(*learned - prof);
            if (std::abs(off) > 0.25) {
                const double turn = 90.0 * std::round(off / 90.0);
                if (turn != 0.0 && std::abs(video::wrap_deg(off - turn)) < 0.5)
                    learned = video::wrap_deg(prof + turn);
                res.event_angle_deg = learned;
                res.event_angle_source = "calibrated from flash";
            }
        }
    } else {
        res.event_angle_deg = video::calibrate_event_angle(feats.polar, feats.fps,
                                                           res.flash_epochs_s, res.cycle_period_s,
                                                           profile.hand_model);
        if (res.event_angle_deg) {
            res.event_angle_source = "calibrated from flash";
            res.warnings.push_back(
                "Event hand angle derived from this source, not supplied by a profile. "
                "The reading is ~10x more sensitive to non-linear plant video processing "
                "(gamma, contrast). Supply a profile.");
        }
    }

    const auto hand = video::hand_epochs_from_polar(feats.polar, feats.fps,
                                                    res.event_angle_deg.value_or(-90.0),
                                                    res.cycle_period_s, profile.hand_model);
    res.hand_rate_deg_per_frame = hand.rate_deg_per_frame;
    res.hand_eccentricity_deg = hand.eccentricity_deg;
    res.hand_fit_rms_deg = hand.rms_deg;
    if (!res.cycle_period_s && hand.epochs_s.size() > 1) {
        std::vector<double> d;
        for (std::size_t i = 1; i < hand.epochs_s.size(); ++i) d.push_back(hand.epochs_s[i] - hand.epochs_s[i - 1]);
        res.cycle_period_s = dsp::median(d);
    }

    res.video_epochs_s = method == Method::Hand ? hand.epochs_s : res.flash_epochs_s;
    if (method == Method::Hand && hand.epochs_s.empty()) {
        res.video_epochs_s = res.flash_epochs_s;
        if (!res.flash_epochs_s.empty())
            res.warnings.push_back("Hand tracking unavailable; fell back to flash vertex.");
    }
    if (res.video_epochs_s.empty()) res.warnings.push_back("No video epoch detected - cannot measure.");
    if (std::isfinite(hand.rms_deg) && hand.rms_deg > 1.0) {
        char msg[160];
        std::snprintf(msg, sizeof msg,
                      "Hand fit RMS %.2f deg exceeds the 1.0 deg target (spec 10); video timing may be degraded.",
                      hand.rms_deg);
        res.warnings.push_back(msg);
    }

    const double half = res.cycle_period_s.value_or(4.004) / 2.0;
    const auto& v = res.video_epochs_s;

    for (std::size_t ci = 0; ci < feats.samples.size(); ++ci) {
        ChannelResult cr;
        cr.channel = static_cast<int>(ci) + 1;
        const auto& x = feats.samples[ci];
        double peak = 0;
        for (double s : x) peak = std::max(peak, std::abs(s));
        if (peak > 0) cr.level_dbfs = 20.0 * std::log10(peak);

        const auto ae = audio::audio_epochs(x, feats.sample_rate, profile.left_gate_lead_samples);
        cr.leg = ae.leg;
        cr.freq_hz = ae.f0_hz;
        if (ae.family_mismatch) {
            // Tone is there but it is not VALID: audio-only diagnostics.
            cr.status = Status::FamilyMismatch;
            res.channels.push_back(cr);
            continue;
        }
        // A tone with no VALID gap in more than two cycles is some other
        // signal, not silence.
        const double dur_s = static_cast<double>(x.size()) / feats.sample_rate;
        if (ae.epochs_s.empty() && peak > 1e-3 && dur_s > 2 * 4.1) {
            cr.status = Status::FamilyMismatch;
            cr.leg = audio::Leg::None;
            res.channels.push_back(cr);
            continue;
        }
        if (ae.epochs_s.empty()) {
            cr.status = Status::NoTone;
            cr.leg = audio::Leg::None;
            cr.freq_hz.reset();
            res.channels.push_back(cr);
            continue;
        }
        if (v.empty()) {
            cr.status = Status::NoVideoEvent;
            res.channels.push_back(cr);
            continue;
        }
        for (double a : ae.epochs_s) {
            // Nearest video epoch (first on ties, as Python's min()).
            double nearest = v[0];
            for (double e : v) if (std::abs(a - e) < std::abs(a - nearest)) nearest = e;
            if (std::abs(a - nearest) <= half) cr.deltas_ms.push_back((a - nearest) * 1000.0);
        }
        if (cr.deltas_ms.empty()) {
            cr.status = Status::Acquiring;
            res.channels.push_back(cr);
            continue;
        }
        const double offset = dsp::median(cr.deltas_ms);
        cr.offset_ms = offset;
        cr.status = cr.deltas_ms.size() >= 3 ? Status::Locked : Status::Acquiring;
        // Near the ambiguity edge the pairing may have chosen the wrong
        // cycle, so the sign is not trustworthy (spec 7.4).
        if (std::abs(offset) > 0.8 * half * 1000.0) cr.status = Status::RangeWarning;
        res.channels.push_back(cr);
    }
    return res;
}

}  // namespace valid::analysis
