#include "valid/service.hpp"

#include "valid/json.hpp"
#include "valid/profile.hpp"

#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <stdexcept>

namespace fs = std::filesystem;

namespace valid::service {

namespace {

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
    char buf[40];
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
    } else if (c.input_type != "decklink") {
        throw std::runtime_error(path + ": input.type must be \"file\" or \"decklink\"");
    }

    c.profile_path = resolve(base, doc.string("profile").value_or(""));
    c.profile_dir = resolve(base, doc.string("profile_dir").value_or(""));
    if (c.profile_path.empty() == c.profile_dir.empty())
        throw std::runtime_error(path + ": give exactly one of \"profile\" or \"profile_dir\"");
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
    throw source::SourceError("input type \"" + cfg.input_type + "\" is not implemented yet");
}

Summary run(const Config& cfg, source::Source& src, const std::vector<std::ostream*>& out,
            const std::atomic<bool>& stop) {
    Summary sum;
    auto write = [&](const json::Object& o) {
        const std::string s = o.str();
        for (auto* os : out) { *os << s << '\n'; os->flush(); }
    };
    auto line = [](const char* type) {
        json::Object o;
        o.add("t", utc_now()).add("type", type);
        return o;
    };
    auto fail = [&](int code, const std::string& msg) {
        write(line("error").add("message", msg));
        sum.exit_code = code;
        sum.reason = msg;
        write(line("stop").add("reason", msg).add("exit_code", code).add("frames", sum.frames)
                  .add("measurements", sum.measurements));
        return sum;
    };

    const auto fmt = src.format();
    const std::string src_class = src.source_class();

    // Profile: explicit, or selected from a directory by the input format.
    profile::SourceProfile prof;
    try {
        if (!cfg.profile_path.empty()) {
            prof = profile::load(cfg.profile_path);
        } else {
            std::vector<std::string> report;
            auto sel = profile::select(cfg.profile_dir, fmt, &report);
            if (!sel) {
                std::string why = "no profile in '" + cfg.profile_dir + "' matches input " + fmt.describe();
                for (const auto& r : report) why += "; " + r;
                return fail(kRefused, why);
            }
            prof = *sel;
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
    const auto kcal = cal.find("VALID", fmt.video_key(), src_class);

    {
        auto s = line("start");
        s.add("version", kVersion).add("config", cfg.config_path).add("source", src_class)
            .add("input", src.describe()).add("format", fmt.describe()).add("profile", prof.name)
            .add("profile_path", prof.path).add("profile_verified", prof.verified);
        if (kcal) s.add("k_cal_ms", kcal->k_cal_ms, 4).add("calibration", cal.path);
        else s.add_null("k_cal_ms").add("calibration", cal.path.empty() ? "none" : cal.path);
        write(s);
    }
    const auto check = profile::check(prof, fmt);
    if (!check.ok && !cfg.allow_profile_mismatch) {
        std::string why = "profile '" + prof.name + "' does not match input " + fmt.describe();
        for (const auto& p : check.problems) why += "; " + p;
        return fail(kRefused, why);
    }
    if (!kcal)
        write(line("event").add("stream_t", 0.0).add("text", "no K_cal for VALID " + fmt.video_key() + " from a " +
                                                                 src_class + " source: readings are UNCAL"));

    live::Config lc;
    lc.profile = prof;
    lc.format = fmt;
    lc.allow_profile_mismatch = cfg.allow_profile_mismatch;
    lc.filter_window = cfg.filter_window;
    lc.analysis_interval_s = cfg.analysis_interval_s;
    lc.video_window_cycles = cfg.video_window_cycles;
    live::Analyzer an(lc);

    auto label = [&](int ch) {
        const auto it = cfg.channel_labels.find(ch);
        return it == cfg.channel_labels.end() ? std::string() : it->second;
    };
    auto corrected = [&](double raw) -> std::optional<double> {
        if (!kcal) return std::nullopt;
        return raw - kcal->k_cal_ms;
    };
    const bool overridden = !check.ok;

    auto drain = [&] {
        for (const auto& e : an.take_events()) write(line("event").add("stream_t", e.t_s).add("text", e.text));
        for (const auto& m : an.take_measurements()) {
            ++sum.measurements;
            auto o = line("measurement");
            o.add("stream_t", m.audio_epoch_s).add("source", src_class).add("format", fmt.video_key())
                .add("channel", m.channel);
            if (const auto l = label(m.channel); !l.empty()) o.add("label", l);
            o.add("status", analysis::status_name(m.status)).add("calibrated", kcal.has_value())
                .add("offset_ms", corrected(m.headline_ms), 4).add("raw_ms", m.headline_ms, 4)
                .add("cycle_raw_ms", m.delta_ms, 4).add("audio_epoch_s", m.audio_epoch_s, 6)
                .add("video_epoch_s", m.video_epoch_s, 6);
            if (overridden) o.add("profile_overridden", true);
            write(o);
        }
    };
    auto status = [&](double t) {
        const auto s = an.snapshot();
        std::string chans = "[";
        for (const auto& c : s.channels) {
            if (chans.size() > 1) chans += ',';
            json::Object o;
            o.add("channel", c.channel);
            if (const auto l = label(c.channel); !l.empty()) o.add("label", l);
            o.add("leg", audio::leg_name(c.leg)).add("status", analysis::status_name(c.status))
                .add("offset_ms", c.headline_ms ? corrected(*c.headline_ms) : std::nullopt, 4)
                .add("raw_ms", c.headline_ms, 4).add("std_ms", c.std_ms, 4).add("n", c.n_total);
            chans += o.str();
        }
        chans += "]";
        auto o = line("status");
        o.add("stream_t", t).add("state", live::state_name(s.state)).add("calibrated", kcal.has_value())
            .add("discontinuities", s.discontinuities).add("hand_fit_rms_deg", s.hand_fit_rms_deg, 3)
            .add("event_angle_source", s.event_angle_source);
        if (overridden) o.add("profile_overridden", true);
        o.add_raw("channels", chans);
        write(o);
    };

    double next_status = cfg.status_interval_s, stream_t = 0;
    try {
        for (;;) {
            const source::Unit u = src.next();
            if (u.kind == source::Unit::Kind::End) {
                sum.reason = stop.load() ? "stopped" : (u.text.empty() ? "end of input" : u.text);
                break;
            }
            stream_t = std::max(stream_t, u.t_s);
            switch (u.kind) {
                case source::Unit::Kind::Frame: ++sum.frames; an.push_frame(u.frame, u.t_s); break;
                case source::Unit::Kind::Audio: an.push_audio(u.audio, u.channels, u.t_s); break;
                case source::Unit::Kind::Discontinuity: an.discontinuity(u.text, u.t_s); break;
                case source::Unit::Kind::End: break;
            }
            drain();
            if (stream_t >= next_status) {
                status(stream_t);
                next_status = stream_t + cfg.status_interval_s;
            }
        }
        if (!stop.load()) an.flush();
        drain();
        status(stream_t);
    } catch (const std::exception& e) {
        return fail(kError, e.what());
    }
    sum.discontinuities = an.snapshot().discontinuities;
    write(line("stop").add("reason", sum.reason).add("exit_code", sum.exit_code).add("stream_t", stream_t)
              .add("frames", sum.frames).add("measurements", sum.measurements)
              .add("discontinuities", sum.discontinuities));
    return sum;
}

}  // namespace valid::service
