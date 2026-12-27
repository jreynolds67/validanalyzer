// QR sources in the picture: phones and commercial generators
// (QR Notes.md part 7, "Analyzer").
//
// Every few frames the picture is searched for codes; each one that
// parses is filed under its device ID. A source carries what its codes
// say: model, OS and software versions, network, clock status, and its
// event times T (field 02, and 07 from generators), kept only once each
// and only when they can be used: a phone's `7f 80` times (the phone's own,
// unsynced clock) and zero times are left out.
//
// The phone app's tilt warning (all-ff ID, only field 04) carries no identity; it
// is put on the source nearest where it appeared.
#pragma once

#include "valid/qr.hpp"
#include "valid/utc.hpp"
#include "valid/video.hpp"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace valid::qrmon {

struct Source {
    std::string id;                       // device ID, hex
    std::string magic;                    // "GL" or "MB"
    std::optional<qr::Device> device;     // field 03, once seen
    std::optional<std::uint8_t> network;  // field 0a
    std::optional<std::uint32_t> field04; // Phone app: the per-model number
    std::optional<qr::Time> last_time;    // the last field 02 seen
    std::deque<std::int64_t> events;      // usable T values, ns, newest last (last 8)
    double first_seen_s = 0, last_seen_s = 0, tilt_seen_s = -1e9;
    double cx = 0, cy = 0;                // where in the picture, px
    long long codes = 0;

    bool is_phone() const { return magic == "GL"; }
    // Phone app: synced to a time server; generators: their time is taken as is.
    bool time_usable() const;
};

// One cycle event as this input saw it, on UTC: the picture's (VALID
// flash or hand epoch, phone fade centre) and the sound's (VALID gap, phone
// first click), one per channel that measured it.
struct Epoch {
    std::int64_t video_ns = 0;
    std::vector<std::int64_t> audio_ns;
};

// A source's latency over its last few event times (QR Notes part 7,
// "Absolute delay"; commercial generator's manual 8.3.11: latency is video only):
// picture delay = event seen here minus T; the sound's delay likewise, for
// information. Medians over the paired cycles.
struct Timing {
    int n = 0;                                   // of the last `of` event times due, how many were paired
    int of = 0;
    std::optional<double> video_ms, audio_ms;
};

// A source counts as in the picture while its codes keep being read, at least
// one in this long.
inline constexpr double kReadS = 2.0;

// Cycles a latency or a Content reading is taken over.
inline constexpr int kTimingCycles = 5;

// The source's clock, from its codes' clock status bytes (QR Notes part 6):
//   7f 80, or any xx 80     no working clock (the phone app's own unsynced clock;
//                           generator 2 sends 00 80)
//   xx 03                   NTP (the phone app: synced)
//   xx 01                   PTP (generator 1; a guess)
// with xx, when 80 to fe, the clock's error as log2 seconds (the phone app's e6 to
// f2 are 15 ns to 61 us; a guess that fits how it settles after a start).
// 00 means no estimate. Anything else is taken as NTP without an estimate.
utc::Quality source_quality(const Source& s);
// The same, except that our own generator (this machine's QR device ID)
// shares our clock, so it gets our quality exactly rather than what its
// status byte can carry (a power of two).
utc::Quality source_quality(const Source& s, const utc::Quality& ours);

// The "(n/5)" beside a latency (commercial generator's manual 6.2.1): the lower of the
// source's clock score and ours.
int clock_score(const Source& s, const utc::Quality& ours);

struct Options {
    int every_n_frames = 4;               // search one frame in n
    double forget_s = 10;                 // a source unseen this long is dropped
    // Search on a thread of its own, for a live input: push() only copies
    // the frame, and files what an earlier search found. A frame due while
    // a search is still running is left out.
    bool background = false;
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
    // Those of them read within kReadS: after a switch, the new source and not
    // the one it replaced. All of them when none is (codes covered or blurred).
    std::vector<const Source*> current() const;
    // Human-readable changes since the last call ("iPhone17,1 ... in
    // picture", "... tilted", "... gone").
    std::vector<std::pair<double, std::string>> take_events();
    // A cycle event this input measured, on UTC (absent sound: picture only).
    void epoch(std::int64_t video_ns, std::optional<std::int64_t> audio_ns);
    // The source's latency, now_utc_ns being the input's current time on
    // UTC: event times newer than about a cycle are not yet due.
    Timing timing(const Source& s, std::int64_t now_utc_ns) const;
    // The source this input's latency is read from, of the current() ones: the
    // one with a usable time and the most codes, else the one with the most codes.
    const Source* primary() const;
    // This input's recent picture events on UTC, oldest first.
    std::vector<std::int64_t> picture_events() const;
    // {"sources": [...]} for the status line and web model. Latency only
    // with the input on UTC; its "quality" is clock_score() with `ours`.
    std::string json(double now_s, std::optional<std::int64_t> now_utc_ns = std::nullopt,
                     const utc::Quality& ours = {}) const;

private:
    void file(const qr::Message& m, const qr::Found& where, double t_s);
    void file_all(const std::vector<qr::Found>& found, double t_s);
    void search_loop();

    Options opt_;
    std::unique_ptr<qr::Finder> finder_;  // background: the search thread's
    // Background search: the frame is the thread's while busy_; results wait
    // in found_ for the next push().
    std::mutex m_;
    std::condition_variable cv_;
    bool busy_ = false, ready_ = false, quit_ = false;
    std::vector<std::uint8_t> pixels_;
    int width_ = 0, height_ = 0;
    double search_t_ = 0;
    std::vector<qr::Found> found_;
    std::thread thread_;
    long long frames_ = 0;
    double latest_s_ = 0;                 // the last frame's time
    std::map<std::string, Source> sources_;
    std::deque<Epoch> epochs_;
    std::vector<std::pair<double, std::string>> events_;
};

// Content (commercial generator's manual 8.3.8, 8.3.10): the picture timing of `input`
// against the reference input `ref`, ms, + = later than the reference.
// Each of the input's last kTimingCycles picture events is paired with the
// reference's nearest one within half a 4 s cycle (the manual's +-2 s
// range); the median of the differences. The reference against itself is
// 0. When either input carries QR sources, the two must share one (the
// manual matches inputs by the code's source; only current() ones count);
// nullopt otherwise, or with nothing paired. Nothing to do with sound.
std::optional<double> content_ms(const Monitor& input, const Monitor& ref);
// The pairing alone, on event times (ns, any order).
std::optional<double> content_ms(const std::vector<std::int64_t>& input, const std::vector<std::int64_t>& ref);
inline constexpr std::int64_t kContentRangeNs = 2'000'000'000;

// "iPhone17,1 (iOS 27.2.1, app 1.2.16)" / "<generator model> 1.13.2 #4123".
std::string describe(const Source& s);

}  // namespace valid::qrmon
