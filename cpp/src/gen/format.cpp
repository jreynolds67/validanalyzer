#include "valid/gen/format.hpp"

#include <stdexcept>

namespace valid::gen {

namespace {

VideoFormat make(const char* name, int w, int h, int num, int den, bool interlaced = false) {
    VideoFormat f;
    f.name = name;
    f.width = w;
    f.height = h;
    f.fps_num = num;
    f.fps_den = den;
    f.interlaced = interlaced;
    // 4.004 s on the 1001 family, 4.000 s on integer rates.
    const bool drop = (den == 1001);
    // frames = period * fps; exact by construction for every entry below.
    f.frames_per_cycle = drop ? int(int64_t(4004) * num / (1000LL * den))
                              : int(int64_t(4) * num / den);
    return f;
}

}  // namespace

VideoFormat VideoFormat::field_format() const {
    VideoFormat f = *this;
    f.interlaced = false;
    f.fps_num *= fields();
    f.frames_per_cycle *= fields();
    return f;
}

const std::vector<VideoFormat>& all_formats() {
    static const std::vector<VideoFormat> formats = [] {
        std::vector<VideoFormat> v = {
            make("720p59.94", 1280, 720, 60000, 1001),
            make("720p50", 1280, 720, 50, 1),
            make("1080p59.94", 1920, 1080, 60000, 1001),
            make("1080p50", 1920, 1080, 50, 1),
            make("1080p29.97", 1920, 1080, 30000, 1001),
            make("1080p25", 1920, 1080, 25, 1),
            make("1080p23.98", 1920, 1080, 24000, 1001),
            make("1080p24", 1920, 1080, 24, 1),
            make("1080i59.94", 1920, 1080, 30000, 1001, true),
            make("1080i50", 1920, 1080, 25, 1, true),
        };
        for (const auto& f : v) {
            const int64_t num = int64_t(f.frames_per_cycle) * 48000 * f.fps_den;
            if (num % f.fps_num != 0)
                throw std::logic_error("non-integer samples per cycle: " + f.name);
        }
        return v;
    }();
    return formats;
}

VideoFormat find_format(const std::string& name) {
    for (const auto& f : all_formats())
        if (f.name == name) return f;
    throw std::invalid_argument("unknown format '" + name + "'; supported:" + offered_formats());
}

VideoFormat find_offered_format(const std::string& name) {
    const VideoFormat f = find_format(name);
    if (!f.offered()) throw std::invalid_argument(name + ": 25 and 50 Hz formats are not supported; supported:" + offered_formats());
    return f;
}

std::string offered_formats() {
    std::string names;
    for (const auto& f : all_formats())
        if (f.offered()) names += " " + f.name;
    return names;
}

}  // namespace valid::gen
