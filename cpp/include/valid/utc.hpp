// Wall-clock time for absolute latency (QR Notes.md part 7).
//
// A Glass phone or a MatchBox generator stamps each cycle event with T, in
// UTC from its own NTP or PTP clock. To turn T into a delay the analyzer
// needs the UTC time each frame and audio sample arrived, so it needs a
// clock it trusts and a way to put each source's timeline on it.
//
//   Clock     system time corrected by NTP. A background thread asks a time
//             server (SNTP, RFC 4330) every interval, keeps the best of the
//             recent replies (the one with the shortest round trip) and
//             applies its offset, as Glass does with its own clock. Its
//             status says whether the time is good enough for latency.
//   Timeline  maps a source's own seconds (DeckLink stream time, the
//             generator's frame count) onto UTC, from when units arrive:
//             a unit can never arrive before it happened, so the smallest
//             arrival-minus-timestamp over a recent window is the mapping.
//
// The generator and the reader of one `valid` share one Clock, so a
// loopback through the box measures zero whatever the clock's error; the
// error matters only against another box or a phone.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace valid::utc {

// System time, ns since 1970 UTC.
std::int64_t system_ns();

// One SNTP exchange.
struct Sample {
    bool ok = false;
    std::string error;       // why not, when !ok
    double offset_s = 0;     // server minus local
    double delay_s = 0;      // round trip, less the server's own time
    int stratum = 0;         // 1 = the server has a reference clock
    std::int64_t at_ns = 0;  // local system time of the exchange
};

// Asks `server` ("time.apple.com", "127.0.0.1:12345") once. Blocks for at
// most timeout_s.
Sample query(const std::string& server, double timeout_s = 1.0);

struct Status {
    std::string server;          // empty = NTP off, system time as it is
    bool synced = false;         // a good reply within the last 4 intervals
    double offset_ms = 0;        // correction being applied
    double delay_ms = 0;         // round trip of the reply it came from
    int stratum = 0;
    std::int64_t checked_ns = 0; // last reply, 0 = none yet
    std::string error;           // last failure, empty if the last query worked
};

struct ClockConfig {
    std::string ntp_server;      // empty = NTP off
    double interval_s = 64;      // between queries (faster until the first reply)
    double timeout_s = 1.0;
    double max_delay_ms = 250;   // replies with a longer round trip are not used
};

class Clock {
public:
    explicit Clock(ClockConfig cfg);
    ~Clock();
    Clock(const Clock&) = delete;
    Clock& operator=(const Clock&) = delete;

    // Corrected UTC, ns since 1970.
    std::int64_t now_ns() const;
    // The correction now_ns() applies to system time.
    std::int64_t offset_ns() const { return offset_ns_.load(std::memory_order_relaxed); }
    Status status() const;
    // For tests: apply a sample as if it had come from the server.
    void feed(const Sample& s);

private:
    void run();

    ClockConfig cfg_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::deque<Sample> recent_;   // last 8 good samples
    Status status_;
    std::atomic<std::int64_t> offset_ns_{0};
    std::thread thread_;
};

// The one Clock of the process, shared by the reader and the generator so a
// loopback measures against itself. NTP off until start_process_clock().
Clock& process_clock();
// Replaces the process clock (call once at startup, before anything reads it).
void start_process_clock(const ClockConfig& cfg);

// A source's seconds onto UTC.
class Timeline {
public:
    explicit Timeline(double window_s = 10.0) : window_s_(window_s) {}
    // A unit stamped t_s (source seconds) arrived at utc_ns.
    void observe(double t_s, std::int64_t utc_ns);
    // UTC of source time t_s; nullopt before the first observe.
    std::optional<std::int64_t> to_utc(double t_s) const;
    void reset() { pts_.clear(); }

private:
    struct Pt {
        double t_s;
        std::int64_t lag_ns;   // utc - t_s
    };
    double window_s_;
    std::deque<Pt> pts_;       // increasing t_s, increasing lag (monotonic deque of minima)
};

}  // namespace valid::utc
