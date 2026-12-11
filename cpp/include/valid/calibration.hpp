// K_cal store (spec 8): per (mode, video format, source class) zero-point.
//
//   offset = t_audio_epoch - t_video_epoch - K_cal       (+ = audio late)
//
// Readings are shown as calibrated only when an entry matches all three
// keys. Otherwise they are UNCAL: the raw value is still logged, but no
// absolute offset is claimed (spec 1.1 rule 3, 14). In particular a K_cal
// measured from a file is never applied to live capture, or vice versa
// (spec 5.2a): the file cannot observe the card's A/V skew.
//
// File format (JSON):
//   { "entries": [ { "mode": "VALID", "format": "1920x1080p59.94",
//                    "source": "decklink", "k_cal_ms": 0.123,
//                    "measured": "2026-12-06", "note": "..." } ] }
#pragma once

#include <optional>
#include <string>
#include <vector>

namespace valid::calibration {

struct Entry {
    std::string mode = "VALID";
    std::string format;   // InputFormat::video_key()
    std::string source;   // Source::source_class()
    double k_cal_ms = 0;
    std::string measured, note;
};

struct Store {
    std::string path;
    std::vector<Entry> entries;
    // The entry for exactly this mode, format and source class.
    std::optional<Entry> find(const std::string& mode, const std::string& format,
                              const std::string& source) const;
};

// A missing file is an empty store (everything UNCAL); a malformed one
// throws.
Store load(const std::string& path);

}  // namespace valid::calibration
