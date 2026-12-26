#include "valid/service.hpp"
#include "valid/idents.hpp"

#include "valid/decklink/capture.hpp"
#include "valid/decklink/mock.hpp"
#include "valid/blits.hpp"
#include "valid/common_move.hpp"
#include "valid/auto_reader.hpp"
#include "valid/glass.hpp"
#include "valid/qrmon.hpp"
#include "valid/meter.hpp"
#include "valid/repeat_repair.hpp"
#include "valid/route_file.hpp"

#include "valid/gen/loopback.hpp"

#include "valid/ingest.hpp"
#include "valid/json.hpp"
#include "valid/log_writer.hpp"
#include "valid/profile.hpp"
#include "valid/raster_check.hpp"
#include "valid/st2110.hpp"
#include "valid/dsp.hpp"
#include <set>
#include "valid/live.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

namespace fs = std::filesystem;

namespace valid::service {

namespace {

// Channel rows the status always lists: the generator's 16, whatever the
// input delivers (missing ones are NOT_DELIVERED).
constexpr int kShownChannels = 16;

constexpr double kWebStatusIntervalS = 0.5;  // display model refresh to the web UI
// Built-in generator self-calibration: cycles of the zero-offset live
// stream read before its K_cal is set (every channel reads each cycle).
constexpr int kSelfCalCycles = 3;
constexpr const char* kSelfCalLock =
    "the built-in generator is measuring its path bias (all offsets at 0); offsets can be changed once it is done";
constexpr double kMeterIntervalS = 1.0 / 15;  // audio meters to the web UI (wall clock: display only)
// Capture queue between the source and the analyzer, for sources that can
// wait (files, the in-app loopback): about 1 s of 1080p. A capture card
// cannot wait, and gets ingest::live_buffer_bytes: acquiring 16 tones took
// four 1.2-1.4 s bursts back to back on a Xeon E5-1650 v3, 3-4 s behind.
constexpr std::size_t kIngestBufferBytes = ingest::kMinBufferBytes;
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
        g.format = gen::find_offered_format(in.string("format").value_or("1080p59.94"));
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

    const auto* in1 = doc.find("input");
    const auto* ins = doc.find("inputs");
    if (in1 && ins) throw std::runtime_error(path + ": give \"input\" or \"inputs\", not both");
    std::vector<const json::Value*> in_list;
    if (ins) {
        if (!ins->is_array() || ins->as_array().empty() || ins->as_array().size() > std::size_t(kMaxInputs))
            throw std::runtime_error(path + ": \"inputs\" must be a list of 1 to " + std::to_string(kMaxInputs) + " inputs");
        for (const auto& v : ins->as_array()) in_list.push_back(&v);
    } else if (in1) {
        in_list.push_back(in1);
    }
    if (in_list.empty()) throw std::runtime_error(path + ": missing \"input\" object");
    for (std::size_t i = 0; i < in_list.size(); ++i) {
        const json::Value* in = in_list[i];
        const std::string where = in_list.size() > 1 ? "inputs[" + std::to_string(i) + "]" : std::string("input");
        if (!in->is_object()) throw std::runtime_error(path + ": " + where + " must be an object");
        InputConfig x;
        x.index = static_cast<int>(i);
        x.type = in->string("type").value_or("file");
        if (x.type == "file") {
            x.path = resolve(base, in->string("path").value_or(""));
            if (x.path.empty()) throw std::runtime_error(path + ": " + where + ".path is required for a file input");
            x.audio_path = resolve(base, in->string("audio_path").value_or(""));
            x.realtime = get_bool(*in, "realtime", true, path);
            x.loop = get_bool(*in, "loop", false, path);
        } else if (x.type == "generator") {
            // The in-app loopback: generator output straight into the reader.
            if (in_list.size() > 1)
                throw std::runtime_error(path + ": the in-app loopback input works alone; for two inputs use \"output\" "
                                         "with decklink inputs on device \"mock\"");
            x.generator = parse_generator(*in, base, path + ": " + where);
            x.realtime = get_bool(*in, "realtime", true, path);
            const double mf = in->number("max_frames").value_or(0.0);
            if (!(mf >= 0 && mf == std::floor(mf))) throw std::runtime_error(path + ": " + where + ".max_frames must be a whole number >= 0");
            x.generator_max_frames = static_cast<long long>(mf);
        } else if (x.type == "decklink") {
            // Live capture (spec 5.2). "device": an index from `valid devices`,
            // part of a device name, or "mock" (the software loopback card).
            x.decklink_device = in->string("device").value_or("0");
            x.decklink_mode = in->string("mode").value_or("1080p59.94");
            x.decklink_channels = static_cast<int>(in->number("channels").value_or(16));
            const bool mock = x.decklink_device == "mock";
            try {
                gen::find_offered_format(x.decklink_mode);   // the card's modes have the same names
                decklink::find_mode(x.decklink_mode);
            } catch (const std::exception& e) {
                throw std::runtime_error(path + ": " + where + ".mode: " + e.what());
            }
            if (x.decklink_channels < 1 || x.decklink_channels > 64)
                throw std::runtime_error(path + ": " + where + ".channels must be 1-64");
            if (const auto v = in->number("mock_ptp_offset_us")) {
                if (!mock) throw std::runtime_error(path + ": " + where + ".mock_ptp_offset_us is for device \"mock\" only");
                if (!(std::fabs(*v) <= 1e6)) throw std::runtime_error(path + ": " + where + ".mock_ptp_offset_us must be within ±1 s");
                x.mock_ptp_offset_us = *v;
            }
            const auto df = in->number("mock_delay_frames");
            const auto da = in->number("mock_audio_delay_ms");
            if ((df || da) && (!mock || i == 0))
                throw std::runtime_error(path + ": " + where + ".mock_delay_frames and mock_audio_delay_ms are for a second "
                                         "input on device \"mock\"");
            if (df && !(*df >= 0 && *df <= 600 && *df == std::floor(*df)))
                throw std::runtime_error(path + ": " + where + ".mock_delay_frames must be a whole number 0-600");
            if (da && !(*da >= 0 && *da <= 1000))
                throw std::runtime_error(path + ": " + where + ".mock_audio_delay_ms must be 0-1000");
            x.mock_delay_frames = static_cast<int>(df.value_or(0));
            x.mock_audio_delay_ms = da.value_or(0);
            if (const auto* m = in->find("mock_st2110")) {
                if (!mock) throw std::runtime_error(path + ": " + where + ".mock_st2110 needs device \"mock\"");
                if (m->type() == json::Value::Type::Bool) {
                    if (m->as_bool()) x.decklink_mock_ip = decklink::MockIp{};
                } else if (m->is_object()) {
                    decklink::MockIp ip;
                    ip.ptp_locked = get_bool(*m, "ptp_locked", true, path);
                    ip.margin_ns = static_cast<long long>(m->number("margin_ns").value_or(double(ip.margin_ns)));
                    ip.grandmaster = m->string("grandmaster").value_or(ip.grandmaster);
                    ip.channel_order = m->string("channel_order").value_or("");
                    ip.ptime_ms = m->number("ptime_ms").value_or(ip.ptime_ms);
                    if (const auto* files = m->find("audio_sdp_files")) {
                        if (!files->is_array())
                            throw std::runtime_error(path + ": " + where + ".mock_st2110.audio_sdp_files must be a list");
                        for (const auto& f : files->as_array()) {
                            if (!f.is_string())
                                throw std::runtime_error(path + ": " + where + ".mock_st2110.audio_sdp_files must be file names");
                            const auto file = resolve(base, f.as_string());
                            std::ifstream is(file, std::ios::binary);
                            if (!is) throw std::runtime_error(path + ": cannot read SDP file " + file);
                            ip.audio_sdps.emplace_back(std::istreambuf_iterator<char>(is), std::istreambuf_iterator<char>());
                        }
                    }
                    x.decklink_mock_ip = std::move(ip);
                } else {
                    throw std::runtime_error(path + ": " + where + ".mock_st2110 must be true/false or an object");
                }
            }
        } else {
            throw std::runtime_error(path + ": " + where + ".type must be \"file\", \"generator\" or \"decklink\"");
        }
        c.inputs.push_back(std::move(x));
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
        const std::string send = o->string("send").value_or("auto");
        if (send == "auto") c.output_send = decklink::SendMode::Auto;
        else if (send == "scheduled") c.output_send = decklink::SendMode::Scheduled;
        else if (send == "timed") c.output_send = decklink::SendMode::Timed;
        else throw std::runtime_error(path + ": output.send must be \"auto\", \"scheduled\" or \"timed\"");
        c.output_generator = parse_generator(*o, base, path + ": output");
        if (c.output_enabled && c.inputs.front().type == "generator")
            throw std::runtime_error(path + ": \"output\" and the in-app loopback input are exclusive "
                                     "(use input.type \"decklink\" with device \"mock\" to loop the output back)");
    }

    {
        bool card = c.output_enabled && c.output_device != "mock";
        for (const auto& in : c.inputs) card = card || (in.type == "decklink" && in.decklink_device != "mock");
        c.startup_boot_wait_s = card ? 120 : 0;
        c.startup_reopen_s = card ? 60 : 0;
        std::string routes_file = "input_routes.json";
        if (const auto* s = doc.find("startup")) {
            if (!s->is_object()) throw std::runtime_error(path + ": \"startup\" must be an object");
            c.startup_boot_wait_s = s->number("boot_wait_s").value_or(c.startup_boot_wait_s);
            c.startup_reopen_s = s->number("reopen_s").value_or(c.startup_reopen_s);
            routes_file = s->string("routes_file").value_or(routes_file);
            if (!(c.startup_boot_wait_s >= 0 && c.startup_boot_wait_s <= 86400 && c.startup_reopen_s >= 0 && c.startup_reopen_s <= 86400))
                throw std::runtime_error(path + ": startup.boot_wait_s and reopen_s must be 0-86400");
        }
        for (auto& in : c.inputs)
            if (in.type == "decklink" && in.decklink_device != "mock" && !routes_file.empty())
                in.decklink_routes_file = resolve(base, routes_file);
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
        c.buffer_s = a->number("buffer_s").value_or(c.buffer_s);
        if (c.filter_window < 1 || c.analysis_interval_s <= 0 || c.video_window_cycles < 1 || !(c.buffer_s >= 0))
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
            if (c.web.preview_fps < 0 || c.web.preview_fps > 60 || c.web.preview_width < 64 ||
                c.web.preview_quality < 1 || c.web.preview_quality > 100)
                throw std::runtime_error(path + ": web.preview needs 0 <= fps <= 60, width >= 64, 1 <= quality <= 100");
        }
        if (const auto* ct = w->find("controls")) {
            if (!ct->is_object()) throw std::runtime_error(path + ": web.controls must be an object");
            c.web.controls = get_bool(*ct, "enabled", true, path);
            // "token" was a password for the controls; older configs may still have it.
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
    // Names given on the page replace the config's; "web.labels_file": ""
    // turns saving them off.
    c.web.channel_labels = c.channel_labels;
    {
        const auto* w = doc.find("web");
        const auto lf = (w && w->is_object() ? w->string("labels_file") : std::nullopt).value_or("channel_labels.json");
        if (!lf.empty()) c.web.labels_file = resolve(base, lf);
    }
    {
        // Guards the generator settings and the channel names;
        // "generator.password_file": "" turns it off.
        const auto* g = doc.find("generator");
        const auto pf = (g && g->is_object() ? g->string("password_file") : std::nullopt).value_or("generator_password.json");
        if (!pf.empty()) c.web.generator_password_file = resolve(base, pf);
    }
    if (const auto* g = doc.find("generator")) {
        if (!g->is_object()) throw std::runtime_error(path + ": \"generator\" must be an object");
        c.panel_enabled = get_bool(*g, "enabled", true, path);
        auto& o = c.panel;
        o.text_file = resolve(base, g->string("text_file").value_or("generator_text.json"));
        o.fonts_dir = resolve(base, g->string("fonts_dir").value_or("fonts"));
        if (c.panel_enabled && !c.web_enabled)
            throw std::runtime_error(path + ": \"generator\" needs \"web\" enabled (it is edited in the web UI)");
        c.web.generator = c.panel_enabled;
        c.web.fonts_dir = o.fonts_dir;
    }
    // An old config's "display" (offset colour limits) is ignored: the page
    // colours offsets by the AV timing bar's own limits.
    if (c.output_enabled && c.inputs.size() > 1)
        for (auto& in : c.inputs) in.decklink_grouped = true;
    return c;
}

std::string ready_in(double seconds) {
    const int s = static_cast<int>(std::ceil(seconds));
    if (s <= 0) return "Almost ready";
    char b[48];
    std::snprintf(b, sizeof b, "Ready in %d:%02d", s / 60, s % 60);
    return b;
}

std::unique_ptr<source::Source> open_source(const InputConfig& in, const std::atomic<bool>* stop) {
    if (in.type == "file") {
        source::FileOptions o;
        o.path = in.path;
        o.audio_path = in.audio_path;
        o.realtime = in.realtime;
        o.loop = in.loop;
        o.stop = stop;
        return std::make_unique<source::FileSource>(std::move(o));
    }
    if (in.type == "generator") {
        gen::LoopbackOptions o;
        o.realtime = in.realtime;
        o.max_frames = in.generator_max_frames;
        o.stop = stop;
        o.utc_now = [] { return utc::process_clock().now_ns(); };
        o.utc_quality = [] { return utc::quality(utc::process_clock().status()); };
        try {
            return std::make_unique<gen::LoopbackSource>(in.generator, o);
        } catch (const std::exception& e) {
            throw source::SourceError(std::string("generator: ") + e.what());
        }
    }
    if (in.type == "decklink") {
        decklink::CaptureOptions o;
        o.device = in.decklink_device;
        o.mode = in.decklink_mode;
        o.audio_channels = in.decklink_channels;
        o.stop = stop;
        if (in.decklink_device != "mock") {
            o.reopen_after_start_frames = 120;  // about 2 s of signal
            o.queue_frames = 48;                // 0.8 s: the first tone estimates of two inputs keep the PC busy
            static const auto group = std::make_shared<decklink::InputGroup>();
            if (in.decklink_grouped) o.group = group;
        }
        if (!in.decklink_routes_file.empty()) {
            // One for all inputs that keep theirs in the same file.
            static std::mutex m;
            static std::map<std::string, std::shared_ptr<RouteFile>> files;
            std::lock_guard<std::mutex> lk(m);
            auto& file = files[in.decklink_routes_file];
            if (!file) file = std::make_shared<RouteFile>(in.decklink_routes_file);
            o.last_routes = [f = file](const std::string& input) { return f->last(input); };
            o.note_routes = [f = file](const std::string& input, const decklink::Routes& now) { f->note(input, now); };
        }
        if (in.decklink_device == "mock") {
            auto mock = decklink::shared_mock();
            if (in.index == 0) {
                // The card's own settings come from input 1.
                mock->set_ip(in.decklink_mock_ip);
                mock->set_ptp(in.mock_ptp_offset_us.has_value(), std::llround(in.mock_ptp_offset_us.value_or(0) * 1000));
                o.card = mock;
            } else {
                o.card = decklink::mock_tap(mock, in.mock_delay_frames, in.mock_audio_delay_ms);
            }
        }
        return std::make_unique<decklink::DeckLinkSource>(std::move(o));
    }
    throw source::SourceError("input type \"" + in.type + "\" is not implemented yet");
}

std::unique_ptr<source::Source> open_source(const Config& cfg, const std::atomic<bool>* stop) {
    if (cfg.inputs.empty()) throw source::SourceError("no input configured");
    return open_source(cfg.inputs.front(), stop);
}

std::unique_ptr<decklink::GeneratorOutput> open_output(const Config& cfg) {
    if (!cfg.output_enabled) return nullptr;
    decklink::PlayoutOptions o;
    o.device = cfg.output_device;
    o.preroll_frames = cfg.output_preroll_frames;
    o.send = cfg.output_send;
    o.utc_now = [] { return utc::process_clock().now_ns(); };
    o.utc_quality = [] { return utc::quality(utc::process_clock().status()); };
    try {
        return std::make_unique<decklink::GeneratorOutput>(cfg.output_generator, o);
    } catch (const std::exception& e) {
        throw std::runtime_error(std::string("output: ") + e.what());
    }
}

namespace {

// A live input that cannot wait for the analysis (the mock card behaves so).
bool is_card(const std::string& source_class) { return source_class == "decklink" || source_class == "mock"; }

// One unit after the reader has seen it, with what the reader had to say, or
// only the latter (after a command). Made by the thread that measures the
// input, finished by the service thread.
struct Measured {
    std::optional<ingest::OwnedUnit> unit;
    std::string error;                // measuring it failed; the reader was restarted
    bool first_repair = false;        // the first repaired packet of a card's audio
    std::vector<live::Event> events;
    std::vector<live::Measurement> readings;
    std::shared_ptr<const live::Snapshot> snapshot;   // when it may have changed
    std::shared_ptr<const struct Reading> now;        // from this unit on: the input has another format
    std::string other_raster;         // raster::Check::other()
};

// How an input of one format is read: chosen at the start, and again when a
// card's input follows its source to another format.
struct Reading {
    profile::InputFormat fmt;
    std::string format_short;         // "1080p59.94"
    profile::SourceProfile prof;
    bool use_valid = true, use_glass = true;
    std::string no_valid_why;
    profile::FormatCheck check;
    bool overridden = false;
    std::optional<calibration::Entry> kcal_valid, kcal_glass;
    std::string glass_cfg_mode, glass_cal_mode;
};

// Rings when any input has something for the service thread.
struct Bell {
    std::mutex m;
    std::condition_variable cv;
};

// Two inputs: units measured but not finished by the service thread, at most
// (a frame and its sound are two: 1 s of input at 59.94). The reader waits
// beyond that, and its capture queue takes the rest.
constexpr std::size_t kMeasuredAhead = 120;
// Stream time between two snapshots of a reader with nothing new to say.
constexpr double kSnapshotIntervalS = 0.1;

// One input's whole analysis (MatchBox manual 8.3.8: every input is
// measured all the time): its source and capture queue, profile and K_cal,
// readers, QR sources, UTC timeline and watchdog.
//
// With two inputs each is measured on a thread of its own (start_reader), so
// that neither ever waits for the other. The reader (`an`) and the audio
// repair (`repeats`) are then that thread's alone: the service thread sends
// commands (on_reader) and reads what comes back (take_measured, snapshot).
// Everything else is the service thread's. With one input the service thread
// does both, one unit at a time.
struct Lane : Reading {
    int index = 0;                    // 0-based
    source::Source* src = nullptr;
    std::string src_class;
    // The measuring thread's, like `an`: a reader for an input that has
    // changed its format, and how that one is read.
    std::function<std::pair<std::shared_ptr<const Reading>, std::unique_ptr<live::AutoReader>>(const profile::InputFormat&)> read_as;
    std::optional<int> coherence_ref; // the operator's, for the next reader too
    raster::Check raster;
    bool repairs = false;             // a card's 48 kHz sound
    std::unique_ptr<live::AutoReader> an;
    std::string other_raster;         // the picture is in this format, not in fmt; empty: it fits
    utc::Timeline input_utc;          // stream time on this machine's clock, see utc_of()
    std::unique_ptr<qrmon::Monitor> qr = std::make_unique<qrmon::Monitor>();
    double qr_from_s = -1e18;         // cycles from before this are another source's
    // The signal is gone, and what comes back can be another source: its
    // name, Latency and Content start anew.
    void forget_source(double t_s) {
        qr->reset();
        qr_from_s = t_s;
    }
    std::unique_ptr<ingest::Ingest> capture;
    // The capture thread's: levels, and when they are due on the page (wall
    // clock: a file read faster than real time does not flood the browser).
    meter::Meter meters;
    std::chrono::steady_clock::time_point next_meter;
    repair::RepeatRepair repeats;     // a card's repeated audio packets, measurement audio only
    st2110::Status ip_now;
    std::string ip_why;
    int ip_channels = 0;
    std::chrono::steady_clock::time_point last_unit;
    std::deque<double> analysis_errors;
    double stream_t = 0;
    bool stalled = false, ended = false;
    // When its status is due in the log and on the page (stream time), and
    // the same while it is stalled (wall clock).
    double next_status = 0, next_web = 0;
    std::chrono::steady_clock::time_point stall_log_at, stall_web_at;
    long long sound_filled = 0;       // times the card left out sound and silence took its place
    long long frames = 0;
    // Built-in generator self-calibration (loopback input only).
    gen::LoopbackSource* loopback = nullptr;
    bool self_cal = false;
    double self_cal_from = -1;
    std::vector<double> self_cal_deltas;
    std::set<long long> self_cal_cycles;
    // The last LOCKED value of each (tone family, channel) since the input was
    // opened, and a move of all of them that is not checked yet (check_moved).
    CommonMove common_move;
    struct Moved {
        CommonMove::Values from;         // every channel's value before the first move
        double at_s = 0;                 // stream time of the last move
        std::optional<double> switched_s;   // the check is under way since
        bool doubt = false;              // seen after a reopen (check_reopened): not LOCKED until it is checked
    };
    std::optional<Moved> moved;
    // The card has put the sound somewhere else (check_moved): nothing is
    // LOCKED until the inputs have been reopened, which is asked for once.
    bool sound_wrong = false, reopen_asked = false;
    std::optional<std::chrono::steady_clock::time_point> wrong_at;   // last asked for
    // The sound is in pieces: nothing is LOCKED while it is, and one reopen is
    // tried (check_torn).
    CommonMove::Torn torn = CommonMove::Torn::No;
    std::optional<std::chrono::steady_clock::time_point> torn_at;    // last tried
    // From before the input was reopened, until the first LOCKED values after
    // it have been held against it (check_reopened).
    struct Before {
        CommonMove::Values right;        // each channel's value while it was steady
        CommonMove::Values moved;        // the one that led to the reopen: as good, if it is still there
        std::string source;              // the QR code's
        bool again = false;              // the input was reopened a second time for it
        bool kept = true;                // its signal never went: the source should be the same
    };
    std::optional<Before> before;
    bool lost = false;                   // the signal went since the last reopen
    std::string qr_source;               // the QR code's, at the last LOCKED values
    // What is shown while the sound is switched off and on, and until when.
    std::optional<live::Snapshot> held;
    double held_until_s = 0;

    int locked(const live::Snapshot& s) const {
        return static_cast<int>(std::count_if(s.channels.begin(), s.channels.end(),
                                              [](const auto& c) { return c.status == analysis::Status::Locked; }));
    }
    analysis::Status shown(analysis::Status s) const {
        return (sound_wrong || torn != CommonMove::Torn::No || (moved && moved->doubt)) && s == analysis::Status::Locked ? analysis::Status::Acquiring : s;
    }
    // The reopen after the launch: channels LOCKED when it was asked for, and
    // whether the reader has got to it.
    int launch_locked = 0;
    bool launch_reopened = false;

    void forget_move() {
        common_move = CommonMove(prof.cycle_period_s.value_or(4.004));
        moved.reset();
        held.reset();
        sound_wrong = reopen_asked = false;
        torn = CommonMove::Torn::No;
    }
    // What the values after a reopen are held against. move: the one that
    // leads to it. What was remembered for a reopen still to come stays, and
    // so it does when the input is reopened again before anything was LOCKED.
    void remember(const CommonMove::Move* move = nullptr) {
        if (common_move.settled().empty() || (before && (before->again || sound_wrong))) return;
        Before b;
        b.right = common_move.settled();
        if (moved) for (const auto& [key, ms] : moved->from) b.right[key] = ms;
        for (const auto& [key, ms] : b.right)
            if (const auto to = common_move.last(key)) b.moved[key] = *to;
        if (move)
            for (const auto& [key, ms] : move->from) b.right[key] = ms, b.moved[key] = ms + move->by_ms;
        b.source = qr_source;
        before = std::move(b);
    }

    std::optional<calibration::Entry> kcal_for(std::string_view mode) const {
        return mode == "GLASS" ? kcal_glass : kcal_valid;
    }

    Lane() = default;
    ~Lane() { stop_reader(); }
    Lane(const Lane&) = delete;
    Lane& operator=(const Lane&) = delete;

    // --- on the thread that measures ---

    void flush_audio() { repeats.flush(audio_to_reader()); }
    // Shows the unit to the reader and collects what it says.
    Measured measure(ingest::OwnedUnit&& owned) {
        Measured out;
        const source::Unit u = owned.view();
        read_t = u.t_s < read_t - 1.0 ? u.t_s : std::max(read_t, u.t_s);
        try {
            switch (u.kind) {
                case source::Unit::Kind::Frame:
                    an->push_frame(u.frame, u.t_s);
                    if (!is_card(src_class)) break;
                    raster.push(u.frame, u.t_s);
                    if (raster.other() != other_seen) {
                        other_seen = raster.other();
                        // Nothing read from the picture before counts.
                        if (!other_seen.empty()) an->restart("the picture is " + other_seen + ", not the input's format", u.t_s);
                    }
                    break;
                case source::Unit::Kind::Audio: {
                    if (u.missing) an->sound_missing(u.t_s, u.t_s + double(u.missing) / 48000);   // cards only
                    if (!repairs) {
                        an->push_audio(u.audio, u.channels, u.t_s);
                        break;
                    }
                    const bool none = repeats.repaired() == 0;
                    repeats.push(u.audio, u.channels, u.t_s, 48000, audio_to_reader());
                    out.first_repair = none && repeats.repaired() > 0;
                    repaired = repeats.repaired();
                    break;
                }
                case source::Unit::Kind::Discontinuity:
                    flush_audio();
                    an->discontinuity(u.text, u.t_s);
                    if (u.clock_restarted || u.format) {
                        raster.reset();
                        other_seen.clear();
                    }
                    if (u.format && read_as) {
                        collect(out);   // the old reader's last words
                        auto [now, reader] = read_as(*u.format);
                        an = std::move(reader);
                        if (coherence_ref) an->set_coherence_ref(coherence_ref);
                        out.now = std::move(now);
                    }
                    break;
                case source::Unit::Kind::End: break;
            }
        } catch (const std::exception& e) {
            out.error = e.what();
            if (out.error.empty()) out.error = "unknown";
            an->restart("analysis error", read_t);
        }
        out.unit = std::move(owned);
        collect(out);
        return out;
    }
    void collect(Measured& out) {
        for (auto& e : an->take_events()) out.events.push_back(std::move(e));
        for (auto& m : an->take_measurements()) out.readings.push_back(std::move(m));
        out.other_raster = other_seen;
    }

    // --- on the service thread ---

    // From here on this input is measured on its own thread, until its end.
    void start_reader(Bell& b) {
        bell = &b;
        latest = std::make_shared<const live::Snapshot>(an->snapshot());
        reader = std::thread([this] { read(); });
    }
    // Runs `f`, which uses the reader, on the thread that measures; what it
    // changes comes back like a unit's readings.
    void on_reader(std::function<void()> f) {
        if (reader.joinable()) {
            std::lock_guard lk(bell->m);
            commands.push_back(std::move(f));
        } else {
            f();
        }
    }
    // The next unit measured by the input's thread; false: none waiting.
    bool take_measured(Measured& out) {
        {
            std::lock_guard lk(bell->m);
            if (measured.empty()) return false;
            out = std::move(measured.front());
            measured.pop_front();
        }
        bell->cv.notify_all();
        if (out.snapshot) latest = out.snapshot;
        return true;
    }
    // Nothing waits to be measured or finished: what is missing is the
    // source's doing.
    bool idle() const {
        std::lock_guard lk(bell->m);
        return waiting_for_input && measured.empty();
    }
    // After the input's end, or to give up: the reader is this thread's again.
    void stop_reader() {
        if (!reader.joinable()) return;
        {
            std::lock_guard lk(bell->m);
            reader_quit = true;
        }
        bell->cv.notify_all();
        reader.join();
        for (auto& f : commands) f();
        commands.clear();
    }
    std::shared_ptr<const live::Snapshot> snapshot() const {
        return reader.joinable() ? latest : std::make_shared<const live::Snapshot>(an->snapshot());
    }

    std::atomic<long long> repaired{0};   // audio packets, repeats.repaired()

private:
    repair::RepeatRepair::Sink audio_to_reader() {
        return [this](std::span<const double> a, int channels, double t_s) { an->push_audio(a, channels, t_s); };
    }
    void read() {
        double snapshot_t = -1e300;
        for (bool end = false; !end;) {
            std::deque<std::function<void()>> todo;
            {
                std::unique_lock lk(bell->m);
                bell->cv.wait(lk, [&] { return reader_quit || measured.size() < kMeasuredAhead; });
                if (reader_quit) return;
                todo.swap(commands);
            }
            Measured out;
            if (!todo.empty()) {
                try {
                    for (auto& f : todo) f();
                } catch (const std::exception& e) {
                    out.error = e.what();
                }
                collect(out);
            } else {
                ingest::OwnedUnit u;
                if (!capture->pop_for(0.02, u)) {
                    std::lock_guard lk(bell->m);
                    waiting_for_input = true;
                    continue;
                }
                end = u.kind == source::Unit::Kind::End;
                {
                    std::lock_guard lk(bell->m);
                    waiting_for_input = false;
                }
                out = measure(std::move(u));
            }
            if (!todo.empty() || out.now || !out.error.empty() || !out.events.empty() || !out.readings.empty() ||
                std::abs(read_t - snapshot_t) >= kSnapshotIntervalS) {
                out.snapshot = std::make_shared<const live::Snapshot>(an->snapshot());
                snapshot_t = read_t;
            }
            {
                std::lock_guard lk(bell->m);
                measured.push_back(std::move(out));
            }
            bell->cv.notify_all();
        }
    }

    double read_t = 0;                    // stream time measured so far
    std::string other_seen;               // raster.other(), as last looked at
    std::shared_ptr<const live::Snapshot> latest;
    // Under bell->m:
    Bell* bell = nullptr;
    std::deque<Measured> measured;
    std::deque<std::function<void()>> commands;
    bool waiting_for_input = false, reader_quit = false;
    std::thread reader;
};

std::string short_format(const profile::InputFormat& fmt) {
    char b[32];
    std::snprintf(b, sizeof b, "%d%c%.2f", fmt.height, fmt.progressive ? 'p' : 'i', fmt.fps());
    std::string r = b;
    while (r.back() == '0') r.pop_back();
    if (r.back() == '.') r.pop_back();
    return r;
}

// Luma and audio as the capture queue holds them, bytes per second.
double queued_bytes_per_s(const profile::InputFormat& f) {
    return double(f.width) * f.height * f.fps() + double(f.sample_rate) * f.audio_channels * sizeof(double);
}

// Slow picture copies to the card in a second that put the inputs in doubt:
// single ones do no harm, the hold-ups that did had about ten.
constexpr long long kSlowCopiesPerS = 5;
// Their readings are then withheld until the copies have been calm for a
// while and the inputs are reopened, and that not sooner than kReopenWait
// after the last time: reopening starts the tone estimates again, and that
// work can itself slow the copies, which must not go round in a circle.
constexpr std::chrono::seconds kCopiesCalm{3}, kReopenWait{60};

// Latency this far below 0 is not measuring noise.
constexpr double kLatencySlackMs = 2.0;
// Sound that is still in pieces after a reopen: this long to the next one.
constexpr std::chrono::minutes kTornAgain{10};
// The move is checked once no other came for this long: someone may be
// adjusting. The last reading stays on show until the channels are LOCKED
// again, but not longer than kHeldS after the sound is back.
constexpr double kMovedSteadyS = 10.0, kHeldS = 12.0, kCheckMostS = 40.0;   // the last: a check without an answer

// The booting screen waits no longer than this for the readings after that
// reopen: what was LOCKED before may be gone.
constexpr double kLaunchReadingsMaxS = 45.0;

// Asks each card for its ST 2110 state about once a second, on a thread of
// its own: a driver call per value and flow, which must not hold up the
// measuring of either input. For display and the log only.
class IpPoller {
public:
    explicit IpPoller(std::vector<const source::Source*> srcs) : srcs_(std::move(srcs)), latest_(srcs_.size()) {
        if (!srcs_.empty()) thread_ = std::thread([this] { run(); });
    }
    ~IpPoller() {
        {
            std::lock_guard lk(m_);
            quit_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }
    IpPoller(const IpPoller&) = delete;
    IpPoller& operator=(const IpPoller&) = delete;

    // What the card said since the last call; nullopt: nothing new.
    std::optional<st2110::CardReport> take(const source::Source* src) {
        std::lock_guard lk(m_);
        for (std::size_t i = 0; i < srcs_.size(); ++i)
            if (srcs_[i] == src) return std::exchange(latest_[i], std::nullopt);
        return std::nullopt;
    }

private:
    void run() {
        std::unique_lock lk(m_);
        while (!cv_.wait_for(lk, std::chrono::seconds(1), [&] { return quit_; })) {
            for (std::size_t i = 0; i < srcs_.size() && !quit_; ++i) {
                lk.unlock();
                std::optional<st2110::CardReport> r;
                try {
                    r = srcs_[i]->ip_report();
                } catch (const std::exception&) {
                    // The next one may do: what is shown stays.
                }
                lk.lock();
                if (r) latest_[i] = std::move(r);
            }
        }
    }

    const std::vector<const source::Source*> srcs_;
    std::vector<std::optional<st2110::CardReport>> latest_;
    std::mutex m_;
    std::condition_variable cv_;
    bool quit_ = false;
    std::thread thread_;
};

}  // namespace

Summary run(const Config& cfg, source::Source& src, const std::vector<std::ostream*>& out,
            const std::atomic<bool>& stop, web::Server* web, const decklink::GeneratorOutput* output) {
    return run(cfg, std::vector<source::Source*>{&src}, out, stop, web, output);
}

Summary run(const Config& cfg, const std::vector<source::Source*>& srcs, const std::vector<std::ostream*>& out,
            const std::atomic<bool>& stop, web::Server* web, const decklink::GeneratorOutput* output) {
    Summary sum;
    if (srcs.empty()) throw std::invalid_argument("service::run: no input");
    const bool multi = srcs.size() > 1;
    std::vector<std::unique_ptr<Lane>> lanes;
    for (std::size_t i = 0; i < srcs.size(); ++i) {
        auto l = std::make_unique<Lane>();
        l->index = static_cast<int>(i);
        l->src = srcs[i];
        l->fmt = srcs[i]->format();
        l->src_class = srcs[i]->source_class();
        l->format_short = short_format(l->fmt);   // for fail()
        if (is_card(l->src_class)) {
            qrmon::Options q;
            q.background = true;
            l->qr = std::make_unique<qrmon::Monitor>(q);
        }
        l->next_status = cfg.status_interval_s;
        lanes.push_back(std::move(l));
    }
    // Whose stream time dates what is not about one input.
    Lane& first = *lanes.front();

    // Recent events, for clients that connect later.
    std::deque<std::pair<std::string, std::string>> recent;  // (t, text)
    // A log stream that stops taking lines is reported once, on the other
    // streams and the web UI, and in every status line until it takes lines
    // again (audit 3 M3).
    logfile::LogWriter log(
        out,
        [](const std::string& text) {
            return json::Object().add("t", utc_now()).add("type", "event").add("text", text).str();
        },
        [web](const std::string& event_line, const std::string& text) {
            if (web) web->publish("event", event_line);
            std::fprintf(stderr, "valid run: %s\n", text.c_str());
        });
    auto write = [&](const json::Object& o, const char* type, int input = web::Server::kAllInputs) {
        std::string s = o.str();
        if (web && std::string_view(type) != "status_log") web->publish(type, s, input);  // UI gets its own status
        log.write(std::move(s));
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
    // An input's own event: says which input when there are several.
    auto lane_event = [&](const Lane& l, double t, const std::string& text) {
        event(t, multi ? "input " + std::to_string(l.index + 1) + ": " + text : text);
    };
    auto tag = [&](json::Object& o, const Lane& l) -> json::Object& {
        if (multi) o.add("input", l.index + 1);
        return o;
    };
    auto fail = [&](int code, const std::string& msg) {
        if (web) {
            json::Object st;
            st.add("type", "status").add("state", code == kRefused ? "REFUSED" : "ERROR").add("error", msg)
                .add("format", first.fmt.describe()).add("source", first.src_class);
            web->set_status(st.str());
            web->publish("status", st.str());
        }
        write(line("error").add("message", msg), "error");
        sum.exit_code = code;
        sum.reason = msg;
        write(line("stop").add("reason", msg).add("exit_code", code).add("frames", sum.frames)
                  .add("measurements", sum.measurements), "stop");
        return sum;
    };
    auto input_name = [&](const Lane& l) { return multi ? "input " + std::to_string(l.index + 1) + " " : std::string(); };

    calibration::Store cal;
    try {
        cal = calibration::load(cfg.calibration_path);
    } catch (const std::exception& e) {
        return fail(kError, std::string("calibration: ") + e.what());
    }

    // How an input in this format is read. `refused`: why it cannot be; what
    // is returned then shows the mismatch and times nothing. Uses only what
    // does not change after the start: any thread. Throws on a bad profile.
    const std::size_t inputs = srcs.size();
    const auto choose = [&cfg, &cal, input_name](const Lane& l, const profile::InputFormat& fmt, std::string& refused) {
        Reading r;
        r.fmt = fmt;
        r.format_short = short_format(fmt);
        // Profile: explicit, or selected from a directory by the input format.
        // Readers: AUTO runs both and shows whichever signal is present;
        // VALID or GLASS pins one. The VALID reader needs a source profile;
        // in AUTO, an input no profile covers (a 720p30 camera) reads Glass only.
        r.use_valid = cfg.mode != "GLASS";
        r.use_glass = cfg.mode != "VALID";
        if (!r.use_valid) {
            // Glass only: no clock to profile.
        } else if (!cfg.profile_path.empty()) {
            r.prof = profile::load(cfg.profile_path);
        } else if (!cfg.profile_dir.empty()) {
            std::vector<std::string> report;
            auto sel = profile::select(cfg.profile_dir, fmt, &report);
            if (!sel) {
                std::string why = "no profile in '" + cfg.profile_dir + "' matches " + input_name(l) + "input " + fmt.describe();
                for (const auto& p : report) why += "; " + p;
                if (r.use_glass) {
                    r.use_valid = false;
                    r.no_valid_why = why;
                } else {
                    refused = why;
                }
            } else {
                r.prof = *sel;
            }
        } else {
            r.use_valid = false;
            r.no_valid_why = "no profile configured";
        }
        // K_cal keys: Glass calibrates per phone model (spec 8.3). The model
        // comes from the phone's own QR code (field 03) once one is read; until
        // then from the config's glass.phone_model, if any.
        r.glass_cfg_mode = cfg.glass_phone_model.empty() ? std::string("GLASS") : "GLASS:" + cfg.glass_phone_model;
        r.glass_cal_mode = r.glass_cfg_mode;
        if (r.use_valid) r.kcal_valid = cal.find("VALID", fmt.video_key(), l.src_class);
        if (r.use_glass) r.kcal_glass = cal.find(r.glass_cal_mode, fmt.video_key(), l.src_class);
        r.check = r.use_valid ? profile::check(r.prof, fmt) : profile::FormatCheck{};
        if (!r.use_valid) r.check.ok = true;
        if (!r.check.ok && !cfg.allow_profile_mismatch && refused.empty()) {
            refused = "profile '" + r.prof.name + "' does not match " + input_name(l) + "input " + fmt.describe();
            for (const auto& p : r.check.problems) refused += "; " + p;
        }
        r.overridden = !r.check.ok && cfg.allow_profile_mismatch;
        return r;
    };
    const auto make_reader = [&cfg, inputs](const Lane& l, const Reading& r) {
        live::Config lc;
        lc.profile = r.prof;
        lc.format = r.fmt;
        lc.allow_profile_mismatch = cfg.allow_profile_mismatch;
        lc.filter_window = cfg.filter_window;
        lc.analysis_interval_s = cfg.analysis_interval_s;
        lc.video_window_cycles = cfg.video_window_cycles;
        lc.background_estimates = is_card(l.src_class);
        // Several inputs: a small fixed set each, together half the machine's
        // threads for the passes and one more each for the tone estimates.
        // With a full set each (8 + 3) their bursts filled every core of the
        // appliance PC (12 threads), and in 10 minutes with both inputs
        // searching again and again 9 pictures came in without sound and 17
        // went out late; with 3 + 1, none.
        if (inputs > 1) {
            lc.analysis_threads = std::clamp(int(std::thread::hardware_concurrency() / 2 / inputs), 1, 8);
            lc.estimate_threads = 1;
        }
        std::unique_ptr<live::Analyzer> valid_reader;
        std::unique_ptr<glass::Analyzer> glass_reader;
        if (r.use_glass) {
            glass::Config gc;
            gc.format = r.fmt;
            gc.distance_m = cfg.glass_distance_m;
            gc.shutter_fraction = cfg.glass_shutter_fraction;
            gc.roi = cfg.glass_roi;
            gc.filter_window = std::min(cfg.filter_window, 3);  // Glass sessions are short: 3 cycles = 12 s
            glass_reader = std::make_unique<glass::Analyzer>(gc);
        }
        if (r.use_valid) valid_reader = std::make_unique<live::Analyzer>(lc);
        return std::make_unique<live::AutoReader>(std::move(valid_reader), std::move(glass_reader));
    };
    auto say_uncal = [&](const Lane& l, double t) {
        if (!l.no_valid_why.empty()) lane_event(l, t, "VALID reader off (" + l.no_valid_why + "); reading MatchBox Glass only");
        if (l.use_valid && !l.kcal_valid && !l.self_cal)
            lane_event(l, t, "no K_cal for VALID " + l.fmt.video_key() + " from a " + l.src_class + " source: readings are UNCAL");
        if (l.use_glass && !l.kcal_glass)
            lane_event(l, t, "no K_cal for " + l.glass_cal_mode + " " + l.fmt.video_key() + " from a " + l.src_class +
                                 " source: Glass readings are UNCAL");
    };

    for (auto& lp : lanes) {
        Lane& l = *lp;
        std::string refused;
        try {
            static_cast<Reading&>(l) = choose(l, l.src->format(), refused);
        } catch (const std::exception& e) {
            return fail(kError, std::string("profile: ") + e.what());
        }
        const auto& kcal = l.use_valid ? l.kcal_valid : l.kcal_glass;  // the start line's

        {
            auto s = line("start");
            tag(s, l);
            s.add("version", kVersion).add("config", cfg.config_path).add("source", l.src_class)
                .add("input", l.src->describe()).add("format", l.fmt.describe()).add("mode", cfg.mode).add("valid_reader", l.use_valid)
                .add("glass_reader", l.use_glass).add("profile", l.prof.name)
                .add("profile_path", l.prof.path).add("profile_verified", l.prof.verified);
            if (multi) s.add("inputs", static_cast<int>(lanes.size()));
            if (kcal) s.add("k_cal_ms", kcal->k_cal_ms, 4).add("calibration", cal.path);
            else s.add_null("k_cal_ms").add("calibration", cal.path.empty() ? "none" : cal.path);
            write(s, "start");
        }
        if (!refused.empty()) return fail(kRefused, refused);
        // The built-in generator calibrates itself (Jack, Dec 14) from the
        // live stream: every offset, inversion and phase shift goes to 0 and
        // offset/tone changes are refused until the reader has measured
        // kSelfCalCycles cycles of it (LOCKED readings only); the median of those readings is the
        // path's K_cal. Then the configured offsets go back on air. An entry
        // in the calibration file still wins.
        l.loopback = dynamic_cast<gen::LoopbackSource*>(l.src);
        l.self_cal = l.use_valid && !l.kcal_valid && l.loopback;
        if (l.self_cal) {
            l.loopback->begin_hold();
            if (web) web->set_generator_lock(kSelfCalLock);
            lane_event(l, 0.0, "built-in generator: calibrating its path bias from the live stream, all offsets at 0; offset changes are locked until done");
        }
        say_uncal(l, 0.0);
        l.an = make_reader(l, l);
        l.forget_move();
        l.repairs = is_card(l.src_class) && l.fmt.sample_rate == 48000;
        l.read_as = [&l, choose, make_reader](const profile::InputFormat& fmt) {
            std::string why;   // the reader says the same: PROFILE_MISMATCH
            auto r = std::make_shared<const Reading>(choose(l, fmt, why));
            return std::pair(r, make_reader(l, *r));
        };
    }
    struct ReleaseOnExit {
        std::vector<std::unique_ptr<Lane>>* lanes;
        web::Server* web;
        ~ReleaseOnExit() {
            for (auto& l : *lanes) {
                if (!l->self_cal) continue;
                l->loopback->end_hold();
                if (web) web->set_generator_lock("");
            }
        }
    } self_cal_guard{&lanes, web};

    auto label = [&](int ch) {
        if (web) return web->channel_label(ch);  // can be changed on the page
        const auto it = cfg.channel_labels.find(ch);
        return it == cfg.channel_labels.end() ? std::string() : it->second;
    };
    auto corrected = [&](const Lane& l, double raw, std::string_view mode) -> std::optional<double> {
        const auto k = l.kcal_for(mode);
        if (!k) return std::nullopt;
        return raw - k->k_cal_ms;
    };

    // Wall-clock time (QR Notes part 7): NTP status, and each input's
    // timeline on UTC, for absolute latency against a QR code's T and for
    // Content between inputs.
    utc::Clock& clock = utc::process_clock();
    // The correction goes on here, not on the arrivals: one that changes holds
    // at once, not when the arrivals from before it are forgotten.
    const auto utc_of = [&clock](const Lane& l, double stream_s) -> std::optional<std::int64_t> {
        const auto pc = l.input_utc.to_utc(stream_s);
        if (!pc) return std::nullopt;
        return *pc + clock.offset_ns();
    };
    // Auto K_cal key: GLASS:<model> from the Glass phone's QR code. A
    // model with no entry falls back to the configured key's entry.
    auto glass_model_from_qr = [&](Lane& l, double t) {
        const auto* p = l.qr->primary();
        if (!p || !p->is_glass() || !p->device || p->device->model.empty()) return;
        const std::string want = "GLASS:" + p->device->model;
        if (want == l.glass_cal_mode) return;
        l.glass_cal_mode = want;
        l.kcal_glass = cal.find(want, l.fmt.video_key(), l.src_class);
        std::string text = "Glass phone " + p->device->model + " read from its QR code: ";
        char b[96];
        if (l.kcal_glass) {
            std::snprintf(b, sizeof b, "K_cal %+.4f ms (", l.kcal_glass->k_cal_ms);
            text += b + want + ")";
        } else if (const auto fb = cal.find(l.glass_cfg_mode, l.fmt.video_key(), l.src_class)) {
            l.kcal_glass = fb;
            std::snprintf(b, sizeof b, "no K_cal for %s, using %s's %+.4f ms", want.c_str(), l.glass_cfg_mode.c_str(), fb->k_cal_ms);
            text += b;
        } else {
            text += "no K_cal for " + want + " " + l.fmt.video_key() + " from a " + l.src_class + " source: Glass readings are UNCAL";
        }
        lane_event(l, t, text);
    };
    // A reopen can itself come back out of place, by whole blocks of the card
    // (docs/FINDINGS.md 6.19). The first LOCKED values after it are held
    // against the ones from before, and a second reopen decides. True: they are
    // not to be shown.
    auto check_reopened = [&](Lane& l, const std::vector<CommonMove::Mark>& marks) {
        if (!l.before) return false;
        std::optional<double> by, stayed;
        bool alike = true;
        std::size_t known = 0;
        for (const auto& m : marks) {
            const auto it = l.before->right.find(m.key);
            if (it == l.before->right.end()) continue;
            ++known;
            const double d = m.ms - it->second;
            if (!by) by = d;
            alike = alike && std::abs(d - *by) <= kMovedAlikeMs;
            if (const auto to = l.before->moved.find(m.key); to != l.before->moved.end()) stayed = m.ms - to->second;
        }
        if (known < std::min<std::size_t>(2, l.before->right.size())) return false;
        const double at_s = marks.front().at_s;
        const auto* p = l.qr->primary();
        const bool other = p && !l.before->source.empty() && p->id != l.before->source;
        char b[200];
        if (!alike || other || std::abs(*by) < kMovedMs) {
            l.before.reset();
            return false;
        }
        const bool stays = stayed && std::abs(*stayed) < kMovedMs;
        // Not by whole blocks, and the signal never went: another input that
        // joins the stream does that (6.21). One more switch of the sound decides.
        if (l.before->kept && !l.before->again && !stays && !card_blocks(*by)) {
            std::snprintf(b, sizeof b, "after the reopen every channel is off by %+.2f ms: the input's sound stream is switched off and on once more", *by);
            lane_event(l, at_s, b);
            l.moved.emplace();
            l.moved->from = l.before->right;
            l.moved->at_s = at_s;
            l.moved->doubt = true;
            l.before.reset();
            return false;
        }
        if (l.before->again || stays || !card_blocks(*by)) {
            std::snprintf(b, sizeof b, "after the reopen every channel reads %+.2f ms from before%s", *by,
                          l.before->again ? ", and after a second one: believed" : stays ? ", as just before it: the move is real" : "");
            lane_event(l, at_s, b);
            l.before.reset();
            return false;
        }
        std::snprintf(b, sizeof b, "after the reopen every channel is off by %+.2f ms, %ld of the card's blocks of sound: the inputs are reopened once more",
                      *by, std::labs(*card_blocks(*by)));
        lane_event(l, at_s, b);
        l.before->again = true;
        l.sound_wrong = true;
        l.wrong_at.reset();   // it is only this one more: no waiting
        return true;
    };
    // The channels step by different amounts, again and again: the card has the
    // sound in pieces. A sound that is still so after a reopen comes that way,
    // and is not reopened for again soon; it is not LOCKED either.
    auto check_torn = [&](Lane& l) {
        const auto was = std::exchange(l.torn, l.common_move.torn());
        const auto now = std::chrono::steady_clock::now();
        if (l.torn == CommonMove::Torn::Yes && (!l.torn_at || now - *l.torn_at >= kTornAgain) &&
            (!l.wrong_at || now - *l.wrong_at >= kReopenWait)) {
            l.torn_at = now;
            l.sound_wrong = true;
            lane_event(l, l.stream_t, "the channels keep moving by different amounts, the card's sound is in pieces: the inputs are reopened");
        } else if (was == CommonMove::Torn::No && l.torn != was) {
            lane_event(l, l.stream_t, "channels keep moving by different amounts: nothing is LOCKED until they are steady");
        } else if (l.torn == CommonMove::Torn::No && l.torn != was) {
            lane_event(l, l.stream_t, "the channels are steady again");
        }
    };
    // A short break in the sound alone leaves an ST 2110 card's received sound
    // out of place, without a word from the card (docs/FINDINGS.md 6.9): every
    // channel moves by the same amount from one cycle to the next. A real
    // change of the source looks the same, so it is shown at once like any
    // other. When it has been steady for a while the input's sound stream is
    // switched off and on, which puts the card's sound right and leaves a real
    // change as it is; the picture and the reading go on meanwhile.
    auto check_moved = [&](Lane& l, const std::vector<live::Measurement>& ms) {
        auto* card = dynamic_cast<decklink::DeckLinkSource*>(l.src);
        if (!card || !card->can_restart_sound() || l.sound_wrong) return;
        std::vector<CommonMove::Mark> marks;
        for (const auto& m : ms)
            if (m.status == analysis::Status::Locked) marks.push_back({{m.family, m.channel}, m.audio_epoch_s, m.delta_ms});
        char b[200];
        // The sound is silent at once and then right: no reading in between.
        if (l.moved && l.moved->switched_s) {
            // One channel is enough here: the first ones LOCKED come alone.
            const auto now = std::find_if(marks.begin(), marks.end(), [&](const auto& m) {
                return m.at_s > *l.moved->switched_s + 0.1 && l.common_move.last(m.key);
            });
            if (now != marks.end()) {
                const double to = *l.common_move.last(now->key);
                const auto it = l.moved->from.find(now->key);
                const double from = it == l.moved->from.end() ? to : it->second;
                if (std::abs(now->ms - to) < kMovedMs) std::snprintf(b, sizeof b, "the move is real: it is still there after switching the sound stream");
                else if (std::abs(now->ms - from) < kMovedMs) std::snprintf(b, sizeof b, "the move was the card's doing: %+.2f ms corrected to %+.2f ms", to, now->ms);
                else {
                    // Neither: the switch itself has put the sound somewhere.
                    std::snprintf(b, sizeof b, "the sound came back out of place, at %+.2f ms after %+.2f and %+.2f ms: the inputs are reopened", now->ms, from, to);
                    // After a reopen already (check_reopened): what is read
                    // after the next one is believed, or they would go on.
                    if (!l.moved->doubt) l.remember();
                    l.sound_wrong = true;
                }
                lane_event(l, now->at_s, b);
                // The other channels of this cycle may still come.
                l.moved.reset();
                l.common_move.clear();
                if (l.sound_wrong) return;
            }
        }
        if (check_reopened(l, marks)) return;
        if (const auto* p = l.qr->primary(); p && !marks.empty()) l.qr_source = p->id;
        const auto move = l.common_move.add(marks);
        if (!move) return check_torn(l);
        if (move->blocks && (!l.wrong_at || std::chrono::steady_clock::now() - *l.wrong_at >= kReopenWait)) {
            // Within kReopenWait the check below has to do.
            std::snprintf(b, sizeof b, "every channel moved by %+.2f ms at once, %ld of the card's blocks of sound: the inputs are reopened", move->by_ms, std::labs(*move->blocks));
            lane_event(l, move->at_s, b);
            l.before.reset();
            l.remember(&*move);
            l.sound_wrong = true;
            return;
        }
        if (!l.moved) {
            std::snprintf(b, sizeof b, "every channel moved by %+.2f ms at once: to be checked once it is steady", move->by_ms);
            lane_event(l, move->at_s, b);
            l.moved.emplace().from = move->from;
        }
        l.moved->at_s = move->at_s;
    };
    auto check_sound = [&](Lane& l) {
        if (l.sound_wrong) {
            l.moved.reset();
            l.held.reset();
            const auto now = std::chrono::steady_clock::now();
            if (l.reopen_asked || (l.wrong_at && now - *l.wrong_at < kReopenWait)) return;
            l.reopen_asked = true;
            l.wrong_at = now;
            dynamic_cast<decklink::DeckLinkSource*>(l.src)->distrust("the card has put the input's sound out of place");
            return;
        }
        if (l.held && (l.stream_t >= l.held_until_s || (!l.moved && l.locked(*l.snapshot()) >= l.locked(*l.held)))) l.held.reset();
        if (!l.moved) return;
        if (!l.moved->switched_s) {
            if (!l.moved->doubt && l.stream_t - l.moved->at_s < kMovedSteadyS) return;
            std::string why;
            l.moved->switched_s = dynamic_cast<decklink::DeckLinkSource*>(l.src)->restart_sound_running(why);
            if (!l.moved->switched_s) {
                lane_event(l, l.stream_t, "the move is not checked: " + (why.empty() ? "the input is being reopened" : why));
                l.moved.reset();
                return;
            }
            lane_event(l, l.stream_t, "checking the move: the input's sound stream is switched off and on");
        }
        // The analysis can be behind: what came before the switch is shown.
        const double back_s = *l.moved->switched_s + decklink::kSoundBackS;
        // The sound went meanwhile: nothing is left to compare with.
        if (l.stream_t >= back_s + kCheckMostS) {
            lane_event(l, l.stream_t, "the move is not checked: no reading came back");
            l.moved.reset();
            return;
        }
        if (!l.moved->doubt && !l.held && l.stream_t >= *l.moved->switched_s && l.stream_t < back_s) {
            if (const auto s = l.snapshot(); l.locked(*s)) l.held = *s;
            l.held_until_s = back_s + kHeldS;
        }
    };
    // Logs and files what the reader said; true: there were readings.
    auto drain = [&](Lane& l, const Measured& said) {
        bool any = false;
        for (const auto& e : said.events)   // while held: every channel's tone lost and back
            if (!l.held || e.text.starts_with("discontinuity")) lane_event(l, e.t_s, e.text);
        const auto& ms = said.readings;
        check_moved(l, ms);
        check_sound(l);
        for (const auto& m : ms) {
            ++sum.measurements;
            any = true;
            auto o = line("measurement");
            tag(o, l);
            o.add("stream_t", m.audio_epoch_s).add("mode", m.mode).add("family", m.family).add("source", l.src_class)
                .add("format", l.fmt.video_key()).add("channel", m.channel);
            if (const auto lb = label(m.channel); !lb.empty()) o.add("label", lb);
            o.add("status", analysis::status_name(l.shown(m.status))).add("calibrated", l.kcal_for(m.mode).has_value())
                .add("offset_ms", corrected(l, m.headline_ms, m.mode), 4).add("raw_ms", m.headline_ms, 4)
                .add("cycle_raw_ms", m.delta_ms, 4).add("audio_epoch_s", m.audio_epoch_s, 6)
                .add("video_epoch_s", m.video_epoch_s, 6);
            if (l.overridden) o.add("profile_overridden", true);
            if (l.moved || l.sound_wrong || l.torn != CommonMove::Torn::No) o.add("checking", true);
            write(o, "measurement", l.index);
            // Absolute latency against QR event times (QR Notes part 7).
            if (const auto v = utc_of(l, m.video_epoch_s); v && m.video_epoch_s >= l.qr_from_s)
                l.qr->epoch(*v, utc_of(l, m.audio_epoch_s));
            if (l.self_cal && l.self_cal_from >= 0 && std::string_view(m.mode) == "VALID" && std::string_view(m.family) == "VALID" &&
                m.status == analysis::Status::Locked && m.audio_epoch_s > l.self_cal_from) {
                l.self_cal_deltas.push_back(m.delta_ms);
                l.self_cal_cycles.insert(std::llround(m.audio_epoch_s / l.prof.cycle_period_s.value_or(4.004)));
            }
        }
        return any;
    };
    // The display model (spec 9.2): header, every channel, recent events.
    // The same object is the log's periodic status line (without events)
    // and the web UI's /api/status. It shows the reference input.
    auto clock_json = [&](const Lane& l) {
        const auto c = clock.status();
        json::Object k;
        if (c.server.empty()) k.add_null("ntp_server");
        else k.add("ntp_server", c.server);
        k.add("primary", c.primary).add("fallback", c.fallback).add("on_fallback", c.on_fallback);
        k.add("synced", c.synced).add("offset_ms", c.checked_ns ? std::optional<double>(c.offset_ms) : std::nullopt, 3)
            .add("delay_ms", c.checked_ns ? std::optional<double>(c.delay_ms) : std::nullopt, 3)
            .add("stratum", c.stratum).add("input_on_utc", utc_of(l, 0).has_value());
        if (c.error.empty()) k.add_null("error");
        else k.add("error", c.error);
        return k.str();
    };
    // How the generator output reaches the card; null without one.
    auto output_json = [&]() -> std::string {
        if (!output) return "null";
        const auto st = output->stats();
        json::Object o;
        o.add("send", st.send.timed ? "timed" : "scheduled").add("late", st.late).add("dropped", st.dropped)
            .add("refused", st.refused).add("reopens", st.reopens);
        if (st.error.empty()) o.add_null("error");
        else o.add("error", st.error);
        o.add("stream_off", st.stream_off);
        if (st.send.timed)
            o.add("send_at_ms", st.send.at_ms, 2).add("sent", st.send.sent).add("missed_slots", st.send.missed_slots)
                .add("starved", st.send.starved).add("restarts", st.send.restarts)
                .add("slow_copies", st.send.slow_copies).add("worst_copy_ms", st.send.worst_copy_ms, 2)
                .add("worst_late_ms", st.send.worst_late_ms, 2).add("start_us", st.send.start_us, 0)
                .add("first_copy_ms", st.send.first_copy_ms, 2).add("early_start", st.send.early_start)
                .add("clock_steps", st.send.clock_steps).add("clock_step_ms", st.send.clock_step_ms, 3);
        return o.str();
    };
    // Transport timing against the PTP frame grid (valid/transport.hpp).
    auto transport_json = [&](const Lane& l) {
        const auto r = l.src->transport();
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
    // Video Timing (MatchBox manual 8.3.8-8.3.11), one row per input.
    // Content = the input's picture timing against the reference input's
    // (0.0 for the reference itself; inputs with QR codes must share a
    // source). The reference is the input the page looks at (Jack, Dec 17). Latency = picture delay from the QR source's T, with (n/5)
    // the lower of the source's clock score and ours. "qr": the input's QR
    // source is being read now (Jack, Dec 17: a check so nobody guesses),
    // "qr_time": and it carries a usable time. Transport: the input's
    // offset from the PTP grid minus the reference's (both measuring).
    auto video_timing = [&](const utc::Quality& ours, Lane& rl) {
        const auto ref_tr = rl.src->transport();
        std::string rows = "[";
        for (auto& lp : lanes) {
            Lane& l = *lp;
            const double t = l.stream_t;
            const auto now_utc = utc_of(l, t);
            json::Object in;
            const bool is_ref = &l == &rl;
            const auto* card = dynamic_cast<const decklink::DeckLinkSource*>(l.src);
            // A QR code can be read in a picture that lies in the wrong frame,
            // but nothing is known of when that picture came in.
            const bool fits = l.other_raster.empty();
            // Its signal is gone: the last code read says nothing about now.
            // (A recording that ended keeps its last readings, as the table does.)
            const auto closed_s = card ? card->closed_for_s() : std::nullopt;
            const bool gone = l.stalled || closed_s, ref_gone = rl.stalled;
            in.add("input", l.index + 1).add("ref", is_ref).add("format", l.format_short)
                .add("state", multi && l.ended ? "ENDED" : l.stalled ? "NO_INPUT" : !l.other_raster.empty() ? "FORMAT_MISMATCH" : live::state_name(l.snapshot()->state))
                .add("picture_format", l.other_raster)
                .add("closed_s", closed_s, 0)
                .add("content_ms", fits && rl.other_raster.empty() && !gone && !ref_gone ? qrmon::content_ms(*l.qr, *rl.qr) : std::nullopt, 1);
            const auto* p = l.qr->primary();
            const bool reading = p && !l.ended && !gone && t - p->last_seen_s <= qrmon::kReadS;
            in.add("qr", reading).add("qr_time", reading && p->time_usable());
            if (p) in.add("source", qrmon::describe(*p)).add("source_id", p->id).add("kind", p->is_glass() ? "GLASS" : "MATCHBOX");
            else in.add_null("source");
            std::optional<double> latency;
            std::optional<int> quality;
            int n = 0;
            bool clocks_disagree = false;
            if (fits && !gone && p && p->time_usable() && now_utc) {
                const auto tm = l.qr->timing(*p, *now_utc);
                latency = tm.video_ms;
                n = tm.n;
                quality = qrmon::clock_score(*p, ours);
                // Seen before it was sent: the clocks are further apart than
                // they say.
                if (latency && *latency < -kLatencySlackMs) {
                    quality = 0;
                    clocks_disagree = true;
                }
            }
            in.add("latency_ms", latency, 2).add("n", n).add("our_score", utc::score(ours))
                .add("clocks_disagree", clocks_disagree);
            if (quality) in.add("quality", *quality);
            else in.add_null("quality");
            if (p) in.add("source_score", utc::score(qrmon::source_quality(*p, ours)));
            const auto tr = l.src->transport();
            std::optional<double> tr_us;
            if (tr.state == transport::State::Measuring && ref_tr.state == transport::State::Measuring)
                tr_us = tr.offset_us - ref_tr.offset_us;
            in.add("transport_us", tr_us, 1);
            if (rows.size() > 1) rows += ',';
            rows += in.str();
        }
        return json::Object().add("ref", rl.index + 1).add_raw("inputs", rows + "]").str();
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
    // SDPs, polled about once a second (IpPoller). Not a measurement
    // input: the reader still learns offsets from the signal alone.
    auto read_ip = [&](const Lane& l) {
        const auto r = l.src->ip_report();
        return r ? st2110::summarize(*r, l.ip_channels) : st2110::no_input(l.ip_why);
    };
    auto ip_layout = [](const st2110::Status& s) {
        std::string k;
        for (const auto& a : s.audio)
            k += std::to_string(a.id) + ":" + std::to_string(a.info.channels) + a.info.encoding + "/" +
                 st2110::compact_order(a.info.groups) + ";";
        return k;
    };
    for (auto& lp : lanes) {
        Lane& l = *lp;
        l.ip_why = l.src_class == "generator" ? "loopback" : l.src_class == "file" ? "file input" : l.src_class;
        const auto ci = static_cast<std::size_t>(l.index);
        l.ip_channels = ci < cfg.inputs.size() && cfg.inputs[ci].type == "decklink" ? cfg.inputs[ci].decklink_channels : 0;
        l.ip_now = read_ip(l);
        if (l.ip_now.input == st2110::InputKind::Ip) lane_event(l, 0.0, "2110 input: " + l.ip_now.text);
    }
    std::vector<const source::Source*> ip_cards;
    for (const auto& l : lanes)
        if (l->ip_now.input == st2110::InputKind::Ip) ip_cards.push_back(l->src);
    IpPoller ip_poller(std::move(ip_cards));
    auto check_ip = [&](Lane& l, double t) {
        const auto r = ip_poller.take(l.src);
        if (!r) return;
        st2110::Status was = std::move(l.ip_now);
        l.ip_now = st2110::summarize(*r, l.ip_channels);
        if (l.ip_now.input != st2110::InputKind::Ip) return;
        const auto& p = l.ip_now.ptp;
        // Transport timing holds its reading while the card's PTP is unlocked.
        if (auto* dl = dynamic_cast<decklink::DeckLinkSource*>(l.src); dl && p.available)
            dl->set_ptp_status(p.locked, p.margin_ns);
        if (was.input == st2110::InputKind::Ip && was.ptp.locked != p.locked)
            lane_event(l, t, p.locked ? "PTP locked to grandmaster " + p.grandmaster : std::string("PTP lock LOST"));
        else if (was.ptp.locked && p.locked && was.ptp.grandmaster != p.grandmaster)
            lane_event(l, t, "PTP grandmaster changed: " + was.ptp.grandmaster + " -> " + p.grandmaster);
        if (was.input == st2110::InputKind::Ip && ip_layout(was) != ip_layout(l.ip_now))
            lane_event(l, t, "2110 audio layout changed: " + l.ip_now.text);
    };
    // The inputs are reopened once, a while after the launch: by then the PC
    // and the signals are settled, whatever happened to the inputs while they
    // were not. The page shows its booting screen until that is done and its
    // readings are back; the readings before it are in the status and the log.
    bool reopen_due = cfg.startup_reopen_s > 0 && std::any_of(lanes.begin(), lanes.end(), [](const auto& l) {
        return dynamic_cast<const decklink::DeckLinkSource*>(l->src) != nullptr;
    });
    bool launching = reopen_due;
    const auto reopen_at = std::chrono::steady_clock::now() + std::chrono::duration<double>(cfg.startup_reopen_s);
    auto check_startup = [&] {
        if (!reopen_due || std::chrono::steady_clock::now() < reopen_at) return;
        reopen_due = false;
        for (auto& l : lanes)
            if (auto* card = dynamic_cast<decklink::DeckLinkSource*>(l->src)) {
                l->launch_locked = l->locked(*l->snapshot());
                l->launch_reopened = false;
                card->distrust("the launch is over: reopening the input once more", true);
            }
    };
    auto booting = [&]() -> std::string {
        const bool resetting = std::any_of(lanes.begin(), lanes.end(), [](const auto& l) {
            const auto* card = dynamic_cast<const decklink::DeckLinkSource*>(l->src);
            return card && card->resetting();
        });
        if (launching) {
            const double left = std::chrono::duration<double>(reopen_at - std::chrono::steady_clock::now()).count();
            // The reader can be seconds behind the card: what was LOCKED must
            // be so again on this side of the reopen.
            const bool back = !reopen_due && !resetting && std::all_of(lanes.begin(), lanes.end(), [](const auto& l) {
                return l->launch_locked == 0 || (l->launch_reopened && l->locked(*l->snapshot()) >= l->launch_locked);
            });
            launching = !back && left > -kLaunchReadingsMaxS;
            if (launching) return ready_in(left + kLaunchReadingsS);
        }
        return resetting ? "Resetting the inputs" : "";
    };
    // What the page shows about one input, and that input's line in the log.
    auto status = [&](Lane& l, bool with_events) {
        const double t = l.stream_t;
        const auto ours = utc::quality(clock.status());
        auto s = l.held && !l.stalled ? *l.held : *l.snapshot();
        for (auto& c : s.channels) c.status = l.shown(c.status);
        const auto& broles = s.blits;  // BLITS roles, groups and downmixes (live reader)
        std::optional<double> blits_period;
        const bool glass_shown = s.mode == "GLASS";
        const auto shown_kcal = l.kcal_for(s.mode);
        std::string chans = "[";
        for (const auto& c : s.channels) {
            if (chans.size() > 1) chans += ',';
            json::Object o;
            o.add("channel", c.channel);
            if (const auto lb = label(c.channel); !lb.empty()) o.add("label", lb);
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
                .add("offset_ms", c.headline_ms ? corrected(l, *c.headline_ms, s.mode) : std::nullopt, 4)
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
        // The page keeps one fixed layout (Jack, Dec 18): always at least the
        // generator's 16 channels. Channels the input does not deliver (a
        // mixer or a 2110 flow often returns two or three) are listed as
        // NOT_DELIVERED so the cards never move.
        {
            int top = 0;
            for (const auto& c : s.channels) top = std::max(top, c.channel);
            for (int ch = top + 1; ch <= kShownChannels; ++ch) {
                if (chans.size() > 1) chans += ',';
                json::Object o;
                o.add("channel", ch);
                if (const auto lb = label(ch); !lb.empty()) o.add("label", lb);
                o.add("leg", "none").add("status", "NOT_DELIVERED");
                chans += o.str();
            }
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
        o.add("input", l.index + 1).add("inputs", static_cast<int>(lanes.size()));
        o.add("stream_t", t).add("state", multi && l.ended ? "ENDED" : l.stalled ? "NO_INPUT" : !l.other_raster.empty() ? "FORMAT_MISMATCH" : live::state_name(s.state)).add("mode", s.mode)
            .add("source", l.src_class)
            .add("format", l.fmt.describe()).add("picture_format", l.other_raster).add("profile", glass_shown ? std::string() : l.prof.name)
            .add("profile_verified", l.prof.verified)
            .add("profile_overridden", l.overridden).add("calibrated", shown_kcal.has_value()).add("calibrating", l.self_cal).add("booting", booting())
            .add("checking", l.moved || l.held || l.sound_wrong || l.torn != CommonMove::Torn::No)
            .add("k_cal_ms", shown_kcal ? std::optional<double>(shown_kcal->k_cal_ms) : std::nullopt, 4)
            .add("k_cal_key", glass_shown ? l.glass_cal_mode : std::string("VALID"))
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
                                         .add("frame_width", l.fmt.width).add("frame_height", l.fmt.height).str());
        }
        if (s.glass_fade_peak) o.add("glass_fade_peak", *s.glass_fade_peak, 3);
        // The clock ring's BLITS map, from video alone (display only).
        if (s.ring_turn) o.add("ring_turn", *s.ring_turn);
        o.add("ring_phase_s", s.ring_phase_s, 3).add("ring_score", s.ring_score, 3);
        o.add("event_angle_deg", s.event_angle_deg, 3);
        o.add("hand_fit_rms_deg", s.hand_fit_rms_deg, 3).add("event_angle_source", s.event_angle_source)
            .add("discontinuities", s.discontinuities)
            .add_raw("clock", clock_json(l))
            .add_raw("transport", transport_json(l))
            .add_raw("st2110", st2110::to_json(l.ip_now))
            .add_raw("output", output_json())
            .add_raw("qr", l.qr->json(t, utc_of(l, t), ours))
            .add_raw("video_timing", video_timing(ours, l))
            .add_raw("channels", chans);
        if (is_card(l.src_class)) o.add("audio_repairs", l.repaired.load());
        else o.add_null("audio_repairs");
        if (is_card(l.src_class)) o.add("audio_filled", l.sound_filled);
        else o.add_null("audio_filled");
        if (const auto log_error = log.error(); log_error.empty()) o.add_null("log_error");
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
    auto publish_status = [&](Lane& l) {
        if (!web) return;
        const std::string st = status(l, true).str();
        web->set_status(st, l.index);
        web->publish("status", st, l.index);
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
        cs[1].group = "Measurement";
        cs[1].help = "Write an operator marker into the event list and the JSON log, to find this moment later.";
        cs[2].id = "coherence_ref";
        cs[2].label = "Coherence reference";
        cs[2].kind = web::Control::Kind::Choice;
        cs[2].group = "Coherence reference";
        cs[2].help = "The channel coherence is measured against (it reads 0.00). Automatic uses channel 1, checks it "
                     "against the median of channels 1-6 and moves to the next good one in 1-6 if it is off; a channel "
                     "picked here is never moved, only flagged.";
        cs[2].choices.push_back({"auto", "Auto"});
        for (int ch = 1; ch <= 16; ++ch) cs[2].choices.push_back({std::to_string(ch), std::to_string(ch)});
        cs[2].value = "auto";
        web->set_controls(std::move(cs));
    }
    auto apply_controls = [&] {
        if (!web) return;
        const double stream_t = first.stream_t;
        for (const auto& n : web->take_notes()) event(stream_t, n);
        for (const auto& a : web->take_actions()) {
            auto o = line("control");
            o.add("stream_t", stream_t).add("id", a.id);
            if (!a.value.empty()) o.add("value", a.value);
            o.add("peer", a.peer);
            write(o, "control");
            if (a.id == "restart") {
                for (auto& l : lanes)
                    l->on_reader([l = l.get(), why = "operator restart (" + a.peer + ")", t = l->stream_t] { l->an->restart(why, t); });
            } else if (a.id == "marker") {
                event(stream_t, "operator marker (" + a.peer + ")");
            } else if (a.id == "coherence_ref") {
                try {
                    const auto ch = a.value == "auto" ? std::nullopt : std::optional<int>(std::stoi(a.value));
                    for (const auto& l : lanes)
                        if (ch && l->use_valid && (*ch < 1 || *ch > l->fmt.audio_channels))
                            throw std::invalid_argument("coherence reference channel out of range");
                    for (auto& l : lanes) l->on_reader([l = l.get(), ch] {
                        l->coherence_ref = ch;
                        l->an->set_coherence_ref(ch);
                    });
                } catch (const std::exception& e) {
                    event(stream_t, std::string("coherence reference not changed: ") + e.what());
                }
            }
        }
    };

    // Generator out health (spec 15.3: an underrun is a fault), polled on
    // the wall clock.
    decklink::GeneratorOutput::Stats out_seen;
    auto next_out_check = std::chrono::steady_clock::now(), next_slow_log = next_out_check;
    long long slow_logged = 0;
    bool in_doubt = false;  // the copies were held up and the inputs are not reopened yet
    std::chrono::steady_clock::time_point last_held_up;
    std::optional<std::chrono::steady_clock::time_point> reopened_at;
    auto check_output = [&] {
        if (!output) return;
        const auto now = std::chrono::steady_clock::now();
        if (now < next_out_check) return;
        next_out_check = now + std::chrono::seconds(1);
        const auto st = output->stats();
        const long long late = st.late - out_seen.late, dropped = st.dropped - out_seen.dropped;
        const double stream_t = first.stream_t;
        if (late > 0 || dropped > 0)
            event(stream_t, "generator out: " + std::to_string(late) + " late, " + std::to_string(dropped) +
                                " dropped frame(s) (" + std::to_string(st.late) + " / " + std::to_string(st.dropped) +
                                " in total)");
        if (!st.error.empty() && out_seen.error.empty()) event(stream_t, "generator out stopped: " + st.error + "; trying to start it again");
        if (st.stream_off != out_seen.stream_off)
            event(stream_t, st.stream_off ? "generator out: the card refused to switch its stream on, so nothing leaves it; it is tried again every few seconds"
                                          : "generator out: the card switched its stream on");
        if (st.refused > out_seen.refused)
            event(stream_t, "generator out: the card refused " + std::to_string(st.refused - out_seen.refused) + " picture(s) (" +
                                std::to_string(st.refused) + " in total)");
        if (st.reopens > out_seen.reopens) {
            event(stream_t, "generator out started again, it had stopped: " + st.reopen_reason);
            for (auto& l : lanes)
                if (auto* card = dynamic_cast<decklink::DeckLinkSource*>(l->src))
                    card->distrust("the card's output was started again, which can put received sound out of place");
        }
        if (st.send.early_start && !out_seen.send.early_start) {
            char b[200];
            std::snprintf(b, sizeof b, "generator out: the first picture reached the card too fast (%.1f ms), the pictures may leave a frame before "
                                       "their sound; restart VALID", st.send.first_copy_ms);
            event(stream_t, b);
        }
        if (st.send.restarts > out_seen.send.restarts)
            event(stream_t, "generator out: picture and sound started again together, " + st.send.restart_reason + " (" +
                                std::to_string(st.send.restarts) + " in total)");
        // Rare: after the card's network was gone. The inputs of the DeckLink
        // IP HD Optical keep a clock of their own, but what a step does to
        // the sound they receive is not known, so it is put in place again.
        if (st.send.clock_steps > out_seen.send.clock_steps) {
            const bool acted = st.send.restarts > out_seen.send.restarts ||
                               std::fabs(st.send.clock_step_ms) * 1000 >= decklink::TimedSender::kClockStepUs;
            char b[200];
            std::snprintf(b, sizeof b, "generator out: the card's clock was stepped by %+.2f ms (%lld in total)%s", st.send.clock_step_ms,
                          st.send.clock_steps, acted ? "" : ", too little to start picture and sound again");
            event(stream_t, b);
            if (acted)
                for (auto& l : lanes)
                    if (auto* card = dynamic_cast<decklink::DeckLinkSource*>(l->src))
                        card->distrust("the card's clock was stepped, which can put received sound out of place");
        }
        // Seen on the DeckLink IP HD Optical with two inputs: copies held up
        // for seconds (a Windows service working on memory) tore the received
        // sound, which then stayed out of place until the input was reopened.
        if (multi && st.send.slow_copies - out_seen.send.slow_copies >= kSlowCopiesPerS) {
            in_doubt = true;
            last_held_up = now;
        }
        if (in_doubt) {
            for (auto& l : lanes)
                if (auto* card = dynamic_cast<decklink::DeckLinkSource*>(l->src))
                    card->distrust("the card's output was held up, which can put received sound out of place");
            if (now - last_held_up >= kCopiesCalm && (!reopened_at || now - *reopened_at >= kReopenWait)) {
                in_doubt = false;   // not called again: the inputs reopen
                reopened_at = now;
            }
        }
        if (st.send.slow_copies > slow_logged && now >= next_slow_log) {
            char b[160];
            std::snprintf(b, sizeof b, "generator out: %lld slow picture copies to the card, over %.1f ms (slowest %.1f ms)",
                          st.send.slow_copies - slow_logged, decklink::TimedSender::kSlowCopyMs, st.send.worst_copy_ms);
            event(stream_t, b);
            slow_logged = st.send.slow_copies;
            next_slow_log = now + std::chrono::minutes(1);
        }
        out_seen = st;
    };
    // An exception inside the analysis restarts the measurement (measure()
    // did, or the caller does) instead of ending the service: an appliance
    // must keep running. Repeated failures within a minute of stream time
    // still end it.
    auto analysis_failed = [&](Lane& l, const char* what) {
        lane_event(l, l.stream_t, std::string("analysis error: ") + what + "; measurement restarted");
        l.analysis_errors.push_back(l.stream_t);
        while (!l.analysis_errors.empty() && l.analysis_errors.front() < l.stream_t - 60.0) l.analysis_errors.pop_front();
        if (l.analysis_errors.size() >= kMaxAnalysisErrors)
            throw std::runtime_error(input_name(l) + "analysis failed " + std::to_string(kMaxAnalysisErrors) +
                                     " times within 60 s; last: " + what);
    };
    // One input keeps its last state at the end, as before; with two, an
    // input that has ended says so ("ENDED").
    // Each input's status goes out at intervals of its own stream time. Its
    // page also shows the other input's Video Timing, so an ended one's is
    // sent along with the one still running.
    auto timers = [&](Lane& l, bool measured) {
        if (l.stream_t >= l.next_status) {
            write(status(l, false), "status_log");
            l.next_status = l.stream_t + cfg.status_interval_s;
        }
        if (measured || l.stream_t >= l.next_web) {
            for (auto& o : lanes)
                if (o.get() == &l || o->ended) publish_status(*o);
            l.next_web = l.stream_t + kWebStatusIntervalS;
        }
    };
    auto self_calibrate = [&](Lane& l) {
        if (l.self_cal && l.self_cal_from < 0 && !l.loopback->change_pending()) l.self_cal_from = l.stream_t;
        if (!l.self_cal || static_cast<int>(l.self_cal_cycles.size()) < kSelfCalCycles) return;
        const double k = dsp::median(l.self_cal_deltas);
        const auto [lo, hi] = std::minmax_element(l.self_cal_deltas.begin(), l.self_cal_deltas.end());
        calibration::Entry e;
        e.format = l.fmt.video_key();
        e.source = l.src_class;
        e.k_cal_ms = k;
        e.note = "built-in generator self-calibration (live stream, offsets 0)";
        l.kcal_valid = e;
        l.self_cal = false;
        l.loopback->end_hold();
        if (web) web->set_generator_lock("");
        char buf[200];
        std::snprintf(buf, sizeof buf,
                      "built-in generator self-calibrated: K_cal %+.4f ms (%zu readings over %d cycles, spread %.4f ms); offsets unlocked",
                      k, l.self_cal_deltas.size(), kSelfCalCycles, *hi - *lo);
        lane_event(l, l.stream_t, buf);
    };
    // Everything else a measured unit brings: clocks, meters, log lines, the
    // web page, controls. Service thread. False: the input has ended.
    auto process = [&](Lane& l, Measured& done) -> bool {
        if (!done.unit) {   // a command's result
            if (!done.error.empty()) analysis_failed(l, done.error.c_str());
            timers(l, drain(l, done));
            return true;
        }
        ingest::OwnedUnit& owned = *done.unit;
        l.last_unit = std::chrono::steady_clock::now();
        if (l.stalled) {
            l.stalled = false;
            lane_event(l, owned.t_s, "input resumed");
        }
        const source::Unit u = owned.view();
        if (u.kind == source::Unit::Kind::End) {
            if (!owned.error.empty()) throw std::runtime_error(input_name(l) + owned.error);
            l.ended = true;
            l.stop_reader();
            if (sum.reason.empty() || &l == &first)
                sum.reason = stop.load() ? "stopped" : (u.text.empty() ? "end of input" : u.text);
            if (multi && !stop.load()) lane_event(l, l.stream_t, "ended (" + (u.text.empty() ? std::string("end of input") : u.text) + ")");
            return false;
        }
        if (l.other_raster != done.other_raster) {
            l.other_raster = done.other_raster;
            lane_event(l, u.t_s, l.other_raster.empty()
                                     ? "the picture fits the input's format, " + l.format_short
                                     : "the picture is " + l.other_raster + ", but the card takes it for " + l.format_short +
                                           ": the source changed its format and the card was not sent the new stream description. Route the source to this input again");
        }
        if (u.t_s < l.stream_t - 1.0) {
            // Stream time restarted lower (a card's streams restarted):
            // its status timers follow it.
            l.next_status = u.t_s;
            l.next_web = u.t_s;
            l.stream_t = u.t_s;
        }
        l.stream_t = std::max(l.stream_t, u.t_s);
        try {
            switch (u.kind) {
                case source::Unit::Kind::Frame:
                    ++sum.frames;
                    ++l.frames;
                    l.qr->push(u.frame, u.t_s);
                    l.input_utc.observe(u.t_s, owned.arrived_ns);
                    for (const auto& [et, text] : l.qr->take_events()) lane_event(l, et, text);
                    if (l.use_glass) glass_model_from_qr(l, u.t_s);
                    break;
                case source::Unit::Kind::Audio:
                    if (done.first_repair) {
                        lane_event(l, u.t_s, "the card repeated an audio packet from 64 ms earlier; such packets are repaired for the measurement and counted");
                    }
                    if (u.missing) {
                        ++l.sound_filled;
                        char b[128];
                        std::snprintf(b, sizeof b, "the card left out %.1f ms of sound; the reading goes on without the cycle it touches",
                                      1e3 * double(u.missing) / l.fmt.sample_rate);
                        lane_event(l, u.t_s, b);
                    }
                    break;
                case source::Unit::Kind::Discontinuity:
                    // The earliest arrival of the 10 s before would put
                    // events too early, and Latency too low, by the time the
                    // input was closed.
                    if (u.signal_lost) {
                        l.forget_source(u.t_s);
                        l.lost = true;
                    }
                    if (u.clock_restarted) {
                        l.input_utc.reset();
                        l.remember();
                        if (l.before && l.lost) l.before->kept = false;
                        l.lost = false;
                        l.forget_move();
                        l.launch_reopened = true;
                    }
                    l.held.reset();   // not the switch's doing: show what there is
                    if (done.now) {
                        static_cast<Reading&>(l) = *done.now;
                        const bool timed = l.use_valid && (l.check.ok || l.overridden);
                        lane_event(l, u.t_s, "input format is now " + l.format_short + ", " +
                                                 (timed ? "read with profile '" + l.prof.name + "'" : std::string("which no VALID profile covers")));
                        say_uncal(l, u.t_s);
                        l.forget_move();
                        l.before.reset();
                        // Another picture altogether: its codes are looked for anew.
                        qrmon::Options q;
                        q.background = is_card(l.src_class);
                        l.qr = std::make_unique<qrmon::Monitor>(q);
                    }
                    break;
                case source::Unit::Kind::End: break;
            }
        } catch (const std::exception& e) {
            analysis_failed(l, e.what());
            l.on_reader([&l, t = l.stream_t] { l.an->restart("analysis error", t); });
        }
        if (!done.error.empty()) analysis_failed(l, done.error.c_str());
        check_startup();
        check_output();
        check_clock(first.stream_t);
        check_ip(l, l.stream_t);
        apply_controls();
        self_calibrate(l);
        timers(l, drain(l, done));
        l.capture->recycle(std::move(owned));
        return true;
    };
    for (auto& l : lanes) publish_status(*l);
    try {
        // Capture threads (spec 5.3), one per input: each reads its source
        // and feeds what only shows it (preview, meters, Listen); this thread
        // only measures.
        for (auto& lp : lanes) {
            Lane* l = lp.get();
            const bool card = is_card(l->src_class);
            // A card's input can turn to a larger format while it runs.
            double bytes_per_s = queued_bytes_per_s(l->fmt);
            if (card) {
                auto most = l->fmt;
                most.width = 1920, most.height = 1080, most.fps_num = 60000, most.fps_den = 1001;
                bytes_per_s = std::max(bytes_per_s, queued_bytes_per_s(most));
            }
            const std::size_t buffer = card ? ingest::live_buffer_bytes(cfg.buffer_s, bytes_per_s, lanes.size(),
                                                                        ingest::physical_memory_bytes())
                                            : kIngestBufferBytes;
            if (card) {
                char b[96];
                std::snprintf(b, sizeof b, "capture buffer: up to %.1f s (%.0f MB)", double(buffer) / bytes_per_s,
                              double(buffer) / (1 << 20));
                lane_event(*l, 0.0, b);
            }
            l->capture = std::make_unique<ingest::Ingest>(*l->src, buffer, [web, l, rate = l->fmt.sample_rate](const source::Unit& u) {
                if (!web) return;
                if (u.kind == source::Unit::Kind::Audio) {
                    // The sound as it came in, before any repair.
                    web->offer_audio(u.audio, u.channels, rate, l->index);
                    l->meters.push(u.audio, u.channels);
                    const auto now = std::chrono::steady_clock::now();
                    if (now < l->next_meter || l->meters.empty()) return;
                    web->publish("meters", l->meters.take_json(), l->index);
                    l->next_meter = now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                              std::chrono::duration<double>(kMeterIntervalS));
                    return;
                }
                web->offer_frame(u.frame, u.t_s, l->index);
                // Chroma only for frames the colour preview will take (display
                // only; the analysis queue gets luma either way).
                l->src->set_want_color(web->preview_wants_color(l->index));
            }, card);
            l->last_unit = std::chrono::steady_clock::now();
        }
        // With one input every unit is measured and finished here, one at a
        // time. With more, each is measured on its own thread and finished
        // here: an input whose analysis takes long, or starts again, holds up
        // neither the other one nor the page.
        Bell bell;
        struct StopReaders {   // before the bell goes
            std::vector<std::unique_ptr<Lane>>* lanes;
            ~StopReaders() {
                for (auto& l : *lanes) l->stop_reader();
            }
        } stop_readers{&lanes};
        if (multi)
            for (auto& l : lanes) l->start_reader(bell);
        // The next measured unit of an input; false: none waiting.
        auto next_measured = [&](Lane& l, double wait_s, Measured& done) {
            if (multi) return l.take_measured(done);
            ingest::OwnedUnit owned;
            if (!l.capture->pop_for(wait_s, owned)) return false;
            done = l.measure(std::move(owned));
            return true;
        };
        for (;;) {
            // In turn, a unit of each.
            bool any = false, live = false;
            for (auto& lp : lanes) {
                Lane& l = *lp;
                if (l.ended) continue;
                live = true;
                Measured done;
                if (!next_measured(l, 0.25, done)) continue;
                any = true;
                process(l, done);
            }
            if (!live) break;
            if (!any) {
                if (multi) {
                    std::unique_lock lk(bell.m);
                    bell.cv.wait_for(lk, std::chrono::milliseconds(20));
                }
                apply_controls();
                check_startup();
                check_output();   // its health does not wait for an input
            }
            // Input watchdog: after kInputStallS with nothing from an input,
            // stop showing its old readings. Only an input with nothing left
            // to measure counts: one still queued is waiting for its analysis,
            // not for its source.
            const auto now = std::chrono::steady_clock::now();
            for (auto& lp : lanes) {
                Lane& l = *lp;
                if (l.ended || (multi ? !l.idle() : any)) continue;
                const double idle = std::chrono::duration<double>(now - l.last_unit).count();
                if (!l.stalled && idle >= kInputStallS) {
                    l.stalled = true;
                    l.forget_source(l.stream_t);
                    l.on_reader([&l, t = l.stream_t] {
                        l.flush_audio();
                        l.an->discontinuity("no input for " + std::to_string(static_cast<int>(kInputStallS)) + " s", t);
                    });
                    if (!multi) {
                        Measured said;
                        l.collect(said);
                        drain(l, said);
                    }
                    l.stall_web_at = l.stall_log_at = now;   // show it at once
                }
                if (!l.stalled) continue;
                // Nothing drives a stalled input's status timers (they run on
                // its stream time): refresh its page at the normal rate and
                // keep its status lines coming in the log (NO_INPUT), both on
                // the wall clock.
                const auto in = [now](double s) {
                    return now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(s));
                };
                if (now >= l.stall_web_at) {
                    publish_status(l);
                    l.stall_web_at = in(kWebStatusIntervalS);
                }
                if (now >= l.stall_log_at) {
                    write(status(l, false), "status_log");
                    l.stall_log_at = in(cfg.status_interval_s);
                }
            }
        }
        if (web) web->set_controls({});  // nothing left to operate
        for (auto& lp : lanes) {
            if (!stop.load()) {
                lp->flush_audio();
                lp->an->flush();
            }
            Measured said;
            lp->collect(said);
            drain(*lp, said);
        }
        for (auto& l : lanes) {
            write(status(*l, false), "status_log");
            publish_status(*l);
        }
    } catch (const std::exception& e) {
        if (web) web->set_controls({});
        return fail(kError, e.what());
    }
    for (auto& lp : lanes) sum.discontinuities += lp->an->snapshot().discontinuities;
    double end_t = 0;
    for (auto& lp : lanes) end_t = std::max(end_t, lp->stream_t);
    write(line("stop").add("reason", sum.reason).add("exit_code", sum.exit_code).add("stream_t", end_t)
              .add("frames", sum.frames).add("measurements", sum.measurements)
              .add("discontinuities", sum.discontinuities), "stop");
    return sum;
}

}  // namespace valid::service
