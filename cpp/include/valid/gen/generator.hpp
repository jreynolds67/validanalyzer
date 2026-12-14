// The generator as a whole: one looped A/V sequence on one clock
// (spec 15.1-15.3). Output engines -- files now, DeckLink scheduled
// playback later -- pull frames and audio from here by stream index, so
// video and audio advance in exact integer lockstep and cannot drift.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "valid/gen/audio.hpp"
#include "valid/gen/background.hpp"
#include "valid/gen/clock.hpp"
#include "valid/gen/format.hpp"
#include "valid/gen/frame.hpp"
#include "valid/gen/text.hpp"

namespace valid::gen {

struct GeneratorConfig {
    VideoFormat format = find_format("720p59.94");
    Background background = Background::Pathological;
    AudioConfig audio;
    ClockConfig clock;
    std::string font_path;            // empty = no text
    std::vector<TextLine> text;       // explicit ident lines
    bool default_idents = true;       // used when a font is given and `text` is empty
    // Stream frame at which the first epoch falls. Lets a file start a
    // little before the first flash so a decoder sees it whole.
    int lead_in_frames = 60;
};

class Generator {
public:
    explicit Generator(const GeneratorConfig& cfg);

    const GeneratorConfig& config() const { return cfg_; }
    const VideoFormat& format() const { return cfg_.format; }
    const ClockRenderer& clock() const { return clock_; }
    // Background plus idents, before the clock and crosshair.
    const Frame& base() const { return base_; }

    // Video frame for stream frame index k (k >= 0).
    Frame video_frame(int64_t k) const;
    // Sequence phase of stream frame k; 0 is an epoch frame.
    int phase_of(int64_t k) const;
    // The phase where a live settings change goes on air: a quarter second
    // before the epoch (15/16 of the cycle), clear of every VALID gap (L at
    // the epoch, R 0.75 and 1.5 s after it) yet still in time for the next
    // one. Swapping at the epoch spliced the audio right at the L gap's
    // edge, so the first changed cycle read 0.01-0.02 ms off.
    int swap_phase() const { return cfg_.format.frames_per_cycle * 15 / 16; }
    // Frames before the picture repeats exactly: one cycle, or three with
    // the clock's BLITS ring map (720 at 59.94). Frame caches key on
    // ring_phase_of(), never phase_of().
    int frames_per_sequence() const;
    // Stream frame k's place in that repeat, [0, frames_per_sequence());
    // its phase_of() is this modulo frames_per_cycle.
    int ring_phase_of(int64_t k) const;

    // Audio for stream samples [first, first+count), interleaved 16 ch.
    void audio_s32(int64_t first, int64_t count, int32_t* out);

    // Stream sample of the frame-0 presentation start is 0; this is the
    // stream sample of the first (un-offset) epoch.
    int64_t epoch_sample() const { return epoch_sample_; }
    // Audio samples spanning frames [0, k).
    int64_t samples_before_frame(int64_t k) const;

    bool offsets_active() const;
    const std::vector<std::string>& warnings() const { return warnings_; }
    std::string font_family() const { return font_family_; }

private:
    GeneratorConfig cfg_;
    ClockRenderer clock_;
    AudioSequence audio_;
    Frame base_;  // background + idents, composited once
    int64_t epoch_sample_ = 0;
    std::vector<std::string> warnings_;
    std::string font_family_;
};

// Default ident lines (spec 15.4/15.6): title, format/level, calibration
// state, and an OFFSETS ACTIVE banner when any offset is non-zero.
std::vector<TextLine> default_ident_lines(const GeneratorConfig& cfg, bool offsets_active);
// The OFFSETS ACTIVE banner, wrapped over as many lines as the offsets need.
std::vector<TextLine> offsets_banner_lines(const GeneratorConfig& cfg);

}  // namespace valid::gen
