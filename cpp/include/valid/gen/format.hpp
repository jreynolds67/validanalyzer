// Output formats and the sequence geometry derived from them (spec 15.1/15.2).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace valid::gen {

struct VideoFormat {
    std::string name;      // e.g. "720p59.94"
    int width = 0;
    int height = 0;
    int fps_num = 0;
    int fps_den = 1;
    // Frames in one tone-sequence cycle. The cycle is 4.004 s on the
    // 1000/1001 rate family and 4.000 s on integer rates, so this is 240
    // at 59.94, 200 at 50, 120 at 29.97, and so on.
    int frames_per_cycle = 0;

    bool interlaced = false;  // two fields a frame, upper field first, each its own moment

    double fps() const { return double(fps_num) / fps_den; }
    int fields() const { return interlaced ? 2 : 1; }  // moments a frame shows
    // The format its fields would make as whole pictures, which the clock is
    // drawn for. Itself when progressive.
    VideoFormat field_format() const;
    double cycle_period_s() const {
        return double(frames_per_cycle) * fps_den / fps_num;
    }
    // Samples per cycle at `sample_rate`. Always an exact integer for the
    // supported formats (192 192 at 59.94, 192 000 at 50); validated in
    // find_format so nothing downstream ever rounds.
    int64_t samples_per_cycle(int sample_rate = 48000) const {
        return int64_t(frames_per_cycle) * sample_rate * fps_den / fps_num;
    }
    // Hand rotation per frame, degrees (1.5 at 59.94).
    double degrees_per_frame() const { return 360.0 / frames_per_cycle; }
    bool operator==(const VideoFormat&) const = default;
};

// Rates are frame rates, also for the interlaced formats: "1080i59.94" is
// 30000/1001 frames, 59.94 fields.
const std::vector<VideoFormat>& supported_formats();

// Throws std::invalid_argument for an unknown name.
VideoFormat find_format(const std::string& name);

}  // namespace valid::gen
