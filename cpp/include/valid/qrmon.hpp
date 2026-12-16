// QR sources in the picture: Glass phones and MatchBox generators
// (QR Notes.md part 7, "Analyzer").
//
// Every few frames the picture is searched for codes; each one that
// parses is filed under its device ID. A source carries what its codes
// say: model, OS and software versions, network, clock status, and its
// event times T (field 02, and 07 from generators), kept only once each
// and only when they can be used: Glass `7f 80` times (the phone's own,
// unsynced clock) and zero times are left out.
//
// Glass's tilt warning (all-ff ID, only field 04) carries no identity; it
// is put on the source nearest where it appeared.
#pragma once

#include "valid/qr.hpp"
#include "valid/video.hpp"

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace valid::qrmon {

struct Source {
    std::string id;                       // device ID, hex
    std::string magic;                    // "GL" or "MB"
    std::optional<qr::Device> device;     // field 03, once seen
    std::optional<std::uint8_t> network;  // field 0a
    std::optional<std::uint32_t> field04; // Glass: the per-model number
    std::optional<qr::Time> last_time;    // the last field 02 seen
    std::deque<std::int64_t> events;      // usable T values, ns, newest last (last 8)
    double first_seen_s = 0, last_seen_s = 0, tilt_seen_s = -1e9;
    double cx = 0, cy = 0;                // where in the picture, px
    long long codes = 0;

    bool is_glass() const { return magic == "GL"; }
    // Glass: synced to a time server; generators: their time is taken as is.
    bool time_usable() const;
};

// One cycle event as this input saw it, on UTC: the picture's (VALID
// flash or hand epoch, Glass fade centre) and the sound's (VALID gap, Glass
// first click), one per channel that measured it.
struct Epoch {
    std::int64_t video_ns = 0;
    std::vector<std::int64_t> audio_ns;
};

// A source's latency over its last few event times (QR Notes part 7,
// "Absolute delay"): picture delay = event seen here minus T, sound delay
// likewise, content = sound minus picture. Medians over the paired cycles.
struct Timing {
    int n = 0;                                   // of the last `of` event times, how many were paired
    int of = 0;
    std::optional<double> video_ms, audio_ms, content_ms;
};

// Cycles a source's latency is read over ("n/5" on the panel).
inline constexpr int kTimingCycles = 5;

struct Options {
    int every_n_frames = 4;               // search one frame in n
    double forget_s = 10;                 // a source unseen this long is dropped
};

class Monitor {
public:
    explicit Monitor(Options o = {});
    ~Monitor();
    Monitor(const Monitor&) = delete;
    Monitor& operator=(const Monitor&) = delete;

    void push(const video::Frame& f, double t_s);
    void reset();
    // Sources now in the picture, most codes first.
    std::vector<const Source*> sources() const;
    // Human-readable changes since the last call ("Glass iPhone17,1 ... in
    // picture", "... tilted", "... gone").
    std::vector<std::pair<double, std::string>> take_events();
    // A cycle event this input measured, on UTC (absent sound: picture only).
    void epoch(std::int64_t video_ns, std::optional<std::int64_t> audio_ns);
    // The source's latency, now_utc_ns being the input's current time on
    // UTC: event times newer than about a cycle are not yet due.
    Timing timing(const Source& s, std::int64_t now_utc_ns) const;
    // {"sources": [...]} for the status line and web model. Latency only
    // with the input on UTC.
    std::string json(double now_s, std::optional<std::int64_t> now_utc_ns = std::nullopt) const;

private:
    void file(const qr::Message& m, const qr::Found& where, double t_s);

    Options opt_;
    std::unique_ptr<qr::Finder> finder_;
    long long frames_ = 0;
    std::map<std::string, Source> sources_;
    std::deque<Epoch> epochs_;
    std::vector<std::pair<double, std::string>> events_;
};

// "Glass iPhone17,1 (iOS 27.2.1, Glass 1.2.16)" / "MatchBox 1.13.2 #4123".
std::string describe(const Source& s);

}  // namespace valid::qrmon
