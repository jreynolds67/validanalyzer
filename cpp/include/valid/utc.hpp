// Wall-clock time for absolute latency (QR Notes.md part 7).
//
// A Glass phone or a MatchBox generator stamps each cycle event with T, in
// UTC from its own NTP or PTP clock. To turn T into a delay the analyzer
// needs the UTC time each frame and audio sample arrived, so it needs a
// clock it trusts and a way to put each source's timeline on it.
//
//   Clock     this machine's steady counter put on UTC by NTP. A background
//             thread asks a time server (SNTP, RFC 4330) every interval, keeps
//             the best of the recent replies (the one with the shortest round
//             trip) and applies its offset, as Glass does with its own clock.
//             From all of them it learns how fast the counter runs, so that
//             the time holds between replies too. Its status says whether the
//             time is good enough for latency.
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
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace valid::utc {

// This machine's time, ns since 1970: the operating system's clock as it was
// at the first call, and from there the steady counter. It is not the system
// clock: Windows and ntpd correct that one by running it up to 500 ppm fast or
// slow, for hours after a start. Times taken seconds apart, as Latency needs,
// then do not fit: at 70 ppm our own output read about 0.5 ms below 0 on the
// card (docs/FINDINGS.md 6.24). Clock's correction takes this to UTC.
std::int64_t system_ns();
// The operating system's clock itself.
std::int64_t os_ns();
// For tests: another clock in place of the operating system's; nullptr = back.
void set_os_clock(std::int64_t (*now)());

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
    std::string server;          // the server in use; empty = NTP off, the operating system's time
    std::string primary, fallback;   // as configured
    bool on_fallback = false;    // the primary failed its last query; the fallback answered
    bool synced = false;         // a good reply within the last 4 intervals
    double offset_ms = 0;        // correction being applied to system_ns(), now
    std::optional<double> counter_ppm;   // how fast this machine's counter runs against the server, once learned
    double os_offset_ms = 0;     // how far the operating system's clock is behind UTC now
    double delay_ms = 0;         // round trip of the reply it came from
    int stratum = 0;
    std::int64_t checked_ns = 0; // last reply, 0 = none yet
    double age_error_ms = 0;     // what the PC's clock can have drifted since the reply in use
    std::string error;           // last failure, empty if the last query worked
};

// The default time servers (Jack, Dec 16): NIST, then Google.
inline constexpr const char* kDefaultNtpServer = "time.nist.gov";
inline constexpr const char* kDefaultNtpFallback = "time.google.com";

struct ClockConfig {
    std::string ntp_server;      // the primary; empty = NTP off
    std::string fallback_server; // asked when the primary fails; empty = none
    double interval_s = 64;      // between queries (every 5 s until 8 replies are in)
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
    // UTC of a time taken with system_ns() lately.
    std::int64_t to_utc(std::int64_t system) const;
    // That time at the pace of UTC: without the counter's own rate, once it is
    // known, and never with a jump. It is not UTC yet: add offset_ns(), which
    // is constant between replies. For times that are compared over seconds
    // (Timeline), where a new correction must hold at once for all of them.
    std::int64_t paced_ns(std::int64_t system) const;
    std::int64_t offset_ns() const { return map().offset_ns; }
    Status status() const;
    // For tests: apply a sample as if it had come from the server.
    void feed(const Sample& s);
    // Changes the servers while running (the web UI's Settings). The
    // samples so far are dropped and the primary is asked at once.
    void set_servers(const std::string& primary, const std::string& fallback);

private:
    void run();
    void follow_os();   // mu_ held: no reply to go by, so the operating system's time
    void feed_from(const Sample& s, const std::string& server);   // mu_ held
    void learn_rate();   // mu_ held

    // system_ns() to UTC: paced = system + gained + rate * (system - since),
    // UTC = paced + offset.
    struct Map {
        std::int64_t since_ns = 0, gained_ns = 0, offset_ns = 0;
        double rate = 0;
        std::int64_t paced(std::int64_t system) const;
    };
    // The output's thread asks while it has a picture to send: it never waits.
    Map map() const;
    void set_map(const Map& m);   // mu_ held

    ClockConfig cfg_;
    unsigned long generation_ = 0;   // set_servers() count
    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    // Last 8 good samples of each server, kept across switches so a dropped
    // reply doesn't throw away the best round trip found so far. Without
    // those from before a step of this machine's clock.
    std::map<std::string, std::deque<Sample>> history_;
    std::map<std::string, int> replies_;   // good ones since set_servers()
    std::optional<Sample> used_;           // the reply the correction is from
    std::deque<Sample> trend_;             // replies of trend_server_ the rate is learned from
    std::string trend_server_;
    bool rate_known_ = false;
    int primary_fails_ = 0;       // in a row
    Status status_;
    std::atomic<std::uint64_t> map_seq_{0};   // odd: being written
    std::atomic<std::int64_t> map_since_{0}, map_gained_{0}, map_offset_{0};
    std::atomic<double> map_rate_{0};
    std::thread thread_;
};

// How good a clock's time is, for the "(n/5)" beside a latency (the
// MatchBox manual, 6.2.1 and 8.3.11: "the confidence in the results based
// on the clock source accuracies, with 5/5 being the best"; 0/5 when the
// analyser has no working clock). A latency is only as good as the worse
// of the two clocks, the source's and ours, so the shown score is the
// lower of the two.
struct Quality {
    enum class Kind { None, Ntp, Ptp };
    Kind kind = Kind::None;
    std::optional<double> error_s;   // the clock's own error estimate, if it gives one
};
// 0-5. By error: <=0.1 ms 5, <=1 ms 4, <=5 ms 3, <=20 ms 2, <=100 ms 1,
// else 0. NTP is at most 4 (PTP at both ends is the manual's best case);
// without an error estimate NTP scores 4 and PTP 5. None is 0.
int score(const Quality& q);

// A PTP lock as a card reports it (ST 2110): locked, and the margin of
// error of its PLL if known.
struct PtpLock {
    bool locked = false;
    std::optional<double> margin_ns;
};
// Our own clock's quality: PTP when the card is locked, else NTP while
// synced (error = half the round trip of the reply in use, and the drift since
// it came), else None. The service passes NTP only: the DeckLink IP HD Optical
// locks to PTP but gives no PTP time stamps, so nothing here is timed by it
// (docs/FINDINGS.md 6.11).
Quality quality(const Status& ntp, const std::optional<PtpLock>& ptp = std::nullopt);

// ST 2110 RTP timestamps (SMPTE 2059-1): a 32-bit count of 90 kHz ticks of
// PTP time (TAI since 1970), rolling over every ~13.3 h. Unwraps one onto
// the full time line using a coarse UTC within a few hours of it, and
// returns that instant in UTC ns. TAI - UTC is 37 s (since 2017).
inline constexpr std::int64_t kTaiMinusUtcNs = 37'000'000'000;
std::int64_t rtp90k_to_utc_ns(std::uint32_t rtp, std::int64_t coarse_utc_ns);
// The inverse, for tests and a mock card.
std::uint32_t utc_ns_to_rtp90k(std::int64_t utc_ns);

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
