#include "valid/auto_reader.hpp"

#include <stdexcept>

namespace valid::live {

namespace {

constexpr double kDecideIntervalS = 0.25;

bool valid_present(const Snapshot& s) {
    // Evidence only: a reading, or a VALID leg heard in the audio. A bare
    // ACQUIRING is not evidence: every channel reads it while the reader
    // looks for a clock, and a channel of room noise reads it until the
    // no-VALID timer runs out, which kept a Glass session on VALID for 16 s.
    for (const auto& c : s.channels) {
        if (c.status == analysis::Status::Locked || c.status == analysis::Status::RangeWarning ||
            c.status == analysis::Status::MonoSumSuspect)
            return true;
        if (c.leg != audio::Leg::None &&
            (c.status == analysis::Status::Acquiring || c.status == analysis::Status::NoVideoEvent))
            return true;
    }
    return false;
}

bool glass_present(const Snapshot& s) {
    // A Glass channel leaves NO_TONE only while trains keep arriving.
    for (const auto& c : s.channels)
        if (c.status != analysis::Status::NoTone) return true;
    return false;
}

}  // namespace

AutoReader::AutoReader(std::unique_ptr<Analyzer> valid, std::unique_ptr<glass::Analyzer> glass)
    : valid_(std::move(valid)), glass_(std::move(glass)) {
    if (!valid_ && !glass_) throw std::invalid_argument("AutoReader needs a reader");
    active_ = valid_ ? "VALID" : "GLASS";
}

void AutoReader::push_frame(const video::Frame& f, double t_s) {
    if (valid_) valid_->push_frame(f, t_s);
    if (glass_) glass_->push_frame(f, t_s);
    decide(t_s);
}

void AutoReader::push_audio(std::span<const double> interleaved, int channels, double t_s) {
    if (valid_) valid_->push_audio(interleaved, channels, t_s);
    if (glass_) glass_->push_audio(interleaved, channels, t_s);
    decide(t_s);
}

void AutoReader::sound_missing(double t0_s, double t1_s) {
    if (valid_) valid_->sound_missing(t0_s, t1_s);
    if (glass_) glass_->sound_missing(t0_s, t1_s);
}

void AutoReader::discontinuity(const std::string& why, double t_s) {
    if (valid_) valid_->discontinuity(why, t_s);
    if (glass_) glass_->discontinuity(why, t_s);
    next_decide_ = -1e300;  // stream time may restart lower
}

void AutoReader::restart(const std::string& why, double t_s) {
    next_decide_ = -1e300;
    if (valid_) valid_->restart(why, t_s);
    if (glass_) glass_->restart(why, t_s);
}

void AutoReader::flush() {
    if (valid_) valid_->flush();
    if (glass_) glass_->flush();
    decide(1e300);
}

void AutoReader::decide(double t_s) {
    if (!valid_ || !glass_ || t_s < next_decide_) return;
    next_decide_ = t_s + kDecideIntervalS;
    const bool v = valid_present(valid_->snapshot()), g = glass_present(glass_->snapshot());
    std::string want = active_;
    if (v && !g) want = "VALID";
    else if (g && !v) want = "GLASS";
    if (want == active_) return;
    active_ = want;
    events_.push_back(Event{t_s < 1e299 ? t_s : 0.0,
                            want == "GLASS" ? "signal detected: MatchBox Glass (click train in the audio)"
                                            : "signal detected: VALID (VALID tone in the audio)"});
}

Snapshot AutoReader::snapshot() const {
    return active_ == "GLASS" ? glass_->snapshot() : valid_->snapshot();
}

std::vector<Measurement> AutoReader::take_measurements() {
    std::vector<Measurement> out;
    if (valid_) out = valid_->take_measurements();
    if (glass_)
        for (auto& m : glass_->take_measurements()) out.push_back(std::move(m));
    return out;
}

std::vector<Event> AutoReader::take_events() {
    std::vector<Event> out = std::move(events_);
    events_.clear();
    // Each reader reports the same discontinuity; keep only the shown one's.
    auto add = [&](std::vector<Event> evs, bool shown) {
        for (auto& e : evs)
            if (shown || e.text.rfind("discontinuity", 0) != 0) out.push_back(std::move(e));
    };
    if (valid_) add(valid_->take_events(), active_ == "VALID" || !glass_);
    if (glass_) add(glass_->take_events(), active_ == "GLASS" || !valid_);
    return out;
}

}  // namespace valid::live
