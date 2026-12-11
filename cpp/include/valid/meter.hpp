// Audio level meters for the web UI (spec 9: per-channel level).
//
// Display only, never measurement: the reader's input audio (full scale =
// 1.0) is reduced to a per-channel sample peak and RMS over each publish
// interval. The page applies peak hold and decay. Sample peak, not
// true-peak (no oversampling) and no PPM ballistics: for the alignment
// tones this analyzer works with, the two agree to well under 0.1 dB.
#pragma once

#include <array>
#include <span>
#include <string>

namespace valid::meter {

inline constexpr int kMaxChannels = 16;
inline constexpr double kFloorDbfs = -120.0;  // below this: reported as null (silence)

class Meter {
public:
    // Interleaved samples, `channels` per frame (channels beyond 16 ignored).
    void push(std::span<const double> interleaved, int channels);
    // The levels since the last take() as JSON:
    //   {"channels": n, "peak_dbfs": [...], "rms_dbfs": [...], "clip": [...]}
    // and resets. `clip` is true where any sample reached full scale.
    std::string take_json();
    bool empty() const { return frames_ == 0; }

private:
    int channels_ = 0;
    long long frames_ = 0;
    std::array<double, kMaxChannels> peak_{}, sumsq_{};
    std::array<bool, kMaxChannels> clip_{};
};

double to_dbfs(double linear);  // 20·log10, -inf for 0

}  // namespace valid::meter
