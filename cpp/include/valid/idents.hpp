// Generator ident text, as edited in the web UI (spec 3.7, 15.6).
//
// The operator sets what each ident line says, where it sits, how big it
// is and its colour; the generator (valid::gen, spec 15) draws it with a
// TTF/OTF font. This module is the model the web UI edits: validation of
// what a browser sends, the JSON the page reads back, and the saved file.
// It knows nothing about HTTP or about how text is drawn.
//
// Coordinates follow the generator's TextLine exactly, so what the page
// shows is what the generator draws:
//   x     left edge of the line, fraction of picture width
//   y     top of the line box, fraction of picture height
//   size  line height (font pixel size), fraction of picture height
//
// Fonts are named, never given as paths: the browser picks one of the
// files in the configured fonts directory, so a request can never point
// the generator at an arbitrary file on the appliance.
#pragma once

#include "valid/gen/voice.hpp"

#include "valid/json.hpp"

#include <array>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace valid::idents {

inline constexpr int kMaxLines = 8;
inline constexpr std::size_t kMaxTextBytes = 120;
inline constexpr double kMinSize = 0.01, kMaxSize = 0.25;
inline constexpr double kMaxPos = 0.98;  // keep at least a sliver of the line on the picture

struct Line {
    std::string text;           // UTF-8, one line, no control characters
    double x = 0.05, y = 0.05;  // fractions, see above
    double size = 0.045;
    std::string color = "#FFFFFF";  // #RRGGBB
};

struct Text {
    std::string font;  // file name in the fonts directory; empty: no text drawn
    std::vector<Line> lines;
};

// Audio offsets keyed into the generator for testing (spec 15.3): every
// channel is delayed by global_ms + channel_ms[ch]; positive = audio late.
// Known only to the generator and the operator -- never to the analyzer,
// which must find them from the signal.
inline constexpr int kChannels = 16;
// +/-6 s: half the 12 s BLITS sequence, the range BLITS channels are read
// over. A VALID channel reads its offset modulo its 4.004 s cycle, so past
// +/-2 s it aliases (VALID's own range is +/-2 s).
inline constexpr double kMaxOffsetMs = 6000.0;
inline constexpr double kMaxPhaseSamples = 20.0;  // under half the shortest VALID carrier period (~45 samples)
struct Offsets {
    double global_ms = 0;
    std::array<double, kChannels> channel_ms{};
    std::array<bool, kChannels> invert{};  // polarity inversion (test impairment)
    // Carrier phase shift in samples, gates left in place (test impairment
    // for the coherence readout; VALID tones only). |v| <= kMaxPhaseSamples.
    std::array<double, kChannels> phase_samples{};
    bool active() const;
};

// Tone assigned to each channel (spec 3.7): "valid" (the VALID8 group for
// that channel) or a BLITS role, "L", "R", "C", "LFE", "Ls", "Rs"
// (experimental, EBU Tech 3304), or a BLITS2 role "L2" .. "Rs2" (last
// section at 1.5 kHz). Names match valid::gen::tone_role_name().
using Tones = std::array<std::string, kChannels>;
Tones default_tones();  // all "valid"
const std::vector<std::string>& tone_names();


struct Invalid : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// Validates a document from the browser. `fonts` is the list of names
// font_list() returned; the font must be one of them (or empty). Throws
// Invalid with a message naming the offending line and field.
Text parse(const json::Value& v, const std::vector<std::string>& fonts);

std::string to_json(const Text& t);

// {"global_ms": 0, "channel_ms": [16 numbers]}; each value, and each
// channel's total (global + own), within ±kMaxOffsetMs.
Offsets parse_offsets(const json::Value& v);
std::string to_json(const Offsets& o);

// {"tones": [16 names]}.
Tones parse_tones(const json::Value& v);
std::string to_json(const Tones& t);

// Channel names for the analyzer's Label column: {"labels": [up to 16
// texts]}, trimmed, at most kMaxLabelBytes each. Returned by channel
// number, empty ones left out.
constexpr std::size_t kMaxLabelBytes = 64;
std::map<int, std::string> parse_labels(const json::Value& v);
std::string labels_json(const std::map<int, std::string>& labels);

// Voice idents (gen::VoiceConfig): {"enabled", "common_intro", "stagger", "lfe_sub",
// "tone_length_s" (12, 24, ... 120), "intro": [4 texts], "group": [16 of
// 0-4], "ident": [16 texts]}. Missing fields keep their defaults. Throws
// Invalid naming the bad field.
gen::VoiceConfig parse_voice(const json::Value& v);
std::string to_json(const gen::VoiceConfig& v);

// Starting point when nothing has been saved: the generator's own static
// ident lines (title and the UNCAL marker; spec 15.4).
Text defaults();

// Font files (.ttf, .otf, .ttc) directly in `dir`, sorted; empty if the
// directory is missing.
std::vector<std::string> font_list(const std::string& dir);

// True if `name` is a plain file name that font_list() could return
// (no separators, no leading dot, allowed extension).
bool safe_font_name(const std::string& name);

// Load a saved document; defaults() if the file does not exist. A file
// that exists but is invalid throws Invalid (with the path).
Text load(const std::string& path, const std::vector<std::string>& fonts);
// Write atomically (temp file + rename).
void save(const std::string& path, const Text& t);

}  // namespace valid::idents
