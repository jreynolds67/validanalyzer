// Wall-clock time for absolute latency (valid/utc.hpp).
//
//   - an SNTP query against a local fake server that runs 250 ms ahead
//     reads +250 ms, and rejects a reply to someone else's request and an
//     unsynchronised server
//   - Clock applies the offset of the shortest round trip, and reports not
//     synced before any reply
//   - Clock falls back to the next server while the primary is silent,
//     takes a new list at once (primary first again), and turns NTP off
//     with an empty list; server names are checked
//   - Timeline recovers a source's mapping onto UTC from arrivals that are
//     late by random amounts, follows a drifting source, and starts again
//     when the source's time steps back
#include "valid/utc.hpp"

#include <atomic>
#include <chrono>
#include <vector>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <thread>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using sock_t = SOCKET;
static void close_sock(sock_t s) { closesocket(s); }
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using sock_t = int;
static void close_sock(sock_t s) { ::close(s); }
#endif

using namespace valid;

namespace {

int failures = 0;
void expect(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}

void put64(unsigned char* p, std::uint64_t v) {
    for (int i = 7; i >= 0; --i, v >>= 8) p[i] = static_cast<unsigned char>(v & 0xff);
}
std::uint64_t ntp_of(std::int64_t ns) {
    const auto s = static_cast<std::uint64_t>(ns / 1000000000) + 2208988800ull;
    return (s << 32) | static_cast<std::uint64_t>((ns % 1000000000) / 1e9 * 4294967296.0);
}

// Answers one request: ahead_s fast, with `stratum`; `wrong_origin` echoes
// a different originate timestamp.
struct FakeServer {
    sock_t s;
    int port = 0;
    std::thread th;
    FakeServer(double ahead_s, int stratum, bool wrong_origin) {
        s = socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a);
        socklen_t len = sizeof a;
        getsockname(s, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
        th = std::thread([=, this] {
            unsigned char req[48], rep[48] = {};
            sockaddr_in from{};
            socklen_t fl = sizeof from;
            if (recvfrom(s, reinterpret_cast<char*>(req), sizeof req, 0, reinterpret_cast<sockaddr*>(&from), &fl) < 48) return;
            const auto now = utc::system_ns() + static_cast<std::int64_t>(ahead_s * 1e9);
            rep[0] = 0x24;   // version 4, server
            rep[1] = static_cast<unsigned char>(stratum);
            std::memcpy(rep + 24, req + 40, 8);
            if (wrong_origin) rep[31] ^= 1;
            put64(rep + 32, ntp_of(now));
            put64(rep + 40, ntp_of(now + 20000));   // 20 us in the server
            sendto(s, reinterpret_cast<const char*>(rep), sizeof rep, 0, reinterpret_cast<sockaddr*>(&from), fl);
        });
    }
    ~FakeServer() {
        th.join();
        close_sock(s);
    }
    std::string addr() const { return "127.0.0.1:" + std::to_string(port); }
};

void test_query() {
    std::printf("SNTP query\n");
    {
        FakeServer srv(0.25, 1, false);
        const auto r = utc::query(srv.addr(), 1.0);
        // SNTP is good to half the round trip: a busy machine (CI) can wake
        // the fake server late, which puts the error on one leg only.
        expect(r.ok && std::abs(r.offset_s - 0.25) <= r.delay_s / 2 + 0.002 && r.delay_s >= 0 && r.delay_s < 0.2 &&
                   r.stratum == 1,
               "a server 250 ms ahead reads +" + std::to_string(r.offset_s * 1000) + " ms (round trip " +
                   std::to_string(r.delay_s * 1000) + " ms)");
    }
    {
        FakeServer srv(0, 1, true);
        const auto r = utc::query(srv.addr(), 0.3);
        expect(!r.ok, "a reply to another request is ignored (" + r.error + ")");
    }
    {
        FakeServer srv(0, 0, false);
        const auto r = utc::query(srv.addr(), 0.5);
        expect(!r.ok, "an unsynchronised server is refused (" + r.error + ")");
    }
    expect(!utc::query("no-such-host.invalid", 0.3).ok, "an unknown host fails");
}

void test_clock() {
    std::printf("Clock\n");
    utc::Clock c({});
    expect(!c.status().synced && std::abs(c.now_ns() - utc::system_ns()) < 5000000, "NTP off: system time, not synced");
    auto sample = [](double off, double delay) {
        utc::Sample s;
        s.ok = true;
        s.offset_s = off;
        s.delay_s = delay;
        s.stratum = 2;
        s.at_ns = utc::system_ns();
        return s;
    };
    c.feed(sample(0.030, 0.040));
    c.feed(sample(0.012, 0.008));   // shortest round trip wins
    c.feed(sample(0.050, 0.090));
    const auto st = c.status();
    expect(st.synced && std::abs(st.offset_ms - 12) < 1e-9 && std::abs(st.delay_ms - 8) < 1e-9, "offset from the shortest round trip");
    expect(std::abs((c.now_ns() - utc::system_ns()) - 12000000) < 2000000, "now() is corrected by +12 ms");
    c.feed(sample(0.5, 0.6));
    expect(std::abs(c.status().offset_ms - 12) < 1e-9 && !c.status().error.empty(), "a 600 ms round trip is not used");
}

// Takes requests and never answers: a primary that is down.
struct SilentServer {
    sock_t s;
    int port = 0;
    SilentServer() {
        s = socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a);
        socklen_t len = sizeof a;
        getsockname(s, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
    }
    ~SilentServer() { close_sock(s); }
    std::string addr() const { return "127.0.0.1:" + std::to_string(port); }
};

template <class F>
bool wait_for(F ok, double seconds) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (std::chrono::steady_clock::now() < end) {
        if (ok()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return ok();
}

void test_fallback() {
    std::printf("Clock: primary and fallback servers\n");
    expect(utc::default_servers() == std::vector<std::string>{"time.nist.gov", "time.google.com"},
           "defaults: NIST first, then Google");
    expect(utc::check_server("time.nist.gov").empty() && utc::check_server("10.0.0.5:123").empty() &&
               utc::check_server("ntp1.plant-net.local").empty(),
           "host names, IPv4 and host:port accepted");
    expect(!utc::check_server("").empty() && !utc::check_server("a b").empty() && !utc::check_server("x:0").empty() &&
               !utc::check_server("x:99999").empty() && !utc::check_server("-x").empty() &&
               !utc::check_server("http://time.nist.gov").empty() && !utc::check_server("a..b").empty(),
           "bad names refused (space, scheme, port 0 or > 65535, leading -, empty label)");

    SilentServer down;
    FakeServer fallback(0.25, 1, false);
    FakeServer back(-0.1, 1, false);
    utc::ClockConfig cfg;
    cfg.servers = {down.addr(), fallback.addr()};
    cfg.timeout_s = 0.3;
    cfg.interval_s = 3600;   // only set_servers() makes it ask again
    utc::Clock c(cfg);
    expect(c.status().server == down.addr() && c.status().servers == cfg.servers, "before any reply: the primary is shown");
    expect(wait_for([&] { return c.status().synced; }, 5), "synced through the fallback while the primary is silent");
    auto st = c.status();
    expect(st.server == fallback.addr() && std::abs(st.offset_ms - 250) <= st.delay_ms / 2 + 2,
           "in use: the fallback, offset " + std::to_string(st.offset_ms) + " ms");

    // A new list from the web UI: its primary answers at once.
    c.set_servers({back.addr(), fallback.addr()});
    expect(wait_for([&] { return c.status().server == back.addr(); }, 5), "a new list is asked at once, primary first");
    st = c.status();
    expect(st.synced && std::abs(st.offset_ms + 100) <= st.delay_ms / 2 + 2,
           "the new server's own offset, not the old one's best (" + std::to_string(st.offset_ms) + " ms)");

    c.set_servers({});
    st = c.status();
    expect(!st.synced && st.server.empty() && st.servers.empty() && std::abs(c.now_ns() - utc::system_ns()) < 5000000,
           "an empty list turns NTP off: system time, not synced");
}

void test_timeline() {
    std::printf("Timeline\n");
    std::mt19937 rng(7);
    std::exponential_distribution<double> late(1.0 / 0.004);   // mean 4 ms late
    const std::int64_t base = 1797310000000000000ll;
    utc::Timeline tl(10.0);
    expect(!tl.to_utc(0).has_value(), "nothing before the first unit");
    double worst = 0;
    for (int i = 0; i < 600; ++i) {
        const double t = 100.0 + i / 59.94;
        tl.observe(t, base + static_cast<std::int64_t>(t * 1e9) + 1500000 + static_cast<std::int64_t>(late(rng) * 1e9));
        if (i > 120) worst = std::max(worst, std::abs(double(*tl.to_utc(t) - (base + static_cast<std::int64_t>(t * 1e9) + 1500000))));
    }
    expect(worst < 0.5e6, "random lateness: mapped within " + std::to_string(worst / 1e6) + " ms (want < 0.5)");

    // A source clock 50 ppm slow: the 10 s window follows it.
    utc::Timeline d(10.0);
    double err = 0;
    for (int i = 0; i < 60 * 120; ++i) {
        const double t = i / 60.0;
        const auto truth = base + static_cast<std::int64_t>(t * (1 + 50e-6) * 1e9);
        d.observe(t, truth + static_cast<std::int64_t>(late(rng) * 1e9));
        if (i > 600) err = std::max(err, std::abs(double(*d.to_utc(t) - truth)));
    }
    expect(err < 1.0e6, "50 ppm drift over 2 min: within " + std::to_string(err / 1e6) + " ms (want < 1)");

    utc::Timeline r;
    r.observe(50, base + 50000000000ll);
    r.observe(1, base + 99000000000ll);   // looped
    expect(*r.to_utc(1) == base + 99000000000ll, "a step back starts again");
}

}  // namespace

int main() {
#ifdef _WIN32
    // The fake server opens its socket before utc::query starts Winsock.
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    test_query();
    test_clock();
    test_fallback();
    test_timeline();
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
