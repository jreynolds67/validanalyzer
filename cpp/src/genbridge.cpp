#include "valid/genbridge.hpp"

#include "valid/gen/file_output.hpp"
#include "valid/gen/qr_beacon.hpp"
#include "valid/gen/text.hpp"
#include "valid/json.hpp"
#include "valid/png.hpp"

#include <map>
#include <memory>
#include <mutex>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <system_error>

namespace valid::genbridge {

namespace fs = std::filesystem;

namespace {

double channel(const std::string& hex, std::size_t at) {
    return std::stoi(hex.substr(at, 2), nullptr, 16) / 255.0;
}

std::string hex_of(double r, double g, double b) {
    auto c = [](double v) { return static_cast<int>(std::lround(std::fmin(1.0, std::fmax(0.0, v)) * 255.0)); };
    char s[8];
    std::snprintf(s, sizeof s, "#%02X%02X%02X", c(r), c(g), c(b));
    return s;
}

}  // namespace

std::vector<gen::TextLine> to_gen(const idents::Text& t) {
    std::vector<gen::TextLine> out;
    for (const auto& l : t.lines) {
        gen::TextLine g;
        g.text = l.text;
        g.x = l.x;
        g.y = l.y;
        g.size = l.size;
        g.r = channel(l.color, 1);
        g.g = channel(l.color, 3);
        g.b = channel(l.color, 5);
        out.push_back(std::move(g));
    }
    return out;
}

idents::Offsets offsets_of(const gen::AudioConfig& a) {
    idents::Offsets o;
    o.global_ms = a.global_offset_ms;
    for (int i = 0; i < idents::kChannels; ++i) o.channel_ms[static_cast<std::size_t>(i)] = a.channel_offset_ms[static_cast<std::size_t>(i)];
    for (int i = 0; i < idents::kChannels; ++i) o.invert[static_cast<std::size_t>(i)] = a.invert[static_cast<std::size_t>(i)];
    for (int i = 0; i < idents::kChannels; ++i)
        o.phase_samples[static_cast<std::size_t>(i)] = a.carrier_shift_samples[static_cast<std::size_t>(i)];
    return o;
}

std::array<gen::ToneRole, gen::kChannels> to_gen(const idents::Tones& t) {
    std::array<gen::ToneRole, gen::kChannels> out{};
    for (int i = 0; i < gen::kChannels; ++i) out[static_cast<std::size_t>(i)] = gen::parse_tone_role(t[static_cast<std::size_t>(i)]);
    return out;
}

idents::Tones tones_of(const gen::AudioConfig& a) {
    idents::Tones t;
    for (int i = 0; i < gen::kChannels; ++i) t[static_cast<std::size_t>(i)] = gen::tone_role_name(a.tone[static_cast<std::size_t>(i)]);
    return t;
}

idents::Text text_of(const gen::GeneratorConfig& cfg, const std::string& fonts_dir) {
    idents::Text t;
    if (!cfg.font_path.empty() && !fonts_dir.empty()) {
        std::error_code ec;
        const fs::path font = fs::weakly_canonical(cfg.font_path, ec);
        const fs::path dir = fs::weakly_canonical(fonts_dir, ec);
        const std::string name = font.filename().string();
        if (!ec && font.parent_path() == dir && idents::safe_font_name(name)) t.font = name;
    }
    for (const auto& g : cfg.text) {
        idents::Line l;
        l.text = g.text;
        l.x = g.x;
        l.y = g.y;
        l.size = g.size;
        l.color = hex_of(g.r, g.g, g.b);
        t.lines.push_back(std::move(l));
    }
    return t;
}

genpanel::Hooks hooks(const gen::GeneratorConfig& base, gen::LiveGenerator* live, const std::string& fonts_dir) {
    genpanel::Hooks h;
    // The panel's voice settings, for renders (a live generator also gets
    // them on air).
    auto voice = std::make_shared<std::pair<std::mutex, gen::VoiceConfig>>();
    voice->second = (live ? live->settings() : base).audio.voice;
    h.initial_voice = voice->second;
    h.live_voice = [voice, live](const gen::VoiceConfig& v) {
        gen::validate(v);
        if (live) live->set_voice(v);
        std::lock_guard<std::mutex> lk(voice->first);
        voice->second = v;
    };
    h.render = [base, live, voice](const idents::Text& text, const std::string& font_path, const idents::Offsets& offs,
                            const idents::Tones& tones, const std::string& output_path,
                            const std::atomic<bool>& stop) -> std::string {
        gen::GeneratorConfig cfg = live ? live->settings() : base;
        cfg.font_path = font_path;
        cfg.text = to_gen(text);
        cfg.default_idents = false;  // the editor's list is the whole text; empty means none
        cfg.audio.global_offset_ms = offs.global_ms;
        for (int i = 0; i < idents::kChannels; ++i)
            cfg.audio.channel_offset_ms[static_cast<std::size_t>(i)] = offs.channel_ms[static_cast<std::size_t>(i)];
        for (int i = 0; i < idents::kChannels; ++i)
            cfg.audio.invert[static_cast<std::size_t>(i)] = offs.invert[static_cast<std::size_t>(i)];
        for (int i = 0; i < idents::kChannels; ++i)
            cfg.audio.carrier_shift_samples[static_cast<std::size_t>(i)] = offs.phase_samples[static_cast<std::size_t>(i)];
        cfg.audio.tone = to_gen(tones);
        {
            std::lock_guard<std::mutex> lk(voice->first);
            cfg.audio.voice = voice->second;
        }
        gen::FileOutputOptions o;
        o.path = output_path;
        o.progress = false;
        o.stop = &stop;
        try {
            gen::render_file(cfg, o);
        } catch (const std::exception& e) {
            std::error_code ec;
            fs::remove(output_path, ec);  // a partial file is worse than none
            return e.what();
        }
        return {};
    };
    // Placement preview: the same TextRenderer the generator composites
    // with, at the output raster, so box and glyphs match pixel for pixel.
    // One renderer per font file, kept (a font is a few MB at most).
    auto cache = std::make_shared<std::pair<std::mutex, std::map<std::string, std::shared_ptr<gen::TextRenderer>>>>();
    h.layout = [base, live, cache](const idents::Text& text, const std::string& font_path) -> std::string {
        const gen::GeneratorConfig cfg = live ? live->settings() : base;
        const gen::VideoFormat fmt = cfg.format;
        const auto coverage = [](const std::vector<float>& alpha, int w, int h) {
            std::vector<std::uint8_t> a(alpha.size());
            for (std::size_t i = 0; i < a.size(); ++i)
                a[i] = static_cast<std::uint8_t>(std::lround(std::fmin(1.0f, std::fmax(0.0f, alpha[i])) * 255.0f));
            return png::base64(png::encode_gray(a.data(), w, h, w));
        };
        std::string lines = "[";
        std::shared_ptr<gen::TextRenderer> tr;
        if (!font_path.empty()) {
            std::lock_guard<std::mutex> lk(cache->first);
            auto& slot = cache->second[font_path];
            if (!slot) slot = std::make_shared<gen::TextRenderer>(font_path);
            tr = slot;
        }
        for (const auto& g : to_gen(text)) {
            if (lines.size() > 1) lines += ',';
            if (!tr) { lines += "null"; continue; }
            const gen::Overlay ov = tr->render(g, fmt.width, fmt.height);
            json::Object o;
            o.add("x0", ov.x0).add("y0", ov.y0).add("w", ov.width).add("h", ov.height);
            if (ov.width > 0 && ov.height > 0) o.add("png", coverage(ov.alpha, ov.width, ov.height));
            lines += o.str();
        }
        lines += "]";
        // The generator's own format and level labels, which it draws
        // whatever the text is: shown so the operator can keep clear of them.
        std::string fixed = "[";
        if (tr)
            for (const auto& label : gen::centre_labels(*tr, cfg)) {
                const auto b = gen::centre_label_box(label);
                if (b.width <= 0) continue;
                if (fixed.size() > 1) fixed += ',';
                fixed += json::Object().add("what", label.what).add("text", label.text).add("x0", b.x0).add("y0", b.y0)
                             .add("w", b.width).add("h", b.height).add("png", coverage(b.alpha, b.width, b.height)).str();
            }
        fixed += "]";
        // The QR code where the output engine draws it, with a sample code
        // in it (the real one changes with the clock). Sent also while it is
        // hidden; the page shows it when the QR code is on.
        gen::QrBeacon beacon(fmt, cfg.lead_in_frames);
        const gen::QrBox qb = beacon.box();
        std::vector<std::uint8_t> luma(static_cast<std::size_t>(fmt.width) * static_cast<std::size_t>(fmt.height));
        beacon.draw_luma8(luma.data(), fmt.width, beacon.symbol(0, 0, {0x00, 0x80}));
        const std::string qr =
            json::Object().add("x0", qb.x0).add("y0", qb.y0).add("w", qb.size).add("h", qb.size)
                .add("png", png::base64(png::encode_gray(
                                luma.data() + static_cast<std::size_t>(qb.y0) * static_cast<std::size_t>(fmt.width) + qb.x0,
                                qb.size, qb.size, fmt.width))).str();
        return json::Object().add("width", fmt.width).add("height", fmt.height).add_raw("lines", lines)
            .add_raw("fixed", fixed).add_raw("qr", qr).str();
    };
    if (live) {
        h.live_text = [live](const idents::Text& text, const std::string& font_path) {
            live->set_text(font_path, to_gen(text), false);
        };
        h.live_offsets = [live](const idents::Offsets& o) {
            std::array<double, gen::kChannels> ch{};
            for (int i = 0; i < gen::kChannels; ++i) ch[static_cast<std::size_t>(i)] = o.channel_ms[static_cast<std::size_t>(i)];
            std::array<bool, gen::kChannels> inv{};
            for (int i = 0; i < gen::kChannels; ++i) inv[static_cast<std::size_t>(i)] = o.invert[static_cast<std::size_t>(i)];
            std::array<double, gen::kChannels> ph{};
            for (int i = 0; i < gen::kChannels; ++i) ph[static_cast<std::size_t>(i)] = o.phase_samples[static_cast<std::size_t>(i)];
            live->set_offsets(o.global_ms, ch, inv, ph);
        };
        h.live_tones = [live](const idents::Tones& t) { live->set_tones(to_gen(t)); };
        h.live_qr = [live](bool show) { live->set_show_qr(show); };
        h.live_picture = [live](const std::string& circle, bool edges) {
            live->set_picture(gen::parse_circle_mode(circle), edges);
        };
        const gen::GeneratorConfig on_air = live->settings();
        h.initial_tones = tones_of(on_air.audio);
        h.initial_show_qr = on_air.show_qr;
        h.initial_circle = gen::circle_mode_name(on_air.clock.circle);
        h.initial_edge_markers = on_air.edge_markers;
        h.initial_offsets = offsets_of(on_air.audio);
        h.initial_text = text_of(on_air, fonts_dir);
        h.live_name = live->live_name();
    }
    return h;
}

}  // namespace valid::genbridge
