#include "valid/meter.hpp"

#include "valid/json.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace valid::meter {

double to_dbfs(double v) { return v > 0 ? 20.0 * std::log10(v) : -INFINITY; }

void Meter::push(std::span<const double> x, int channels) {
    if (channels <= 0) return;
    const int n = std::min(channels, kMaxChannels);
    channels_ = std::max(channels_, n);
    const std::size_t frames = x.size() / static_cast<std::size_t>(channels);
    for (std::size_t f = 0; f < frames; ++f) {
        const double* s = x.data() + f * static_cast<std::size_t>(channels);
        for (int c = 0; c < n; ++c) {
            const double a = std::fabs(s[c]);
            if (a > peak_[c]) peak_[c] = a;
            sumsq_[c] += s[c] * s[c];
            if (a >= 1.0) clip_[c] = true;
        }
    }
    frames_ += static_cast<long long>(frames);
}

std::string Meter::take_json() {
    auto list = [&](auto value) {
        std::string s = "[";
        for (int c = 0; c < channels_; ++c) {
            if (c) s += ',';
            const double d = value(c);
            if (!(d >= kFloorDbfs)) { s += "null"; continue; }
            char b[32];
            std::snprintf(b, sizeof b, "%.2f", d);
            s += b;
        }
        return s + "]";
    };
    const std::string peak = list([&](int c) { return to_dbfs(peak_[c]); });
    const std::string rms = list([&](int c) { return frames_ ? to_dbfs(std::sqrt(sumsq_[c] / frames_)) : -INFINITY; });
    std::string clip = "[";
    for (int c = 0; c < channels_; ++c) clip += std::string(c ? "," : "") + (clip_[c] ? "true" : "false");
    clip += "]";
    const std::string out = json::Object().add("channels", channels_).add_raw("peak_dbfs", peak).add_raw("rms_dbfs", rms)
                                .add_raw("clip", clip).str();
    peak_.fill(0);
    sumsq_.fill(0);
    clip_.fill(false);
    frames_ = 0;
    return out;
}

}  // namespace valid::meter
