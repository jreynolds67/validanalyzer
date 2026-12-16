#include "valid/utc.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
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

}  // namespace

std::int64_t system_ns() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
}

std::string check_server(const std::string& server) {
    if (server.empty()) return "empty server name";
    if (server.size() > 255) return "server name too long";
    std::string host = server;
    if (const auto c = server.find(':'); c != std::string::npos) {
        host = server.substr(0, c);
        const std::string port = server.substr(c + 1);
        if (port.empty() || port.size() > 5 || port.find_first_not_of("0123456789") != std::string::npos ||
            std::stoi(port) < 1 || std::stoi(port) > 65535)
            return "bad port in \"" + server + "\" (want host or host:port, port 1-65535)";
    }
    if (host.empty() || host.front() == '-' || host.front() == '.' || host.back() == '-' ||
        host.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != std::string::npos ||
        host.find("..") != std::string::npos)
        return "\"" + server + "\" is not a host name or IPv4 address";
    return {};
}

Sample query(const std::string& server, double timeout_s) {
#ifdef _WIN32
    static WsaInit wsa;
#endif
    Sample out;
    out.server = server;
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
    if (!cfg_.servers.empty()) thread_ = std::thread([this] { run(); });
}

Clock::~Clock() {
    {
        std::lock_guard lk(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

std::int64_t Clock::now_ns() const { return system_ns() + offset_ns_.load(std::memory_order_relaxed); }

Status Clock::status() const {
    std::lock_guard lk(mu_);
    Status s = status_;
    s.servers = cfg_.servers;
    s.server = cfg_.servers.empty() ? std::string() : !answered_.empty() ? answered_ : cfg_.servers.front();
    s.synced = s.checked_ns != 0 && system_ns() - s.checked_ns < static_cast<std::int64_t>(4 * cfg_.interval_s * 1e9) &&
               !recent_.empty();
    return s;
}

void Clock::feed(const Sample& s) {
    std::lock_guard lk(mu_);
    if (!s.ok) {
        status_.error = s.error;
        return;
    }
    status_.error.clear();
    if (s.delay_s * 1000 > cfg_.max_delay_ms) {
        status_.error = "round trip too long";
        return;
    }
    // Another server is another clock: its samples start a new best-of.
    if (!s.server.empty() && s.server != answered_) {
        recent_.clear();
        answered_ = s.server;
    }
    recent_.push_back(s);
    while (recent_.size() > 8) recent_.pop_front();
    // The shortest round trip has the least room for asymmetry.
    const auto best = *std::min_element(recent_.begin(), recent_.end(),
                                        [](const Sample& x, const Sample& y) { return x.delay_s < y.delay_s; });
    offset_ns_.store(static_cast<std::int64_t>(std::llround(best.offset_s * 1e9)), std::memory_order_relaxed);
    status_.offset_ms = best.offset_s * 1000;
    status_.delay_ms = best.delay_s * 1000;
    status_.stratum = best.stratum;
    status_.checked_ns = s.at_ns;
}

void Clock::set_servers(std::vector<std::string> servers) {
    {
        std::lock_guard lk(mu_);
        cfg_.servers = std::move(servers);
        ++generation_;
        status_.error.clear();
        if (cfg_.servers.empty()) {
            recent_.clear();
            answered_.clear();
            status_ = Status{};
            offset_ns_.store(0, std::memory_order_relaxed);
        }
        if (!thread_.joinable() && !cfg_.servers.empty()) thread_ = std::thread([this] { run(); });
    }
    cv_.notify_all();
}

std::vector<std::string> Clock::servers() const {
    std::lock_guard lk(mu_);
    return cfg_.servers;
}

void Clock::run() {
    std::unique_lock lk(mu_);
    while (!stop_) {
        const auto list = cfg_.servers;
        const auto gen = generation_;
        if (list.empty()) {  // NTP off: wait for a list
            cv_.wait(lk, [&] { return stop_ || generation_ != gen; });
            continue;
        }
        lk.unlock();
        // Primary first; a fallback only while the ones before it fail.
        Sample got;
        std::string errors;
        for (const auto& srv : list) {
            got = query(srv, cfg_.timeout_s);
            if (got.ok) break;
            if (!errors.empty()) errors += "; ";
            errors += list.size() > 1 && got.error.find(srv) == std::string::npos ? srv + ": " + got.error : got.error;
        }
        if (!got.ok) got.error = errors;
        lk.lock();
        if (stop_) break;
        if (generation_ != gen) continue;  // the list changed meanwhile: ask the new one now
        lk.unlock();
        feed(got);
        lk.lock();
        // Every 4 s until the first good reply, then every interval.
        const double wait = status_.checked_ns ? cfg_.interval_s : std::min(4.0, cfg_.interval_s);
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

}  // namespace valid::utc
