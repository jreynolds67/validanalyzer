// Signal auto-detection (spec 4, 9): VALID or phone app, chosen from
// the signal itself.
//
// Both readers see every unit. The display, status and readings follow
// whichever signal is present:
//   - VALID is present when any channel has a VALID reading (LOCKED,
//     RANGE_WARNING, MONO_SUM_SUSPECT) or a VALID leg heard in its audio
//     (ACQUIRING or NO_VIDEO_EVENT with a leg). ACQUIRING alone is not
//     enough: every channel reads it while the clock is being looked for;
//   - the phone app is present when any channel has had a phone click train in
//     the last 9 s. A phone fade alone is not enough: the VALID clock's
//     flash is a similar pulse, but VALID tones never make click trains.
// When both or neither are present the current choice stays (VALID at
// start). Each switch is reported as an event. Measurements from either
// reader are passed on, tagged with their mode.
//
// The VALID reader is optional: with no source profile for the input
// format (a 720p30 camera, say) only the phone app can be read.
#pragma once

#include "valid/phone.hpp"
#include "valid/live.hpp"

#include <memory>
#include <string>
#include <vector>

namespace valid::live {

class AutoReader final : public Reader {
public:
    // Either may be null, not both.
    AutoReader(std::unique_ptr<Analyzer> valid, std::unique_ptr<phone::Analyzer> phone);

    void push_frame(const video::Frame& f, double t_s) override;
    void push_audio(std::span<const double> interleaved, int channels, double t_s) override;
    void sound_missing(double t0_s, double t1_s) override;
    void discontinuity(const std::string& why, double t_s) override;
    void restart(const std::string& why, double t_s) override;
    void flush() override;

    Snapshot snapshot() const override;
    std::vector<Measurement> take_measurements() override;
    std::vector<Event> take_events() override;

    // Coherence reference (Analyzer::set_coherence_ref); ignored without a
    // VALID reader.
    void set_coherence_ref(std::optional<int> channel) {
        if (valid_) valid_->set_coherence_ref(channel);
    }

    // "VALID" | "PHONE": the signal being displayed.
    const std::string& active() const { return active_; }

private:
    void decide(double t_s);

    std::unique_ptr<Analyzer> valid_;
    std::unique_ptr<phone::Analyzer> phone_;
    std::string active_;
    std::vector<Event> events_;
    double next_decide_ = -1e300;
};

}  // namespace valid::live
