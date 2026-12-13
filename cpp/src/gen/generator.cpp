#include "valid/gen/generator.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace valid::gen {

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
    std::string line2 = buf;
    std::string blits;
    for (int ch = 0; ch < kChannels; ++ch)
        if (cfg.audio.tone[ch] != ToneRole::Valid)
            blits += (blits.empty() ? "" : " ") + std::to_string(ch + 1) + "=" +
                     tone_role_name(cfg.audio.tone[ch]);
    if (!blits.empty()) line2 += "  BLITS " + blits;
    lines.push_back({line2, 0.05, 0.11, 0.035, 0.85, 0.85, 0.85});
    // Spec 15.4: an uncalibrated generator says so on its ident.
    lines.push_back({"UNCAL SOURCE", 0.05, 0.88, 0.04, 1, 0.85, 0.2});
    if (offsets) {
        std::string s = "OFFSETS ACTIVE  " + fmt_ms(cfg.audio.global_offset_ms) + " ms";
        for (int ch = 0; ch < kChannels; ++ch)
            if (cfg.audio.channel_offset_ms[ch] != 0.0)
                s += "  ch" + std::to_string(ch + 1) + " " +
                     fmt_ms(cfg.audio.channel_offset_ms[ch]);
        // Top left, the top of the text on line 2, in yellow so it stands
        // out on the pink background (Jack, Dec 13).
        lines.push_back({s, 0.05, 0.0, 0.0392, 1, 0.92, 0.1});  // y: see the banner pin in Generator()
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

    std::string blits;
    for (int ch = 0; ch < kChannels; ++ch)
        if (cfg_.audio.tone[ch] != ToneRole::Valid)
            blits += (blits.empty() ? "" : ",") + std::to_string(ch + 1);
    if (!blits.empty())
        warnings_.push_back("channels " + blits +
                            " carry BLITS line-up tones (experimental): the reader "
                            "measures no A/V offset on them");
    if (!blits.empty() && cfg_.audio.blits == BlitsVariant::Ebu13_4 && cfg_.clock.blits_ring)
        warnings_.push_back("BLITS uses the 13.4 s EBU loop, which drifts against the clock "
                            "ring's 12 s BLITS map");

    std::vector<TextLine> lines = cfg_.text;
    if (!cfg_.font_path.empty()) {
        TextRenderer tr(cfg_.font_path);
        font_family_ = tr.family();
        if (lines.empty() && cfg_.default_idents) {
            lines = default_ident_lines(cfg_, offsets_active());
        } else if (offsets_active()) {
            // Operator text must never hide that the signal carries
            // deliberate offsets (spec 15.6): the banner is always drawn.
            auto defaults = default_ident_lines(cfg_, true);
            lines.push_back(defaults.back());
        }
        // Text inside the ring or outside it is fine (the reference puts
        // idents in both places); text crossing the ring is drawn over by
        // it, so say so.
        const double r_in = cfg_.clock.inner_glow * clock_.ring_radius();
        const double r_out = clock_.outer_radius();
        // The OFFSETS ACTIVE banner (always the last line when offsets are
        // set) is pinned by its ink, not its line box: the top of the
        // letters sits on picture line 2 (row 1), whatever the font.
        const std::size_t banner = offsets_active() ? lines.size() - 1 : lines.size();
        for (std::size_t li = 0; li < lines.size(); ++li) {
            const auto& line = lines[li];
            Overlay ov = tr.render(line, f.width, f.height);
            if (li == banner) {
                int top = -1;
                for (int r = 0; r < ov.height && top < 0; ++r)
                    for (int c = 0; c < ov.width; ++c)
                        if (ov.alpha[ov.at(c, r)] >= 0.5f) { top = r; break; }
                if (top >= 0) ov.y0 = 1 - top;
            }
            const bool near = overlaps_disc(ov, clock_.center_x(), clock_.center_y(), r_out);
            double far = 0.0;
            for (double x : {double(ov.x0), double(ov.x0 + ov.width)})
                for (double y : {double(ov.y0), double(ov.y0 + ov.height)})
                    far = std::max(far, std::hypot(x - clock_.center_x(), y - clock_.center_y()));
            if (near && far > r_in)
                warnings_.push_back("ident \"" + line.text + "\" crosses the clock ring");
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

int Generator::frames_per_sequence() const {
    return cfg_.format.frames_per_cycle * clock_.turns();
}

int Generator::ring_phase_of(int64_t k) const {
    const int64_t S = frames_per_sequence();
    return int((((k - cfg_.lead_in_frames) % S) + S) % S);
}

Frame Generator::video_frame(int64_t k) const {
    const int p = phase_of(k);
    const int turn = ring_phase_of(k) / cfg_.format.frames_per_cycle;
    Frame f = base_;
    composite(f, clock_.render(p, turn));
    // The crosshair goes over the ring and idents: the reference draws it
    // through everything.
    if (auto cross = clock_.crosshair(p)) composite(f, *cross);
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

}  // namespace valid::gen
