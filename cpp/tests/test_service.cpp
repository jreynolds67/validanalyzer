// The measurement service: configuration, calibration store, JSON-lines
// output, an end-to-end run through the generator loopback, and (with
// --media, when ffmpeg and media/ are available) end-to-end runs on the
// reference recording.
//
//   test_service <repo-root> [--media]
//
// End-to-end, on the 720p reference through FileSource:
//   - every output line is valid JSON with t and type; start first, stop last
//   - every channel LOCKED; raw readings at the known reference value
//   - a K_cal entry for the file source class is applied, one for decklink
//     is not (spec 5.2a), and without an entry readings are UNCAL
//   - a profile for another format is refused with exit code 3
//   - a realtime run stops promptly on the stop flag

#include "valid/calibration.hpp"
#include "valid/decklink/capture.hpp"
#include "valid/decklink/mock.hpp"
#include "valid/decklink/playout.hpp"
#include "valid/gen/loopback.hpp"
#include "valid/json.hpp"
#include "valid/ingest.hpp"
#include "valid/service.hpp"
#include "valid/web.hpp"

#include <atomic>
#include <chrono>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <streambuf>
#include <thread>

#ifdef _WIN32
#define popen _popen
#define pclose _pclose
#endif

namespace fs = std::filesystem;
using namespace valid;

namespace {

int failures = 0;
void expect(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}

fs::path tmp_dir() {
    auto d = fs::temp_directory_path() / "valid_test_service";
    fs::create_directories(d);
    return d;
}

void write(const fs::path& p, const std::string& text) { std::ofstream(p) << text; }

bool throws(const fs::path& cfg) {
    try { service::load_config(cfg.string()); } catch (const std::exception&) { return true; }
    return false;
}

// 25 and 50 Hz are not offered: not as an input, the loopback or the output.
void test_formats_offered() {
    std::printf("formats a config can name\n");
    const auto d = tmp_dir();
    const auto cfg = [&](const std::string& in, const std::string& out) {
        write(d / "f.json", R"({"input":{"type":"decklink","device":"mock","mode":")" + in +
            R"("},"output":{"type":"decklink","device":"mock","format":")" + out + R"("},"profile_dir":"."})");
        return throws(d / "f.json");
    };
    const auto loop = [&](const std::string& f) {
        write(d / "f.json", R"({"input":{"type":"generator","format":")" + f + R"("},"profile_dir":"."})");
        return throws(d / "f.json");
    };
    for (const char* f : {"1080p59.94", "720p59.94", "1080i59.94"}) expect(!cfg(f, f), std::string(f) + " accepted");
    for (const char* f : {"1080p50", "720p50", "1080i50", "1080p25"})
        expect(cfg(f, "1080p59.94") && cfg("1080p59.94", f) && loop(f), std::string(f) + " refused");
    expect(!loop("1080p59.94"), "1080p59.94 loopback accepted");
}

void test_json() {
    std::printf("json writer\n");
    json::Object o;
    o.add("s", "a \"q\" \\ \n\t\x01 é").add("n", 1.23456789, 4).add("nan", NAN).add("none", std::optional<double>{})
        .add("i", 42).add("b", true).add_raw("arr", "[1,2]");
    const auto v = json::parse(o.str());
    expect(v.string("s") == std::string("a \"q\" \\ \n\t\x01 é"), "string escapes round-trip");
    expect(v.number("n") == 1.2346, "fixed decimals");
    expect(v.find("nan")->is_null() && v.find("none")->is_null(), "NaN and empty optional are null");
    expect(v.number("i") == 42 && v.find("b")->as_bool() && v.find("arr")->as_array().size() == 2, "int, bool, raw");
}

void test_live_buffer() {
    std::printf("capture card buffer size\n");
    using ingest::live_buffer_bytes;
    const double rate = 130e6;  // 1080p59.94, 16 channels
    const std::uint64_t gb = std::uint64_t(1) << 30;
    expect(live_buffer_bytes(0, rate, 1, 16 * gb) == std::size_t(10 * rate), "automatic: 10 s on a 16 GB machine");
    expect(live_buffer_bytes(0, rate, 1, 8 * gb) == gb, "automatic: at most an eighth of the memory");
    expect(live_buffer_bytes(0, rate, 2, 8 * gb) == gb / 2, "two inputs share it");
    expect(live_buffer_bytes(20, rate, 1, 16 * gb) == std::size_t(20 * rate), "a chosen length is used");
    expect(live_buffer_bytes(1000, rate, 1, 16 * gb) == 8 * gb, "a chosen length takes at most half the memory");
    expect(live_buffer_bytes(0, rate, 1, 0) == ingest::kMinBufferBytes && live_buffer_bytes(0.1, rate, 1, 16 * gb) == ingest::kMinBufferBytes,
           "never below the minimum");
    expect(ingest::physical_memory_bytes() > gb / 2, "this machine's memory is read");
}

void test_config() {
    std::printf("configuration\n");
    const auto d = tmp_dir();
    write(d / "ok.json", R"({"input":{"type":"file","path":"media/x.mov","realtime":false},
        "profile_dir":"../profiles","calibration":"cal.json","channel_labels":{"1":"PGM L","16":"X"},
        "log":{"stdout":false,"file":"logs/v.jsonl"},"status_interval_s":5,
        "analyzer":{"filter_window":7}})");
    const auto c = service::load_config((d / "ok.json").string());
    expect(c.inputs.size() == 1 && c.inputs[0].path == (d / "media/x.mov").lexically_normal().string(), "input path relative to the config");
    expect(c.profile_dir == (d.parent_path() / "profiles").lexically_normal().string(), "profile_dir resolved");
    expect(!c.inputs[0].realtime && !c.inputs[0].loop && !c.log_stdout && c.log_file == (d / "logs/v.jsonl").lexically_normal().string(), "flags and log file");
    expect(c.channel_labels.size() == 2 && c.channel_labels.at(16) == "X", "channel labels");
    expect(c.filter_window == 7 && c.status_interval_s == 5 && c.analysis_interval_s == 1.0, "analyzer settings, defaults");

    expect(c.buffer_s == 0, "capture buffer automatic by default");
    write(d / "buf.json", R"({"input":{"path":"x"},"profile":"p","analyzer":{"buffer_s":6}})");
    expect(service::load_config((d / "buf.json").string()).buffer_s == 6, "capture buffer length");
    write(d / "buf2.json", R"({"input":{"path":"x"},"profile":"p","analyzer":{"buffer_s":-1}})");
    expect(throws(d / "buf2.json"), "negative buffer_s refused");

    for (const std::string section : {"phone", "an_older_name"}) {
        write(d / "ph.json", R"({"input":{"path":"x"},"profile":"p",")" + section +
                                 R"(":{"distance_m":3,"shutter_fraction":0.25,"phone_model":"iPhone17,1","roi":[8,16,320,640]}})");
        const auto ph = service::load_config((d / "ph.json").string());
        expect(ph.phone_distance_m == 3 && ph.phone_shutter_fraction == 0.25 && ph.phone_model == "iPhone17,1" &&
                   ph.phone_roi && *ph.phone_roi == std::array<int, 4>{8, 16, 320, 640},
               "phone settings, section \"" + section + "\"");
    }
    write(d / "g1.json", R"({"input":{"path":"x"},"profile":"p","mode":"PHONES"})");
    expect(throws(d / "g1.json"), "unknown mode refused");

    write(d / "b1.json", R"({"profile":"p.json"})");
    expect(throws(d / "b1.json"), "missing input refused");
    write(d / "b2.json", R"({"input":{"path":"x"},"profile":"p","profile_dir":"d"})");
    expect(throws(d / "b2.json"), "profile and profile_dir together refused");
    write(d / "b3.json", R"({"input":{"path":"x"},"profile":"p","channel_labels":{"L":"x"}})");
    expect(throws(d / "b3.json"), "non-numeric channel label refused");
    write(d / "b4.json", R"({"input":{"path":"x","realtime":"yes"},"profile":"p"})");
    expect(throws(d / "b4.json"), "non-boolean flag refused");
    write(d / "b5.json", R"({"input":{"type":"sdi","path":"x"},"profile":"p"})");
    expect(throws(d / "b5.json"), "unknown input type refused");
    write(d / "b6.json", R"({"input":{"path":"x"},"profile":"p",})");
    expect(throws(d / "b6.json"), "malformed JSON refused");
    write(d / "b7.json", R"({"input":{"type":"generator","level_dbfs":6},"profile":"p"})");
    expect(throws(d / "b7.json"), "generator level outside -30..-12 dBFS refused");
    write(d / "b8.json", R"({"input":{"type":"generator","max_frames":-1},"profile":"p"})");
    expect(throws(d / "b8.json"), "negative max_frames refused");
    write(d / "g.json", R"({"input":{"type":"generator","format":"720p59.94","level_dbfs":-24,"max_frames":600},"profile":"p"})");
    const auto g = service::load_config((d / "g.json").string());
    expect(g.inputs[0].generator.audio.tone_dbfs == -24 && g.inputs[0].generator_max_frames == 600, "generator level and max_frames");
    expect(c.clock.ntp_server == "time.nist.gov" && c.clock.fallback_server == "time.google.com",
           "NTP by default: time.nist.gov, falling back to time.google.com");
    write(d / "k.json", R"({"input":{"path":"x"},"profile":"p","clock":{"ntp_server":"time.apple.com","interval_s":32}})");
    const auto k = service::load_config((d / "k.json").string());
    expect(k.clock.ntp_server == "time.apple.com" && k.clock.interval_s == 32 && k.clock.max_delay_ms == 250, "clock settings");
    write(d / "m1.sdp", "v=0\r\ns=x\r\nm=audio 5004 RTP/AVP 97\r\na=rtpmap:97 L24/48000/8\r\n");
    write(d / "m.json", R"J({"input":{"type":"decklink","device":"mock","mock_st2110":{"ptp_locked":false,
        "margin_ns":-7,"channel_order":"SMPTE2110.(51,ST)","audio_sdp_files":["m1.sdp"]}},"profile":"p"})J");
    const auto m0 = service::load_config((d / "m.json").string());
    const auto& m = m0.inputs[0];
    expect(m.decklink_mock_ip && !m.decklink_mock_ip->ptp_locked && m.decklink_mock_ip->margin_ns == -7 &&
               m.decklink_mock_ip->channel_order == "SMPTE2110.(51,ST)" && m.decklink_mock_ip->audio_sdps.size() == 1 &&
               m.decklink_mock_ip->audio_sdps[0].find("L24/48000/8") != std::string::npos,
           "mock_st2110 settings and SDP files");
    write(d / "m2.json", R"({"input":{"type":"decklink","device":"0","mock_st2110":true},"profile":"p"})");
    expect(throws(d / "m2.json"), "mock_st2110 on a real device refused");
    write(d / "m3.json", R"({"input":{"type":"decklink","device":"mock","mock_st2110":{"audio_sdp_files":["none.sdp"]}},"profile":"p"})");
    expect(throws(d / "m3.json"), "missing SDP file refused");
    // Two inputs (dual-input analysis): "inputs", the second a delayed tap of the mock.
    write(d / "two.json", R"({"inputs":[{"type":"decklink","device":"mock"},
        {"type":"decklink","device":"mock","mock_delay_frames":2,"mock_audio_delay_ms":3.5}],"profile":"p"})");
    const auto two = service::load_config((d / "two.json").string());
    expect(two.inputs.size() == 2 && two.inputs[1].index == 1 && two.inputs[1].mock_delay_frames == 2 &&
               two.inputs[1].mock_audio_delay_ms == 3.5 && two.inputs[0].mock_delay_frames == 0,
           "inputs list with a delayed mock tap");
    write(d / "two1.json", R"({"input":{"path":"x"},"inputs":[{"path":"y"}],"profile":"p"})");
    expect(throws(d / "two1.json"), "input and inputs together refused");
    write(d / "two2.json", R"({"inputs":[{"path":"x"},{"path":"y"},{"path":"z"}],"profile":"p"})");
    expect(throws(d / "two2.json"), "three inputs refused");
    write(d / "two3.json", R"({"inputs":[{"type":"generator"},{"type":"decklink","device":"mock"}],"profile":"p"})");
    expect(throws(d / "two3.json"), "in-app loopback with a second input refused");
    write(d / "two4.json", R"({"input":{"type":"decklink","device":"mock","mock_delay_frames":1},"profile":"p"})");
    expect(throws(d / "two4.json"), "mock delay on input 1 refused");
    write(d / "two5.json", R"({"inputs":[{"path":"x"},{"type":"decklink","device":"0","mock_delay_frames":1}],"profile":"p"})");
    expect(throws(d / "two5.json"), "mock delay on a real device refused");
    write(d / "k0.json", R"({"input":{"path":"x"},"profile":"p","clock":{"ntp_server":"","fallback_server":""}})");
    expect(service::load_config((d / "k0.json").string()).clock.ntp_server.empty(), "ntp_server \"\" turns NTP off");
    write(d / "clock_settings.json", R"({"ntp_server":"ntp.plant.local","fallback_server":""})");
    const auto ks = service::load_config((d / "k.json").string());
    expect(ks.clock.ntp_server == "ntp.plant.local" && ks.clock.fallback_server.empty() &&
               ks.web.clock_config_primary == "time.apple.com" && ks.web.clock_file == (d / "clock_settings.json").string(),
           "servers saved from Settings win over the config's");
    fs::remove(d / "clock_settings.json");
    expect(service::ready_in(79.2) == "Ready in 1:20" && service::ready_in(5) == "Ready in 0:05" && service::ready_in(0) == "Almost ready",
           "the booting screen's countdown");
    // The wait after a PC start and the reopen are for a real card only.
    write(d / "s0.json", R"({"input":{"type":"decklink","device":"0"},"profile":"p"})");
    const auto s0 = service::load_config((d / "s0.json").string());
    write(d / "s1.json", R"({"input":{"type":"decklink","device":"0"},"profile":"p","startup":{"boot_wait_s":0,"reopen_s":30}})");
    const auto s1 = service::load_config((d / "s1.json").string());
    expect(s0.startup_boot_wait_s == 120 && s0.startup_reopen_s == 60 && two.startup_boot_wait_s == 0 && two.startup_reopen_s == 0 &&
               s1.startup_boot_wait_s == 0 && s1.startup_reopen_s == 30, "startup wait and reopen: a real card only, settable");
    write(d / "s2.json", R"({"input":{"type":"decklink","device":"0"},"profile":"p","startup":{"routes_file":""}})");
    expect(s1.inputs[0].decklink_routes_file == (d / "input_routes.json").string() && two.inputs[0].decklink_routes_file.empty() &&
               service::load_config((d / "s2.json").string()).inputs[0].decklink_routes_file.empty(),
           "what an input was connected to: kept next to the config, for a real card only, can be turned off");
    write(d / "s2.json", R"({"input":{"path":"x"},"profile":"p","startup":{"reopen_s":-1}})");
    expect(throws(d / "s2.json"), "negative startup time refused");
    write(d / "b9.json", R"({"input":{"path":"x"},"profile":"p","clock":{"ntp_server":"x","interval_s":0}})");
    expect(throws(d / "b9.json"), "clock interval_s 0 refused");
}

void test_calibration() {
    std::printf("calibration store\n");
    const auto d = tmp_dir();
    write(d / "cal.json", R"({"entries":[
        {"format":"1920x1080p59.94","source":"decklink","k_cal_ms":1.5},
        {"mode":"VALID","format":"1280x720p59.94","source":"file","k_cal_ms":0.25}]})");
    const auto s = calibration::load((d / "cal.json").string());
    expect(s.find("VALID", "1920x1080p59.94", "decklink")->k_cal_ms == 1.5, "exact match found");
    expect(!s.find("VALID", "1920x1080p59.94", "file"), "decklink K_cal not applied to a file source");
    expect(!s.find("VALID", "1920x1080p50.00", "decklink"), "no transfer between formats");
    expect(calibration::load((d / "absent.json").string()).entries.empty(), "missing store: everything UNCAL");
    write(d / "badcal.json", R"({"entries":[{"format":"x","k_cal_ms":1}]})");
    bool threw = false;
    try { calibration::load((d / "badcal.json").string()); } catch (const std::exception&) { threw = true; }
    expect(threw, "entry without a source class refused");
}

// curl output (status code with -w), or "" if curl is missing.
std::string sh(const std::string& cmd) {
    std::string body;
    if (std::FILE* p = popen(cmd.c_str(), "r")) {
        char buf[4096];
        for (std::size_t n; (n = std::fread(buf, 1, sizeof buf, p)) > 0;) body.append(buf, n);
        pclose(p);
    }
    return body;
}

// The status a web::Server holds, via a real request.
std::string web_status(web::Server& ws, int input = 1) {
    ws.start();
    const std::string url = "curl -s http://127.0.0.1:" + std::to_string(ws.port()) + "/api/status?input=" + std::to_string(input);
    std::string body;
    if (std::FILE* p = popen(url.c_str(), "r")) {
        char buf[4096];
        for (std::size_t n; (n = std::fread(buf, 1, sizeof buf, p)) > 0;) body.append(buf, n);
        pclose(p);
    }
    ws.stop();
    return body;
}

struct Run {
    service::Summary sum;
    std::vector<json::Value> lines;
    bool all_valid = true;
};

Run run_service(const fs::path& cfg_path, const std::atomic<bool>& stop, web::Server* web = nullptr) {
    Run r;
    const auto cfg = service::load_config(cfg_path.string());
    std::ostringstream out;
    auto src = service::open_source(cfg, &stop);
    r.sum = service::run(cfg, *src, {&out}, stop, web);
    std::istringstream in(out.str());
    for (std::string l; std::getline(in, l);) {
        try {
            auto v = json::parse(l);
            if (!v.string("t") || !v.string("type")) r.all_valid = false;
            r.lines.push_back(std::move(v));
        } catch (const std::exception&) {
            r.all_valid = false;
        }
    }
    return r;
}

// `valid run` end to end with no media: the in-app generator loopback
// through the whole service (start/stop lines, measurements, UNCAL, the
// status model, and an operator note from another thread logged as an
// event). Runs everywhere, CI included.
void test_loopback_end_to_end(const fs::path& root) {
    std::printf("end to end (generator loopback, 720p)\n");
    const auto d = tmp_dir();
    json::Object in;
    in.add("type", "generator").add("format", "720p59.94").add("realtime", false).add("max_frames", 60 + 6 * 240);
    json::Object o;
    o.add_raw("input", in.str()).add("mode", "VALID").add("profile_dir", (root / "docs" / "profiles").string());
    write(d / "loop.json", o.str());
    web::Options wo;
    wo.port = 0;
    web::Server ws(wo);
    ws.add_note("generator offsets set (test)");  // as the generator editor does
    std::atomic<bool> no_stop{false};
    const auto r = run_service(d / "loop.json", no_stop, &ws);
    expect(r.all_valid && !r.lines.empty() && r.lines.front().string("type") == "start" &&
               r.lines.back().string("type") == "stop",
           "every line JSON; start first, stop last (" + std::to_string(r.lines.size()) + " lines)");
    expect(r.sum.exit_code == 0 && r.lines.back().string("reason") == "end of generator run",
           "ends at max_frames, exit 0 (" + r.lines.back().string("reason").value_or("?") + ")");
    int n = 0;
    bool uncal = true, noted = false;
    for (const auto& l : r.lines) {
        if (l.string("type") == "measurement") {
            ++n;
            uncal = uncal && !l.find("calibrated")->as_bool() && l.find("offset_ms")->is_null();
        }
        noted = noted || (l.string("type") == "event" && l.string("text") == "generator offsets set (test)");
    }
    expect(n >= 16 * 3 && uncal, "measurements on every channel, all UNCAL (" + std::to_string(n) + ")");
    expect(noted, "an operator note from another thread is logged as an event");
    const json::Value* last = nullptr;
    for (const auto& l : r.lines) if (l.string("type") == "status") last = &l;
    bool locked = last != nullptr;
    double lo = 1e9, hi = -1e9;
    if (last)
        for (const auto& c : last->find("channels")->as_array()) {
            locked = locked && c.string("status") == "LOCKED";
            const double v = c.number("raw_ms").value_or(1e9);
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
    const json::Value* ip = last ? last->find("st2110") : nullptr;
    expect(ip && ip->string("input") == "none" && ip->string("why") == "loopback" &&
               ip->string("text") == "No 2110 input (loopback)" && !ip->find("ptp")->find("locked")->as_bool(),
           "2110 diagnostics: no 2110 input (loopback)");
    char buf[128];
    std::snprintf(buf, sizeof buf, "final status: 16 LOCKED, raw %+.4f..%+.4f ms (within 0.2 ms of zero, 0.02 apart)", lo, hi);
    expect(locked && std::abs(lo) < 0.2 && std::abs(hi) < 0.2 && hi - lo < 0.02, buf);
}

// Returns false when skipped (no media or no ffmpeg).
bool test_end_to_end(const fs::path& root) {
    const fs::path media = root / "media" / "valid_ref_720p5994.mov";
#ifdef _WIN32
    const std::string probe = "ffmpeg -version > NUL 2>&1";
#else
    const std::string probe = "ffmpeg -version > /dev/null 2>&1";
#endif
    if (!fs::exists(media) || std::system(probe.c_str()) != 0) {
        std::printf("end to end: skipped (needs ffmpeg and %s)\n", media.string().c_str());
        return false;
    }
    std::printf("end to end (720p reference)\n");
    const auto d = tmp_dir();
    write(d / "cal_file.json", R"({"entries":[
        {"format":"1280x720p59.94","source":"decklink","k_cal_ms":9.9},
        {"format":"1280x720p59.94","source":"file","k_cal_ms":0.45}]})");
    auto cfg = [&](const std::string& name, const std::string& extra, bool realtime, const fs::path& profile = {}) {
        json::Object in;
        in.add("type", "file").add("path", media.string()).add("realtime", realtime).add("loop", realtime);
        json::Object o;
        o.add_raw("input", in.str());
        if (profile.empty()) o.add("profile_dir", (root / "docs" / "profiles").string());
        else o.add("profile", profile.string());
        o.add_raw("channel_labels", R"({"1":"PGM L"})");
        std::string text = o.str();
        if (!extra.empty()) text.insert(text.size() - 1, "," + extra);
        write(d / name, text);
        return d / name;
    };
    std::atomic<bool> no_stop{false};

    // Calibrated (file-class K_cal).
    const auto a = run_service(cfg("cal.json", R"("calibration":")" + (d / "cal_file.json").generic_string() + "\"", false), no_stop);
    expect(a.all_valid && !a.lines.empty(), "every line is JSON with t and type (" + std::to_string(a.lines.size()) + " lines)");
    expect(a.lines.front().string("type") == "start" && a.lines.back().string("type") == "stop", "start first, stop last");
    expect(a.sum.exit_code == 0 && a.lines.back().string("reason") == "end of file", "ends at end of file, exit 0");
    expect(a.lines.front().number("k_cal_ms") == 0.45, "file-class K_cal selected; decklink entry ignored");
    int n = 0;
    bool cal_ok = true, label_ok = false;
    for (const auto& l : a.lines) {
        if (l.string("type") != "measurement") continue;
        ++n;
        cal_ok = cal_ok && l.find("calibrated")->as_bool() &&
                 std::abs(*l.number("offset_ms") - (*l.number("raw_ms") - 0.45)) < 1e-4;
        if (l.number("channel") == 1) label_ok = l.string("label") == "PGM L";
    }
    expect(n == 64 && cal_ok, "64 measurements, offset_ms = raw_ms - K_cal on each (" + std::to_string(n) + ")");
    expect(label_ok, "channel label carried");
    const json::Value* last_status = nullptr;
    for (const auto& l : a.lines) if (l.string("type") == "status") last_status = &l;
    bool locked = last_status != nullptr;
    double worst = 0;
    if (last_status)
        for (const auto& c : last_status->find("channels")->as_array()) {
            locked = locked && c.string("status") == "LOCKED";
            worst = std::max(worst, std::abs(*c.number("raw_ms") - 0.4546));
        }
    char buf[96];
    std::snprintf(buf, sizeof buf, "final status: 16 LOCKED, raw within 0.05 ms of +0.4546 (worst %.4f)", worst);
    expect(locked && worst < 0.05, buf);

    // Uncalibrated, with the web UI's display model.
    web::Options wo;
    wo.port = 0;
    web::Server ws(wo);
    const auto b = run_service(cfg("uncal.json", "", false), no_stop, &ws);
    bool uncal = b.lines.front().find("k_cal_ms")->is_null();
    for (const auto& l : b.lines)
        if (l.string("type") == "measurement")
            uncal = uncal && !l.find("calibrated")->as_bool() && l.find("offset_ms")->is_null() && l.number("raw_ms");
    expect(uncal, "without K_cal: offset_ms null, raw_ms present (UNCAL)");
    // The display model left for the web UI (not started: set_status only).
    bool model_ok = false;
    std::string groups;
    try {
        const auto m = json::parse(web_status(ws));
        const auto* g = m.find("geometry");
        model_ok = g && g->is_object() && g->number("width") == 1280.0 && g->number("height") == 720.0 &&
                   std::abs(*g->number("center_x") - 640) < 5 && std::abs(*g->number("center_y") - 360) < 5 &&
                   *g->number("ring_radius") > 50 && *g->number("band_lo") < *g->number("band_hi") &&
                   m.number("event_angle_deg").has_value();
        model_ok = model_ok && m.string("state") == "RUNNING" && m.string("video_method") == "hand" &&
                   !m.find("calibrated")->as_bool() && m.find("events")->as_array().size() >= 3;
        const auto* k = m.find("clock");
        model_ok = model_ok && k && k->find("ntp_server")->is_null() && !k->find("synced")->as_bool() &&
                   k->find("input_on_utc")->as_bool();
        // Video Timing: one input, the reference, Content 0.0 against itself.
        const auto* vt = m.find("video_timing");
        const auto& in0 = vt->find("inputs")->as_array().at(0);
        model_ok = model_ok && vt->number("ref") == 1.0 && in0.find("ref")->as_bool() && in0.string("format") == "720p59.94" &&
                   in0.number("content_ms") == 0.0 && in0.find("latency_ms")->is_null() && in0.number("our_score") == 0.0;
        for (const auto& c : m.find("channels")->as_array()) {
            groups += c.string("group").value_or("?");
            model_ok = model_ok && c.string("status") == "LOCKED" && c.number("f0_hz") && c.string("leg") != "none";
        }
    } catch (const std::exception&) {
        model_ok = false;
    }
    expect(model_ok && groups == "AABBCCDDEEFFGGHH",
           "web display model: RUNNING, hand, UNCAL, 16 LOCKED, groups " + groups +
               ", events, clock geometry for the overlay");

    // Wrong profile refused.
    const auto c = run_service(cfg("wrong.json", "", false, root / "docs/profiles/valid8_1080p5994.json"), no_stop);
    expect(c.sum.exit_code == service::kRefused && c.lines.back().string("type") == "stop" &&
               std::any_of(c.lines.begin(), c.lines.end(), [](const json::Value& l) { return l.string("type") == "error"; }),
           "1080p profile on 720p input refused, exit 3, error line");

    // Realtime + loop, stopped after 1 s; meanwhile the web UI operates
    // the controls and pulls a preview frame, as a browser would.
    std::atomic<bool> stop{false};
    web::Options ro;
    ro.port = 0;
    web::Server rs(ro);
    rs.start();
    const std::string base = "http://127.0.0.1:" + std::to_string(rs.port());
    std::string marker_code, restart_code, snap;
    std::thread t([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        // Double quotes: cmd.exe hands single ones to curl as they are.
#ifdef _WIN32
        const std::string quiet = "curl -s -o NUL ";
#else
        const std::string quiet = "curl -s -o /dev/null ";
#endif
        const std::string post = quiet + "-w \"%{http_code}\" -X POST -H \"Content-Type: application/json\" -d \"{}\" ";
        // A slow machine is still opening the file: no controls, and no
        // preview frame, until the run has started.
        for (int i = 0; i < 100; ++i) {
            marker_code = sh(post + base + "/api/controls/marker");
            if (marker_code != "404") break;
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        restart_code = sh(post + base + "/api/controls/restart");
        for (int i = 0; i < 100; ++i) {
            snap = sh(quiet + "-w \"%{http_code} %{content_type}\" " + base + "/api/preview.jpg");
            if (snap.rfind("503", 0) != 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        stop = true;
    });
    const auto t0 = std::chrono::steady_clock::now();
    const auto rt = run_service(cfg("rt.json", "", true), stop, &rs);
    t.join();
    if (marker_code.empty()) {
        std::printf("  skip curl not available: controls not exercised\n");
    } else {
        int controls = 0;
        bool marked = false, restarted = false;
        for (const auto& l : rt.lines) {
            if (l.string("type") == "control") controls += l.string("peer") == "127.0.0.1";
            const auto text = l.string("text").value_or("");
            marked = marked || text == "operator marker (127.0.0.1)";
            restarted = restarted || text == "discontinuity: operator restart (127.0.0.1); measurement state reset";
        }
        expect(marker_code == "202" && restart_code == "202" && controls == 2 && marked && restarted,
               "controls from the web UI: marker and restart applied, each logged as a control line (" +
                   marker_code + "/" + restart_code + ")");
        expect(snap == "200 image/jpeg", "preview frame served during the run (" + snap + ")");
        expect(sh("curl -s " + base + "/api/controls").find("\"restart\"") == std::string::npos,
               "controls withdrawn when the run ends");
    }
    rs.stop();
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const double stream_t = rt.lines.back().number("stream_t").value_or(1e9);
    std::snprintf(buf, sizeof buf, "realtime run stops on request (%.1f s wall, %.2f s stream)", secs, stream_t);
    expect(rt.lines.back().string("reason") == "stopped" && rt.sum.exit_code == 0 && stream_t < 3.0, buf);
    return true;
}

// The input stops delivering anything (a card that stopped calling back, a
// stalled decoder): within the watchdog's 2 s the status must say NO_INPUT
// and no channel may keep its old LOCKED reading; an event says why.
void test_input_stall(const fs::path& root) {
    std::printf("input stall watchdog\n");
    if (sh("curl --version").empty()) {
        std::printf("  skip curl not available\n");
        return;
    }
    struct Stalling : source::Source {
        gen::LoopbackSource in;
        long long n = 0, stall_at;
        Stalling(const gen::GeneratorConfig& g, long long at) : in(g, [] { gen::LoopbackOptions o; o.realtime = false; return o; }()), stall_at(at) {}
        profile::InputFormat format() const override { return in.format(); }
        std::string describe() const override { return "stalling loopback"; }
        const char* source_class() const override { return "generator"; }
        source::Unit next() override {
            if (n >= stall_at) {
                while (!interrupted()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
                source::Unit u;
                u.text = "stopped";
                return u;
            }
            auto u = in.next();
            if (u.kind == source::Unit::Kind::Frame) ++n;
            return u;
        }
    };
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    Stalling src(g, 60 + 6 * 240);
    service::Config cfg;
    cfg.mode = "VALID";
    cfg.profile_dir = (root / "docs" / "profiles").string();
    cfg.status_interval_s = 1.0;
    web::Options wo;
    wo.port = 0;
    web::Server ws(wo);
    ws.start();
    std::atomic<bool> stop{false};
    std::ostringstream out;
    std::thread t([&] { service::run(cfg, src, {&out}, stop, &ws); });
    const std::string url = "curl -s http://127.0.0.1:" + std::to_string(ws.port()) + "/api/status";
    bool locked_before = false, no_input = false, stale = false;
    const auto t0 = std::chrono::steady_clock::now();
    while (!no_input && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(120)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        try {
            const auto m = json::parse(sh(url));
            const bool any_locked = std::any_of(m.find("channels")->as_array().begin(), m.find("channels")->as_array().end(),
                                                [](const json::Value& c) { return c.string("status") == "LOCKED"; });
            if (m.string("state") == "NO_INPUT") {
                no_input = true;
                stale = any_locked;
            } else {
                locked_before = locked_before || any_locked;
            }
        } catch (const std::exception&) {
        }
    }
    // While stalled (audit 4, F3): status pushes at the web UI's normal
    // rate (2 a second), not on every pass of the loop, and NO_INPUT status
    // lines keep coming in the log.
    int pushes = 0;
    if (no_input) {
        const std::string ev = sh("curl -sN --max-time 4 http://127.0.0.1:" + std::to_string(ws.port()) + "/api/events");
        for (std::size_t at = 0; (at = ev.find("event: status\n", at)) != std::string::npos; ++at) ++pushes;
    }
    stop = true;
    src.interrupt();
    t.join();
    ws.stop();
    const bool logged = out.str().find("no input for 2 s") != std::string::npos;
    expect(locked_before && no_input && !stale && logged,
           "stalled input: LOCKED before, then NO_INPUT with no LOCKED channel, event logged");
    int no_input_lines = 0;
    {
        std::istringstream in(out.str());
        for (std::string l; std::getline(in, l);)
            if (l.find("\"type\":\"status\"") != std::string::npos && l.find("\"state\":\"NO_INPUT\"") != std::string::npos) ++no_input_lines;
    }
    expect(pushes >= 4 && pushes <= 10, std::to_string(pushes) + " status pushes in 4 s while stalled (want about 8)");
    expect(no_input_lines >= 3, std::to_string(no_input_lines) + " NO_INPUT status lines in the log (status every 1 s)");
}

// The card is asked for its ST 2110 state about once a second, and slow
// answers must not hold up the measuring: only the first is waited for, at
// the start. What it says still reaches the log.
void test_slow_card_status(const fs::path& root) {
    std::printf("card slow to report its 2110 state\n");
    struct Slow : source::Source {
        gen::LoopbackSource in;
        std::thread::id run_thread;
        mutable std::atomic<int> asked{0}, asked_by_run{0};
        explicit Slow(const gen::GeneratorConfig& g) : in(g, [] { gen::LoopbackOptions o; o.realtime = true; return o; }()) {}
        profile::InputFormat format() const override { return in.format(); }
        std::string describe() const override { return "slow card"; }
        const char* source_class() const override { return "generator"; }
        source::Unit next() override {
            if (!interrupted()) return in.next();
            source::Unit u;
            u.text = "stopped";
            return u;
        }
        std::optional<st2110::CardReport> ip_report() const override {
            if (std::this_thread::get_id() == run_thread) ++asked_by_run;
            st2110::CardReport r;
            r.ip = r.ptp.available = true;
            r.ptp.locked = asked++ < 2;
            r.ptp.grandmaster = r.ptp.locked ? "00-11" : "";
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            return r;
        }
    };
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    Slow src(g);
    service::Config cfg;
    cfg.mode = "VALID";
    cfg.profile_dir = (root / "docs" / "profiles").string();
    std::atomic<bool> stop{false};
    std::ostringstream out;
    std::thread t([&] {
        src.run_thread = std::this_thread::get_id();
        service::run(cfg, src, {&out}, stop);
    });
    for (int i = 0; i < 200 && src.asked < 5; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    stop = true;
    src.interrupt();
    t.join();
    expect(src.asked >= 5 && src.asked_by_run == 1,
           "asked " + std::to_string(src.asked) + " times, " + std::to_string(src.asked_by_run) + " of them by the measuring thread (want 1)");
    expect(out.str().find("PTP lock LOST") != std::string::npos, "lost PTP lock logged");
}

}  // namespace

// test_service <repo-root>          configuration, calibration, loopback end to end
// test_service <repo-root> --media  the 720p reference end to end (exit 77 if absent)
// Preview, meters and Listen are fed as the input comes in, not when the
// analysis gets to it: Listen used to go silent for seconds during a burst.
void test_shown_while_busy() {
    std::printf("what shows the input does not wait for the analysis\n");
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    gen::LoopbackOptions lo;
    lo.realtime = false;
    lo.max_frames = 60;
    gen::LoopbackSource src(g, lo);
    std::atomic<int> frames{0};
    std::atomic<long long> samples{0};
    ingest::Ingest in(src, std::size_t(256) << 20, [&](const source::Unit& u) {
        if (u.kind == source::Unit::Kind::Frame) ++frames;
        else samples += static_cast<long long>(u.audio.size()) / u.channels;
    });
    // Nothing is taken out of the queue: the analysis is busy.
    for (int i = 0; i < 100 && (frames < 60 || samples < 48000 * 9 / 10); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    expect(frames == 60 && samples >= 48000 * 9 / 10,
           std::to_string(frames.load()) + " frames and " + std::to_string(samples.load()) + " samples shown with none analysed");
}

// Two inputs at once (dual-input analysis, commercial generator's manual 8.3.8): every
// input is measured in full, each line says which input, Video Timing has
// a row per input with Content against the reference (input 1), and the
// run ends once both inputs have ended.
void test_two_inputs(const fs::path& root) {
    std::printf("two inputs (two generator loopbacks, 720p)\n");
    const auto d = tmp_dir();
    json::Object in;
    in.add("type", "generator").add("format", "720p59.94").add("realtime", false);
    json::Object o;
    o.add_raw("input", in.str()).add("mode", "VALID").add("profile_dir", (root / "docs" / "profiles").string());
    write(d / "two.json", o.str());
    const auto cfg = service::load_config((d / "two.json").string());
    std::atomic<bool> no_stop{false};
    gen::LoopbackOptions lo;
    lo.realtime = false;
    lo.max_frames = 60 + 5 * 240;
    auto gc = cfg.inputs[0].generator;
    gen::LoopbackSource a(gc, lo);
    lo.max_frames = 60 + 4 * 240;  // input 2 ends first; the run goes on
    gen::LoopbackSource b(gc, lo);
    web::Options wo;
    wo.port = 0;
    wo.inputs = 2;
    web::Server ws(wo);
    std::ostringstream out;
    const auto sum = service::run(cfg, std::vector<source::Source*>{&a, &b}, {&out}, no_stop, &ws);
    std::istringstream is(out.str());
    std::vector<json::Value> lines;
    for (std::string l; std::getline(is, l);) lines.push_back(json::parse(l));
    int m1 = 0, m2 = 0, starts = 0;
    bool ended2 = false;
    for (const auto& l : lines) {
        const auto type = l.string("type").value_or("");
        if (type == "start") ++starts;
        if (type == "measurement") {
            const auto* n = l.find("input");
            (n && n->as_number() == 2 ? m2 : m1) += n ? 1 : 0;
        }
        ended2 = ended2 || (type == "event" && l.string("text").value_or("").rfind("input 2: ended", 0) == 0);
    }
    expect(sum.exit_code == 0 && lines.back().string("type") == "stop" && starts == 2,
           "one start line per input, stop last, exit 0");
    expect(m1 >= 16 * 2 && m2 >= 16 * 2, "both inputs measured on every channel (" + std::to_string(m1) + ", " +
                                              std::to_string(m2) + ")");
    expect(ended2, "input 2 ending is an event; input 1 carries on");
    const json::Value* last = nullptr;
    int of2 = 0;
    for (const auto& l : lines) {
        if (l.string("type") != "status") continue;
        if (l.find("input")->as_number() == 1) last = &l;
        else ++of2;
    }
    const auto* vt = last ? last->find("video_timing") : nullptr;
    const auto* rows = vt ? vt->find("inputs") : nullptr;
    bool ok = rows && rows->is_array() && rows->as_array().size() == 2 && vt->find("ref")->as_number() == 1;
    if (ok) {
        const auto& r1 = rows->as_array()[0];
        const auto& r2 = rows->as_array()[1];
        ok = r1.find("ref")->as_bool() && !r2.find("ref")->as_bool() && r1.find("qr") && r2.find("qr") &&
             r2.string("state") == "ENDED";
        const auto* c1 = r1.find("content_ms");
        ok = ok && c1 && c1->is_number() && c1->as_number() == 0.0;
        std::printf("  input 1 qr %d content %s; input 2 qr %d content %s\n", r1.find("qr")->as_bool(),
                    c1 && c1->is_number() ? std::to_string(c1->as_number()).c_str() : "-", r2.find("qr")->as_bool(),
                    r2.find("content_ms")->is_number() ? std::to_string(r2.find("content_ms")->as_number()).c_str() : "-");
    }
    expect(ok, "Video Timing: two rows, input 1 the reference at 0.0, QR state on each, input 2 ENDED");
    expect(last && last->find("input")->as_number() == 1 && last->find("inputs")->as_number() == 2,
           "the status shows input 1 of 2");
    expect(of2 >= 1, "input 2 has its own status lines (" + std::to_string(of2) + ")");
    // Each page looks at the input it chose, which is then its reference.
    if (const auto body = web_status(ws, 2); body.empty()) {
        std::printf("  skip curl not available: input 2's page not checked\n");
    } else {
        const auto s2 = json::parse(body);
        const auto* v2 = s2.find("video_timing");
        expect(s2.find("input")->as_number() == 2 && v2->find("ref")->as_number() == 2 &&
                   v2->find("inputs")->as_array()[1].find("ref")->as_bool() && s2.string("state") == "ENDED",
               "input 2's page: its own state, itself the reference");
    }
}

// The sound of an ST 2110 card moves without a word from the card: VALID
// reopens the input once. The card's own fault is gone then; a real change
// of the source is still there and believed.
void test_moved_sound(const fs::path& root) {
    std::printf("every channel moves at once (mock ST 2110 card, real time)\n");
    const auto d = tmp_dir();
    json::Object in, o;
    in.add("type", "decklink").add("device", "mock").add("mode", "720p59.94");
    o.add_raw("input", in.str()).add("mode", "VALID").add("profile_dir", (root / "docs" / "profiles").string());
    write(d / "mv.json", o.str());
    auto cfg = service::load_config((d / "mv.json").string());
    cfg.status_interval_s = 0.25;
    decklink::MockOptions mo;
    mo.realtime = true;
    auto card = std::make_shared<decklink::MockCard>(mo);
    card->set_ip(decklink::MockIp{});
    decklink::PlayoutOptions po;
    po.card = card;
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    decklink::GeneratorOutput gen_out(g, po);
    std::atomic<bool> stop{false};
    decklink::CaptureOptions co;
    co.card = card;
    co.mode = "720p59.94";
    co.stop = &stop;
    decklink::DeckLinkSource src(co);
    struct Seen {
        std::string text;             // event
        bool locked = false;          // channel 1 of a status or measurement line
        double raw = 0;
        bool status = false;          // of a status line: what the page shows
        bool timing = false;          // Video Timing gives a Content or a Latency
        std::chrono::steady_clock::time_point at = std::chrono::steady_clock::now();
    };
    struct Lines final : std::streambuf {
        std::mutex m;
        std::string part;
        std::vector<Seen> seen;
        static bool timing(const json::Value& status) {
            const auto& row = status.find("video_timing")->find("inputs")->as_array()[0];
            return row.number("content_ms") || row.number("latency_ms");
        }
        int overflow(int c) override {
            if (c != '\n') { part += char(c); return c; }
            try {
                const auto v = json::parse(part);
                const auto type = v.string("type");
                std::lock_guard lk(m);
                if (type == "event") seen.push_back({v.string("text").value_or("")});
                if (type == "measurement" && v.number("channel") == 1.0)
                    seen.push_back({{}, v.string("status") == "LOCKED", v.number("raw_ms").value_or(0)});
                if (const auto* ch = v.find("channels"); type == "status" && ch && !ch->as_array().empty())
                    seen.push_back({{}, ch->as_array()[0].string("status") == "LOCKED", ch->as_array()[0].number("raw_ms").value_or(0), true, timing(v)});
            } catch (const std::exception&) {
            }
            part.clear();
            return c;
        }
    } lines;
    std::ostream out(&lines);
    std::thread t([&] { service::run(cfg, src, {&out}, stop); });
    std::size_t from = 0;
    auto until = [&](auto pred) {     // of the lines since the last call
        const auto t0 = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(60)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            std::lock_guard lk(lines.m);
            if (std::any_of(lines.seen.begin() + long(from), lines.seen.end(), pred)) return true;
        }
        return false;
    };
    auto cut = [&] {                  // the LOCKED values since the last call
        std::vector<double> v;
        std::lock_guard lk(lines.m);
        for (; from < lines.seen.size(); ++from)
            if (lines.seen[from].locked) v.push_back(lines.seen[from].raw);
        return v;
    };
    const auto near = [](const std::vector<double>& v, double x) {
        return !v.empty() && std::all_of(v.begin(), v.end(), [&](double r) { return std::fabs(r - x) < 0.1; });
    };
    const auto told = [](const char* s) { return [s](const Seen& e) { return e.text.find(s) != std::string::npos; }; };
    const auto locked = [](const Seen& e) { return e.locked; };
    expect(until(locked), "LOCKED");
    std::this_thread::sleep_for(std::chrono::seconds(9));   // every channel, two cycles
    const auto v0 = cut();
    const double raw0 = v0.empty() ? 0 : v0.back();
    expect(near(v0, raw0), "a steady reading");

    // How long until the page shows this value LOCKED; -1: not within 120 s.
    const auto shown_after = [&](double x) {
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = until([&](const Seen& e) { return e.status && e.locked && std::fabs(e.raw - x) < 0.1; });
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::printf("  %+.2f ms shown after %.1f s\n", x, ok ? s : -1.0);
        return ok ? s : -1.0;
    };
    // The page while the check runs, up to its verdict: only this, LOCKED.
    const auto steady_page = [&](const char* verdict, double x) {
        std::lock_guard lk(lines.m);
        int n = 0;
        bool in = false, good = true;
        for (const auto& e : lines.seen) {
            if (e.text.find("checking the move") != std::string::npos) { in = true; n = 0; good = true; }
            if (e.text.find(verdict) != std::string::npos) in = false;
            if (!in || !e.status) continue;
            ++n;
            good = good && e.locked && std::fabs(e.raw - x) < 0.1;
        }
        return n >= 10 && good;
    };
    // A machine too slow for real time loses input, and the reader starts
    // over: such a run says nothing, and is made again.
    for (int run = 1;; ++run) {
        std::vector<std::pair<bool, std::string>> got;
        const auto want = [&](bool ok, const char* what) { got.emplace_back(ok, what); };
        std::size_t first = 0;
        {
            std::lock_guard lk(lines.m);
            first = lines.seen.size();
        }
        const long long reopens = src.stats().reopens, switches = card->sound_restarts();

        // Someone adjusts the source: every step is on the page within two cycles.
        // The sound of two pictures is lost at the same moment: no new start,
        // and it hides nothing. It can cost a cycle.
        card->lose_sound(2);
        card->displace_sound(-240, false);   // 5 ms
        double after = shown_after(raw0 - 5);
        want(after >= 0 && after < 13, "a real change is shown at once");
        card->displace_sound(-480, false);
        after = shown_after(raw0 - 10);
        want(after >= 0 && after < 9 && card->sound_restarts() == switches, "and the next one, before any check");
        want(until(told("checking the move")), "then the move is checked");
        want(until(told("the move is real")), "and believed");
        want(steady_page("the move is real", raw0 - 10), "the page keeps the reading during the check");
        cut();
        std::this_thread::sleep_for(std::chrono::seconds(12));
        want(near(cut(), raw0 - 10), "and after it");

        card->lose_sound(1);
        card->displace_sound(480);           // the card's fault, 10 ms
        want(until(told("the move was the card's doing")), "the card's fault is noticed");
        want(steady_page("the move was the card's doing", raw0), "the page keeps the reading until then");
        cut();
        after = shown_after(raw0 - 10);
        want(after >= 0 && after < 9, "and corrected");
        cut();
        std::this_thread::sleep_for(std::chrono::seconds(12));
        want(near(cut(), raw0 - 10), "for good");
        want(card->sound_restarts() == switches + 2 && src.stats().reopens == reopens, "one switch each, no reopen");

        const bool good = std::all_of(got.begin(), got.end(), [](const auto& g) { return g.first; });
        std::string lost;
        {
            std::lock_guard lk(lines.m);
            for (std::size_t i = first; i < lines.seen.size(); ++i)
                if (lines.seen[i].text.starts_with("discontinuity")) lost = lines.seen[i].text;
        }
        if (good || lost.empty() || run == 4) {
            for (const auto& [ok, what] : got) expect(ok, what.c_str());
            break;
        }
        std::printf("  run %d not counted: %s\n", run, lost.c_str());
        cut();
        card->displace_sound(0, false);
        until(told("the move is real"));
        until(locked);
        std::this_thread::sleep_for(std::chrono::seconds(9));
        cut();
    }

    // The signal goes while the page holds a reading: it does not outlive it.
    card->displace_sound(0, false);
    expect(until(told("checking the move")), "another check");
    std::this_thread::sleep_for(std::chrono::seconds(1));
    bool had_timing = false;
    {
        std::lock_guard lk(lines.m);
        had_timing = std::any_of(lines.seen.begin(), lines.seen.end(), [](const Seen& x) { return x.timing; });
    }
    card->pull_cable(true);
    std::this_thread::sleep_for(std::chrono::seconds(1));
    cut();
    std::this_thread::sleep_for(std::chrono::seconds(5));
    expect(cut().empty(), "nothing LOCKED without a signal");
    {
        std::lock_guard lk(lines.m);
        const auto& e = *std::find_if(lines.seen.rbegin(), lines.seen.rend(), [](const Seen& x) { return x.status; });
        expect(!e.timing && had_timing, "and no Content or Latency");
    }
    card->pull_cable(false);
    expect(until(locked), "LOCKED again with it");

    // The sound goes for good during a check: the check ends without an answer.
    std::this_thread::sleep_for(std::chrono::seconds(9));
    cut();
    card->displace_sound(-240, false);
    expect(until(told("checking the move")), "one more check");
    card->lose_sound(1000000);
    expect(until(told("the move is not checked: no reading came back")), "it ends when no sound comes back");
    card->lose_sound(0);
    cut();
    expect(until(locked), "LOCKED again with the sound");

    // The switch itself puts the sound a second away: neither the value from
    // before the move nor the one after it, so it is never LOCKED.
    std::this_thread::sleep_for(std::chrono::seconds(9));
    const auto right = [&](const char* what) {
        const auto v = cut();
        expect(near(v, raw0 - 5), what);
        if (!near(v, raw0 - 5)) for (const double x : v) std::printf("    %.3f\n", x);
    };
    cut();
    card->displace_sound(100);
    card->misplace_restart(47104);
    expect(until(told("the sound came back out of place")), "a check that ends somewhere else is noticed");
    const auto wrong_at = std::chrono::steady_clock::now();
    cut();
    expect(until(told("put its sound back in place")), "and the input reopened");
    expect(cut().empty(), "nothing LOCKED in between");
    expect(until(locked), "LOCKED again");
    std::this_thread::sleep_for(std::chrono::seconds(9));
    right("on the right value");
    {
        std::lock_guard lk(lines.m);
        expect(std::none_of(lines.seen.begin(), lines.seen.end(), [&](const Seen& e) { return e.locked && e.raw > raw0 + 900; }),
               "the value a second away was never LOCKED");
    }

    // The card moves the sound by one of its blocks: no waiting for a check.
    std::this_thread::sleep_until(wrong_at + std::chrono::seconds(61));
    cut();
    card->displace_sound(-64);
    expect(until(told("of the card's blocks of sound")), "a move by a whole block is the card's");
    cut();
    expect(until(told("put its sound back in place")), "and the input reopened at once");
    expect(cut().empty(), "nothing LOCKED in between");
    expect(until(locked), "LOCKED again");
    std::this_thread::sleep_for(std::chrono::seconds(9));
    right("on the right value");

    // The reopen itself comes back a block out: a second one puts it right.
    // On a machine that is slow the reopen can also come from lost input.
    const auto reopens0 = src.stats().reopens;
    card->misplace_restart(64);
    card->pull_cable(true);
    std::this_thread::sleep_for(std::chrono::seconds(3));
    card->pull_cable(false);
    expect(until(told("the inputs are reopened once more")), "a reopen that comes back a block out is noticed");
    cut();
    expect(until(told("put its sound back in place")), "and the input reopened again, without waiting");
    expect(cut().empty(), "nothing LOCKED in between");
    expect(until(locked), "LOCKED again");
    std::this_thread::sleep_for(std::chrono::seconds(9));
    right("on the right value");
    std::printf("  %lld reopens\n", static_cast<long long>(src.stats().reopens - reopens0));

    // Another input was interrupted, so this one is reopened, and comes back
    // out by no whole block: its sound is switched once more, without a reopen.
    std::this_thread::sleep_for(std::chrono::seconds(5));
    const auto reopens2 = src.stats().reopens;
    const auto switches2 = card->sound_restarts();
    card->misplace_restart(1000);
    src.distrust("another input was interrupted");
    expect(until(told("the input's sound stream is switched off and on once more")), "a reopen that comes back out by no whole block is noticed");
    expect(until(told("the move was the card's doing")), "one more switch puts it right");
    expect(until(locked), "LOCKED again");
    std::this_thread::sleep_for(std::chrono::seconds(5));
    right("on the right value, and on no other");
    expect(src.stats().reopens == reopens2 + 1 && card->sound_restarts() == switches2 + 2, "without another reopen");

    // The sound lands somewhere else at every switch: one more reopen, and
    // what is read then is believed. Not a reopen a minute for ever.
    const auto reopens3 = src.stats().reopens;
    cut();
    card->misplace_restarts(1000);
    src.distrust("another input was interrupted");
    expect(until(told("the sound came back out of place")), "a switch that puts it somewhere else again is noticed");
    cut();
    expect(until(told("put its sound back in place")), "one more reopen");
    expect(cut().empty(), "nothing LOCKED in between");
    expect(until(locked), "then it is believed");
    std::this_thread::sleep_for(std::chrono::seconds(9));
    expect(src.stats().reopens == reopens3 + 2, "without another reopen");
    card->misplace_restarts(0);
    cut();
    src.distrust("another input was interrupted");
    expect(until(told("the move is real: it is still there")), "a reopen that puts it right is believed after one more switch");
    expect(until(locked), "LOCKED again");
    cut();
    std::this_thread::sleep_for(std::chrono::seconds(9));
    right("on the right value");

    // Someone changes the source by exactly a block: one reopen, then believed.
    std::this_thread::sleep_for(std::chrono::seconds(52));
    const auto reopens1 = src.stats().reopens;
    cut();
    card->displace_sound(-240 - 64, false);
    expect(until(told("as just before it: the move is real")), "a real change by a block is believed after the reopen");
    cut();
    std::this_thread::sleep_for(std::chrono::seconds(12));
    const auto real = cut();
    expect(near(real, raw0 - 5 - 4.0 / 3), "and LOCKED on its own value");
    expect(src.stats().reopens == reopens1 + 1, "after a single reopen");
    stop = true;
    t.join();
    expect(std::count_if(lines.seen.begin(), lines.seen.end(), told("the inputs are reopened once more")) == 1, "one second reopen in all");
    for (const auto& e : lines.seen)
        if (e.text.find("reopen") != std::string::npos || e.text.find("mov") != std::string::npos || e.text.find("changed") != std::string::npos) std::printf("    event: %s\n", e.text.c_str());
}

// "startup": the card's input is reopened once, a while after the launch;
// nothing is LOCKED until the new readings are there, and they agree.
void test_startup_reopen(const fs::path& root) {
    std::printf("the input is reopened once after the launch (mock card, real time)\n");
    if (sh("curl --version").empty()) {
        std::printf("  skip curl not available\n");
        return;
    }
    const auto d = tmp_dir();
    json::Object in, su, o;
    in.add("type", "decklink").add("device", "mock").add("mode", "720p59.94");
    su.add("reopen_s", 40.0);
    o.add_raw("input", in.str()).add_raw("startup", su.str()).add("mode", "VALID")
        .add("profile_dir", (root / "docs" / "profiles").string());
    write(d / "su.json", o.str());
    auto cfg = service::load_config((d / "su.json").string());
    cfg.status_interval_s = 0.25;
    decklink::MockOptions mo;
    mo.realtime = true;
    auto card = std::make_shared<decklink::MockCard>(mo);
    card->set_ip(decklink::MockIp{});
    decklink::PlayoutOptions po;
    po.card = card;
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    decklink::GeneratorOutput gen_out(g, po);
    std::atomic<bool> stop{false};
    decklink::CaptureOptions co;
    co.card = card;
    co.mode = "720p59.94";
    co.stop = &stop;
    co.reopen_after_start_frames = 30;
    decklink::DeckLinkSource src(co);
    web::Options wo;
    wo.port = 0;
    web::Server ws(wo);
    ws.start();
    std::ostringstream out;
    std::thread t([&] { service::run(cfg, src, {&out}, stop, &ws); });
    // Until it is LOCKED again after the reopen, however slow the machine.
    const std::string url = "curl -s http://127.0.0.1:" + std::to_string(ws.port()) + "/api/status";
    bool again = false;
    const auto t0 = std::chrono::steady_clock::now();
    while (!again && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(180)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        try {
            const auto m = json::parse(sh(url));
            const auto& ch = m.find("channels")->as_array();
            again = src.stats().reopens > 1 && !ch.empty() && ch[0].string("status") == "LOCKED" && m.string("booting") == "";
        } catch (const std::exception&) {
        }
    }
    std::this_thread::sleep_for(std::chrono::seconds(1));   // a few status lines more
    stop = true;
    t.join();
    ws.stop();
    int reopened = 0, before = 0, held = 0, after = 0, boot_launch = 0, boot_reopen = 0, boot_locked = 0, uncovered = 0;
    int shown = 0;
    double raw_before = 0, raw_after = 1e9;
    std::istringstream is(out.str());
    for (std::string l; std::getline(is, l);) {
        const auto v = json::parse(l);
        if (v.string("type") == "event") {
            const auto text = v.string("text").value_or("");
            if (text.find("the launch is over") != std::string::npos) ++reopened;
        }
        const auto* ch = v.find("channels");
        if (v.string("type") != "status" || !ch || ch->as_array().empty()) continue;
        const auto& c = ch->as_array()[0];
        const bool locked = c.string("status") == "LOCKED";
        if (!reopened && locked) { ++before; raw_before = c.number("raw_ms").value_or(0); }
        if (reopened && !after && !locked) ++held;
        if (reopened && locked && held) { ++after; raw_after = c.number("raw_ms").value_or(1e9); }
        if (after && v.string("booting").value_or("").empty()) ++shown;
        if (reopened && locked && !held) expect(false, "a channel stayed LOCKED through the reopen");
        if (!v.string("booting").value_or("").empty()) {   // the page covers itself with the boot screen
            ++(reopened ? boot_reopen : boot_launch);
            boot_locked += locked && !reopened;
        } else if (!after || !locked) {
            ++uncovered;
        }
    }
    expect(reopened == 1 && src.stats().reopens == 2 && card->sound_restarts() == 2,
           "reopened once after the start and once more, each time with the sound stream switched");
    expect(before > 0 && held > 0 && after > 0, "LOCKED (" + std::to_string(before) + " status lines), then not (" +
                                                    std::to_string(held) + "), then LOCKED again (" + std::to_string(after) + ")");
    expect(std::fabs(raw_before - raw_after) < 0.05, "the same reading before and after");
    expect(boot_launch > 0 && boot_reopen > 0 && boot_locked > 0 && uncovered == 0 && shown > 0,
           "booting from the launch (" + std::to_string(boot_launch) + " status lines, " + std::to_string(boot_locked) +
               " with readings) until the readings are back after the reopen (" + std::to_string(boot_reopen) + "), " +
               std::to_string(uncovered) + " gaps");
}

int main(int argc, char** argv) {
    const fs::path root = fs::absolute(argc > 1 ? fs::path(argv[1]) : fs::path("..")).lexically_normal();
    if (argc > 2 && std::string(argv[2]) == "--moved") {   // this one alone
        test_moved_sound(root);
        return failures ? 1 : 0;
    }
    if (argc > 2 && std::string(argv[2]) == "--media") {
        if (!test_end_to_end(root)) return 77;
    } else {
        test_json();
        test_formats_offered();
        test_live_buffer();
        test_config();
        test_calibration();
        test_loopback_end_to_end(root);
        test_input_stall(root);
        test_slow_card_status(root);
        test_shown_while_busy();
        test_two_inputs(root);
        test_moved_sound(root);
        test_startup_reopen(root);
    }
    std::printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
