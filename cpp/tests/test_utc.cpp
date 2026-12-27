// Wall-clock time for absolute latency (valid/utc.hpp).
//
//   - an SNTP query against a local fake server that runs 250 ms ahead
//     reads +250 ms, and rejects a reply to someone else's request and an
//     unsynchronised server
//   - Clock applies the offset of the shortest round trip, and reports not
//     synced before any reply
//   - Timeline recovers a source's mapping onto UTC from arrivals that are
//     late by random amounts, follows a drifting source, and starts again
//     when the source's time steps back
#include "valid/utc.hpp"

#include <atomic>
#include <cmath>
#include <chrono>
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

    // Primary unreachable: the fallback answers, and the status says so.
    {
        FakeServer fb(0.1, 2, false);
        utc::ClockConfig cc;
        cc.ntp_server = "no-such-host.invalid";
        cc.fallback_server = fb.addr();
        cc.timeout_s = 0.3;
        utc::Clock f(cc);
        for (int i = 0; i < 100 && !f.status().synced; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const auto st = f.status();
        expect(st.synced && st.on_fallback && st.server == fb.addr() && st.primary == "no-such-host.invalid" &&
                   std::abs(st.offset_ms - 100) < st.delay_ms / 2 + 2,
               "primary fails: synced to the fallback (" + st.server + ", " + std::to_string(st.offset_ms) + " ms)");
        // Settings change the servers while running: samples are dropped.
        f.set_servers("", "");
        const auto off = f.status();
        expect(!off.synced && off.primary.empty() && std::abs(f.offset_ns()) < 5000000, "set_servers(\"\"): NTP off, offset cleared");
    }
}

// The operating system's clock is corrected while we run: times taken before
// and after must still fit together.
void test_corrected_os_clock() {
    std::printf("The operating system's clock is corrected\n");
    const std::int64_t before = utc::system_ns(), os = utc::os_ns();
    utc::Clock ntp({}), off({});
    utc::Sample s;
    s.ok = true;
    s.offset_s = 0.003;
    s.delay_s = 0.0004;
    s.at_ns = before;
    ntp.feed(s);
    const std::int64_t ntp_before = ntp.now_ns();
    utc::set_os_clock([]() -> std::int64_t {
        using namespace std::chrono;
        return duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count() + 2'000'000'000ll;
    });
    const double passed = double(utc::os_ns() - os) / 1e6 - 2000;   // real ms
    const double ours = double(utc::system_ns() - before) / 1e6, synced = double(ntp.now_ns() - ntp_before) / 1e6;
    expect(std::abs(ours - passed) < 100, "our time does not follow it: moved by " + std::to_string(ours - passed) + " ms (want 0)");
    expect(std::abs(synced - passed) < 100, "nor does the time server's: " + std::to_string(synced - passed) + " ms (want 0)");
    expect(std::abs(ntp.status().offset_ms - 3) < 1e-9 && std::abs(ntp.status().os_offset_ms + 1997) < 100,
           "the status says how far off it is: " + std::to_string(ntp.status().os_offset_ms) + " ms (want -1997)");
    off.set_servers("", "");
    expect(std::abs(double(off.now_ns() - utc::os_ns()) / 1e6) < 100, "without a time server it is what we go by");
    utc::set_os_clock(nullptr);
}

// Replies as they come on a local network, one every 64 s; PC times are made up.
void test_clock_choice() {
    std::printf("Clock: which reply\n");
    const std::int64_t t0 = utc::system_ns() - 3600'000'000'000;
    const auto sample = [&](double at_s, double off_ms, double delay_ms) {
        utc::Sample s;
        s.ok = true;
        s.offset_s = off_ms / 1e3;
        s.delay_s = delay_ms / 1e3;
        s.stratum = 1;
        s.at_ns = t0 + static_cast<std::int64_t>(at_s * 1e9);
        return s;
    };
    // The correction at that time.
    const auto ms_at = [&](const utc::Clock& c, double at_s) {
        const std::int64_t pc = t0 + static_cast<std::int64_t>(at_s * 1e9);
        return static_cast<double>(c.to_utc(pc) - pc) / 1e6;
    };
    {   // the machine's clock is stepped by 10 ms: the next reply holds at once
        utc::Clock c({});
        for (int i = 0; i < 8; ++i) c.feed(sample(64 * i, 3, i == 3 ? 0.2 : 0.5));
        c.feed(sample(64 * 8, 13, 0.6));
        expect(std::abs(c.status().offset_ms - 13) < 1e-9, "after a step of 10 ms: " + std::to_string(c.status().offset_ms) + " ms (want 13)");
        c.feed(sample(64 * 9, 13.1, 9));   // a slow one does not bring the old ones back
        expect(std::abs(c.status().offset_ms - 13) < 1e-9, "and stays there");
    }
    for (const int at : {3, 6, 9, 30}) {   // the same before the counter's rate is known, and after
        for (const double by : {0.6, 10.0, 80.0}) {
            utc::Clock c({});
            double worst = 0;
            for (int i = 0; i < 60; ++i) {
                const double truth = 3 + 0.0108 * 64 * i + (i >= at ? by : 0);
                c.feed(sample(64 * i, truth + (i % 3 - 1) * 0.03, 0.4));
                // 5 minutes to get over it, 15 for a small one: it looks like a rate at first
                if (i > at + (by > 1 ? 5 : 15) || (i > 5 && i < at)) worst = std::max(worst, std::abs(ms_at(c, 64 * i + 60) - truth - 0.0108 * 60));
            }
            expect(worst < 0.15, "a step of " + std::to_string(by) + " ms at reply " + std::to_string(at) + ": within " + std::to_string(worst) + " ms");
        }
    }
    {   // the counter's rate changes for good (another counter after a sleep)
        utc::Clock c({});
        double truth = 3, worst = 0;
        for (int i = 0; i < 60; ++i) {
            const double rate = i < 30 ? 0.0108 : -0.04;
            c.feed(sample(64 * i, truth, 0.4));
            if (i > 45) worst = std::max(worst, std::abs(ms_at(c, 64 * i + 60) - truth - rate * 60));
            truth += rate * 64;
        }
        expect(worst < 0.15, "a counter that changes by 50 ppm is learned again: within " + std::to_string(worst) + " ms");
    }
    {   // it drifts by 5 ppm: an old reply with a short round trip is no better
        utc::Clock c({});
        double worst = 0;
        for (int i = 0; i < 60; ++i) {
            const double truth = 5e-3 * 64 * i;
            c.feed(sample(64 * i, truth + (i % 3 - 1) * 0.1, i % 8 == 0 ? 0.2 : 0.4));
            worst = std::max(worst, std::abs(ms_at(c, 64 * i) - truth));
        }
        expect(worst < 0.5, "5 ppm of drift: within " + std::to_string(worst) + " ms");
    }
    // The rate of the counter is learned. Replies as VALID asks for them, with
    // uneven ways there and back; the time is checked every second, between
    // them too, and what is paced must not jump.
    const auto drifting = [&](double ppm, double delay_ms, double jitter_ms, double from_s, double until_s, double& ppm_read) {
        utc::Clock c({});
        std::mt19937 rng(3);
        std::exponential_distribution<double> late(1 / jitter_ms);
        double worst = 0, next = 0, jump = 0;
        std::int64_t paced = 0;
        for (int s = 0, n = 0; s < until_s; ++s) {
            const double truth = 7 - ppm * 1e-3 * s;   // a fast counter needs less and less
            const std::int64_t pc = t0 + s * 1'000'000'000ll;
            if (s >= next) {
                const double there = delay_ms / 2 + late(rng), back = delay_ms / 2 + late(rng);
                c.feed(sample(s, truth + (there - back) / 2, there + back));
                next = s + (++n >= 8 ? 64 : 5);
            }
            const std::int64_t p = c.paced_ns(pc);
            if (s > 0) jump = std::max(jump, std::abs(static_cast<double>(p - paced - 1'000'000'000) / 1e6));
            paced = p;
            if (s >= from_s) worst = std::max(worst, std::abs(ms_at(c, s) - truth));
        }
        ppm_read = c.status().counter_ppm.value_or(999);
        expect(jump < 0.21, "  no jump in the paced time: " + std::to_string(jump) + " ms at most in a second");
        return worst;
    };
    for (const double ppm : {-10.8, 0.0, 10.8, 60.0}) {
        double read = 0;
        const double worst = drifting(ppm, 0.35, 0.03, 300, 7200, read);
        expect(worst < 0.15 && std::abs(read - ppm) < 0.5, "a counter " + std::to_string(ppm) + " ppm fast reads " + std::to_string(read) +
                                                               ", the time holds within " + std::to_string(worst) + " ms (want < 0.15)");
    }
    {   // over the internet the replies are too uneven to settle it soon
        double read = 0;
        const double worst = drifting(-10.8, 20, 3, 300, 4 * 3600, read);
        expect(worst < 6, "round trips of 20 to 40 ms: within " + std::to_string(worst) + " ms, rate " + std::to_string(read) + " ppm");
    }
    {   // NTP off after the rate was learned: the operating system's time, and no jump of the paced time
        utc::Clock c({});
        const std::int64_t now = utc::system_ns();
        for (int i = 0; i < 20; ++i) {
            utc::Sample s = sample(0, 3 + 0.0108 * 64 * i, 0.4);
            s.at_ns = now - (19 - i) * 64'000'000'000ll;
            c.feed(s);
        }
        const std::int64_t before = c.paced_ns(now);
        expect(c.status().counter_ppm.has_value(), "the rate is known");
        c.set_servers("", "");
        expect(!c.status().counter_ppm && std::abs(double(c.paced_ns(now) - before)) < 1e5 &&
                   std::abs(double(c.now_ns() - utc::os_ns())) < 1e8, "NTP off: forgotten, without a jump");
    }
    {   // far away, the shortest round trip still wins
        utc::Clock c({});
        for (int i = 0; i < 8; ++i) c.feed(sample(64 * i, i == 2 ? 5 : 5 + 4.0 * (i % 3), i == 2 ? 12 : 30));
        expect(std::abs(c.status().offset_ms - 5) < 1e-9, "round trips of 12 and 30 ms: the short one");
    }
    {   // the age counts in the quality
        utc::Clock c({});
        c.feed(sample(0, 3, 0.4));     // an hour old
        const auto s = c.status();
        expect(s.age_error_ms > 30 && s.age_error_ms < 60, "a reply an hour old: " + std::to_string(s.age_error_ms) + " ms more");
        utc::Status q;
        q.server = "x";
        q.synced = true;
        q.delay_ms = 0.4;
        const int fresh = utc::score(utc::quality(q));
        q.age_error_ms = 3;
        expect(fresh == 4 && utc::score(utc::quality(q)) == 3, "and a lower score for it");
    }
    {   // another server: what is in use stays until a reply is as good, or short
        utc::Clock c({});
        for (int i = 0; i < 8; ++i) c.feed(sample(3590, 3, 0.4));
        c.set_servers("127.0.0.1:9", "");   // nobody answers there
        c.feed(sample(3594, 10, 14.6));
        expect(std::abs(c.status().offset_ms - 3) < 1e-9 && std::abs(double(c.offset_ns()) - 3e6) < 1, "its first reply took 14.6 ms: not used");
        c.feed(sample(3599, 3.2, 0.5));
        expect(std::abs(c.status().offset_ms - 3.2) < 1e-9, "the next one is");
    }
    {   // one that really is elsewhere, and one that never answers fast
        utc::Clock c({});
        c.feed(sample(3590, 3, 0.4));
        c.set_servers("127.0.0.1:9", "");
        c.feed(sample(3594, 40, 14.6));
        expect(std::abs(c.status().offset_ms - 40) < 1e-9, "a server with another time is believed at once");
        c.set_servers("127.0.0.1:10", "");
        for (int i = 0; i < 4; ++i) c.feed(sample(3595 + i, 42, 20));
        expect(std::abs(c.status().offset_ms - 42) < 1e-9, "four replies are enough");
    }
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
    test_corrected_os_clock();
    test_clock_choice();
    test_timeline();
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
