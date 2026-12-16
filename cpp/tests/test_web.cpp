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
//   - preview: nothing is copied without a viewer; a snapshot and the MJPEG
//     stream deliver JPEGs at the chosen rate; offer_frame stays cheap; a
//     viewer that stops reading is dropped
//   - controls: declared controls are listed and streamed; a POST is
//     validated (kind, choice, enabled) and queued for the application;
//     access is refused without JSON, cross-origin, with a non-loopback Host
//     (DNS rebinding), or without the token when one is configured

#include "valid/json.hpp"
#include "valid/web.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <vector>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")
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


// A request with a body, as a browser's fetch() would send it.
std::string post(int port, const std::string& path, const std::string& body, const std::string& headers) {
    sock_t s = connect_to(port);
    send_all(s, "POST " + path + " HTTP/1.1\r\n" + headers + "Content-Length: " + std::to_string(body.size()) +
                    "\r\n\r\n" + body);
    std::string out;
    char buf[4096];
    for (int n; (n = static_cast<int>(::recv(s, buf, sizeof buf, 0))) > 0;) out.append(buf, static_cast<std::size_t>(n));
    close_sock(s);
    return out;
}

int status_code(const std::string& r) { return r.size() > 12 ? std::atoi(r.c_str() + 9) : 0; }

struct TestFrame {
    std::vector<std::uint8_t> px;
    video::Frame f;
    TestFrame(int w, int h) : px(static_cast<std::size_t>(w) * h) {
        for (std::size_t i = 0; i < px.size(); ++i) px[i] = static_cast<std::uint8_t>(i * 7 % 251);
        f.data = px.data();
        f.width = w;
        f.height = h;
        f.stride = w;
    }
};

std::size_t count_of(const std::string& hay, const std::string& needle) {
    std::size_t n = 0;
    for (auto p = hay.find(needle); p != std::string::npos; p = hay.find(needle, p + 1)) ++n;
    return n;
}

}  // namespace

int main() {
#ifdef _WIN32
    // 1 ms sleep granularity (default 15.6 ms), so the paced 59.94 Hz test
    // input below arrives on time.
    timeBeginPeriod(1);
#endif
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

    // ---- preview ----------------------------------------------------------
    std::printf("preview\n");
    web::Options po;
    po.port = 0;
    po.stall_s = 1.0;
    po.preview_fps = 30;
    web::Server ps(po);
    ps.start();
    const int pp = ps.port();
    TestFrame fr(1920, 1080);
    for (int i = 0; i < 30; ++i) ps.offer_frame(fr.f, i / 60.0);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    expect(ps.preview_frames_encoded() == 0, "no viewer: no frame copied or encoded");

    auto snap = std::async(std::launch::async, [&] { return get(pp, "/api/preview.jpg"); });
    for (int i = 0; i < 60 && snap.wait_for(std::chrono::milliseconds(16)) != std::future_status::ready; ++i)
        ps.offer_frame(fr.f, 1.0 + i / 60.0);
    const auto sj = snap.get();
    const auto sb = body_of(sj);
    expect(status_code(sj) == 200 && sj.find("image/jpeg") != std::string::npos && sb.size() > 100 &&
               static_cast<unsigned char>(sb[0]) == 0xFF && static_cast<unsigned char>(sb[1]) == 0xD8 &&
               sj.find("X-Source-Size: 1920x1080") != std::string::npos,
           "GET /api/preview.jpg answers with the next frame as JPEG (" + std::to_string(sb.size()) + " bytes)");
    expect(sj.find("X-Preview-Color: 0") != std::string::npos, "a luma-only frame is sent as a grey JPEG");

    // Colour: a frame carrying 4:2:2 chroma comes out as a 3-component
    // 4:2:0 JPEG while colour is selected, and grey once Luma is chosen.
    {
        std::vector<std::uint8_t> cb(960 * 1080, 90), cr(960 * 1080, 200);
        TestFrame cf(1920, 1080);
        cf.f.cb = cb.data();
        cf.f.cr = cr.data();
        cf.f.chroma_width = 960;
        cf.f.chroma_height = 1080;
        cf.f.chroma_stride = 960;
        auto snap_of = [&](double t0) {
            auto fut = std::async(std::launch::async, [&] { return get(pp, "/api/preview.jpg"); });
            // The chroma request is a prediction for the next frame due, so it
            // can be false right after a frame is taken: keep offering frames
            // for a few input periods after the reply before judging it.
            bool wanted = false;
            for (int i = 0, after = 0; i < 90 && after < 6; ++i) {
                if (fut.wait_for(std::chrono::milliseconds(16)) == std::future_status::ready) ++after;
                ps.offer_frame(cf.f, t0 + i / 60.0);
                wanted = wanted || ps.preview_wants_color();
            }
            return std::make_pair(fut.get(), wanted);
        };
        auto components = [](const std::string& jpg) {
            const auto sof = jpg.find("\xFF\xC0");
            return sof == std::string::npos || sof + 9 >= jpg.size() ? 0 : static_cast<int>(static_cast<unsigned char>(jpg[sof + 9]));
        };
        const auto [cj, cw] = snap_of(2.0);
        expect(cj.find("X-Preview-Color: 1") != std::string::npos && components(body_of(cj)) == 3 && cw,
               "colour selected: the source is asked for chroma and the JPEG has 3 components");
        const std::string h = "Host: 127.0.0.1:" + std::to_string(pp) + "\r\nContent-Type: application/json\r\n";
        const auto rc = post(pp, "/api/controls/preview_color", R"({"value":"luma"})", h);
        const auto [lj, lw] = snap_of(2.5);
        expect(status_code(rc) == 202 && lj.find("X-Preview-Color: 0") != std::string::npos && components(body_of(lj)) == 1 &&
                   !lw,
               "Preview colour = Luma: chroma not asked for, grey JPEG");
        post(pp, "/api/controls/preview_color", R"({"value":"color"})", h);
        const auto rw = post(pp, "/api/controls/preview_width", R"({"value":"1280"})", h);
        const auto [wj, ww] = snap_of(2.8);
        (void)ww;
        expect(status_code(rw) == 202 && components(body_of(wj)) == 3 &&
                   body_of(wj).find(std::string("\x02\xD0\x05\x00", 4)) != std::string::npos,
               "Preview size 1280: the JPEG is 1280x720");
        post(pp, "/api/controls/preview_width", R"({"value":"640"})", h);
    }

    // One viewer for 1.5 s of a 59.94 Hz input at the given preview rate.
    struct Watch { long long encoded; std::size_t parts; double worst_ms; bool multipart; std::size_t color_parts; int offered, with_chroma; bool octet; };
    // A 4:2:2 chroma source for the colour run: it attaches chroma only
    // when the server asked for it after the previous frame, as
    // DeckLinkSource does.
    std::vector<std::uint8_t> wcb(960 * 1080, 100), wcr(960 * 1080, 160);
    video::Frame cfr = fr.f;
    cfr.cb = wcb.data();
    cfr.cr = wcr.data();
    cfr.chroma_width = 960;
    cfr.chroma_height = 1080;
    cfr.chroma_stride = 960;
    double t_in = 3.0;
    auto watch = [&](const char* rate, bool colour_source = false, const char* path = "/api/preview.mjpg") {
        post(pp, "/api/controls/preview_fps", std::string(R"({"value":")") + rate + "\"}",
             "Host: 127.0.0.1:" + std::to_string(pp) + "\r\nContent-Type: application/json\r\n");
        sock_t mv = connect_to(pp);
        send_all(mv, std::string("GET ") + path + " HTTP/1.1\r\nHost: x\r\n\r\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        std::atomic<bool> pumping{true};
        std::string mj;
        std::thread rd([&] {
            char b[65536];
            while (pumping.load()) {
                const auto n = ::recv(mv, b, sizeof b, 0);
                if (n <= 0) break;
                mj.append(b, static_cast<std::size_t>(n));
            }
        });
        const long long e0 = ps.preview_frames_encoded();
        double worst = 0;
        int offered = 0, with_chroma = 0;
        bool want = false;
        const auto t0 = clk::now();
        for (int i = 0; clk::now() - t0 < std::chrono::milliseconds(1500); ++i) {  // paced like a 59.94 Hz input
            std::this_thread::sleep_until(t0 + std::chrono::microseconds(16683LL * i));
            const auto a = clk::now();
            const bool chroma = colour_source && want;
            ps.offer_frame(chroma ? cfr : fr.f, t_in += 1001.0 / 60000.0);
            want = ps.preview_wants_color();
            ++offered;
            with_chroma += chroma;
            worst = std::max(worst, std::chrono::duration<double, std::milli>(clk::now() - a).count());
        }
        const long long encoded = ps.preview_frames_encoded() - e0;
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        pumping = false;
        close_sock(mv);
        rd.join();
        return Watch{encoded, count_of(mj, "--validframe\r\nContent-Type: image/jpeg"), worst,
                     mj.find("multipart/x-mixed-replace; boundary=validframe") != std::string::npos,
                     count_of(mj, "X-Preview-Color: 1"), offered, with_chroma,
                     mj.find("Content-Type: application/octet-stream\r\n") != std::string::npos};
    };
    char pm[160];
    for (const auto& [rate, lo, hi] : std::vector<std::tuple<const char*, long long, long long>>{{"30", 43, 46}, {"60", 87, 91}}) {
        const auto w = watch(rate);
        std::snprintf(pm, sizeof pm, "preview %s fps from a 59.94 Hz input: %lld frames encoded in 1.5 s (%lld-%lld), %zu received",
                      rate, w.encoded, lo, hi, w.parts);
        expect(w.multipart && w.encoded >= lo && w.encoded <= hi && w.parts + 2 >= static_cast<std::size_t>(w.encoded), pm);
        std::snprintf(pm, sizeof pm, "offer_frame with a viewer at %s fps: worst call %.2f ms (1080p copy, < 5)", rate, w.worst_ms);
        expect(w.worst_ms < 5.0, pm);
    }
    {
        // The page's fetch() reader: same parts, served as plain bytes
        // (Safari will not stream multipart/x-mixed-replace to fetch()).
        const auto w = watch("30", false, "/api/preview.stream");
        std::snprintf(pm, sizeof pm, "preview.stream at 30 fps: octet-stream %d, %lld encoded, %zu parts received",
                      int(w.octet), w.encoded, w.parts);
        expect(w.octet && !w.multipart && w.parts > 40, pm);
    }
    {
        const auto w = watch("30", true);
        std::snprintf(pm, sizeof pm, "colour at 30 fps: %lld encoded, %zu of %zu received in colour, chroma asked for %d of %d input frames",
                      w.encoded, w.color_parts, w.parts, w.with_chroma, w.offered);
        // The first frame is grey (nothing asked yet); every later one is
        // colour, and chroma is asked for not much more than the frames
        // taken (about half the input; scheduling jitter adds a few).
        expect(w.encoded >= 43 && w.encoded <= 46 && w.color_parts + 1 >= w.parts && w.parts > 40 &&
                   w.with_chroma * 10 <= w.offered * 7,
               pm);
    }

    sock_t lazy = connect_to(pp, 4096);
    send_all(lazy, "GET /api/preview.mjpg HTTP/1.1\r\nHost: x\r\n\r\n");  // and never read
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const auto l0 = clk::now();
    bool dropped = false;
    for (int i = 0; clk::now() - l0 < std::chrono::seconds(4) && !dropped; ++i) {
        ps.offer_frame(fr.f, 10.0 + i / 60.0);
        std::this_thread::sleep_for(std::chrono::microseconds(16683));
        dropped = ps.preview_clients() == 0;
    }
    expect(dropped, "a viewer that stops reading is dropped after stall_s");
    close_sock(lazy);

    // ---- controls ---------------------------------------------------------
    std::printf("controls\n");
    ps.take_actions();  // the preview-rate changes above
    sock_t ce = connect_to(pp);
    send_all(ce, "GET /api/events HTTP/1.1\r\nHost: x\r\n\r\n");
    std::string cacc;
    read_until(ce, cacc, "event: status");
    {
        std::vector<web::Control> cs(4);
        cs[0].id = "restart"; cs[0].label = "Restart"; cs[0].group = "Measurement"; cs[0].confirm = "Sure?";
        cs[1].id = "freeze"; cs[1].label = "Freeze"; cs[1].kind = web::Control::Kind::Toggle; cs[1].value = "false";
        cs[2].id = "mode"; cs[2].label = "Mode"; cs[2].kind = web::Control::Kind::Choice;
        cs[2].choices = {{"a", "A"}, {"b", "B"}}; cs[2].value = "a";
        cs[3].id = "later"; cs[3].label = "Later"; cs[3].enabled = false;
        ps.set_controls(cs);
    }
    expect(read_until(ce, cacc, "\"id\":\"restart\"") && cacc.find("event: controls") != std::string::npos,
           "set_controls() streams a controls event");
    close_sock(ce);
    const auto list = get(pp, "/api/controls");
    bool list_ok = false;
    try {
        const auto v = json::parse(body_of(list));
        const auto& arr = v.find("controls")->as_array();
        list_ok = v.string("access") == "local" && v.find("allowed")->as_bool() && arr.size() == 7 &&
                  arr[0].string("id") == "preview_fps" && arr[1].string("id") == "preview_color" &&
                  arr[2].string("id") == "preview_width" && arr[3].string("confirm") == "Sure?" &&
                  arr[5].string("kind") == "choice";
    } catch (...) {}
    expect(list_ok, "GET /api/controls: server's preview controls first, then the application's, access local");

    const std::string local = "Host: 127.0.0.1:" + std::to_string(pp) + "\r\n";
    const std::string jsonh = local + "Content-Type: application/json\r\n";
    auto r = post(pp, "/api/controls/restart", "{}", jsonh + "Origin: http://127.0.0.1:" + std::to_string(pp) + "\r\n");
    auto acts = ps.take_actions();
    expect(status_code(r) == 202 && acts.size() == 1 && acts[0].id == "restart" && acts[0].peer == "127.0.0.1" &&
               !acts[0].applied, "button: 202 and queued for the application, with the peer address");
    expect(status_code(post(pp, "/api/controls/restart", "{}", local)) == 415, "no JSON content type -> 415");
    expect(status_code(post(pp, "/api/controls/restart", "{}", jsonh + "Origin: http://evil.example\r\n")) == 403,
           "cross-origin -> 403");
    expect(status_code(post(pp, "/api/controls/restart", "{}",
                            "Host: evil.example:" + std::to_string(pp) + "\r\nContent-Type: application/json\r\n")) == 403,
           "non-loopback Host (DNS rebinding) without a token -> 403");
    expect(status_code(post(pp, "/api/controls/nope", "{}", jsonh)) == 404, "unknown control -> 404");
    expect(status_code(post(pp, "/api/controls/later", "{}", jsonh)) == 409, "disabled control -> 409");
    expect(status_code(post(pp, "/api/controls/mode", R"({"value":"z"})", jsonh)) == 400, "value not a choice -> 400");
    expect(status_code(post(pp, "/api/controls/freeze", R"({"value":3})", jsonh)) == 400, "toggle without a bool -> 400");
    expect(status_code(post(pp, "/api/controls/freeze", "{nope", jsonh)) == 400, "malformed body -> 400");
    r = post(pp, "/api/controls/freeze", R"({"value":true})", jsonh);
    acts = ps.take_actions();
    expect(status_code(r) == 202 && acts.size() == 1 && acts[0].value == "true" &&
               get(pp, "/api/controls").find(R"("id":"freeze","label":"Freeze","kind":"toggle")") != std::string::npos &&
               body_of(get(pp, "/api/controls")).find(R"("value":true)") != std::string::npos,
           "toggle: queued and its value updated");
    r = post(pp, "/api/controls/preview_fps", R"({"value":"0"})", jsonh);
    acts = ps.take_actions();
    expect(status_code(r) == 202 && acts.size() == 1 && acts[0].applied &&
               status_code(get(pp, "/api/preview.mjpg")) == 503,
           "preview rate Off: applied by the server, preview refused");
    ps.stop();

    web::Options to;
    to.port = 0;
    to.control_token = "s3cret";
    web::Server ts(to);
    ts.start();
    const int tp = ts.port();
    const std::string th = "Host: valid.plant:" + std::to_string(tp) + "\r\nContent-Type: application/json\r\n";
    const auto ra = post(tp, "/api/controls/preview_fps", R"({"value":"1"})", th);
    expect(status_code(ra) == 401 && ra.find("WWW-Authenticate: Bearer") != std::string::npos, "token mode: no token -> 401");
    expect(status_code(post(tp, "/api/controls/preview_fps", R"({"value":"1"})", th + "Authorization: Bearer nope\r\n")) == 401,
           "token mode: wrong token -> 401");
    expect(status_code(post(tp, "/api/controls/preview_fps", R"({"value":"1"})", th + "Authorization: Bearer s3cret\r\n")) == 202,
           "token mode: right token from any Host -> 202");
    expect(get(tp, "/api/controls").find("\"access\":\"token\"") != std::string::npos, "access reported as token");
    ts.stop();

    // Page layout defaults (readout columns): GET /api/ui, PUT saves to
    // ui_file and survives a restart, DELETE goes back to the config's.
    {
        const auto dir = std::filesystem::temp_directory_path() / ("valid_ui_test_" + std::to_string(clk::now().time_since_epoch().count()));
        std::filesystem::remove_all(dir);
        web::Options uo;
        uo.port = 0;
        uo.default_hidden_columns = {"cycles"};
        uo.ui_file = (dir / "web_ui.json").string();
        auto req = [](int port, const std::string& method, const std::string& body, const std::string& headers) {
            sock_t s = connect_to(port);
            send_all(s, method + " /api/ui HTTP/1.1\r\n" + headers + "Content-Length: " + std::to_string(body.size()) +
                            "\r\n\r\n" + body);
            std::string out;
            char buf[4096];
            for (int n; (n = static_cast<int>(::recv(s, buf, sizeof buf, 0))) > 0;) out.append(buf, static_cast<std::size_t>(n));
            close_sock(s);
            return out;
        };
        {
            web::Server us(uo);
            us.start();
            const int up = us.port();
            const std::string uh = "Host: 127.0.0.1:" + std::to_string(up) + "\r\n";
            const std::string uj = uh + "Content-Type: application/json\r\n";
            auto b = body_of(get(up, "/api/ui"));
            expect(b.find(R"("hidden":["cycles"],"source":"config")") != std::string::npos &&
                       b.find(R"("can_save":true)") != std::string::npos,
                   "ui: config default served");
            auto r = req(up, "PUT", R"({"columns":{"hidden":["label","coh","label"]}})", uj);
            expect(status_code(r) == 200 && body_of(r).find(R"("hidden":["label","coh"],"source":"saved")") != std::string::npos,
                   "ui: PUT saves (deduplicated)");
            expect(status_code(req(up, "PUT", R"({"columns":{"hidden":["Bad Key"]}})", uj)) == 400, "ui: bad column key -> 400");
            expect(status_code(req(up, "PUT", R"({"hidden":[]})", uj)) == 400, "ui: missing columns -> 400");
            expect(status_code(req(up, "PUT", R"({"columns":{"hidden":[]}})", uh + "Content-Type: text/plain\r\n")) == 415,
                   "ui: PUT needs JSON content type");
            expect(status_code(req(up, "PUT", R"({"columns":{"hidden":[]}})", "Host: valid.plant\r\nContent-Type: application/json\r\n")) == 403,
                   "ui: PUT from off the appliance refused (no token)");
            us.stop();
        }
        {
            web::Server us(uo);  // restart: the saved default is loaded
            us.start();
            const int up = us.port();
            const std::string uh = "Host: 127.0.0.1:" + std::to_string(up) + "\r\n";
            expect(body_of(get(up, "/api/ui")).find(R"("hidden":["label","coh"],"source":"saved")") != std::string::npos,
                   "ui: saved default survives a restart");
            auto r = req(up, "DELETE", "", uh);
            expect(status_code(r) == 200 && body_of(r).find(R"("hidden":["cycles"],"source":"config")") != std::string::npos &&
                       !std::filesystem::exists(uo.ui_file),
                   "ui: DELETE forgets the saved default");
            us.stop();
        }
        web::Options no = uo;
        no.ui_file.clear();
        web::Server ns(no);
        ns.start();
        const std::string nh = "Host: 127.0.0.1:" + std::to_string(ns.port()) + "\r\nContent-Type: application/json\r\n";
        expect(body_of(get(ns.port(), "/api/ui")).find(R"("can_save":false)") != std::string::npos &&
                   status_code(req(ns.port(), "PUT", R"({"columns":{"hidden":[]}})", nh)) == 409,
               "ui: no ui_file -> saving refused");
        ns.stop();
        std::filesystem::remove_all(dir);
    }

    // NTP servers (Settings > Clock): GET /api/clock, PUT applies and
    // saves next to the columns, a saved list is applied again at start,
    // DELETE goes back to the config's.
    {
        const auto dir = std::filesystem::temp_directory_path() / ("valid_clock_test_" + std::to_string(clk::now().time_since_epoch().count()));
        std::filesystem::remove_all(dir);
        std::vector<std::vector<std::string>> applied;
        web::Options co;
        co.port = 0;
        co.ui_file = (dir / "web_ui.json").string();
        co.ntp_servers = {"time.nist.gov", "time.google.com"};
        co.apply_ntp_servers = [&](const std::vector<std::string>& v) { applied.push_back(v); };
        auto req = [](int port, const std::string& method, const std::string& path, const std::string& body, const std::string& headers) {
            sock_t s = connect_to(port);
            send_all(s, method + " " + path + " HTTP/1.1\r\n" + headers + "Content-Length: " + std::to_string(body.size()) +
                            "\r\n\r\n" + body);
            std::string out;
            char buf[4096];
            for (int n; (n = static_cast<int>(::recv(s, buf, sizeof buf, 0))) > 0;) out.append(buf, static_cast<std::size_t>(n));
            close_sock(s);
            return out;
        };
        {
            web::Server cs(co);
            cs.start();
            const int cp = cs.port();
            const std::string ch = "Host: 127.0.0.1:" + std::to_string(cp) + "\r\n";
            const std::string cj = ch + "Content-Type: application/json\r\n";
            auto b = body_of(get(cp, "/api/clock"));
            expect(b.find(R"("ntp_servers":["time.nist.gov","time.google.com"],"source":"config")") != std::string::npos &&
                       b.find(R"("defaults":["time.nist.gov","time.google.com"])") != std::string::npos &&
                       b.find(R"("can_save":true)") != std::string::npos && applied.empty(),
                   "clock: config servers served, nothing applied at start");
            auto r = req(cp, "PUT", "/api/clock", R"({"ntp_servers":["ntp.plant.local","time.nist.gov","ntp.plant.local"]})", cj);
            expect(status_code(r) == 200 &&
                       body_of(r).find(R"("ntp_servers":["ntp.plant.local","time.nist.gov"],"source":"saved")") != std::string::npos &&
                       applied.size() == 1 && applied.back() == std::vector<std::string>{"ntp.plant.local", "time.nist.gov"},
                   "clock: PUT applies own server first, saved (deduplicated)");
            expect(status_code(req(cp, "PUT", "/api/clock", R"({"ntp_servers":["http://x"]})", cj)) == 400 &&
                       status_code(req(cp, "PUT", "/api/clock", R"({"servers":[]})", cj)) == 400 && applied.size() == 1,
                   "clock: bad name or missing ntp_servers -> 400, nothing applied");
            expect(status_code(req(cp, "PUT", "/api/clock", R"({"ntp_servers":[]})", "Host: valid.plant\r\nContent-Type: application/json\r\n")) == 403,
                   "clock: PUT from off the appliance refused (no token)");
            // Saving columns keeps the saved clock, and the other way round.
            expect(status_code(req(cp, "PUT", "/api/ui", R"({"columns":{"hidden":["coh"]}})", cj)) == 200, "clock: columns saved too");
            cs.stop();
        }
        applied.clear();
        {
            web::Server cs(co);  // restart: the saved list is applied again
            cs.start();
            const int cp = cs.port();
            const std::string ch = "Host: 127.0.0.1:" + std::to_string(cp) + "\r\n";
            expect(applied.size() == 1 && applied.back() == std::vector<std::string>{"ntp.plant.local", "time.nist.gov"} &&
                       body_of(get(cp, "/api/clock")).find(R"("source":"saved")") != std::string::npos &&
                       body_of(get(cp, "/api/ui")).find(R"("hidden":["coh"],"source":"saved")") != std::string::npos,
                   "clock: saved list survives a restart and is applied at start; columns kept");
            expect(status_code(req(cp, "DELETE", "/api/ui", "", ch)) == 200 && std::filesystem::exists(co.ui_file) &&
                       body_of(get(cp, "/api/clock")).find(R"("source":"saved")") != std::string::npos,
                   "clock: forgetting the columns keeps the saved clock");
            auto r = req(cp, "DELETE", "/api/clock", "", ch);
            expect(status_code(r) == 200 && body_of(r).find(R"("ntp_servers":["time.nist.gov","time.google.com"],"source":"config")") != std::string::npos &&
                       applied.back() == co.ntp_servers && !std::filesystem::exists(co.ui_file),
                   "clock: DELETE goes back to the config's servers");
            cs.stop();
        }
        web::Options ro = co;
        ro.apply_ntp_servers = nullptr;
        web::Server rs(ro);
        rs.start();
        const std::string rj = "Host: 127.0.0.1:" + std::to_string(rs.port()) + "\r\nContent-Type: application/json\r\n";
        expect(body_of(get(rs.port(), "/api/clock")).find(R"("can_save":false)") != std::string::npos &&
                   status_code(req(rs.port(), "PUT", "/api/clock", R"({"ntp_servers":[]})", rj)) == 409,
               "clock: no clock to change -> read only");
        rs.stop();
        std::filesystem::remove_all(dir);
    }

    // Idle connections (pre-connects, scanners) time out instead of holding
    // every connection slot; and layout requests are rate-limited per peer.
    {
        web::Options io;
        io.port = 0;
        io.max_clients = 1;
        io.max_preview_clients = 1;
        io.request_timeout_s = 0.5;
        io.generator = true;
        web::Server is(io);
        is.set_generator_layout([](const idents::Text&) { return std::string(R"({"lines":[]})"); });
        is.start();
        const int ip = is.port();
        std::vector<sock_t> idle;
        for (int i = 0; i < io.max_clients + io.max_preview_clients + 8; ++i) idle.push_back(connect_to(ip));
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        expect(get(ip, "/api/status").empty(), "idle: all connection slots held by idle sockets");
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        expect(get(ip, "/api/status").rfind("HTTP/1.1 200", 0) == 0, "idle: sockets without a request time out, slots freed");
        for (auto s : idle) close_sock(s);

        const std::string jh = "Host: 127.0.0.1:" + std::to_string(ip) + "\r\nContent-Type: application/json\r\n";
        const std::string lb = R"({"font":"","lines":[]})";
        const int a = status_code(post(ip, "/api/generator/layout", lb, jh));
        const int b = status_code(post(ip, "/api/generator/layout", lb, jh));
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        const int c = status_code(post(ip, "/api/generator/layout", lb, jh));
        std::printf("  layout: %d %d %d\n", a, b, c);
        expect(b == 429 && c != 429, "layout: a second request within 0.1 s gets 429, a later one is served");
        is.stop();
    }

    std::printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
