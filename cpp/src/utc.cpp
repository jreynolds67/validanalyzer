#include "valid/utc.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <memory>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
namespace {
using sock_t = SOCKET;
constexpr sock_t kBad = INVALID_SOCKET;
void close_sock(sock_t s) { closesocket(s); }
struct WsaInit {
    WsaInit() { WSADATA d; WSAStartup(MAKEWORD(2, 2), &d); }
    ~WsaInit() { WSACleanup(); }
};
}  // namespace
#else
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
namespace {
using sock_t = int;
constexpr sock_t kBad = -1;
void close_sock(sock_t s) { ::close(s); }
}  // namespace
#endif

namespace valid::utc {

namespace {

constexpr std::uint64_t kNtpEpoch = 2208988800ull;   // 1900 -> 1970, s

std::uint64_t to_ntp(std::int64_t ns) {
    const auto s = static_cast<std::uint64_t>(ns / 1000000000) + kNtpEpoch;
    const auto frac = static_cast<std::uint64_t>((static_cast<double>(ns % 1000000000) / 1e9) * 4294967296.0);
    return (s << 32) | (frac & 0xffffffffull);
}

double ntp_s(std::uint64_t v) {   // seconds since 1970
    return static_cast<double>(static_cast<std::int64_t>(v >> 32) - static_cast<std::int64_t>(kNtpEpoch)) +
           static_cast<double>(v & 0xffffffffull) / 4294967296.0;
}

std::uint64_t get64(const unsigned char* p) {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
    return v;
}

void put64(unsigned char* p, std::uint64_t v) {
    for (int i = 7; i >= 0; --i, v >>= 8) p[i] = static_cast<unsigned char>(v & 0xff);
}

// A PC's counter drifts by a few ppm against the server: the appliance's by
// 9 to 12. Counted against an older reply, however short its round trip, until the
// rate is learned; then what the rate can still be off by.
constexpr double kDrift = 11e-6, kDriftLearned = 1e-6;
// The rate is learned from the latest replies that settle it to kRateGoal, at
// most kRateReplies (over an hour), and used once it is settled to kRateMax. On
// the appliance's network that takes three minutes. A reply's offset is taken
// to be uncertain by a quarter of its round trip: a constant asymmetry of the
// way there and back does not touch the rate.
constexpr double kRateGoal = 0.25e-6, kRateMax = 1e-6;
constexpr std::size_t kRateReplies = 64;
constexpr double kRateFloorS = 20e-6, kLineSlackS = 0.0002;
constexpr double kRateLimit = 200e-6;      // no working PC's counter is this far off
// More than the two can come apart by the counter's rate and the replies' own
// errors: one of them was stepped. A learned rate can still wander a little,
// with the temperature.
constexpr double kWander = 5e-6, kStepSlackS = 0.0005;
// After a change of server its replies are used once one is as good as the
// one in use, or a round trip is this short, or this many came.
constexpr double kShortTripS = 0.002;
constexpr int kTrustReplies = 4;
constexpr int kFastReplies = 8;

double age_s(const Sample& s, std::int64_t now_ns) { return std::fabs(static_cast<double>(now_ns - s.at_ns)) / 1e9; }
// How far off a reply's offset can be by now.
double error_s(const Sample& s, std::int64_t now_ns, bool rate_known) {
    return s.delay_s / 2 + (rate_known ? kDriftLearned : kDrift) * age_s(s, now_ns);
}
bool stepped(const Sample& was, const Sample& now, std::optional<double> rate) {
    const double age = static_cast<double>(now.at_ns - was.at_ns) / 1e9;
    return std::fabs(now.offset_s - was.offset_s - rate.value_or(0) * age) >
           (now.delay_s + was.delay_s) / 2 + (rate ? kWander : kRateLimit) * std::fabs(age) + kStepSlackS;
}

}  // namespace

namespace {

std::atomic<std::int64_t (*)()> g_os_clock{nullptr};

// A counter nothing corrects. Windows: QueryPerformanceCounter. Elsewhere
// steady_clock can follow the corrections of the system clock's rate, so the
// raw one where there is one.
std::int64_t counter_ns() {
#if defined(CLOCK_MONOTONIC_RAW)
    timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &ts) == 0) return ts.tv_sec * std::int64_t{1'000'000'000} + ts.tv_nsec;
#endif
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

}  // namespace

std::int64_t os_ns() {
    if (const auto f = g_os_clock.load()) return f();
    using namespace std::chrono;
    return duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
}

void set_os_clock(std::int64_t (*now)()) { g_os_clock.store(now); }

std::int64_t system_ns() {
    static const std::int64_t at_first = os_ns() - counter_ns();
    return at_first + counter_ns();
}

Sample query(const std::string& server, double timeout_s) {
#ifdef _WIN32
    static WsaInit wsa;
#endif
    Sample out;
    std::string host = server, port = "123";
    if (const auto c = server.rfind(':'); c != std::string::npos && server.find(':') == c) {
        host = server.substr(0, c);
        port = server.substr(c + 1);
    }
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) {
        out.error = "cannot resolve " + host;
        return out;
    }
    const sock_t s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s == kBad) {
        freeaddrinfo(res);
        out.error = "no socket";
        return out;
    }
    unsigned char pkt[48] = {};
    pkt[0] = 0x23;   // LI 0, version 4, client
    const std::int64_t t1 = system_ns();
    const std::uint64_t t1n = to_ntp(t1);
    put64(pkt + 40, t1n);
    const bool sent = sendto(s, reinterpret_cast<const char*>(pkt), sizeof pkt, 0, res->ai_addr,
                             static_cast<int>(res->ai_addrlen)) == static_cast<int>(sizeof pkt);
    freeaddrinfo(res);
    if (!sent) {
        close_sock(s);
        out.error = "send failed";
        return out;
    }
    const std::int64_t deadline = t1 + static_cast<std::int64_t>(timeout_s * 1e9);
    unsigned char rep[68];
    for (;;) {
        const std::int64_t left = deadline - system_ns();
        if (left <= 0) {
            close_sock(s);
            out.error = "no reply from " + server;
            return out;
        }
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(s, &fds);
        timeval tv{static_cast<decltype(tv.tv_sec)>(left / 1000000000),
                   static_cast<decltype(tv.tv_usec)>((left % 1000000000) / 1000)};
        if (select(static_cast<int>(s) + 1, &fds, nullptr, nullptr, &tv) <= 0) continue;
        const auto n = recv(s, reinterpret_cast<char*>(rep), sizeof rep, 0);
        const std::int64_t t4 = system_ns();
        if (n < 48) continue;
        if (get64(rep + 24) != t1n) continue;   // not the reply to this request
        const int mode = rep[0] & 7, li = rep[0] >> 6;
        out.stratum = rep[1];
        if (mode != 4 || li == 3 || out.stratum == 0 || out.stratum > 15) {
            close_sock(s);
            out.error = server + " is not synchronised";
            return out;
        }
        const double a = ntp_s(t1n), b = ntp_s(get64(rep + 32)), c = ntp_s(get64(rep + 40));
        const double d = a + static_cast<double>(t4 - t1) / 1e9;
        out.offset_s = ((b - a) + (c - d)) / 2;
        out.delay_s = (d - a) - (c - b);
        out.at_ns = t4;
        out.ok = true;
        close_sock(s);
        return out;
    }
}

Clock::Clock(ClockConfig cfg) : cfg_(std::move(cfg)) {
    status_.server = cfg_.ntp_server;
    status_.primary = cfg_.ntp_server;
    status_.fallback = cfg_.fallback_server;
    thread_ = std::thread([this] { run(); });
}

void Clock::set_servers(const std::string& primary, const std::string& fallback) {
    {
        std::lock_guard lk(mu_);
        cfg_.ntp_server = primary;
        cfg_.fallback_server = fallback;
        ++generation_;
        history_.clear();
        replies_.clear();
        primary_fails_ = 0;
        // The current correction stays until the new servers answer, so
        // the time doesn't jump back to the system clock meanwhile.
        const double delay = status_.delay_ms;
        status_ = Status{};
        status_.delay_ms = delay;
        status_.server = primary;
        status_.primary = primary;
        status_.fallback = fallback;
        if (primary.empty()) {
            used_.reset();
            trend_.clear();
            rate_known_ = false;
            Map m = map();
            const std::int64_t now = system_ns();
            m.gained_ns = m.paced(now) - now;
            m.since_ns = now;
            m.rate = 0;
            set_map(m);
            follow_os();
        }
    }
    cv_.notify_all();
}

Clock::~Clock() {
    {
        std::lock_guard lk(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

std::int64_t Clock::Map::paced(std::int64_t system) const {
    return system + gained_ns + std::llround(rate * static_cast<double>(system - since_ns));
}

Clock::Map Clock::map() const {
    for (;;) {
        const auto seq = map_seq_.load();
        Map m;
        m.since_ns = map_since_.load();
        m.gained_ns = map_gained_.load();
        m.offset_ns = map_offset_.load();
        m.rate = map_rate_.load();
        if (seq % 2 == 0 && map_seq_.load() == seq) return m;
    }
}

void Clock::set_map(const Map& m) {
    ++map_seq_;
    map_since_ = m.since_ns;
    map_gained_ = m.gained_ns;
    map_offset_ = m.offset_ns;
    map_rate_ = m.rate;
    ++map_seq_;
}

std::int64_t Clock::paced_ns(std::int64_t system) const { return map().paced(system); }

std::int64_t Clock::to_utc(std::int64_t system) const {
    const Map m = map();
    return m.paced(system) + m.offset_ns;
}

std::int64_t Clock::now_ns() const { return to_utc(system_ns()); }

void Clock::follow_os() {
    if (used_) return;
    Map m = map();
    const std::int64_t os = os_ns();
    m.offset_ns = os - m.paced(system_ns());
    set_map(m);
}

// The slope of the replies' offsets, by least squares.
void Clock::learn_rate() {
    double sw = 0, st = 0, so = 0, stt = 0, sto = 0, error = 1, slope = 0;
    const std::int64_t t0 = trend_.back().at_ns;
    std::size_t n = 0;
    for (auto it = trend_.rbegin(); it != trend_.rend() && error > kRateGoal; ++it) {
        const double t = static_cast<double>(it->at_ns - t0) / 1e9, o = it->offset_s - trend_.back().offset_s;
        const double sigma = kRateFloorS + it->delay_s / 4, w = 1 / (sigma * sigma);
        sw += w;
        st += w * t;
        so += w * o;
        stt += w * t * t;
        sto += w * t * o;
        const double spread = stt - st * st / sw;
        if (++n < 3 || spread <= 0) continue;
        error = 1 / std::sqrt(spread);
        slope = (sto - st * so / sw) / spread;
    }
    while (trend_.size() > n) trend_.pop_front();
    if (error > kRateMax || std::fabs(slope) > kRateLimit) return;
    // They must lie on one line: a small step among them is not a rate.
    const double level = (so - slope * st) / sw;
    for (const Sample& s : trend_) {
        const double t = static_cast<double>(s.at_ns - t0) / 1e9;
        if (std::fabs(s.offset_s - trend_.back().offset_s - level - slope * t) <= s.delay_s / 2 + kLineSlackS) continue;
        trend_.erase(trend_.begin(), trend_.end() - 1);
        return;
    }
    // From the latest reply on: what was paced before stays as it was.
    Map m = map();
    m.gained_ns = m.paced(t0) - t0;
    m.since_ns = t0;
    m.rate = slope;
    set_map(m);
    rate_known_ = true;
}

Status Clock::status() const {
    std::lock_guard lk(mu_);
    Status s = status_;
    s.synced = s.checked_ns != 0 && system_ns() - s.checked_ns < static_cast<std::int64_t>(4 * cfg_.interval_s * 1e9) &&
               history_.count(s.server) && !history_.at(s.server).empty();
    const std::int64_t now = system_ns();
    s.offset_ms = static_cast<double>(to_utc(now) - now) / 1e6;
    s.os_offset_ms = static_cast<double>(now_ns() - os_ns()) / 1e6;
    if (rate_known_) s.counter_ppm = -1e6 * map().rate;
    if (used_) s.age_error_ms = 1e3 * (rate_known_ ? kDriftLearned : kDrift) * age_s(*used_, now);
    return s;
}

void Clock::feed(const Sample& s) {
    std::lock_guard lk(mu_);
    feed_from(s, status_.server);
}

void Clock::feed_from(const Sample& s, const std::string& server) {
    // Each server keeps its own samples.
    if (s.ok && server != status_.server) status_.server = server;
    status_.on_fallback = s.ok && !status_.primary.empty() && server != status_.primary;
    if (!s.ok) {
        status_.error = s.error;
        return;
    }
    status_.error.clear();
    if (s.delay_s * 1000 > cfg_.max_delay_ms) {
        status_.error = "round trip too long";
        return;
    }
    auto& recent = history_[server];
    // A step: what came before is void. The rate goes on, but as one to be
    // learned again, so that a wrong one can't keep calling every reply a step.
    if (server != trend_server_) trend_.clear();
    std::optional<double> rate = rate_known_ ? std::optional(map().rate) : std::nullopt;
    if (!trend_.empty() && stepped(trend_.back(), s, rate)) {
        trend_.clear();
        rate_known_ = false;
    }
    std::erase_if(recent, [&](const Sample& r) { return stepped(r, s, rate); });
    recent.push_back(s);
    // The counter's rate holds against any server, so what is learned stays
    // until this one has taught it too.
    trend_server_ = server;
    trend_.push_back(s);
    while (trend_.size() > kRateReplies) trend_.pop_front();
    while (recent.size() > 8) recent.pop_front();
    ++replies_[server];
    status_.checked_ns = s.at_ns;
    // The shortest round trip has the least room for asymmetry; an old one
    // leaves room for drift instead.
    const auto best = *std::min_element(recent.begin(), recent.end(), [&](const Sample& x, const Sample& y) {
        return error_s(x, s.at_ns, rate_known_) < error_s(y, s.at_ns, rate_known_);
    });
    // A new server's first replies can be far worse than what is in use.
    if (used_ && !stepped(*used_, s, rate) && replies_[server] < kTrustReplies && best.delay_s > kShortTripS &&
        error_s(best, s.at_ns, rate_known_) > error_s(*used_, s.at_ns, rate_known_))
        return;
    used_ = best;
    learn_rate();
    // `best` was right when it came; from there on the counter's rate counts.
    Map m = map();
    m.offset_ns = best.at_ns + static_cast<std::int64_t>(std::llround(best.offset_s * 1e9)) - m.paced(best.at_ns);
    set_map(m);
    status_.delay_ms = best.delay_s * 1000;
    status_.stratum = best.stratum;
}

void Clock::run() {
    std::unique_lock lk(mu_);
    while (!stop_) {
        const unsigned long gen = generation_;
        const std::string primary = cfg_.ntp_server, fallback = cfg_.fallback_server;
        const double timeout = cfg_.timeout_s;
        if (primary.empty()) {   // NTP off: until set_servers()
            follow_os();
            cv_.wait_for(lk, std::chrono::seconds(10), [&] { return stop_ || generation_ != gen; });
            continue;
        }
        const int fails_before = primary_fails_;
        const bool ever_synced = status_.checked_ns != 0;
        lk.unlock();
        // The primary every time; the fallback only when it fails.
        Sample s = query(primary, timeout);
        std::string used = primary;
        const int fails = s.ok ? 0 : fails_before + 1;
        // The fallback only once the primary has missed 3 replies in a row
        // (or before any sync): one dropped UDP reply is no reason to move.
        if (!s.ok && !fallback.empty() && (fails >= 3 || !ever_synced)) {
            Sample f = query(fallback, timeout);
            if (f.ok) {
                s = f;
                used = fallback;
            } else {
                s.error = primary + ": " + s.error + "; " + fallback + ": " + f.error;
            }
        }
        lk.lock();
        if (generation_ != gen) continue;   // servers changed meanwhile: ask the new ones
        primary_fails_ = fails;
        feed_from(s, used);
        follow_os();   // until the first reply
        // Every 5 s (NIST refuses clients asking more often than every 4 s)
        // until 8 good replies are in, so the shortest round trip among them
        // (the one used, and what the clock quality is scored on) is found
        // within a minute of a start or a server change; then every interval.
        const double wait = replies_[used] >= kFastReplies ? cfg_.interval_s : std::min(5.0, cfg_.interval_s);
        cv_.wait_for(lk, std::chrono::duration<double>(wait), [&] { return stop_ || generation_ != gen; });
    }
}

namespace {
std::mutex g_clock_mu;
std::unique_ptr<Clock> g_clock;
}  // namespace

Clock& process_clock() {
    std::lock_guard lk(g_clock_mu);
    if (!g_clock) g_clock = std::make_unique<Clock>(ClockConfig{});
    return *g_clock;
}

void start_process_clock(const ClockConfig& cfg) {
    std::lock_guard lk(g_clock_mu);
    g_clock = std::make_unique<Clock>(cfg);
}

void Timeline::observe(double t_s, std::int64_t utc_ns) {
    const Pt p{t_s, utc_ns - static_cast<std::int64_t>(std::llround(t_s * 1e9))};
    // A timeline that steps back (a looped file, a restart) starts again.
    if (!pts_.empty() && t_s < pts_.back().t_s) pts_.clear();
    while (!pts_.empty() && pts_.back().lag_ns >= p.lag_ns) pts_.pop_back();
    pts_.push_back(p);
    while (pts_.front().t_s < t_s - window_s_) pts_.pop_front();
}

std::optional<std::int64_t> Timeline::to_utc(double t_s) const {
    if (pts_.empty()) return std::nullopt;
    return static_cast<std::int64_t>(std::llround(t_s * 1e9)) + pts_.front().lag_ns;
}


int score(const Quality& q) {
    if (q.kind == Quality::Kind::None) return 0;
    int s = q.kind == Quality::Kind::Ptp ? 5 : 4;
    if (q.error_s) {
        const double e = std::fabs(*q.error_s);
        s = std::min(s, e <= 1e-4 ? 5 : e <= 1e-3 ? 4 : e <= 5e-3 ? 3 : e <= 20e-3 ? 2 : e <= 0.1 ? 1 : 0);
    }
    return s;
}

Quality quality(const Status& ntp, const std::optional<PtpLock>& ptp) {
    Quality q;
    if (ptp && ptp->locked) {
        q.kind = Quality::Kind::Ptp;
        if (ptp->margin_ns) q.error_s = *ptp->margin_ns * 1e-9;
    } else if (!ntp.server.empty() && ntp.synced) {
        q.kind = Quality::Kind::Ntp;
        q.error_s = (0.5 * ntp.delay_ms + ntp.age_error_ms) * 1e-3;
    }
    return q;
}

namespace {
// 90 kHz ticks of a time in ns, floor.
std::int64_t ticks_of(std::int64_t ns) {
    const std::int64_t s = ns >= 0 ? ns / 1'000'000'000 : -((-ns + 999'999'999) / 1'000'000'000);
    const std::int64_t r = ns - s * 1'000'000'000;   // 0 .. 1e9-1
    return s * 90'000 + r * 9 / 100'000;
}
}  // namespace

std::uint32_t utc_ns_to_rtp90k(std::int64_t utc_ns) {
    return static_cast<std::uint32_t>(static_cast<std::uint64_t>(ticks_of(utc_ns + kTaiMinusUtcNs)));
}

std::int64_t rtp90k_to_utc_ns(std::uint32_t rtp, std::int64_t coarse_utc_ns) {
    const std::int64_t coarse = ticks_of(coarse_utc_ns + kTaiMinusUtcNs);
    const auto d = static_cast<std::int32_t>(rtp - static_cast<std::uint32_t>(static_cast<std::uint64_t>(coarse)));
    const std::int64_t full = coarse + d;   // the tick count nearest the coarse time
    // Ticks to ns (exact for whole seconds, rounded within one).
    const std::int64_t s = full >= 0 ? full / 90'000 : -((-full + 89'999) / 90'000);
    const std::int64_t r = full - s * 90'000;
    return s * 1'000'000'000 + (r * 100'000 + 4) / 9 - kTaiMinusUtcNs;
}

}  // namespace valid::utc
