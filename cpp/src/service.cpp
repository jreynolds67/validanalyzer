#include "valid/service.hpp"
#include "valid/idents.hpp"

#include "valid/decklink/capture.hpp"
#include "valid/decklink/mock.hpp"
#include "valid/blits.hpp"
#include "valid/auto_reader.hpp"
#include "valid/glass.hpp"
#include "valid/qrmon.hpp"
#include "valid/meter.hpp"

#include "valid/gen/loopback.hpp"

#include "valid/ingest.hpp"
#include "valid/json.hpp"
#include "valid/logfile.hpp"
#include "valid/profile.hpp"
#include "valid/st2110.hpp"
#include "valid/dsp.hpp"
#include <set>
#include "valid/live.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string_view>

namespace fs = std::filesystem;

namespace valid::service {

namespace {

constexpr double kWebStatusIntervalS = 0.5;  // display model refresh to the web UI
// Built-in generator self-calibration: cycles of the zero-offset live
// stream read before its K_cal is set (every channel reads each cycle).
constexpr int kSelfCalCycles = 3;
constexpr const char* kSelfCalLock =
    "the built-in generator is measuring its path bias (all offsets at 0); offsets can be changed once it is done";
constexpr double kMeterIntervalS = 1.0 / 15;  // audio meters to the web UI (wall clock: display only)
// Capture queue between the source and the analyzer: about 1 s of 1080p
// luma. The longest analysis burst measured is the tone re-acquisition after
// a discontinuity, ~0.6 s on 8 cores (16 channels' first f0 estimates);
// steady-state bursts are ~0.05 s.
constexpr std::size_t kIngestBufferBytes = 128u << 20;
constexpr std::size_t kMaxAnalysisErrors = 5;  // within 60 s of stream time
// Input watchdog (wall clock): no unit at all from the source for this long
// (a card or flow that stopped calling back, a stalled decoder) resets the
// measurement and shows NO_INPUT, so nothing old is shown as current.
constexpr double kInputStallS = 2.0;

std::string resolve(const fs::path& base, const std::string& p) {
    if (p.empty()) return p;
    const fs::path x(p);
    return (x.is_absolute() ? x : base / x).lexically_normal().string();
}

bool get_bool(const json::Value& v, std::string_view key, bool dflt, const std::string& where) {
    const auto* x = v.find(key);
    if (!x) return dflt;
    if (x->type() != json::Value::Type::Bool) throw std::runtime_error(where + ": \"" + std::string(key) + "\" must be true or false");
    return x->as_bool();
}

// Generator settings shared by input.type "generator" (the in-app loopback)
// and "output" (DeckLink playout).
gen::GeneratorConfig parse_generator(const json::Value& in, const fs::path& base, const std::string& where) {
    gen::GeneratorConfig g;
    try {
        g.format = gen::find_format(in.string("format").value_or("1080p59.94"));
        g.background = gen::parse_background(in.string("background").value_or("pathological"));
        g.audio.tone_dbfs = in.number("level_dbfs").value_or(g.audio.tone_dbfs);
        // As valid generate --level-dbfs: this level goes on the wire.
        if (!(g.audio.tone_dbfs >= gen::kMinToneDbfs && g.audio.tone_dbfs <= gen::kMaxToneDbfs))
            throw std::runtime_error("level_dbfs must be -30 to -12 dBFS");
        g.audio.global_offset_ms = in.number("offset_ms").value_or(0.0);
        if (const auto* co = in.find("channel_offsets_ms")) {
            if (!co->is_object()) throw std::runtime_error("channel_offsets_ms must be an object");
            for (const auto& [k, v] : co->as_object()) {
                char* end = nullptr;
                const long ch = std::strtol(k.c_str(), &end, 10);
                if (*end || ch < 1 || ch > gen::kChannels || !v.is_number())
                    throw std::runtime_error("channel_offsets_ms keys are channels 1-16, values ms");
                g.audio.channel_offset_ms[static_cast<std::size_t>(ch - 1)] = v.as_number();
            }
        }
        if (const auto* inv = in.find("invert_channels")) {
            if (!inv->is_array()) throw std::runtime_error("invert_channels must be an array of channels 1-16");
            for (const auto& v : inv->as_array()) {
                const double ch = v.is_number() ? v.as_number() : 0;
                if (ch < 1 || ch > gen::kChannels || ch != std::floor(ch))
                    throw std::runtime_error("invert_channels must be an array of channels 1-16");
                g.audio.invert[static_cast<std::size_t>(ch - 1)] = true;
            }
        }
        g.audio.tone = gen::tone_preset(in.string("tones").value_or("valid"));
        if (const auto bv = in.string("blits_variant")) g.audio.blits = gen::parse_blits_variant(*bv);
        if (const auto* br = in.find("blits_ring")) {  // older key: false = a plain (Blank) circle
            if (br->type() != json::Value::Type::Bool) throw std::runtime_error("blits_ring must be true or false");
            g.clock.circle = br->as_bool() ? gen::CircleMode::Blits : gen::CircleMode::Blank;
        }
        if (const auto c = in.string("circle")) g.clock.circle = gen::parse_circle_mode(*c);
        if (const auto* ct = in.find("channel_tones")) {
            if (!ct->is_object()) throw std::runtime_error("channel_tones must be an object");
            for (const auto& [k, v] : ct->as_object()) {
                char* end = nullptr;
                const long ch = std::strtol(k.c_str(), &end, 10);
                if (*end || ch < 1 || ch > gen::kChannels || !v.is_string())
                    throw std::runtime_error("channel_tones keys are channels 1-16, values valid/L/R/C/LFE/Ls/Rs or L2..Rs2");
                g.audio.tone[static_cast<std::size_t>(ch - 1)] = gen::parse_tone_role(v.as_string());
            }
        }
        for (double v : g.audio.channel_offset_ms)
            if (!(std::abs(v + g.audio.global_offset_ms) <= 6000.0))
                throw std::runtime_error("total channel offset must be within +/-6000 ms");
        g.font_path = resolve(base, in.string("font").value_or(""));
        if (const auto* t = in.find("text")) {
            if (!t->is_array()) throw std::runtime_error("text must be an array of \"x,y,size,#RRGGBB,TEXT\"");
            for (const auto& line : t->as_array()) {
                if (!line.is_string()) throw std::runtime_error("text entries must be strings");
                g.text.push_back(gen::parse_text_line(line.as_string()));
            }
        }
        g.default_idents = get_bool(in, "default_idents", true, where);
        // "edge_dashes" is the older name of the edge markers switch.
        g.edge_markers = get_bool(in, "edge_markers", get_bool(in, "edge_dashes", true, where), where);
        g.show_qr = get_bool(in, "show_qr", true, where);
        if (const auto* vo = in.find("voice")) g.audio.voice = idents::parse_voice(*vo);
    } catch (const std::exception& e) {
        throw std::runtime_error(where + ": " + e.what());
    }
    return g;
}

}  // namespace

std::string utc_now() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto ms = duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000;
    const std::time_t tt = system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &tt);
#else
    gmtime_r(&tt, &tm);
#endif
    char buf[96];  // room for any int the compiler cannot bound
    std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tm.tm_year + 1900, tm.tm_mon + 1,
                  tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, static_cast<int>(ms));
    return buf;
}

Config load_config(const std::string& path) {
    Config c;
    c.config_path = path;
    const fs::path base = fs::absolute(path).parent_path();
    json::Value doc;
    try {
        doc = json::parse_file(path);
    } catch (const std::exception& e) {
        throw std::runtime_error(path + ": " + e.what());
    }
    if (!doc.is_object()) throw std::runtime_error(path + ": not a JSON object");

    const auto* in = doc.find("input");
    if (!in || !in->is_object()) throw std::runtime_error(path + ": missing \"input\" object");
    c.input_type = in->string("type").value_or("file");
    if (c.input_type == "file") {
        c.input_path = resolve(base, in->string("path").value_or(""));
        if (c.input_path.empty()) throw std::runtime_error(path + ": input.path is required for a file input");
        c.input_audio_path = resolve(base, in->string("audio_path").value_or(""));
        c.realtime = get_bool(*in, "realtime", true, path);
        c.loop = get_bool(*in, "loop", false, path);
    } else if (c.input_type == "generator") {
        // The in-app loopback: generator output straight into the reader.
        c.generator = parse_generator(*in, base, path + ": input");
        c.realtime = get_bool(*in, "realtime", true, path);
        const double mf = in->number("max_frames").value_or(0.0);
        if (!(mf >= 0 && mf == std::floor(mf))) throw std::runtime_error(path + ": input.max_frames must be a whole number >= 0");
        c.generator_max_frames = static_cast<long long>(mf);
    } else if (c.input_type == "decklink") {
        // Live capture (spec 5.2). "device": an index from `valid devices`,
        // part of a device name, or "mock" (the software loopback card).
        c.decklink_device = in->string("device").value_or("0");
        c.decklink_mode = in->string("mode").value_or("1080p59.94");
        c.decklink_channels = static_cast<int>(in->number("channels").value_or(16));
        try {
            decklink::find_mode(c.decklink_mode);
        } catch (const std::exception& e) {
            throw std::runtime_error(path + ": input.mode: " + e.what());
        }
        if (c.decklink_channels < 1 || c.decklink_channels > 64)
            throw std::runtime_error(path + ": input.channels must be 1-64");
        if (const auto v = in->number("mock_ptp_offset_us")) {
            if (c.decklink_device != "mock")
                throw std::runtime_error(path + ": input.mock_ptp_offset_us is for device \"mock\" only");
            if (!(std::fabs(*v) <= 1e6)) throw std::runtime_error(path + ": input.mock_ptp_offset_us must be within ±1 s");
            c.mock_ptp_offset_us = *v;
        }
        if (const auto* m = in->find("mock_st2110")) {
            if (c.decklink_device != "mock")
                throw std::runtime_error(path + ": input.mock_st2110 needs device \"mock\"");
            if (m->type() == json::Value::Type::Bool) {
                if (m->as_bool()) c.decklink_mock_ip = decklink::MockIp{};
            } else if (m->is_object()) {
                decklink::MockIp ip;
                ip.ptp_locked = get_bool(*m, "ptp_locked", true, path);
                ip.margin_ns = static_cast<long long>(m->number("margin_ns").value_or(double(ip.margin_ns)));
                ip.grandmaster = m->string("grandmaster").value_or(ip.grandmaster);
                ip.channel_order = m->string("channel_order").value_or("");
                ip.ptime_ms = m->number("ptime_ms").value_or(ip.ptime_ms);
                if (const auto* files = m->find("audio_sdp_files")) {
                    if (!files->is_array())
                        throw std::runtime_error(path + ": input.mock_st2110.audio_sdp_files must be a list");
                    for (const auto& f : files->as_array()) {
                        if (!f.is_string())
                            throw std::runtime_error(path + ": input.mock_st2110.audio_sdp_files must be file names");
                        const auto file = resolve(base, f.as_string());
                        std::ifstream is(file, std::ios::binary);
                        if (!is) throw std::runtime_error(path + ": cannot read SDP file " + file);
                        ip.audio_sdps.emplace_back(std::istreambuf_iterator<char>(is), std::istreambuf_iterator<char>());
                    }
                }
                c.decklink_mock_ip = std::move(ip);
            } else {
                throw std::runtime_error(path + ": input.mock_st2110 must be true/false or an object");
            }
        }
    } else {
        throw std::runtime_error(path + ": input.type must be \"file\", \"generator\" or \"decklink\"");
    }

    // Generator out (spec 5.2c, 15.3): the generator played out of a card.
    if (const auto* o = doc.find("output")) {
        if (!o->is_object()) throw std::runtime_error(path + ": \"output\" must be an object");
        c.output_enabled = get_bool(*o, "enabled", true, path);
        const std::string type = o->string("type").value_or("decklink");
        if (type != "decklink") throw std::runtime_error(path + ": output.type must be \"decklink\"");
        c.output_device = o->string("device").value_or("0");
        c.output_preroll_frames = static_cast<int>(o->number("preroll_frames").value_or(60));
        if (c.output_preroll_frames < 2 || c.output_preroll_frames > 600)
            throw std::runtime_error(path + ": output.preroll_frames must be 2-600");
        c.output_generator = parse_generator(*o, base, path + ": output");
        if (c.output_enabled && c.input_type == "generator")
            throw std::runtime_error(path + ": \"output\" and the in-app loopback input are exclusive "
                                     "(use input.type \"decklink\" with device \"mock\" to loop the output back)");
    }

    // NTP: time.nist.gov, falling back to time.google.com, unless the
    // config names others ("" turns NTP or the fallback off). Servers saved
    // from the web UI's Settings (clock.settings_file) win over both.
    c.clock.ntp_server = utc::kDefaultNtpServer;
    c.clock.fallback_server = utc::kDefaultNtpFallback;
    std::string clock_file = resolve(base, "clock_settings.json");
    if (const auto* k = doc.find("clock")) {
        if (!k->is_object()) throw std::runtime_error(path + ": \"clock\" must be an object");
        c.clock.ntp_server = k->string("ntp_server").value_or(c.clock.ntp_server);
        c.clock.fallback_server = k->string("fallback_server").value_or(c.clock.fallback_server);
        if (const auto f = k->string("settings_file")) clock_file = resolve(base, *f);
        c.clock.interval_s = k->number("interval_s").value_or(64.0);
        c.clock.max_delay_ms = k->number("max_delay_ms").value_or(250.0);
        if (c.clock.interval_s < 1 || c.clock.interval_s > 3600 || c.clock.max_delay_ms <= 0)
            throw std::runtime_error(path + ": clock needs 1 <= interval_s <= 3600 and max_delay_ms > 0");
    }

    c.mode = doc.string("mode").value_or("AUTO");
    if (c.mode != "AUTO" && c.mode != "VALID" && c.mode != "GLASS")
        throw std::runtime_error(path + ": mode must be \"AUTO\", \"VALID\" or \"GLASS\"");
    if (const auto* g = doc.find("glass")) {
        if (!g->is_object()) throw std::runtime_error(path + ": \"glass\" must be an object");
        c.glass_distance_m = g->number("distance_m").value_or(0.0);
        c.glass_shutter_fraction = g->number("shutter_fraction").value_or(0.5);
        c.glass_phone_model = g->string("phone_model").value_or("");
        if (c.glass_distance_m < 0 || c.glass_distance_m > 50 || c.glass_shutter_fraction < 0 || c.glass_shutter_fraction > 1)
            throw std::runtime_error(path + ": glass needs 0 <= distance_m <= 50 and 0 <= shutter_fraction <= 1");
        if (const auto* r = g->find("roi")) {
            if (!r->is_array() || r->as_array().size() != 4)
                throw std::runtime_error(path + ": glass.roi must be [x, y, w, h]");
            std::array<int, 4> v{};
            for (std::size_t i = 0; i < 4; ++i) {
                if (!r->as_array()[i].is_number()) throw std::runtime_error(path + ": glass.roi must be numbers");
                v[i] = static_cast<int>(r->as_array()[i].as_number());
            }
            if (v[0] < 0 || v[1] < 0 || v[2] < 8 || v[3] < 8)
                throw std::runtime_error(path + ": glass.roi needs x, y >= 0 and w, h >= 8");
            c.glass_roi = v;
        }
    }
    c.profile_path = resolve(base, doc.string("profile").value_or(""));
    c.profile_dir = resolve(base, doc.string("profile_dir").value_or(""));
    if (c.mode == "VALID" && c.profile_path.empty() == c.profile_dir.empty())
        throw std::runtime_error(path + ": give exactly one of \"profile\" or \"profile_dir\"");
    if (!c.profile_path.empty() && !c.profile_dir.empty())
        throw std::runtime_error(path + ": give only one of \"profile\" or \"profile_dir\"");
    c.allow_profile_mismatch = get_bool(doc, "allow_profile_mismatch", false, path);
    c.calibration_path = resolve(base, doc.string("calibration").value_or(""));

    if (const auto* labels = doc.find("channel_labels")) {
        if (!labels->is_object()) throw std::runtime_error(path + ": channel_labels must be an object");
        for (const auto& [k, v] : labels->as_object()) {
            char* end = nullptr;
            const long ch = std::strtol(k.c_str(), &end, 10);
            if (*end || ch < 1 || ch > 64 || !v.is_string())
                throw std::runtime_error(path + ": channel_labels keys are channel numbers, values strings");
            c.channel_labels[static_cast<int>(ch)] = v.as_string();
        }
    }
    if (const auto* log = doc.find("log")) {
        c.log_stdout = get_bool(*log, "stdout", true, path);
        c.log_file = resolve(base, log->string("file").value_or(""));
        c.log_retention_days = static_cast<int>(log->number("retention_days").value_or(c.log_retention_days));
        c.log_max_file_mb = log->number("max_file_mb").value_or(c.log_max_file_mb);
        if (c.log_retention_days < 0 || c.log_max_file_mb < 0)
            throw std::runtime_error(path + ": log.retention_days and log.max_file_mb must be >= 0");
    }
    c.status_interval_s = doc.number("status_interval_s").value_or(c.status_interval_s);
    if (c.status_interval_s <= 0) throw std::runtime_error(path + ": status_interval_s must be > 0");
    if (const auto* a = doc.find("analyzer")) {
        c.filter_window = static_cast<int>(a->number("filter_window").value_or(c.filter_window));
        c.analysis_interval_s = a->number("analysis_interval_s").value_or(c.analysis_interval_s);
        c.video_window_cycles = a->number("video_window_cycles").value_or(c.video_window_cycles);
        if (c.filter_window < 1 || c.analysis_interval_s <= 0 || c.video_window_cycles < 1)
            throw std::runtime_error(path + ": analyzer settings out of range");
    }
    c.web.clock_file = clock_file;
    c.web.clock_config_primary = c.clock.ntp_server;
    c.web.clock_config_fallback = c.clock.fallback_server;
    if (!clock_file.empty() && fs::exists(clock_file)) {
        try {
            const auto saved = json::parse_file(clock_file);
            c.clock.ntp_server = saved.string("ntp_server").value_or(c.clock.ntp_server);
            c.clock.fallback_server = saved.string("fallback_server").value_or(c.clock.fallback_server);
        } catch (const std::exception& e) {
            throw std::runtime_error(clock_file + ": " + e.what());
        }
    }
    c.web.ui_file = resolve(base, "web_ui.json");  // web.ui_file: "" turns saving layout defaults off
    if (const auto* w = doc.find("web")) {
        if (!w->is_object()) throw std::runtime_error(path + ": \"web\" must be an object");
        c.web_enabled = get_bool(*w, "enabled", true, path);
        c.web.host = w->string("host").value_or(c.web.host);
        c.web.port = static_cast<int>(w->number("port").value_or(c.web.port));
        c.web.static_dir = resolve(base, w->string("static_dir").value_or(""));
        if (c.web.port < 0 || c.web.port > 65535) throw std::runtime_error(path + ": web.port out of range");
        if (const auto* pv = w->find("preview")) {
            if (!pv->is_object()) throw std::runtime_error(path + ": web.preview must be an object");
            c.web.preview = get_bool(*pv, "enabled", true, path);
            c.web.preview_fps = pv->number("fps").value_or(c.web.preview_fps);
            c.web.preview_width = static_cast<int>(pv->number("width").value_or(c.web.preview_width));
            c.web.preview_quality = static_cast<int>(pv->number("quality").value_or(c.web.preview_quality));
            c.web.preview_color = get_bool(*pv, "color", c.web.preview_color, path);
            if (c.web.preview_fps < 0 || c.web.preview_fps > 60 || c.web.preview_width < 64 ||
                c.web.preview_quality < 1 || c.web.preview_quality > 100)
                throw std::runtime_error(path + ": web.preview needs 0 <= fps <= 60, width >= 64, 1 <= quality <= 100");
        }
        if (const auto* ct = w->find("controls")) {
            if (!ct->is_object()) throw std::runtime_error(path + ": web.controls must be an object");
            c.web.controls = get_bool(*ct, "enabled", true, path);
            c.web.control_token = ct->string("token").value_or("");
        }
        // Readout table columns: a default set of hidden columns, and the
        // file the page saves its own default to (next to the config).
        if (const auto uf = w->string("ui_file")) c.web.ui_file = resolve(base, *uf);
        if (const auto* cols = w->find("columns")) {
            const auto* h = cols->is_object() ? cols->find("hidden") : nullptr;
            if (!h || !h->is_array()) throw std::runtime_error(path + ": web.columns needs \"hidden\": [column keys]");
            c.web.default_hidden_columns.clear();
            for (const auto& v : h->as_array()) {
                if (!v.is_string()) throw std::runtime_error(path + ": web.columns.hidden must hold strings");
                c.web.default_hidden_columns.push_back(v.as_string());
            }
        }
    }
    if (const auto* g = doc.find("generator")) {
        if (!g->is_object()) throw std::runtime_error(path + ": \"generator\" must be an object");
        c.panel_enabled = get_bool(*g, "enabled", true, path);
        auto& o = c.panel;
        o.text_file = resolve(base, g->string("text_file").value_or("generator_text.json"));
        o.fonts_dir = resolve(base, g->string("fonts_dir").value_or("fonts"));
        o.output_dir = resolve(base, g->string("output_dir").value_or("renders"));
        if (c.panel_enabled && !c.web_enabled)
            throw std::runtime_error(path + ": \"generator\" needs \"web\" enabled (it is edited in the web UI)");
        c.web.generator = c.panel_enabled;
        c.web.fonts_dir = o.fonts_dir;
    }
    if (const auto* d = doc.find("display")) {
        c.green_ms = d->number("green_ms").value_or(c.green_ms);
        c.amber_ms = d->number("amber_ms").value_or(c.amber_ms);
        if (c.green_ms <= 0 || c.amber_ms < c.green_ms)
            throw std::runtime_error(path + ": display thresholds need 0 < green_ms <= amber_ms");
    }
    return c;
}

std::unique_ptr<source::Source> open_source(const Config& cfg, const std::atomic<bool>* stop) {
    if (cfg.input_type == "file") {
        source::FileOptions o;
        o.path = cfg.input_path;
        o.audio_path = cfg.input_audio_path;
        o.realtime = cfg.realtime;
        o.loop = cfg.loop;
        o.stop = stop;
        return std::make_unique<source::FileSource>(std::move(o));
    }
    if (cfg.input_type == "generator") {
        gen::LoopbackOptions o;
        o.realtime = cfg.realtime;
        o.max_frames = cfg.generator_max_frames;
        o.stop = stop;
        o.utc_now = [] { return utc::process_clock().now_ns(); };
        o.utc_quality = [] { return utc::quality(utc::process_clock().status()); };
        try {
            return std::make_unique<gen::LoopbackSource>(cfg.generator, o);
        } catch (const std::exception& e) {
            throw source::SourceError(std::string("generator: ") + e.what());
        }
    }
    if (cfg.input_type == "decklink") {
        decklink::CaptureOptions o;
        o.device = cfg.decklink_device;
        o.mode = cfg.decklink_mode;
        o.audio_channels = cfg.decklink_channels;
        o.stop = stop;
        if (cfg.decklink_device == "mock") {
            auto mock = decklink::shared_mock();
            mock->set_ip(cfg.decklink_mock_ip);
            mock->set_ptp(cfg.mock_ptp_offset_us.has_value(), std::llround(cfg.mock_ptp_offset_us.value_or(0) * 1000));
            o.card = mock;
        }
        return std::make_unique<decklink::DeckLinkSource>(std::move(o));
    }
    throw source::SourceError("input type \"" + cfg.input_type + "\" is not implemented yet");
}

std::unique_ptr<decklink::GeneratorOutput> open_output(const Config& cfg) {
    if (!cfg.output_enabled) return nullptr;
    decklink::PlayoutOptions o;
    o.device = cfg.output_device;
    o.preroll_frames = cfg.output_preroll_frames;
    o.utc_now = [] { return utc::process_clock().now_ns(); };
    o.utc_quality = [] { return utc::quality(utc::process_clock().status()); };
    try {
        return std::make_unique<decklink::GeneratorOutput>(cfg.output_generator, o);
    } catch (const std::exception& e) {
        throw std::runtime_error(std::string("output: ") + e.what());
    }
}

Summary run(const Config& cfg, source::Source& src, const std::vector<std::ostream*>& out,
            const std::atomic<bool>& stop, web::Server* web, const decklink::GeneratorOutput* output) {
    Summary sum;
    // Recent events, for clients that connect later.
    std::deque<std::pair<std::string, std::string>> recent;  // (t, text)
    // A log stream that stops taking lines (a full disk, a removed drive)
    // is reported once, on the other streams and the web UI, and in every
    // status line until it takes lines again (audit 3 M3).
    std::string log_error;
    auto write = [&](const json::Object& o, const char* type) {
        const std::string s = o.str();
        std::string failed;
        for (auto* os : out) {
            *os << s << '\n';
            os->flush();
            if (!os->good()) {
                failed = "log write failed";
                if (auto* rl = dynamic_cast<logfile::RotatingLog*>(os); rl && !rl->error().empty()) failed = rl->error();
                os->clear();  // retried with the next line
            }
        }
        if (web && std::string_view(type) != "status_log") web->publish(type, s);  // UI gets its own status
        if (failed.empty() != log_error.empty()) {
            const bool now_failing = !failed.empty();
            log_error = failed;
            json::Object e;
            e.add("t", utc_now()).add("type", "event").add("text", now_failing ? failed : std::string("log writes resumed"));
            const std::string es = e.str();
            for (auto* os : out) { *os << es << '\n'; os->flush(); os->clear(); }
            if (web) web->publish("event", es);
            std::fprintf(stderr, "valid run: %s\n", now_failing ? failed.c_str() : "log writes resumed");
        }
    };
    auto line = [](const char* type) {
        json::Object o;
        o.add("t", utc_now()).add("type", type);
        return o;
    };
    auto event = [&](double stream_t, const std::string& text) {
        auto o = line("event");
        o.add("stream_t", stream_t).add("text", text);
        recent.emplace_back(utc_now(), text);
        while (recent.size() > 50) recent.pop_front();
        write(o, "event");
    };
    auto fail = [&](int code, const std::string& msg) {
        if (web) {
            json::Object st;
            st.add("type", "status").add("state", code == kRefused ? "REFUSED" : "ERROR").add("error", msg)
                .add("format", src.format().describe()).add("source", src.source_class());
            web->set_status(st.str());
        }
        write(line("error").add("message", msg), "error");
        sum.exit_code = code;
        sum.reason = msg;
        write(line("stop").add("reason", msg).add("exit_code", code).add("frames", sum.frames)
                  .add("measurements", sum.measurements), "stop");
        return sum;
    };

    const auto fmt = src.format();
    const std::string src_class = src.source_class();

    // Profile: explicit, or selected from a directory by the input format.
    // Readers: AUTO runs both and shows whichever signal is present;
    // VALID or GLASS pins one. The VALID reader needs a source profile;
    // in AUTO, an input no profile covers (a 720p30 camera) reads Glass only.
    profile::SourceProfile prof;
    bool use_valid = cfg.mode != "GLASS";
    const bool use_glass = cfg.mode != "VALID";
    std::string no_valid_why;
    try {
        if (!use_valid) {
            // Glass only: no clock to profile.
        } else if (!cfg.profile_path.empty()) {
            prof = profile::load(cfg.profile_path);
        } else if (!cfg.profile_dir.empty()) {
            std::vector<std::string> report;
            auto sel = profile::select(cfg.profile_dir, fmt, &report);
            if (!sel) {
                std::string why = "no profile in '" + cfg.profile_dir + "' matches input " + fmt.describe();
                for (const auto& r : report) why += "; " + r;
                if (!use_glass) return fail(kRefused, why);
                use_valid = false;
                no_valid_why = why;
            } else {
                prof = *sel;
            }
        } else {
            use_valid = false;
            no_valid_why = "no profile configured";
        }
    } catch (const std::exception& e) {
        return fail(kError, std::string("profile: ") + e.what());
    }

    calibration::Store cal;
    try {
        cal = calibration::load(cfg.calibration_path);
    } catch (const std::exception& e) {
        return fail(kError, std::string("calibration: ") + e.what());
    }
    // K_cal keys: Glass calibrates per phone model (spec 8.3). The model
    // comes from the phone's own QR code (field 03) once one is read; until
    // then from the config's glass.phone_model, if any.
    const std::string glass_cfg_mode =
        cfg.glass_phone_model.empty() ? std::string("GLASS") : "GLASS:" + cfg.glass_phone_model;
    std::string glass_cal_mode = glass_cfg_mode;
    auto kcal_valid = use_valid ? cal.find("VALID", fmt.video_key(), src_class) : std::nullopt;
    auto kcal_glass = use_glass ? cal.find(glass_cal_mode, fmt.video_key(), src_class) : std::nullopt;
    auto kcal_for = [&](std::string_view mode) { return mode == "GLASS" ? kcal_glass : kcal_valid; };
    const auto& kcal = use_valid ? kcal_valid : kcal_glass;  // the start line's

    {
        auto s = line("start");
        s.add("version", kVersion).add("config", cfg.config_path).add("source", src_class)
            .add("input", src.describe()).add("format", fmt.describe()).add("mode", cfg.mode).add("valid_reader", use_valid)
            .add("glass_reader", use_glass).add("profile", prof.name)
            .add("profile_path", prof.path).add("profile_verified", prof.verified);
        if (kcal) s.add("k_cal_ms", kcal->k_cal_ms, 4).add("calibration", cal.path);
        else s.add_null("k_cal_ms").add("calibration", cal.path.empty() ? "none" : cal.path);
        write(s, "start");
    }
    auto check = use_valid ? profile::check(prof, fmt) : profile::FormatCheck{};
    if (!use_valid) check.ok = true;
    if (!check.ok && !cfg.allow_profile_mismatch) {
        std::string why = "profile '" + prof.name + "' does not match input " + fmt.describe();
        for (const auto& p : check.problems) why += "; " + p;
        return fail(kRefused, why);
    }
    if (!no_valid_why.empty()) event(0.0, "VALID reader off (" + no_valid_why + "); reading MatchBox Glass only");
    // The built-in generator calibrates itself (Jack, Dec 14) from the
    // live stream: every offset, inversion and phase shift goes to 0 and
    // offset/tone changes are refused until the reader has measured
    // kSelfCalCycles cycles of it (LOCKED readings only); the median of those readings is the
    // path's K_cal. Then the configured offsets go back on air. An entry
    // in the calibration file still wins.
    auto* loopback = dynamic_cast<gen::LoopbackSource*>(&src);
    bool self_cal = use_valid && !kcal_valid && loopback;
    double self_cal_from = -1;            // stream time the zeroed signal is on air
    std::vector<double> self_cal_deltas;  // cycle readings since then
    std::set<long long> self_cal_cycles;
    struct ReleaseOnExit {
        gen::LoopbackSource* src;
        web::Server* web;
        bool* active;
        ~ReleaseOnExit() {
            if (!*active) return;
            src->end_hold();
            if (web) web->set_generator_lock("");
        }
    } self_cal_guard{loopback, web, &self_cal};
    if (self_cal) {
        loopback->begin_hold();
        if (web) web->set_generator_lock(kSelfCalLock);
        event(0.0, "built-in generator: calibrating its path bias from the live stream, all offsets at 0; offset changes are locked until done");
    } else if (use_valid && !kcal_valid) {
        event(0.0, "no K_cal for VALID " + fmt.video_key() + " from a " + src_class + " source: readings are UNCAL");
    }
    if (use_glass && !kcal_glass)
        event(0.0, "no K_cal for " + glass_cal_mode + " " + fmt.video_key() + " from a " + src_class +
                       " source: Glass readings are UNCAL");

    live::Config lc;
    lc.profile = prof;
    lc.format = fmt;
    lc.allow_profile_mismatch = cfg.allow_profile_mismatch;
    lc.filter_window = cfg.filter_window;
    lc.analysis_interval_s = cfg.analysis_interval_s;
    lc.video_window_cycles = cfg.video_window_cycles;
    std::unique_ptr<live::Analyzer> valid_reader;
    std::unique_ptr<glass::Analyzer> glass_reader;
    if (use_glass) {
        glass::Config gc;
        gc.format = fmt;
        gc.distance_m = cfg.glass_distance_m;
        gc.shutter_fraction = cfg.glass_shutter_fraction;
        gc.roi = cfg.glass_roi;
        gc.filter_window = std::min(cfg.filter_window, 3);  // Glass sessions are short: 3 cycles = 12 s
        glass_reader = std::make_unique<glass::Analyzer>(gc);
    }
    if (use_valid) valid_reader = std::make_unique<live::Analyzer>(lc);
    live::AutoReader an(std::move(valid_reader), std::move(glass_reader));

    auto label = [&](int ch) {
        const auto it = cfg.channel_labels.find(ch);
        return it == cfg.channel_labels.end() ? std::string() : it->second;
    };
    auto corrected = [&](double raw, std::string_view mode) -> std::optional<double> {
        const auto k = kcal_for(mode);
        if (!k) return std::nullopt;
        return raw - k->k_cal_ms;
    };
    const bool overridden = !check.ok;

    // Wall-clock time (QR Notes part 7): NTP status, and the input's
    // timeline on UTC, for absolute latency against a QR code's T.
    utc::Clock& clock = utc::process_clock();
    utc::Timeline input_utc;
    // QR sources in the picture: Glass phones, MatchBox generators (ours too).
    qrmon::Monitor qr_sources;
    // Auto K_cal key: GLASS:<model> from the Glass phone's QR code. A
    // model with no entry falls back to the configured key's entry.
    auto glass_model_from_qr = [&](double t) {
        const auto* p = qr_sources.primary();
        if (!p || !p->is_glass() || !p->device || p->device->model.empty()) return;
        const std::string want = "GLASS:" + p->device->model;
        if (want == glass_cal_mode) return;
        glass_cal_mode = want;
        kcal_glass = cal.find(want, fmt.video_key(), src_class);
        std::string text = "Glass phone " + p->device->model + " read from its QR code: ";
        char b[96];
        if (kcal_glass) {
            std::snprintf(b, sizeof b, "K_cal %+.4f ms (", kcal_glass->k_cal_ms);
            text += b + want + ")";
        } else if (const auto fb = cal.find(glass_cfg_mode, fmt.video_key(), src_class)) {
            kcal_glass = fb;
            std::snprintf(b, sizeof b, "no K_cal for %s, using %s's %+.4f ms", want.c_str(), glass_cfg_mode.c_str(), fb->k_cal_ms);
            text += b;
        } else {
            text += "no K_cal for " + want + " " + fmt.video_key() + " from a " + src_class + " source: Glass readings are UNCAL";
        }
        event(t, text);
    };
    auto drain = [&] {
        bool any = false;
        for (const auto& e : an.take_events()) event(e.t_s, e.text);
        for (const auto& m : an.take_measurements()) {
            ++sum.measurements;
            any = true;
            auto o = line("measurement");
            o.add("stream_t", m.audio_epoch_s).add("mode", m.mode).add("family", m.family).add("source", src_class)
                .add("format", fmt.video_key()).add("channel", m.channel);
            if (const auto l = label(m.channel); !l.empty()) o.add("label", l);
            o.add("status", analysis::status_name(m.status)).add("calibrated", kcal_for(m.mode).has_value())
                .add("offset_ms", corrected(m.headline_ms, m.mode), 4).add("raw_ms", m.headline_ms, 4)
                .add("cycle_raw_ms", m.delta_ms, 4).add("audio_epoch_s", m.audio_epoch_s, 6)
                .add("video_epoch_s", m.video_epoch_s, 6);
            if (overridden) o.add("profile_overridden", true);
            write(o, "measurement");
            // Absolute latency against QR event times (QR Notes part 7).
            if (const auto v = input_utc.to_utc(m.video_epoch_s))
                qr_sources.epoch(*v, input_utc.to_utc(m.audio_epoch_s));
            if (self_cal && self_cal_from >= 0 && std::string_view(m.mode) == "VALID" && std::string_view(m.family) == "VALID" && m.status == analysis::Status::Locked &&
                m.audio_epoch_s > self_cal_from) {
                self_cal_deltas.push_back(m.delta_ms);
                self_cal_cycles.insert(std::llround(m.audio_epoch_s / prof.cycle_period_s.value_or(4.004)));
            }
        }
        return any;
    };
    bool input_stalled = false;  // the input watchdog fired; see kInputStallS
    // The display model (spec 9.2): header, every channel, recent events.
    // The same object is the log's periodic status line (without events)
    // and the web UI's /api/status.
    auto clock_json = [&] {
        const auto c = clock.status();
        json::Object k;
        if (c.server.empty()) k.add_null("ntp_server");
        else k.add("ntp_server", c.server);
        k.add("primary", c.primary).add("fallback", c.fallback).add("on_fallback", c.on_fallback);
        k.add("synced", c.synced).add("offset_ms", c.checked_ns ? std::optional<double>(c.offset_ms) : std::nullopt, 3)
            .add("delay_ms", c.checked_ns ? std::optional<double>(c.delay_ms) : std::nullopt, 3)
            .add("stratum", c.stratum).add("input_on_utc", input_utc.to_utc(0).has_value());
        if (c.error.empty()) k.add_null("error");
        else k.add("error", c.error);
        return k.str();
    };
    // Transport timing against the PTP frame grid (valid/transport.hpp).
    auto transport_json = [&] {
        const auto r = src.transport();
        json::Object o;
        o.add("state", transport::state_name(r.state));
        if (r.why.empty()) o.add_null("why");
        else o.add("why", r.why);
        if (r.state == transport::State::Measuring) {
            o.add("offset_us", r.offset_us, 1).add("min_us", r.min_us, 1).add("max_us", r.max_us, 1)
                .add("lines", r.lines).add("pixels", r.pixels);
        } else {
            o.add_null("offset_us");
        }
        o.add("frames", r.frames).add("resolution_us", r.resolution_us, 2);
        if (r.ptp_locked) o.add("ptp_locked", *r.ptp_locked);
        else o.add_null("ptp_locked");
        if (r.margin_ns) o.add("margin_ns", *r.margin_ns);
        else o.add_null("margin_ns");
        return o.str();
    };
    // Video Timing (MatchBox manual 8.3.8-8.3.11), one row per input; this
    // analyzer has one input, which is therefore the reference. Content =
    // its picture timing against the reference input's (0.0 for the
    // reference itself). Latency = picture delay from the QR source's T,
    // with (n/5) the lower of the source's clock score and ours.
    const std::string format_short = [&] {
        char b[32];
        std::snprintf(b, sizeof b, "%d%c%.2f", fmt.height, fmt.progressive ? 'p' : 'i', fmt.fps());
        std::string r = b;
        while (r.back() == '0') r.pop_back();
        if (r.back() == '.') r.pop_back();
        return r;
    }();
    auto video_timing = [&](double t, const utc::Quality& ours) {
        const auto now_utc = input_utc.to_utc(t);
        json::Object in;
        in.add("input", 1).add("ref", true).add("format", format_short)
            .add("content_ms", qrmon::content_ms(qr_sources, qr_sources), 1);
        const auto* p = qr_sources.primary();
        if (p) in.add("source", qrmon::describe(*p)).add("source_id", p->id).add("kind", p->is_glass() ? "GLASS" : "MATCHBOX");
        else in.add_null("source");
        std::optional<double> latency;
        std::optional<int> quality;
        int n = 0;
        if (p && p->time_usable() && now_utc) {
            const auto tm = qr_sources.timing(*p, *now_utc);
            latency = tm.video_ms;
            n = tm.n;
            quality = qrmon::clock_score(*p, ours);
        }
        in.add("latency_ms", latency, 2).add("n", n).add("our_score", utc::score(ours));
        if (quality) in.add("quality", *quality);
        else in.add_null("quality");
        if (p) in.add("source_score", utc::score(qrmon::source_quality(*p, ours)));
        return json::Object().add("ref", 1).add_raw("inputs", "[" + in.str() + "]").str();
    };
    bool clock_was_synced = false, clock_was_fallback = false;
    auto check_clock = [&](double t) {
        const auto c = clock.status();
        if (c.primary.empty() && !clock_was_synced) return;
        if (c.synced == clock_was_synced && c.on_fallback == clock_was_fallback) return;
        clock_was_synced = c.synced;
        clock_was_fallback = c.on_fallback;
        char b[320];
        if (c.synced) std::snprintf(b, sizeof b, "clock synced to %s%s (offset %+.1f ms, round trip %.1f ms, stratum %d)",
                                    c.on_fallback ? "fallback " : "", c.server.c_str(), c.offset_ms, c.delay_ms, c.stratum);
        else std::snprintf(b, sizeof b, "clock lost sync with %s%s%s", c.server.c_str(), c.error.empty() ? "" : ": ", c.error.c_str());
        event(t, b);
    };
    // ST 2110 diagnostics (build plan item 10, display only): the card's
    // PTP lock and margin of error and the input audio flow layout from its
    // SDPs, polled about once a second on the wall clock. Not a measurement
    // input: the reader still learns offsets from the signal alone.
    const std::string ip_why = src_class == "generator" ? "loopback" : src_class == "file" ? "file input" : src_class;
    const int ip_channels = cfg.input_type == "decklink" ? cfg.decklink_channels : 0;
    auto read_ip = [&] {
        const auto r = src.ip_report();
        return r ? st2110::summarize(*r, ip_channels) : st2110::no_input(ip_why);
    };
    st2110::Status ip_now = read_ip();
    if (ip_now.input == st2110::InputKind::Ip) event(0.0, "2110 input: " + ip_now.text);
    auto ip_layout = [](const st2110::Status& s) {
        std::string k;
        for (const auto& a : s.audio)
            k += std::to_string(a.id) + ":" + std::to_string(a.info.channels) + a.info.encoding + "/" +
                 st2110::compact_order(a.info.groups) + ";";
        return k;
    };
    auto next_ip_check = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    auto check_ip = [&](double t) {
        const auto now = std::chrono::steady_clock::now();
        if (now < next_ip_check) return;
        next_ip_check = now + std::chrono::seconds(1);
        st2110::Status was = std::move(ip_now);
        ip_now = read_ip();
        if (ip_now.input != st2110::InputKind::Ip) return;
        const auto& p = ip_now.ptp;
        // Transport timing holds its reading while the card's PTP is unlocked.
        if (auto* dl = dynamic_cast<decklink::DeckLinkSource*>(&src); dl && p.available)
            dl->set_ptp_status(p.locked, p.margin_ns);
        if (was.input == st2110::InputKind::Ip && was.ptp.locked != p.locked)
            event(t, p.locked ? "PTP locked to grandmaster " + p.grandmaster : std::string("PTP lock LOST"));
        else if (was.ptp.locked && p.locked && was.ptp.grandmaster != p.grandmaster)
            event(t, "PTP grandmaster changed: " + was.ptp.grandmaster + " -> " + p.grandmaster);
        if (was.input == st2110::InputKind::Ip && ip_layout(was) != ip_layout(ip_now))
            event(t, "2110 audio layout changed: " + ip_now.text);
    };
    auto status = [&](double t, bool with_events) {
        const auto ours = utc::quality(clock.status());
        const auto s = an.snapshot();
        const auto& broles = s.blits;  // BLITS roles, groups and downmixes (live reader)
        std::optional<double> blits_period;
        const bool glass_shown = s.mode == "GLASS";
        const auto shown_kcal = kcal_for(s.mode);
        std::string chans = "[";
        for (const auto& c : s.channels) {
            if (chans.size() > 1) chans += ',';
            json::Object o;
            o.add("channel", c.channel);
            if (const auto l = label(c.channel); !l.empty()) o.add("label", l);
            // Group, measured as MatchBox does: GLITS A-H from the carrier
            // frequency, BLITS 1/2 from the section-3 tone (2 / 1.5 kHz).
            const auto bi = static_cast<std::size_t>(c.channel - 1);
            const blits::ChannelResult* br = bi < broles.size() ? &broles[bi] : nullptr;
            if (!glass_shown) {
                if (c.family == "BLITS" && br && br->variant)
                    o.add("group", std::to_string(br->variant)).add("group_source", "blits");
                else if (c.f0_hz && (c.leg != audio::Leg::None || c.status == analysis::Status::MonoSumSuspect))
                    if (const char g = audio::glits_group(*c.f0_hz))
                        o.add("group", std::string(1, g)).add("group_source", "glits");
            }
            // 5.1 role, read from the signal only (never from config): a
            // BLITS ident if one is heard, else the VALID8 pair from the
            // measured tone and leg.
            if (br && br->role) o.add("role", *br->role).add("role_source", "blits");
            else if (c.f0_hz && c.status != analysis::Status::FamilyMismatch)
                if (const char* r = audio::valid8_role(*c.f0_hz, c.leg))
                    o.add("role", std::string(r)).add("role_source", "valid8");
            if (br && br->roles.size() >= 2) {  // a downmix: every stem heard on this channel
                std::string rs = "[";
                for (const auto& r : br->roles) rs += (rs.size() > 1 ? ",\"" : "\"") + r + "\"";
                o.add_raw("roles", rs + "]");
            }
            if (br && br->set) o.add("blits_set", br->set);
            if (br && br->variant) o.add("blits_variant", br->variant);
            if (br && !br->family.empty()) o.add("blits_family", br->family);
            if (br && br->period_s && !blits_period) blits_period = br->period_s;
            if (!c.family.empty()) o.add("family", c.family);
            if (!glass_shown) o.add("level_dbfs", c.level_dbfs, 2);
            o.add("leg", audio::leg_name(c.leg)).add("status", analysis::status_name(c.status))
                .add("offset_ms", c.headline_ms ? corrected(*c.headline_ms, s.mode) : std::nullopt, 4)
                .add("raw_ms", c.headline_ms, 4).add("instant_raw_ms", c.instant_ms, 4)
                .add("min_raw_ms", c.min_ms, 4).add("max_raw_ms", c.max_ms, 4).add("std_ms", c.std_ms, 4)
                .add("n", c.n_total).add("f0_hz", c.f0_hz, 3)
                .add("coherence_samples", c.coherence_samples, 4)
                .add("carrier_minus_edge_samples", c.carrier_minus_edge_samples, 4)
                .add("carrier_residual_deg", c.carrier_residual_deg, 2);
            if (c.inverted) o.add("inverted", *c.inverted);
            else o.add_null("inverted");
            chans += o.str();
        }
        chans += "]";
        // Coherence reference (spec 3.6): the channel every coherence
        // reading is measured against.
        json::Object cref;
        {
            const auto& r = s.coherence_ref;
            if (r.channel) cref.add("channel", *r.channel);
            else cref.add_null("channel");
            cref.add("pinned", r.pinned).add("fallback", r.fallback)
                .add("deviation_samples", r.deviation_samples, 4).add("compared", r.compared)
                .add("flagged", r.flagged).add("warning", r.warning);
        }
        auto o = line("status");
        o.add_raw("coherence_ref", cref.str());
        o.add("stream_t", t).add("state", input_stalled ? "NO_INPUT" : live::state_name(s.state)).add("mode", s.mode).add("source", src_class)
            .add("format", fmt.describe()).add("profile", glass_shown ? std::string() : prof.name)
            .add("profile_verified", prof.verified)
            .add("profile_overridden", overridden).add("calibrated", shown_kcal.has_value()).add("calibrating", self_cal)
            .add("k_cal_ms", shown_kcal ? std::optional<double>(shown_kcal->k_cal_ms) : std::nullopt, 4)
            .add("k_cal_key", glass_shown ? glass_cal_mode : std::string("VALID"))
            .add("cycle_period_s", s.cycle_period_s, 6).add("blits_period_s", blits_period, 3);
        if (s.video_method.empty()) o.add_null("video_method");
        else o.add("video_method", s.video_method);
        // Acquired geometry in source pixels, for the preview overlay.
        if (s.geometry) {
            json::Object g;
            g.add("width", s.geometry->width).add("height", s.geometry->height)
                .add("center_x", s.geometry->center_x, 2).add("center_y", s.geometry->center_y, 2)
                .add("ring_radius", s.geometry->ring_radius, 2);
            if (s.band) g.add("band_lo", s.band->lo, 2).add("band_hi", s.band->hi, 2);
            o.add_raw("geometry", g.str());
        } else {
            o.add_null("geometry");
        }
        if (s.glass_roi) {
            const auto& r = *s.glass_roi;
            o.add_raw("glass_roi", json::Object().add("x", r[0]).add("y", r[1]).add("w", r[2]).add("h", r[3])
                                         .add("frame_width", fmt.width).add("frame_height", fmt.height).str());
        }
        if (s.glass_fade_peak) o.add("glass_fade_peak", *s.glass_fade_peak, 3);
        // The clock ring's BLITS map, from video alone (display only).
        if (s.ring_turn) o.add("ring_turn", *s.ring_turn);
        o.add("ring_phase_s", s.ring_phase_s, 3).add("ring_score", s.ring_score, 3);
        o.add("event_angle_deg", s.event_angle_deg, 3);
        o.add("hand_fit_rms_deg", s.hand_fit_rms_deg, 3).add("event_angle_source", s.event_angle_source)
            .add("discontinuities", s.discontinuities)
            .add_raw("thresholds", json::Object().add("green_ms", cfg.green_ms, 2).add("amber_ms", cfg.amber_ms, 2).str())
            .add_raw("clock", clock_json())
            .add_raw("transport", transport_json())
            .add_raw("st2110", st2110::to_json(ip_now))
            .add_raw("qr", qr_sources.json(t, input_utc.to_utc(t), ours))
            .add_raw("video_timing", video_timing(t, ours))
            .add_raw("channels", chans);
        if (log_error.empty()) o.add_null("log_error");
        else o.add("log_error", log_error);
        if (with_events) {
            std::string ev = "[";
            for (const auto& [et, text] : recent) {
                if (ev.size() > 1) ev += ',';
                ev += json::Object().add("t", et).add("text", text).str();
            }
            o.add_raw("events", ev + "]");
        }
        return o;
    };
    auto publish_status = [&](double t) {
        if (!web) return;
        const std::string st = status(t, true).str();
        web->set_status(st);
        web->publish("status", st);
    };

    // Operator controls (spec 9.1): declared here, operated from the web UI,
    // applied on this thread between units. Each one is logged.
    if (web) {
        std::vector<web::Control> cs(3);
        cs[0].id = "restart";
        cs[0].label = "Restart measurement";
        cs[0].group = "Measurement";
        cs[0].help = "Discard the current readings and re-acquire the clock, hand band and tones on every channel.";
        cs[0].confirm = "Restart measurement on all channels? Readings are unavailable until re-acquired.";
        cs[1].id = "marker";
        cs[1].label = "Insert log marker";
        cs[1].group = "Log";
        cs[1].help = "Write an operator marker into the event list and the JSON log, to find this moment later.";
        cs[2].id = "coherence_ref";
        cs[2].label = "Coherence reference";
        cs[2].kind = web::Control::Kind::Choice;
        cs[2].group = "Measurement";
        cs[2].help = "The channel coherence is measured against (it reads 0.00). Automatic uses channel 1, checks it "
                     "against the median of channels 1-6 and moves to the next good one in 1-6 if it is off; a channel "
                     "picked here is never moved, only flagged.";
        cs[2].choices.push_back({"auto", "Auto"});
        for (int ch = 1; ch <= 16; ++ch) cs[2].choices.push_back({std::to_string(ch), std::to_string(ch)});
        cs[2].value = "auto";
        web->set_controls(std::move(cs));
    }
    double stream_t = 0;
    auto apply_controls = [&] {
        if (!web) return;
        for (const auto& n : web->take_notes()) event(stream_t, n);
        for (const auto& a : web->take_actions()) {
            auto o = line("control");
            o.add("stream_t", stream_t).add("id", a.id);
            if (!a.value.empty()) o.add("value", a.value);
            o.add("peer", a.peer);
            write(o, "control");
            if (a.id == "restart") an.restart("operator restart (" + a.peer + ")", stream_t);
            else if (a.id == "marker") event(stream_t, "operator marker (" + a.peer + ")");
            else if (a.id == "coherence_ref") {
                try {
                    an.set_coherence_ref(a.value == "auto" ? std::nullopt : std::optional<int>(std::stoi(a.value)));
                } catch (const std::exception& e) {
                    event(stream_t, std::string("coherence reference not changed: ") + e.what());
                }
            }
            else if (a.id == "preview_fps")
                event(stream_t, "preview rate set to " + (a.value == "0" ? std::string("off") : a.value + " fps") +
                                    " (" + a.peer + ")");
            else if (a.id == "preview_color")
                event(stream_t, std::string("preview set to ") + (a.value == "color" ? "colour" : "luma") + " (" + a.peer + ")");
            else if (a.id == "preview_width")
                event(stream_t, "preview size set to " + a.value + " px wide (" + a.peer + ")");
        }
    };

    double next_status = cfg.status_interval_s, next_web = 0;
    // Audio meters (display only): the reader's input levels, published
    // on the wall clock so a faster-than-real-time file does not flood
    // the browser.
    meter::Meter meters;
    auto next_meter = std::chrono::steady_clock::now();
    // Generator out health (spec 15.3: an underrun is a fault), polled on
    // the wall clock.
    decklink::GeneratorOutput::Stats out_seen;
    auto next_out_check = std::chrono::steady_clock::now();
    auto check_output = [&] {
        if (!output) return;
        const auto now = std::chrono::steady_clock::now();
        if (now < next_out_check) return;
        next_out_check = now + std::chrono::seconds(1);
        const auto st = output->stats();
        const long long late = st.late - out_seen.late, dropped = st.dropped - out_seen.dropped;
        if (late > 0 || dropped > 0)
            event(stream_t, "generator out: " + std::to_string(late) + " late, " + std::to_string(dropped) +
                                " dropped frame(s) (" + std::to_string(st.late) + " / " + std::to_string(st.dropped) +
                                " in total)");
        if (!st.error.empty() && out_seen.error.empty()) event(stream_t, "generator out stopped: " + st.error);
        out_seen = st;
    };
    // An exception inside the analysis restarts the measurement instead of
    // ending the service (an appliance must keep running). Repeated
    // failures within a minute of stream time still end it.
    std::deque<double> analysis_errors;
    auto analysis_failed = [&](const char* what) {
        event(stream_t, std::string("analysis error: ") + what + "; measurement restarted");
        analysis_errors.push_back(stream_t);
        while (!analysis_errors.empty() && analysis_errors.front() < stream_t - 60.0) analysis_errors.pop_front();
        if (analysis_errors.size() >= kMaxAnalysisErrors)
            throw std::runtime_error(std::string("analysis failed ") + std::to_string(kMaxAnalysisErrors) +
                                     " times within 60 s; last: " + what);
        an.restart("analysis error", stream_t);
    };
    publish_status(0);
    try {
        // Capture thread (spec 5.3): reads the source and feeds the preview;
        // this thread only measures.
        ingest::Ingest capture(src, kIngestBufferBytes, [web, &src](const video::Frame& f, double t) {
            if (!web) return;
            web->offer_frame(f, t);
            // Chroma only for frames the colour preview will take (display
            // only; the analysis queue gets luma either way).
            src.set_want_color(web->preview_wants_color());
        });
        auto last_unit = std::chrono::steady_clock::now();
        for (ingest::OwnedUnit owned;; capture.recycle(std::move(owned))) {
            if (!capture.pop_for(0.25, owned)) {
                // Nothing from the source: keep the controls and the UI
                // alive, and after kInputStallS stop showing old readings.
                apply_controls();
                const double idle = std::chrono::duration<double>(std::chrono::steady_clock::now() - last_unit).count();
                if (!input_stalled && idle >= kInputStallS) {
                    input_stalled = true;
                    an.discontinuity("no input for " + std::to_string(static_cast<int>(kInputStallS)) + " s", stream_t);
                                drain();
                }
                if (input_stalled) publish_status(stream_t);
                continue;
            }
            last_unit = std::chrono::steady_clock::now();
            if (input_stalled) {
                input_stalled = false;
                event(owned.t_s, "input resumed");
            }
            const source::Unit u = owned.view();
            if (u.kind == source::Unit::Kind::End) {
                if (!owned.error.empty()) throw std::runtime_error(owned.error);
                sum.reason = stop.load() ? "stopped" : (u.text.empty() ? "end of input" : u.text);
                break;
            }
            if (u.t_s < stream_t - 1.0) {
                // Stream time restarted lower (a card's streams restarted):
                // the status timers follow it.
                next_status = u.t_s;
                next_web = u.t_s;
                stream_t = u.t_s;
            }
            stream_t = std::max(stream_t, u.t_s);
            try {
                switch (u.kind) {
                    case source::Unit::Kind::Frame:
                        ++sum.frames;
                        input_utc.observe(u.t_s, owned.arrived_ns + clock.offset_ns());
                        an.push_frame(u.frame, u.t_s);
                        qr_sources.push(u.frame, u.t_s);
                        for (const auto& [et, text] : qr_sources.take_events()) event(et, text);
                        if (use_glass) glass_model_from_qr(u.t_s);
                        break;
                    case source::Unit::Kind::Audio:
                        an.push_audio(u.audio, u.channels, u.t_s);
                        if (web) {
                            meters.push(u.audio, u.channels);
                            web->offer_audio(u.audio, u.channels, fmt.sample_rate);
                        }
                        break;
                    case source::Unit::Kind::Discontinuity:
                        an.discontinuity(u.text, u.t_s);
                                        break;
                    case source::Unit::Kind::End: break;
                }
            } catch (const std::exception& e) {
                analysis_failed(e.what());
            }
            check_output();
            check_clock(stream_t);
            check_ip(stream_t);
            apply_controls();
            if (self_cal && self_cal_from < 0 && !loopback->change_pending()) self_cal_from = stream_t;
            if (self_cal && static_cast<int>(self_cal_cycles.size()) >= kSelfCalCycles) {
                const double k = dsp::median(self_cal_deltas);
                const auto [lo, hi] = std::minmax_element(self_cal_deltas.begin(), self_cal_deltas.end());
                calibration::Entry e;
                e.format = fmt.video_key();
                e.source = src_class;
                e.k_cal_ms = k;
                e.note = "built-in generator self-calibration (live stream, offsets 0)";
                kcal_valid = e;
                self_cal = false;
                loopback->end_hold();
                if (web) web->set_generator_lock("");
                char buf[200];
                std::snprintf(buf, sizeof buf,
                              "built-in generator self-calibrated: K_cal %+.4f ms (%zu readings over %d cycles, spread %.4f ms); offsets unlocked",
                              k, self_cal_deltas.size(), kSelfCalCycles, *hi - *lo);
                event(stream_t, buf);
            }
            if (web && !meters.empty()) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= next_meter) {
                    web->publish("meters", meters.take_json());
                    next_meter = now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                           std::chrono::duration<double>(kMeterIntervalS));
                }
            }
            const bool measured = drain();
            if (stream_t >= next_status) {
                write(status(stream_t, false), "status_log");
                next_status = stream_t + cfg.status_interval_s;
            }
            if (measured || stream_t >= next_web) {
                publish_status(stream_t);
                next_web = stream_t + kWebStatusIntervalS;
            }
        }
        if (web) web->set_controls({});  // nothing left to operate
        if (!stop.load()) an.flush();
        drain();
        write(status(stream_t, false), "status_log");
        publish_status(stream_t);
    } catch (const std::exception& e) {
        if (web) web->set_controls({});
        return fail(kError, e.what());
    }
    sum.discontinuities = an.snapshot().discontinuities;
    write(line("stop").add("reason", sum.reason).add("exit_code", sum.exit_code).add("stream_t", stream_t)
              .add("frames", sum.frames).add("measurements", sum.measurements)
              .add("discontinuities", sum.discontinuities), "stop");
    return sum;
}

}  // namespace valid::service
