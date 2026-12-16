#include "valid/gen/generator.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace valid::gen {

namespace {
// A black outline for burned-in text: the glyph alpha dilated by a disc of
// radius px, on a canvas padded by the radius (kept even for 4:2:2). Drawn
// under the text it was made from.
Overlay outline_of(const Overlay& ov, int px) {
    const int pad = px + (px & 1);
    Overlay ol(ov.x0 - pad, ov.y0 - pad, ov.width + 2 * pad, ov.height + 2 * pad);
    for (int r = 0; r < ol.height; ++r)
        for (int c = 0; c < ol.width; ++c) {
            float a = 0.f;
            for (int dy = -px; dy <= px; ++dy)
                for (int dx = -px; dx <= px; ++dx) {
                    if (dx * dx + dy * dy > px * px + px) continue;
                    const int sr = r - pad + dy, sc = c - pad + dx;
                    if (sr < 0 || sc < 0 || sr >= ov.height || sc >= ov.width) continue;
                    a = std::max(a, ov.alpha[ov.at(sc, sr)]);
                }
            const size_t i = ol.at(c, r);
            ol.alpha[i] = a;
            ol.y[i] = 64.f;  // 10-bit black
        }
    return ol;
}
// Outline width for a text size: 3 lines at the reference's 0.09 (1080p),
// in proportion below that, never under 2.
int outline_px(double size, int height) {
    return std::max(2, int(std::lround(size * height * 3.0 / 97.0)));
}

std::string fmt_ms(double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%+.1f", v);
    return b;
}
}  // namespace

std::vector<TextLine> offsets_banner_lines(const GeneratorConfig& cfg) {
    // Top left, the top of the letters on picture line 2, in yellow so it
    // stands out on the pink background (Jack, Dec 13). y is relative: the
    // generator pins the first line's ink to line 2 and moves the rest with
    // it. Wrapped so the line stays in the left ~70 % of the picture, clear
    // of the analyzer page's meter overlay: four channels after the global
    // offset on the first line, six on each line after.
    constexpr double kSize = 0.0392, kPitch = kSize * 1.15;
    std::vector<std::string> items;
    for (int ch = 0; ch < kChannels; ++ch)
        if (cfg.audio.channel_offset_ms[ch] != 0.0)
            items.push_back("ch" + std::to_string(ch + 1) + " " + fmt_ms(cfg.audio.channel_offset_ms[ch]));
    for (int ch = 0; ch < kChannels; ++ch)
        if (cfg.audio.carrier_shift_samples[ch] != 0.0) {
            char b[48];
            std::snprintf(b, sizeof b, "ch%d phase %+.2f smp", ch + 1, cfg.audio.carrier_shift_samples[ch]);
            items.push_back(b);
        }
    std::vector<TextLine> out;
    std::string cur = "OFFSETS ACTIVE  " + fmt_ms(cfg.audio.global_offset_ms) + " ms";
    std::size_t on_line = 0, cap = 4;
    for (const auto& it : items) {
        if (on_line == cap) {
            out.push_back({cur, 0.05, kPitch * double(out.size()), kSize, 1, 0.92, 0.1});
            cur.clear();
            on_line = 0;
            cap = 6;
        }
        cur += (cur.empty() ? "" : "  ") + it;
        ++on_line;
    }
    out.push_back({cur, 0.05, kPitch * double(out.size()), kSize, 1, 0.92, 0.1});
    return out;
}

std::vector<TextLine> default_ident_lines(const GeneratorConfig& cfg, bool offsets) {
    std::vector<TextLine> lines;
    char buf[160];
    // A banner wrapped over several lines pushes the title down to clear it.
    const auto banner = offsets ? offsets_banner_lines(cfg) : std::vector<TextLine>{};
    const double dy = banner.size() > 1 ? banner.back().y : 0.0;
    lines.push_back({"VALIDANALYZER GENERATOR", 0.05, 0.05 + dy, 0.055, 1, 1, 1});
    std::snprintf(buf, sizeof buf, "%s  %.0f dBFS  %s", cfg.format.name.c_str(),
                  cfg.audio.tone_dbfs, background_name(cfg.background));
    std::string line2 = buf;
    std::string blits;
    for (int ch = 0; ch < kChannels; ++ch)
        if (cfg.audio.tone[ch] != ToneRole::Valid)
            blits += (blits.empty() ? "" : " ") + std::to_string(ch + 1) + "=" +
                     tone_role_name(cfg.audio.tone[ch]);
    if (!blits.empty()) line2 += "  BLITS " + blits;
    lines.push_back({line2, 0.05, 0.11 + dy, 0.035, 0.85, 0.85, 0.85});
    // Spec 15.4: an uncalibrated generator says so on its ident.
    lines.push_back({"UNCAL SOURCE", 0.05, 0.88, 0.04, 1, 0.85, 0.2});
    lines.insert(lines.end(), banner.begin(), banner.end());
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
    if (!blits.empty() && cfg_.audio.blits == BlitsVariant::Ebu13_4 && cfg_.clock.circle == CircleMode::Blits)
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
            const auto banner = offsets_banner_lines(cfg_);
            lines.insert(lines.end(), banner.begin(), banner.end());
        }
        // Text inside the ring or outside it is fine (the reference puts
        // idents in both places); text crossing the ring is drawn over by
        // it, so say so.
        const double r_in = cfg_.clock.inner_glow * clock_.ring_radius();
        const double r_out = clock_.outer_radius();
        // The OFFSETS ACTIVE banner (always the last lines when offsets are
        // set) is pinned by its ink, not its line box: the top of the first
        // line's letters sits on the first row under the edge markers (row
        // 1 with them off), whatever the font; its other lines move by the
        // same amount.
        const int banner_row = cfg_.edge_markers ? edge_marker_pattern(f.width, f.height).thickness : 1;
        const std::size_t n_banner = offsets_active() ? offsets_banner_lines(cfg_).size() : 0;
        const std::size_t banner = lines.size() - n_banner;
        int banner_dy = 0;
        for (std::size_t li = 0; li < lines.size(); ++li) {
            const auto& line = lines[li];
            Overlay ov = tr.render(line, f.width, f.height);
            if (li == banner) {
                int top = -1;
                for (int r = 0; r < ov.height && top < 0; ++r)
                    for (int c = 0; c < ov.width; ++c)
                        if (ov.alpha[ov.at(c, r)] >= 0.5f) { top = r; break; }
                if (top >= 0) banner_dy = banner_row - top - ov.y0;
            }
            if (li >= banner) ov.y0 += banner_dy;
            const bool near = overlaps_disc(ov, clock_.center_x(), clock_.center_y(), r_out);
            double far = 0.0;
            for (double x : {double(ov.x0), double(ov.x0 + ov.width)})
                for (double y : {double(ov.y0), double(ov.y0 + ov.height)})
                    far = std::max(far, std::hypot(x - clock_.center_x(), y - clock_.center_y()));
            if (near && far > r_in)
                warnings_.push_back("ident \"" + line.text + "\" crosses the clock ring");
            if (ov.x0 + ov.width > f.width || ov.y0 + ov.height > f.height)
                warnings_.push_back("ident \"" + line.text + "\" runs off the picture");
            // Every burned-in line gets the black outline (Jack, Dec 13).
            composite(base_, outline_of(ov, outline_px(line.size, f.height)));
            composite(base_, ov);
        }

        // Format and tone level on the picture's centre line, as the VALID
        // generator shows them (Jack, Dec 13), sized and placed from the
        // 1080p reference recording: digits 56 of 1080 lines high, white
        // with a ~3 px black outline, vertically centred on the clock. The
        // format is right-justified ending left of the clock and the level
        // left-justified starting right of it, both inner edges 338 lines
        // from the centre (the reference's two labels average 338). Both
        // come from the generator's own settings, so they always say what
        // it is producing, and are drawn whatever ident text is set.
        {
            std::string fmt_name;  // "1080p59.94" -> "1080p59", as the reference writes it
            for (char ch : f.name) {
                if (ch == '.') break;
                fmt_name += ch;
            }
            char lvl[32];
            std::snprintf(lvl, sizeof lvl, "%.0f dBFS", cfg_.audio.tone_dbfs);
            const double H = f.height;
            const double gap = 338.0 / 1080.0 * H;
            const int outline = std::max(1, int(std::lround(3.0 / 1080.0 * H)));
            // Vertical centre from the digits' ink, not the whole label: a
            // descender (the "p" of 1080p59) would otherwise lift one side.
            // Both labels share the line box, so one measurement serves both.
            int dtop = -1, dbot = -1;
            {
                const Overlay d = tr.render(TextLine{"0123456789", 0.0, 0.0, 0.09, 1, 1, 1}, f.width, f.height);
                for (int r = 0; r < d.height; ++r)
                    for (int c = 0; c < d.width; ++c)
                        if (d.alpha[d.at(c, r)] >= 0.5f) {
                            if (dtop < 0) dtop = r;
                            dbot = r;
                            break;
                        }
            }
            for (int side = 0; side < 2; ++side) {
                TextLine tl{side == 0 ? fmt_name : std::string(lvl), 0.0, 0.0, 0.09, 1, 1, 1};
                Overlay ov = tr.render(tl, f.width, f.height);
                // The ink's extent, so alignment and centring follow the
                // letters, not the line box.
                int top = ov.height, bot = -1, left = ov.width, right = -1;
                for (int r = 0; r < ov.height; ++r)
                    for (int c = 0; c < ov.width; ++c)
                        if (ov.alpha[ov.at(c, r)] >= 0.5f) {
                            top = std::min(top, r); bot = std::max(bot, r);
                            left = std::min(left, c); right = std::max(right, c);
                        }
                if (bot < 0) continue;
                // Centred on the background's colour split (the picture's
                // middle line), which the clock centre sits on.
                const double cx = clock_.center_x(), cy = 0.5 * H;
                const int x_ink = side == 0 ? int(std::lround(cx - gap)) - (right + 1)  // right edge at cx - gap
                                            : int(std::lround(cx + gap)) - left;       // left edge at cx + gap
                const int x0 = x_ink & ~1;  // 4:2:2: overlays start on a chroma pair
                const int y0 = dtop >= 0 ? int(std::lround(cy - 0.5 * (dtop + dbot + 1)))
                                         : int(std::lround(cy - 0.5 * (top + bot + 1)));
                ov.x0 = x0;
                ov.y0 = y0;
                // A leading minus sits low in most fonts (a hyphen, not a
                // maths minus), so the split ran above its middle (Jack,
                // Dec 13). Lift it out and centre its own ink on the split.
                std::vector<Overlay> parts;
                if (!tl.text.empty() && tl.text[0] == '-') {
                    auto col_ink = [&](int c) {
                        for (int r = 0; r < ov.height; ++r)
                            if (ov.alpha[ov.at(c, r)] > 0.f) return true;
                        return false;
                    };
                    int c_end = left;
                    while (c_end < ov.width && col_ink(c_end)) ++c_end;  // the minus: the first run of inked columns
                    Overlay m(ov.x0, ov.y0, ov.width, ov.height);
                    int mt = ov.height, mb = -1;
                    for (int r = 0; r < ov.height; ++r)
                        for (int c = 0; c < c_end; ++c) {
                            const size_t i = ov.at(c, r);
                            if (ov.alpha[i] <= 0.f) continue;
                            m.alpha[i] = ov.alpha[i]; m.y[i] = ov.y[i]; m.cb[i] = ov.cb[i]; m.cr[i] = ov.cr[i];
                            ov.alpha[i] = 0.f;
                            if (m.alpha[i] >= 0.5f) { mt = std::min(mt, r); mb = std::max(mb, r); }
                        }
                    if (mb >= 0) m.y0 = int(std::lround(cy - 0.5 * (mt + mb + 1)));
                    parts.push_back(std::move(m));
                }
                parts.push_back(std::move(ov));
                for (const auto& part : parts) composite(base_, outline_of(part, outline));
                for (const auto& part : parts) composite(base_, part);
            }
        }
    } else if (!lines.empty()) {
        throw std::invalid_argument("text lines given but no font (--font)");
    }
    // Last, so nothing burned in covers it.
    if (cfg_.edge_markers) draw_edge_markers(base_);
}

EdgeMarkerPattern edge_marker_pattern(int width, int height) {
    EdgeMarkerPattern p;
    p.width = width;
    p.height = height;
    p.thickness = 1;  // Jack, Dec 16: keep the edge markers 1 px
    return p;
}

void draw_edge_markers(Frame& f) {
    const auto pat = edge_marker_pattern(f.width, f.height);
    const int W = f.width, H = f.height, T = std::min({pat.thickness, W / 2, H / 2});
    // Written straight into the frame: 4:2:2 neutral chroma, with block
    // edges on even columns at every raster we support (W/16 is even), so
    // no chroma pair straddles black and white. Sides first, then the top
    // and bottom over the corners (the corners agree anyway).
    auto put = [&](int x, int y, bool white) {
        f.Y(x, y) = white ? 940 : 64;
        f.Cb(x / 2, y) = 512;
        f.Cr(x / 2, y) = 512;
    };
    for (int y = 0; y < H; ++y)
        for (int t = 0; t < T; ++t) {
            put(t, y, pat.left_white(y));
            put(W - 1 - t, y, pat.right_white(y));
        }
    for (int x = 0; x < W; ++x)
        for (int t = 0; t < T; ++t) {
            put(x, t, pat.top_white(x));
            put(x, H - 1 - t, pat.bottom_white(x));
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
    for (double v : cfg_.audio.carrier_shift_samples)
        if (v != 0.0) return true;
    return false;
}

}  // namespace valid::gen
