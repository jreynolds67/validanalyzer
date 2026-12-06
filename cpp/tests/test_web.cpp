// Embedded web server (spec 9.1): endpoints, the event stream, and that no
// client can hold up the publisher.
//
//   - GET / serves the page; /api/status the latest status; unknown -> 404;
//     POST -> 405 (read-only)
//   - /api/events: the current status first, then every published event in
//     order, framed as Server-Sent Events
//   - a client that never reads is disconnected once its backlog passes the
//     cap, while publish() keeps returning immediately and other requests
//     are still served
//   - stop() returns promptly with clients connected

#include "valid/json.hpp"
#include "valid/web.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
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
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
using sock_t = int;
static void close_sock(sock_t s) { ::close(s); }
#endif

using namespace valid;
using clk = std::chrono::steady_clock;

namespace {

int failures = 0;
void expect(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}

sock_t connect_to(int port, int rcvbuf = 0) {
    sock_t s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (rcvbuf) setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvbuf), sizeof rcvbuf);
#ifdef _WIN32
    DWORD tv = 3000;
#else
    timeval tv{3, 0};
#endif
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof tv);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<unsigned short>(port));
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    ::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a);
    return s;
}

void send_all(sock_t s, const std::string& d) { ::send(s, d.data(), static_cast<int>(d.size()), 0); }

// Whole response of a Connection: close request.
std::string get(int port, const std::string& path, const char* method = "GET") {
    sock_t s = connect_to(port);
    send_all(s, std::string(method) + " " + path + " HTTP/1.1\r\nHost: x\r\n\r\n");
    std::string out;
    char buf[4096];
    for (int n; (n = static_cast<int>(::recv(s, buf, sizeof buf, 0))) > 0;) out.append(buf, static_cast<std::size_t>(n));
    close_sock(s);
    return out;
}

std::string body_of(const std::string& r) {
    const auto p = r.find("\r\n\r\n");
    return p == std::string::npos ? std::string() : r.substr(p + 4);
}

// Read from an open stream until `needle` appears (or timeout).
bool read_until(sock_t s, std::string& acc, const std::string& needle) {
    char buf[4096];
    const auto end = clk::now() + std::chrono::seconds(3);
    while (acc.find(needle) == std::string::npos && clk::now() < end) {
        const auto n = ::recv(s, buf, sizeof buf, 0);
        if (n <= 0) return false;
        acc.append(buf, static_cast<std::size_t>(n));
    }
    return acc.find(needle) != std::string::npos;
}

}  // namespace

int main() {
    web::Options o;
    o.port = 0;
    o.max_backlog_bytes = 1024 * 1024;
    web::Server srv(o);
    srv.start();
    const int port = srv.port();
    std::printf("server on port %d\n", port);
    srv.set_status(R"({"type":"status","state":"RUNNING","n":1})");

    std::printf("endpoints\n");
    const auto page = get(port, "/");
    expect(page.rfind("HTTP/1.1 200", 0) == 0 && page.find("text/html") != std::string::npos &&
               page.find("<title>VALID analyzer</title>") != std::string::npos,
           "GET / serves the compiled-in page");
    const auto st = get(port, "/api/status");
    bool st_ok = st.rfind("HTTP/1.1 200", 0) == 0;
    try { st_ok = st_ok && json::parse(body_of(st)).string("state") == "RUNNING"; } catch (...) { st_ok = false; }
    expect(st_ok, "GET /api/status returns the status JSON");
    expect(get(port, "/api/status?x=1").find("\"n\":1") != std::string::npos, "query string ignored");
    expect(get(port, "/nope").rfind("HTTP/1.1 404", 0) == 0, "unknown path -> 404");
    expect(get(port, "/api/status", "POST").rfind("HTTP/1.1 405", 0) == 0, "POST -> 405 (read-only)");
    const auto head = get(port, "/", "HEAD");
    expect(head.rfind("HTTP/1.1 200", 0) == 0 && body_of(head).empty(), "HEAD has no body");

    std::printf("event stream\n");
    sock_t es = connect_to(port);
    send_all(es, "GET /api/events HTTP/1.1\r\nHost: x\r\nAccept: text/event-stream\r\n\r\n");
    std::string acc;
    const bool first = read_until(es, acc, "\"state\":\"RUNNING\"");
    expect(first && acc.find("text/event-stream") != std::string::npos &&
               acc.find("event: status\ndata: {") != std::string::npos,
           "stream opens with the current status");
    for (int i = 0; i < 3; ++i) srv.publish("measurement", R"({"channel":)" + std::to_string(i + 1) + "}");
    srv.publish("event", R"({"text":"hello"})");
    const bool got = read_until(es, acc, "hello");
    const auto p1 = acc.find("\"channel\":1"), p2 = acc.find("\"channel\":2"), p3 = acc.find("\"channel\":3");
    expect(got && p1 < p2 && p2 < p3 && acc.find("event: measurement\ndata: {\"channel\":1}\n\n") != std::string::npos,
           "published events arrive in order, SSE-framed");
    expect(srv.clients() == 1, "one event client counted");

    std::printf("slow client\n");
    sock_t slow = connect_to(port, 4096);
    send_all(slow, "GET /api/events HTTP/1.1\r\nHost: x\r\n\r\n");  // and never read
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const std::string big(8000, 'x');
    // The well-behaved client keeps reading throughout.
    std::atomic<bool> reading{true};
    std::atomic<long long> drained{0};
    std::thread reader([&] {
        char rb[65536];
        while (reading.load()) {
            const auto n = ::recv(es, rb, sizeof rb, 0);
            if (n <= 0) break;
            drained += n;
        }
    });
    double worst_ms = 0;
    for (int i = 0; i < 400; ++i) {  // ~3.2 MB in 400 kB bursts, past the 1 MB cap
        const auto a = clk::now();
        srv.publish("measurement", "{\"pad\":\"" + big + "\"}");
        worst_ms = std::max(worst_ms, std::chrono::duration<double, std::milli>(clk::now() - a).count());
        if (i % 50 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(60));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    char wm[96];
    std::snprintf(wm, sizeof wm, "publish never waits on a client (worst call %.3f ms)", worst_ms);
    expect(worst_ms < 5.0, wm);
    expect(srv.clients() == 1 && drained.load() > 3000000,
           "the client that never reads is dropped; the reading one keeps up (" + std::to_string(srv.clients()) +
               " event client left, " + std::to_string(drained.load() / 1000) + " kB delivered)");
    reading = false;
    srv.publish("event", "{}");  // wake the reader
    reader.join();
    expect(get(port, "/api/status").rfind("HTTP/1.1 200", 0) == 0, "server still answers requests");
    close_sock(slow);
    close_sock(es);

    std::printf("limits and shutdown\n");
    std::string huge = "GET / HTTP/1.1\r\nX: " + std::string(9000, 'a');
    sock_t h = connect_to(port);
    send_all(h, huge);
    std::string hr;
    read_until(h, hr, "\r\n");
    expect(hr.rfind("HTTP/1.1 431", 0) == 0, "oversized request header -> 431");
    close_sock(h);
    sock_t held = connect_to(port);
    send_all(held, "GET /api/events HTTP/1.1\r\n\r\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    srv.publish("stop", R"({"reason":"end of file"})");  // published, then straight to shutdown
    const auto s0 = clk::now();
    srv.stop();
    const double stop_ms = std::chrono::duration<double, std::milli>(clk::now() - s0).count();
    char sm[64];
    std::snprintf(sm, sizeof sm, "stop() with a client connected: %.0f ms", stop_ms);
    expect(stop_ms < 500, sm);
    std::string tail;
    expect(read_until(held, tail, "event: stop\ndata: {\"reason\":\"end of file\"}"),
           "the last message published before stop() is delivered");
    close_sock(held);

    bool bind_err = false;
    try {
        web::Options bad;
        bad.host = "not-an-address";
        web::Server b(bad);
        b.start();
    } catch (const web::WebError&) {
        bind_err = true;
    }
    expect(bind_err, "invalid listen address refused at start");

    std::printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
