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
    // Edge markers: a 1 px white dashed line on the picture's outermost
    // rows and columns (see edge_dash_pattern). Jack kept these over the
    // commercial generator's castellated black/white markers (Dec 16).
    bool edge_markers = true;
    // Stream frame at which the first epoch falls. Lets a file start a
    // little before the first flash so a decoder sees it whole.
    int lead_in_frames = 60;
    // The generator-style QR beacon, top left (qr_beacon.hpp). Drawn by the
    // output engines over the frames, since it follows wall-clock time.
    bool show_qr = true;
};

// The edge dashes: period and dash length in pixels, the same on all four
// edges. The period is H/9, the largest that divides both edges of a 16:9
// picture (gcd(1920, 1080) = 120, gcd(1280, 720) = 80), so each edge holds
// a whole number of periods (16 x 9 at 1080, the same counts at 720). Dashes
// and gaps are equal, half the period (60 on 60 off at 1080, 40/40 at 720),
// and dashes are centred on every corner, so each corner is an L of two half dashes and
// the pattern mirrors left/right and top/bottom.
struct EdgeDashPattern {
    int period = 0;
    int dash = 0;
    // On or off at distance u (0..edge-1) along an edge from either end.
    bool on(int u) const { return ((u + dash / 2) % period) < dash; }
};
EdgeDashPattern edge_dash_pattern(int width, int height);
void draw_edge_dashes(Frame& f);

// Threads a sequence is drawn on when a change is made while on air.
inline constexpr unsigned kLiveBuildThreads = 2;

class Generator {
public:
    explicit Generator(const GeneratorConfig& cfg);

    const GeneratorConfig& config() const { return cfg_; }
    const VideoFormat& format() const { return cfg_.format; }
    // Drawn per field when interlaced: its phases then count fields.
    const ClockRenderer& clock() const { return clock_; }
    // Background plus idents, before the clock and crosshair.
    const Frame& base() const { return base_; }

    // Video frame for stream frame index k (k >= 0).
    Frame video_frame(int64_t k) const;
    // The part of frame k that differs from base(): the clock's box and the
    // crosshair's, of both fields when interlaced. All 0 when there is none.
    ClockRenderer::Box moving_box(int64_t k) const;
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

    // With voice idents on, the audio loop in samples (tone + ident
    // block); 0 with them off.
    int64_t voice_loop_samples() const { return audio_.voice_loop(); }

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

// The format and tone level the generator always draws on the picture's
// centre line, either side of the clock, when it has a font.
struct CentreLabel {
    const char* what;            // "format" or "level"
    std::string text;
    std::vector<Overlay> parts;  // placed on the frame, drawn in order
    int outline;                 // black outline round each part, pixels
};
std::vector<CentreLabel> centre_labels(const TextRenderer& tr, const GeneratorConfig& cfg);
// The area a label covers, outline included, and the letters' coverage in it.
struct CentreLabelBox {
    int x0 = 0, y0 = 0, width = 0, height = 0;
    std::vector<float> alpha;
};
CentreLabelBox centre_label_box(const CentreLabel& label);

// Default ident lines (spec 15.4/15.6): title, format/level, calibration
// state, and an OFFSETS ACTIVE banner when any offset is non-zero.
std::vector<TextLine> default_ident_lines(const GeneratorConfig& cfg, bool offsets_active);
// The OFFSETS ACTIVE banner, wrapped over as many lines as the offsets need.
std::vector<TextLine> offsets_banner_lines(const GeneratorConfig& cfg);

}  // namespace valid::gen
