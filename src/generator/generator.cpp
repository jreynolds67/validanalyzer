#include "generator/generator.h"

#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace va::gen {

namespace {
std::string fmt_ms(double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%+.1f", v);
    return b;
}
}  // namespace

std::vector<TextLine> default_ident_lines(const GeneratorConfig& cfg, bool offsets) {
    std::vector<TextLine> lines;
    char buf[160];
    lines.push_back({"VALIDANALYZER GENERATOR", 0.05, 0.05, 0.055, 1, 1, 1});
    std::snprintf(buf, sizeof buf, "%s  %.0f dBFS  %s", cfg.format.name.c_str(),
                  cfg.audio.tone_dbfs, background_name(cfg.background));
    lines.push_back({buf, 0.05, 0.11, 0.035, 0.85, 0.85, 0.85});
    // Spec 15.4: an uncalibrated generator says so on its ident.
    lines.push_back({"UNCAL SOURCE", 0.05, 0.88, 0.04, 1, 0.85, 0.2});
    if (offsets) {
        std::string s = "OFFSETS ACTIVE  " + fmt_ms(cfg.audio.global_offset_ms) + " ms";
        for (int ch = 0; ch < kChannels; ++ch)
            if (cfg.audio.channel_offset_ms[ch] != 0.0)
                s += "  ch" + std::to_string(ch + 1) + " " +
                     fmt_ms(cfg.audio.channel_offset_ms[ch]);
        lines.push_back({s, 0.55, 0.88, 0.04, 1, 0.25, 0.25});
    }
    return lines;
}

Generator::Generator(const GeneratorConfig& cfg)
    : cfg_(cfg), clock_(cfg.format, cfg.clock), audio_(cfg.format, cfg.audio) {
    const auto& f = cfg_.format;
    if (f.width % 2) throw std::invalid_argument("4:2:2 needs an even width");

    const int64_t L = cfg_.lead_in_frames;
    const int64_t num = L * cfg_.audio.sample_rate * f.fps_den;
    if (L < 0 || num % f.fps_num != 0)
        throw std::invalid_argument(
            "lead-in must be a whole number of audio samples (a multiple of 5 "
            "frames on 1000/1001 rates)");
    epoch_sample_ = num / f.fps_num;

    base_ = render_background(cfg_.background, f.width, f.height);

    std::vector<TextLine> lines = cfg_.text;
    if (!cfg_.font_path.empty()) {
        TextRenderer tr(cfg_.font_path);
        font_family_ = tr.family();
        if (lines.empty() && cfg_.default_idents)
            lines = default_ident_lines(cfg_, offsets_active());
        // The decoder normalizes the flash against an annulus at
        // 1.2-1.8 R. Static text there is harmless to the ratio but it is
        // the wrong place for it.
        const double keep_out = 1.8 * clock_.ring_radius();
        for (const auto& line : lines) {
            Overlay ov = tr.render(line, f.width, f.height);
            if (overlaps_disc(ov, clock_.center_x(), clock_.center_y(), keep_out))
                warnings_.push_back("ident \"" + line.text +
                                    "\" overlaps the clock's flash reference area");
            if (ov.x0 + ov.width > f.width || ov.y0 + ov.height > f.height)
                warnings_.push_back("ident \"" + line.text + "\" runs off the picture");
            composite(base_, ov);
        }
    } else if (!lines.empty()) {
        throw std::invalid_argument("text lines given but no font (--font)");
    }

}

int Generator::phase_of(int64_t k) const {
    const int64_t F = cfg_.format.frames_per_cycle;
    return int((((k - cfg_.lead_in_frames) % F) + F) % F);
}

Frame Generator::video_frame(int64_t k) const {
    Frame f = base_;
    composite(f, clock_.render(phase_of(k)));
    return f;
}

int64_t Generator::samples_before_frame(int64_t k) const {
    const auto& f = cfg_.format;
    // floor(k * fs * den / num): the standard 801/801/800/801/801 cadence
    // falls out of this at 59.94.
    return k * cfg_.audio.sample_rate * f.fps_den / f.fps_num;
}

void Generator::audio_s32(int64_t first, int64_t count, int32_t* out) {
    audio_.render_s32(first, count, epoch_sample_, out);
}

bool Generator::offsets_active() const {
    if (cfg_.audio.global_offset_ms != 0.0) return true;
    for (double v : cfg_.audio.channel_offset_ms)
        if (v != 0.0) return true;
    return false;
}

}  // namespace va::gen
