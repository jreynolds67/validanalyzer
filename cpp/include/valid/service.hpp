// The measurement service (spec 9.3): `valid run --config <file>`.
//
// Reads a source, runs the live analyzer and writes the JSON-lines log:
// one line per channel per measurement, plus events, periodic status, and
// start/stop records. The log is the machine-readable record and the feed
// for the web UI.
//
// Configuration (JSON; relative paths are relative to the config file):
//
//   {
//     // "inputs": [ {...}, {...} ] instead analyses two inputs at once; a second
//     // mock DeckLink input may add "mock_delay_frames": 1, "mock_audio_delay_ms": 0
//     "input": { "type": "file", "path": "media/x.mov",
//                "audio_path": "...", "realtime": true, "loop": false },
//     // or { "type": "decklink", "device": "0", "mode": "1080p59.94", "channels": 16 }
//     //    device "mock" may add "mock_st2110": true or { "ptp_locked": true,
//     //    "margin_ns": 25, "grandmaster": "...", "channel_order": "SMPTE2110.(51,ST,...)",
//     //    "ptime_ms": 1, "audio_sdp_files": ["a.sdp"] } to pretend to be a 2110 card
//     // or { "type": "generator", ...generator settings...,  (in-app loopback;
//     //        "max_frames": 0 }  > 0 ends the run after that many frames)
//     "output": { "type": "decklink", "device": "0", "preroll_frames": 60,
//                 "send": "auto",   // or "scheduled" / "timed" (decklink/card.hpp SendMode)
//                 "format": "1080p59.94", "level_dbfs": -20, "offset_ms": 0, ... },
//     "mode": "AUTO",                                 // or "VALID" / "PHONE" (spec 4, 6.7-6.8)
//     "phone": { "distance_m": 0, "shutter_fraction": 0.5,
//                "roi": [x, y, w, h], "phone_model": "iPhone 15" },
//     "profile": "profiles/valid8_1080p5994.json",   // or "profile_dir": "profiles"
//     "allow_profile_mismatch": false,
//     "calibration": "calibration.json",
//     "channel_labels": { "1": "PGM L", "2": "PGM R" },
//     "log": { "stdout": true, "file": "logs/valid.jsonl",
//              "retention_days": 30, "max_file_mb": 256 },  // rotated daily
//     "status_interval_s": 10,
//     "analyzer": { "filter_window": 5, "analysis_interval_s": 1.0,
//                   "video_window_cycles": 4.0,
//                   "buffer_s": 10 },   // capture card only; see below
//     "web": { "enabled": true, "host": "127.0.0.1", "port": 8080,
//              "static_dir": "",
//              "preview": { "enabled": true, "fps": 30, "width": 1280, "quality": 70 },
//              "controls": { "enabled": true } },
//     "generator": { "enabled": true, "text_file": "generator_text.json",
//                    "fonts_dir": "fonts" }
//   }
//
// "mode" AUTO (default) runs the VALID reader and the phone app reader
// (phone.hpp: a phone held in front of a camera) on the same input and
// shows whichever signal is present (auto_reader.hpp). VALID or PHONE pins
// one. The VALID reader needs a profile; in AUTO an input no profile covers
// is read as phone only, and "profile"/"profile_dir" may be omitted. "phone":
// distance_m removes the phone-to-mic acoustic delay (default 0: reported
// in the offset); shutter_fraction is the camera shutter as a fraction of
// the frame period; roi pins the phone region in source pixels (default:
// found from the picture); phone_model keys K_cal ("PHONE:<model>"), since
// each phone's screen and speaker latency differ (spec 8.3).
//
// "generator" adds the ident text editor to the web UI (spec 15.6; needs
// "web"). Text is saved to text_file; fonts are the .ttf/.otf files in
// fonts_dir. An output_dir in an older config is ignored. See genpanel.hpp.
// Changing anything there needs the generator password, chosen on the page
// and kept (hashed) in "password_file" (default generator_password.json
// next to the config; "" turns the password off).
//
// The web UI (spec 9) is served by the same process when "web" is present
// (and not disabled): /api/status carries the display model built here,
// /api/events every log line plus status updates twice a second. Frames
// are offered to the live preview; the operator controls declared in run()
// (restart, log marker, coherence reference) are applied
// between units and each logged as a "control" line.
//
// "buffer_s": how many seconds of a capture card's input may wait while the
// analysis is busy (acquiring 16 channels takes it several seconds) before
// frames are dropped. 1080p59.94 with 16 channels takes about 130 MB per
// second, used only while behind. Limited to half the memory. Left out or 0:
// 10 s, limited to an eighth of the memory.
//
// Line types: start, event, measurement, status, control, stop, error. Every line
// carries "t" (UTC wall time, ISO 8601) and "type". Offsets are in ms,
// + = audio late. "raw_ms" is the uncorrected rolling median; "offset_ms"
// is raw_ms - K_cal and is null (calibrated: false, i.e. UNCAL) unless the
// calibration store has an entry for this mode, format and source class.
#pragma once

#include "valid/calibration.hpp"
#include "valid/decklink/mock.hpp"
#include "valid/decklink/playout.hpp"
#include "valid/genpanel.hpp"
#include "valid/live.hpp"
#include "valid/gen/generator.hpp"
#include "valid/source.hpp"
#include "valid/web.hpp"
#include "valid/utc.hpp"

#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <vector>

namespace valid::service {

// One input (spec 5.2): a file, the in-app loopback, or a DeckLink.
struct InputConfig {
    int index = 0;                    // 0-based position in "inputs" (input 1 is 0)
    std::string type = "file";        // "file" | "generator" | "decklink"
    std::string path, audio_path;
    bool realtime = true, loop = false;
    // type "generator": the in-app loopback (spec 15). Its settings
    // stay with the source; the analyzer never sees them.
    gen::GeneratorConfig generator;
    long long generator_max_frames = 0;  // 0: until stopped
    // type "decklink": live capture (spec 5.2).
    std::string decklink_device = "0", decklink_mode = "1080p59.94";
    int decklink_channels = 16;
    // Device "mock" only: model an ST 2110 card whose PTP-locked RTP stamps
    // put the source this far from the PTP frame grid (transport timing
    // demo and tests). Unset: the mock gives no stamps, as an SDI card.
    std::optional<double> mock_ptp_offset_us;
    // mock_st2110 (device "mock" only): the mock card pretends to be
    // an ST 2110 card for the diagnostics line.
    std::optional<decklink::MockIp> decklink_mock_ip;
    // Device "mock", second and later inputs: the same mock card's wire
    // seen this many frames late, its sound by that plus mock_audio_delay_ms
    // (decklink::mock_tap): two paths from one generator.
    int mock_delay_frames = 0;
    double mock_audio_delay_ms = 0;
    // Set by load_config(): the card also sends and has several inputs, which
    // are then reopened together (decklink::InputGroup).
    bool decklink_grouped = false;
    // "startup": {"routes_file"}, see Config; empty: none is kept.
    std::string decklink_routes_file;
};

// Inputs analysed at once (commercial generator's manual 8.3.8: Video Timing between
// inputs). The DeckLink IP card has two capture channels.
inline constexpr int kMaxInputs = 2;

struct Config {
    std::string config_path;

    // "input" (one) or "inputs" (1 to kMaxInputs). Every input is analysed
    // in full all the time; the web UI shows the one picked as the
    // reference in Video Timing (Jack, Dec 17), and Content is each input's
    // picture timing against it.
    std::vector<InputConfig> inputs;

    // Top-level "output": the generator played out of a DeckLink (15.3).
    bool output_enabled = false;
    std::string output_device = "0";
    int output_preroll_frames = 60;
    decklink::SendMode output_send = decklink::SendMode::Auto;
    gen::GeneratorConfig output_generator;

    // "startup": a DeckLink opened while the PC is still starting can put
    // sound out of place without a sign of it (docs/FINDINGS.md 6.10). The card
    // is left alone until the PC has been up for boot_wait_s, and its inputs
    // are reopened once, reopen_s after the launch. 0 turns either off; the
    // mock card needs neither.
    // What each input was last connected to is kept in routes_file (default
    // input_routes.json next to the config; "" turns it off), and connected
    // again if the card has nothing connected when it is opened: a DeckLink IP
    // forgets it when Windows restarts (docs/FINDINGS.md 6.23).
    double startup_boot_wait_s = 0, startup_reopen_s = 0;

    std::string mode = "AUTO";  // "AUTO" | "VALID" | "PHONE"
    double phone_distance_m = 0, phone_shutter_fraction = 0.5;
    std::optional<std::array<int, 4>> phone_roi;
    std::string phone_model;

    // "clock": NTP for absolute latency (valid/utc.hpp): time.nist.gov, then
    // time.google.com, unless configured or saved from Settings.
    utc::ClockConfig clock;

    std::string profile_path, profile_dir;  // at most one (exactly one in VALID mode)
    bool allow_profile_mismatch = false;
    std::string calibration_path;
    std::map<int, std::string> channel_labels;

    bool log_stdout = true;
    std::string log_file;
    int log_retention_days = 30;   // rotated daily (logfile.hpp); 0 = keep all
    double log_max_file_mb = 256;  // also rotated past this size; 0 = no limit
    double status_interval_s = 10.0;

    int filter_window = 5;
    double analysis_interval_s = 1.0;
    double video_window_cycles = 4.0;
    double buffer_s = 0;  // live input queue; 0: automatic (ingest::live_buffer_bytes)

    bool web_enabled = false;
    web::Options web;

    // Top-level "generator": the web UI's generator editor (not the input).
    bool panel_enabled = false;
    genpanel::Options panel;
};

// Throws std::runtime_error (with the file name) on any invalid setting.
Config load_config(const std::string& path);

std::unique_ptr<source::Source> open_source(const InputConfig& in, const std::atomic<bool>* stop);
// Input 1.
std::unique_ptr<source::Source> open_source(const Config& cfg, const std::atomic<bool>* stop);
// The configured generator output, started; nullptr if none. Throws
// std::runtime_error naming the device or setting the card refused.
std::unique_ptr<decklink::GeneratorOutput> open_output(const Config& cfg);

enum ExitCode { kOk = 0, kError = 1, kUsage = 2, kRefused = 3 };

struct Summary {
    int exit_code = kOk;
    std::string reason;
    long long frames = 0, measurements = 0, discontinuities = 0;
};

// Runs until the source ends or `stop` is set. Every line is written to
// each stream in `out` and flushed, and published to `web` if given.
// `output`, when given, is the generator out (spec 15.3) running beside
// the reader: its late and dropped frames and a feeder failure are logged
// as events (the reader carries on).
// `srcs` are the configured inputs, in order (one per cfg.inputs entry).
// With more than one, every log line from an input carries "input" (1-based)
// and its events say which input; the run ends when every input has ended.
Summary run(const Config& cfg, const std::vector<source::Source*>& srcs, const std::vector<std::ostream*>& out,
            const std::atomic<bool>& stop, web::Server* web = nullptr,
            const decklink::GeneratorOutput* output = nullptr);
Summary run(const Config& cfg, source::Source& src, const std::vector<std::ostream*>& out,
            const std::atomic<bool>& stop, web::Server* web = nullptr,
            const decklink::GeneratorOutput* output = nullptr);

// "2026-12-06T14:22:01.123Z"
std::string utc_now();

// The booting screen's one line: "Ready in 1:20", or "Almost ready" from 0 on.
std::string ready_in(double seconds);
// Usual times, measured on the DeckLink IP HD Optical: opening the card, and
// from the reopen after the launch until its readings are back.
constexpr double kOpenCardS = 6.0, kLaunchReadingsS = 17.0;

inline constexpr const char* kVersion = "0.5.0";

}  // namespace valid::service
