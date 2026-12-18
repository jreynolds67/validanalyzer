// Profile loading, the profile/format guard, and the JSON reader.
//
//   test_profile <profiles-dir>     (docs/profiles)

#include "valid/json.hpp"
#include "valid/profile.hpp"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>

using namespace valid;

namespace {

int failures = 0;

void expect(bool cond, const std::string& what) {
    std::printf("  %-4s %s\n", cond ? "ok" : "FAIL", what.c_str());
    if (!cond) ++failures;
}

bool throws(const char* text) {
    try { json::parse(text); } catch (const json::ParseError&) { return true; }
    return false;
}

profile::InputFormat fmt(int w, int h, int num, int den, int ch = 16, int sr = 48000, bool prog = true) {
    profile::InputFormat f;
    f.width = w; f.height = h; f.fps_num = num; f.fps_den = den;
    f.audio_channels = ch; f.sample_rate = sr; f.progressive = prog;
    return f;
}

}  // namespace

int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    const fs::path dir = argc > 1 ? fs::path(argv[1]) : fs::path("docs/profiles");

    std::printf("json reader\n");
    const auto v = json::parse(R"({"a": [1, -2.5e3, true, null], "s": "x\"é😀", "o": {}})");
    expect(v.find("a")->as_array()[1].as_number() == -2500.0, "numbers and arrays");
    expect(v.string("s") == std::string("x\"\xC3\xA9\xF0\x9F\x98\x80"), "escapes and surrogate pairs to UTF-8");
    expect(throws("{\"a\": 1,}") && throws("[1 2]") && throws("01") && throws("{\"a\":1} x") && throws("\"\x01\""),
           "rejects trailing comma, missing comma, leading zero, trailing text, control chars");

    std::printf("profile %s\n", (dir / "valid8_720p5994.json").string().c_str());
    const auto p = profile::load((dir / "valid8_720p5994.json").string());
    expect(p.raster_width == 1280 && p.raster_height == 720 && p.fps && std::abs(*p.fps - 59.9401) < 1e-9,
           "declares 1280x720 @ 59.9401");
    expect(p.event_hand_angle_deg && std::abs(*p.event_hand_angle_deg + 90.7367) < 1e-9 && !p.event_angle_line_model,
           "event angle -90.7367, eccentric model");
    expect(p.left_gate_lead_samples == 1 && p.channels == 16 && p.cycle_period_s == 4.004, "lead 1, 16 legs, 4.004 s");

    std::printf("format guard\n");
    expect(profile::check(p, fmt(1280, 720, 60000, 1001)).ok, "720p59.94, 16 ch, 48 kHz: accepted");
    auto refuse = [&](const profile::InputFormat& f, const char* label,
                      const profile::SourceProfile* prof = nullptr) {
        const auto c = profile::check(prof ? *prof : p, f);
        expect(!c.ok, std::string(label) + ": refused (" + (c.problems.empty() ? "?" : c.problems.front()) + ")");
    };
    refuse(fmt(1920, 1080, 60000, 1001), "1080p59.94");
    refuse(fmt(1280, 720, 60, 1), "720p60");
    refuse(fmt(1280, 720, 50, 1), "720p50");
    refuse(fmt(1280, 720, 60000, 1001, 16, 48000, false), "interlaced");
    {
        const auto c = profile::check(p, fmt(1280, 720, 60000, 1001, 3));
        bool warned = false;
        for (const auto& w : c.warnings) warned = warned || w.find("delivers 3 audio channels") != std::string::npos;
        expect(c.ok && warned, "3 audio channels: accepted, with a warning");
    }
    refuse(fmt(1280, 720, 60000, 1001, 0), "no audio channels");
    refuse(fmt(1280, 720, 60000, 1001, 16, 44100), "44.1 kHz");

    profile::SourceProfile bare = p;
    bare.raster_width.reset();
    bare.fps.reset();
    refuse(fmt(1280, 720, 60000, 1001), "profile without declared format", &bare);

    std::printf("selection from %s\n", dir.string().c_str());
    std::vector<std::string> report;
    const auto sel = profile::select(dir.string(), fmt(1280, 720, 60000, 1001), &report);
    expect(sel && sel->name == p.name, "720p59.94 selects the 720p profile");
    report.clear();
    const auto hd = profile::select(dir.string(), fmt(1920, 1080, 60000, 1001), &report);
    const bool hd_warned = hd && [&] {
        for (const auto& w : profile::check(*hd, fmt(1920, 1080, 60000, 1001)).warnings)
            if (w.find("unverified") != std::string::npos) return true;
        return false;
    }();
    expect(hd && hd->raster_width == 1920 && !hd->verified && hd_warned,
           "1080p59.94 selects the 1080p profile, flagged unverified");
    for (const auto& r : report) std::printf("       %s\n", r.c_str());

    std::printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
