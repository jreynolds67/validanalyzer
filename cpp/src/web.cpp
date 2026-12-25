#include "valid/web.hpp"

#include "valid/idents.hpp"
#include "valid/jpeg.hpp"
#include "valid/json.hpp"
#include "valid/low_priority.hpp"
#include "valid/password.hpp"
#include "valid/utc.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <stdexcept>

#ifdef _WIN32
#ifndef FD_SETSIZE
#define FD_SETSIZE 256
#endif
#ifndef NOMINMAX
#define NOMINMAX  // windows.h min/max macros break std::max
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
using socklen_t = int;
namespace {
using sock_t = SOCKET;
constexpr sock_t kBad = INVALID_SOCKET;
void close_sock(sock_t s) { closesocket(s); }
bool would_block() { return WSAGetLastError() == WSAEWOULDBLOCK; }
void set_nonblocking(sock_t s) { u_long on = 1; ioctlsocket(s, FIONBIO, &on); }
struct WsaInit {
    WsaInit() { WSADATA d; WSAStartup(MAKEWORD(2, 2), &d); }
    ~WsaInit() { WSACleanup(); }
};
constexpr int kSendFlags = 0;
}  // namespace
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
namespace {
using sock_t = int;
constexpr sock_t kBad = -1;
void close_sock(sock_t s) { ::close(s); }
bool would_block() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
void set_nonblocking(sock_t s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK); }
#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif
}  // namespace
#endif

namespace valid::web {

namespace {

constexpr std::size_t kMaxRequest = 8192;
constexpr std::size_t kMaxBody = 16384;
constexpr std::uintmax_t kMaxFontBytes = 32u << 20;
constexpr double kAliveS = 1.0;  // longest silence on an event stream (the page gives up on the link after 5 s)
constexpr double kShutdownGraceS = 0.3;
constexpr double kSnapshotWaitS = 3.0;
constexpr double kLayoutIntervalS = 0.1;  // per peer, /api/generator/layout
// Kernel send buffer of an event-stream socket. Left alone, the OS grows it
// (to 4 MB on Linux), so a browser that stopped reading could swallow that
// much before the server's own backlog even starts to count. Events are a
// few kB/s; this is plenty for any link, and keeps max_backlog_bytes honest.
constexpr int kEventSndBuf = 128 * 1024;
constexpr const char* kBoundary = "validframe";
double now_s() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

std::string response(int code, const char* reason, const char* type, const std::string& body,
                     const std::string& extra = "") {
    std::ostringstream o;
    o << "HTTP/1.1 " << code << ' ' << reason << "\r\nContent-Type: " << type
      << "\r\nContent-Length: " << body.size() << "\r\nCache-Control: no-store\r\n"
      << "X-Content-Type-Options: nosniff\r\nConnection: close\r\n" << extra << "\r\n" << body;
    return o.str();
}

std::string json_response(int code, const char* reason, const std::string& body, const std::string& extra = "") {
    return response(code, reason, "application/json", body, extra);
}

std::string error_json(const std::string& msg) { return json::Object().add("ok", false).add("error", msg).str(); }

std::string lower(std::string s) {
    for (auto& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

std::string trim(const std::string& s) {
    const auto a = s.find_first_not_of(" \t");
    if (a == std::string::npos) return {};
    return s.substr(a, s.find_last_not_of(" \t\r") - a + 1);
}

// Header names lowercased; the first occurrence wins.
std::map<std::string, std::string> parse_headers(const std::string& head) {
    std::map<std::string, std::string> h;
    std::size_t pos = head.find("\r\n");
    while (pos != std::string::npos && pos + 2 < head.size()) {
        const auto next = head.find("\r\n", pos + 2);
        const std::string ln = head.substr(pos + 2, next == std::string::npos ? std::string::npos : next - pos - 2);
        const auto colon = ln.find(':');
        if (colon != std::string::npos) h.emplace(lower(trim(ln.substr(0, colon))), trim(ln.substr(colon + 1)));
        pos = next;
    }
    return h;
}

// "127.0.0.1:8080", "localhost", "[::1]:80" -> loopback.
bool loopback_host(const std::string& host_header) {
    std::string h = lower(host_header);
    if (!h.empty() && h[0] == '[') {
        const auto close = h.find(']');
        h = close == std::string::npos ? h : h.substr(1, close - 1);
        return h == "::1";
    }
    if (const auto colon = h.find(':'); colon != std::string::npos) h = h.substr(0, colon);
    return h == "localhost" || h.rfind("127.", 0) == 0;
}

std::string control_json(const Control& c) {
    std::string ch = "[";
    for (const auto& x : c.choices) {
        if (ch.size() > 1) ch += ',';
        ch += json::Object().add("value", x.value).add("label", x.label).str();
    }
    ch += "]";
    json::Object o;
    o.add("id", c.id).add("label", c.label).add("kind", kind_name(c.kind)).add("group", c.group)
        .add("help", c.help).add("confirm", c.confirm).add_raw("choices", ch);
    if (c.kind == Control::Kind::Toggle) o.add("value", c.value == "true");
    else if (c.kind == Control::Kind::Choice) o.add("value", c.value);
    else o.add_null("value");
    o.add("enabled", c.enabled);
    return o.str();
}

}  // namespace

const char* kind_name(Control::Kind k) {
    switch (k) {
        case Control::Kind::Button: return "button";
        case Control::Kind::Toggle: return "toggle";
        case Control::Kind::Choice: return "choice";
    }
    return "button";
}

struct Server::Client {
    enum class Kind { Request, Events, Preview, Snapshot, Listen };
    sock_t fd = kBad;
    std::string in, out;
    Kind kind = Kind::Request;
    bool closing = false;      // close once `out` is flushed
    bool loopback = false;     // peer address is 127.0.0.0/8
    std::string peer;
    double opened = 0;
    double last_send = 0;      // last byte sent (keepalive pings)
    double last_progress = 0;  // last time the backlog was empty or shrank (stall detection)
    int input = 0;                   // the input it looks at, from 0
    long long preview_seq = 0;       // Preview, Snapshot: the last picture sent, or not wanted
    int listen_l = 0, listen_r = 0;  // Listen: 0-based channels
    bool listen_all = false;         // Listen: every channel, odd left / even right
};

// What one input shows: its status, its preview and its sound for Listen.
struct Server::Input {
    // Under Server::mu_.
    std::string status = "{}";
    double status_at = 0;  // when set_status() last ran (0: never)

    // Which frames are taken (offer_frame's thread only, except the atomic).
    double next_due = 0;  // wall time the next preview frame is due
    double last_offer = 0, in_period = 0;
    bool color_seen = false;
    int chroma_skips = 0;
    std::atomic<bool> want_chroma{false};

    // The newest taken frame, waiting for the encoder.
    struct Picture {
        std::vector<std::uint8_t> luma;
        std::vector<std::uint8_t> chroma;  // Cb plane then Cr plane; empty: luma only
        int w = 0, h = 0, cw = 0, ch = 0;
        double t = 0;
    };
    std::mutex frame_mu;
    std::condition_variable frame_cv;
    Picture frame;
    bool fresh = false, stop = false;

    // The newest encoded picture, for the server thread.
    struct Jpeg {
        std::string data, meta;
    };
    std::mutex jpeg_mu;
    std::shared_ptr<const Jpeg> jpeg;
    std::atomic<long long> encoded{0};  // which one `jpeg` is, from 1
    std::thread encoder;

    // Audio offered since the server thread last took it, capped.
    std::mutex au_mu;
    std::vector<float> au_buf;
    int au_channels = 0;
    std::atomic<int> au_rate{48000};
    std::atomic<int> listeners{0};
};

Server::Server(Options opt) : opt_(std::move(opt)) {
    for (int i = 0; i < std::max(1, opt_.inputs); ++i) inputs_.push_back(std::make_unique<Input>());
    if (opt_.preview_fps <= 0) opt_.preview = false;
    opt_.preview_width = std::max(64, opt_.preview_width);
}

Server::Input* Server::input_at(int input) const {
    return input >= 0 && input < static_cast<int>(inputs_.size()) ? inputs_[static_cast<std::size_t>(input)].get() : nullptr;
}

Server::~Server() { stop(); }

std::string Server::url() const {
    const std::string host = opt_.host == "0.0.0.0" ? "localhost" : opt_.host;
    return "http://" + host + ":" + std::to_string(port_) + "/";
}

void Server::start() {
    load_ui();
    load_generator_password();
    load_labels();
#ifdef _WIN32
    static WsaInit wsa;
#endif
    sock_t s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == kBad) throw WebError("web: cannot create socket");
    int yes = 1;
#ifdef _WIN32
    // SO_REUSEADDR on Windows lets two programs listen on one port at once,
    // and either may get a connection. This refuses the second one.
    constexpr int kPortOption = SO_EXCLUSIVEADDRUSE;
#else
    constexpr int kPortOption = SO_REUSEADDR;  // no wait after a restart
#endif
    setsockopt(s, SOL_SOCKET, kPortOption, reinterpret_cast<const char*>(&yes), sizeof yes);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<unsigned short>(opt_.port));
    if (inet_pton(AF_INET, opt_.host.c_str(), &a.sin_addr) != 1) {
        close_sock(s);
        throw WebError("web: invalid listen address '" + opt_.host + "' (IPv4 dotted quad)");
    }
    if (::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ::listen(s, 16) != 0) {
        close_sock(s);
        throw WebError("web: cannot listen on " + opt_.host + ":" + std::to_string(opt_.port) +
                       " (port in use?)");
    }
    socklen_t len = sizeof a;
    getsockname(s, reinterpret_cast<sockaddr*>(&a), &len);
    port_ = ntohs(a.sin_port);
    set_nonblocking(s);
    listen_ = static_cast<std::intptr_t>(s);
    running_ = true;
    if (opt_.preview)
        for (auto& in : inputs_) in->encoder = std::thread([this, p = in.get()] { encode_loop(*p); });
    thread_ = std::thread([this] { loop(); });
}

void Server::stop() {
    if (!running_.exchange(false)) return;
    if (thread_.joinable()) thread_.join();
    for (auto& in : inputs_) {
        {
            std::lock_guard<std::mutex> lk(in->frame_mu);
            in->stop = true;
        }
        in->frame_cv.notify_all();
        if (in->encoder.joinable()) in->encoder.join();
    }
    close_sock(static_cast<sock_t>(listen_));
    listen_ = -1;
}

void Server::set_status(std::string json, int input) {
    std::lock_guard<std::mutex> lk(mu_);
    const double now = now_s();
    for (int i = 0; i < static_cast<int>(inputs_.size()); ++i) {
        if (input != kAllInputs && input != i) continue;
        Input& in = *inputs_[static_cast<std::size_t>(i)];
        in.status = json;
        in.status_at = now;
    }
}

std::string Server::alive_event(int input) {
    std::lock_guard<std::mutex> lk(mu_);
    const double at = inputs_[static_cast<std::size_t>(input)]->status_at;
    char age[32] = "null";
    if (at > 0) std::snprintf(age, sizeof age, "%.1f", now_s() - at);
    return std::string("event: alive\ndata: {\"status_age_s\":") + age + "}\n\n";
}

void Server::publish(const std::string& type, const std::string& json, int input) {
    std::string msg = "event: " + type + "\ndata: " + json + "\n\n";
    std::lock_guard<std::mutex> lk(mu_);
    pending_.push_back({input, std::move(msg)});
    while (pending_.size() > 4096) pending_.pop_front();  // server thread stalled: drop oldest
}

// ---- preview --------------------------------------------------------------

long long Server::preview_frames_encoded(int input) const {
    const Input* in = input_at(input);
    return in ? in->encoded.load() : 0;
}

bool Server::preview_wants_color(int input) const {
    const Input* in = input_at(input);
    return in && in->want_chroma.load(std::memory_order_relaxed);
}

void Server::offer_frame(const video::Frame& f, double stream_t, int input) {
    Input* p = input_at(input);
    if (!p || !opt_.preview || !f.data || f.width <= 0 || f.height <= 0) return;
    Input& in = *p;
    const double fps = opt_.preview_fps;
    const double now = now_s();
    // Input frame interval on the wall clock (smoothed), to tell whether the
    // next frame will be taken.
    if (in.last_offer > 0) {
        const double d = std::clamp(now - in.last_offer, 0.001, 0.2);
        in.in_period = in.in_period > 0 ? 0.9 * in.in_period + 0.1 * d : d;
    }
    in.last_offer = now;
    // Chroma is asked of the source only for frames likely to be taken, so
    // at 30 fps from 59.94 Hz every other frame costs no chroma unpack.
    auto want_next = [&](double next_due) {
        in.want_chroma.store(now + 1.25 * in.in_period >= next_due - 0.25 / fps, std::memory_order_relaxed);
    };
    // A fixed schedule (not "period since the last one taken"), with a
    // quarter-period of slack, so arrival jitter costs no frames: 30 fps from
    // a 59.94 Hz input is every second frame. After a gap the schedule
    // restarts rather than catching up in a burst.
    const double period = 1.0 / fps, due = in.next_due;
    if (now < due - 0.25 * period) {
        want_next(due);
        return;
    }
    // Due, and this source gives colour, but this frame came without it
    // (asked too late): take the next one instead of flashing a grey frame.
    // A source that stops giving colour falls back after three.
    if (!f.has_color() && in.color_seen && in.chroma_skips < 3) {
        ++in.chroma_skips;
        in.want_chroma.store(true, std::memory_order_relaxed);
        return;
    }
    in.chroma_skips = 0;
    in.color_seen = f.has_color();
    // The schedule follows the arrival phase a little (a quarter of each
    // taken frame's lateness, within the slack), so the chroma prediction
    // above stays right when frames arrive consistently late against where
    // the schedule was first anchored (timer jitter on a busy host).
    in.next_due = due + period < now ? now + period
                                     : due + period + 0.25 * std::clamp(now - due, -0.25 * period, 0.25 * period);
    want_next(in.next_due);
    {
        std::lock_guard<std::mutex> lk(in.frame_mu);
        Input::Picture& pic = in.frame;
        pic.luma.resize(static_cast<std::size_t>(f.width) * static_cast<std::size_t>(f.height));
        for (int y = 0; y < f.height; ++y)
            std::memcpy(pic.luma.data() + static_cast<std::size_t>(y) * f.width, f.data + y * f.stride,
                        static_cast<std::size_t>(f.width));
        if (f.has_color()) {
            const std::size_t plane = static_cast<std::size_t>(f.chroma_width) * static_cast<std::size_t>(f.chroma_height);
            pic.chroma.resize(2 * plane);
            for (int y = 0; y < f.chroma_height; ++y) {
                std::memcpy(pic.chroma.data() + static_cast<std::size_t>(y) * f.chroma_width, f.cb + y * f.chroma_stride,
                            static_cast<std::size_t>(f.chroma_width));
                std::memcpy(pic.chroma.data() + plane + static_cast<std::size_t>(y) * f.chroma_width,
                            f.cr + y * f.chroma_stride, static_cast<std::size_t>(f.chroma_width));
            }
            pic.cw = f.chroma_width;
            pic.ch = f.chroma_height;
        } else {
            pic.chroma.clear();
            pic.cw = pic.ch = 0;
        }
        pic.w = f.width;
        pic.h = f.height;
        pic.t = stream_t;
        in.fresh = true;
    }
    in.frame_cv.notify_one();
}

void Server::encode_loop(Input& in) {
    this_thread_can_wait();  // a late preview picture is skipped; a late measurement is not
    Input::Picture pic;
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(in.frame_mu);
            in.frame_cv.wait(lk, [&] { return in.fresh || in.stop; });
            if (in.stop) return;
            in.fresh = false;
            std::swap(pic, in.frame);  // the buffers go back and forth
        }
        const int w = pic.w, h = pic.h, cw = pic.cw, ch = pic.ch;
        int ow = 0, oh = 0;
        // Not "small": rpcndr.h (via winsock2.h) defines it as a macro.
        auto scaled = jpeg::downscale(pic.luma.data(), w, h, w, opt_.preview_width, ow, oh);
        const bool color = cw > 0 && ch > 0 && pic.chroma.size() == 2 * static_cast<std::size_t>(cw) * ch;
        auto out = std::make_shared<Input::Jpeg>();
        if (color) {
            // Chroma straight from the source's subsampled planes to the
            // preview's 4:2:0 size, then BT.709 -> the BT.601 matrix JPEG
            // decoders assume (HD sources), at preview size where it is cheap.
            const int pcw = (ow + 1) / 2, pch = (oh + 1) / 2;
            const auto plane = static_cast<std::size_t>(cw) * ch;
            auto cb = jpeg::resize_area(pic.chroma.data(), cw, ch, cw, pcw, pch);
            auto cr = jpeg::resize_area(pic.chroma.data() + plane, cw, ch, cw, pcw, pch);
            if (h >= 720) jpeg::bt709_to_jfif(scaled.data(), ow, oh, cb.data(), cr.data());
            out->data = jpeg::encode_ycc420(scaled.data(), ow, oh, ow, cb.data(), cr.data(), pcw, opt_.preview_quality);
        } else {
            out->data = jpeg::encode_gray(scaled.data(), ow, oh, ow, opt_.preview_quality);
        }
        char meta[192];
        std::snprintf(meta, sizeof meta, "X-Stream-Time: %.3f\r\nX-Source-Size: %dx%d\r\nX-Preview-Color: %d\r\n", pic.t,
                      w, h, color ? 1 : 0);
        out->meta = meta;
        std::lock_guard<std::mutex> lk(in.jpeg_mu);
        in.jpeg = std::move(out);
        ++in.encoded;
    }
}

void Server::send_previews(std::vector<Client>& clients, double now) {
    for (auto& c : clients) {
        if (c.fd == kBad || (c.kind != Client::Kind::Preview && c.kind != Client::Kind::Snapshot)) continue;
        if (!c.out.empty()) continue;  // still sending the last picture: the ones in between are skipped
        Input& in = *inputs_[static_cast<std::size_t>(c.input)];
        if (in.encoded.load() == c.preview_seq) continue;
        std::shared_ptr<const Input::Jpeg> pic;
        {
            std::lock_guard<std::mutex> lk(in.jpeg_mu);
            pic = in.jpeg;
            c.preview_seq = in.encoded.load();
        }
        if (c.kind == Client::Kind::Preview) {
            c.out = std::string("--") + kBoundary + "\r\nContent-Type: image/jpeg\r\nContent-Length: " +
                    std::to_string(pic->data.size()) + "\r\n" + pic->meta + "\r\n" + pic->data + "\r\n";
            c.last_progress = now;
        } else {
            c.out = response(200, "OK", "image/jpeg", pic->data, pic->meta);
            c.kind = Client::Kind::Request;
            c.closing = true;
        }
    }
}

// ---- listen -----------------------------------------------------------------

namespace {
constexpr int kMaxListeners = 4;
constexpr double kListenHoldS = 1.0;      // audio held for the server thread at most
constexpr double kListenBacklogS = 0.5;   // a listener this far behind skips audio rather than lag
}  // namespace

void Server::offer_audio(std::span<const double> x, int channels, int sample_rate, int input) {
    Input* in = input_at(input);
    if (!in || in->listeners.load(std::memory_order_relaxed) == 0 || channels <= 0) return;
    in->au_rate = sample_rate;
    std::lock_guard<std::mutex> lk(in->au_mu);
    if (in->au_channels != channels) { in->au_buf.clear(); in->au_channels = channels; }
    const std::size_t cap = static_cast<std::size_t>(kListenHoldS * sample_rate) * static_cast<std::size_t>(channels);
    if (in->au_buf.size() + x.size() > cap) in->au_buf.clear();  // server thread fell behind: drop, don't grow
    in->au_buf.insert(in->au_buf.end(), x.begin(), x.end());
}

void Server::send_listen(std::vector<Client>& clients, double now, int input) {
    Input& in = *inputs_[static_cast<std::size_t>(input)];
    if (in.listeners.load() == 0) return;
    std::vector<float> a;
    int nch = 0;
    {
        std::lock_guard<std::mutex> lk(in.au_mu);
        a.swap(in.au_buf);
        nch = in.au_channels;
    }
    if (a.empty() || nch <= 0) return;
    const std::size_t frames = a.size() / static_cast<std::size_t>(nch);
    const std::size_t cap = static_cast<std::size_t>(kListenBacklogS * in.au_rate.load()) * 4;
    auto s16 = [](float v) {
        const float c = std::clamp(v, -1.0f, 1.0f) * 32767.0f;
        return static_cast<std::int16_t>(std::lround(c));
    };
    for (auto& c : clients) {
        if (c.fd == kBad || c.kind != Client::Kind::Listen || c.input != input) continue;
        if (c.out.size() > cap) continue;  // not keeping up: skip this audio
        const int l = std::min(c.listen_l, nch - 1), r = std::min(c.listen_r, nch - 1);
        // All channels: odd ones (1, 3, ...) left, even ones right, each side scaled
        // by 1/sqrt(n) so uncorrelated tones keep about one channel's loudness.
        const int nl = (nch + 1) / 2, nr = nch / 2;
        const float gl = 1.0f / std::sqrt(static_cast<float>(nl));
        const float gr = nr ? 1.0f / std::sqrt(static_cast<float>(nr)) : 0.0f;
        std::string pcm(frames * 4, '\0');
        for (std::size_t i = 0; i < frames; ++i) {
            const float* f = &a[i * static_cast<std::size_t>(nch)];
            float lf = f[l], rf = f[r];
            if (c.listen_all) {
                lf = rf = 0.0f;
                for (int k = 0; k < nch; k += 2) lf += f[k];
                for (int k = 1; k < nch; k += 2) rf += f[k];
                lf *= gl;
                rf = nr ? rf * gr : lf;
            }
            const std::int16_t lv = s16(lf);
            const std::int16_t rv = s16(rf);
            pcm[i * 4 + 0] = static_cast<char>(lv & 0xff);
            pcm[i * 4 + 1] = static_cast<char>((lv >> 8) & 0xff);
            pcm[i * 4 + 2] = static_cast<char>(rv & 0xff);
            pcm[i * 4 + 3] = static_cast<char>((rv >> 8) & 0xff);
        }
        if (c.out.empty()) c.last_progress = now;
        c.out += pcm;
    }
}

// ---- controls ---------------------------------------------------------------

void Server::set_controls(std::vector<Control> controls) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        controls_ = std::move(controls);
    }
    publish("controls", controls_json(nullptr));
}

std::vector<Action> Server::take_actions() {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<Action> a;
    a.swap(actions_);
    return a;
}

std::string Server::controls_json(const Client* c) {
    std::string list = "[";
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& x : controls_) {
            if (list.size() > 1) list += ',';
            list += control_json(x);
        }
    }
    list += "]";
    json::Object o;
    if (c) {
        o.add("access", opt_.controls ? "open" : "off").add("allowed", opt_.controls);
        if (!opt_.controls) o.add("reason", "controls are disabled in the configuration");
    }
    return o.add_raw("controls", list).str();
}

std::string Server::access_json() const {
    json::Object o;
    o.add("mode", opt_.controls ? "open" : "off").add("allowed", opt_.controls);
    if (!opt_.controls) o.add("reason", "controls are disabled in the configuration");
    return o.str();
}

void Server::handle_control(Client& c, const std::string& id, const std::string& body, const std::string& content_type,
                            const std::string& origin, const std::string& host) {
    if (!authorize(c, content_type, origin, host)) return;

    json::Value v;
    try {
        v = body.empty() ? json::Value::object({}) : json::parse(body);
    } catch (const std::exception&) {
        c.out = json_response(400, "Bad Request", error_json("body is not JSON"));
        return;
    }
    const json::Value* val = v.is_object() ? v.find("value") : nullptr;

    Action act;
    act.id = id;
    act.peer = c.peer;
    std::string err;
    int code = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = std::find_if(controls_.begin(), controls_.end(), [&](const Control& x) { return x.id == id; });
        if (it == controls_.end()) { code = 404; err = "no control '" + id + "'"; }
        else if (!it->enabled) { code = 409; err = "control '" + id + "' is not available now"; }
        else if (it->kind == Control::Kind::Toggle) {
            if (val && val->type() == json::Value::Type::Bool) act.value = val->as_bool() ? "true" : "false";
            else if (val && val->is_string() && (val->as_string() == "true" || val->as_string() == "false")) act.value = val->as_string();
            else { code = 400; err = "a toggle needs \"value\": true or false"; }
        } else if (it->kind == Control::Kind::Choice) {
            if (val && val->is_string() &&
                std::any_of(it->choices.begin(), it->choices.end(), [&](const Choice& x) { return x.value == val->as_string(); }))
                act.value = val->as_string();
            else { code = 400; err = "\"value\" must be one of the control's choices"; }
        }
        if (!code) {
            if (it->kind != Control::Kind::Button) it->value = act.value;
            actions_.push_back(act);
            while (actions_.size() > 256) actions_.erase(actions_.begin());
        }
    }
    if (code) {
        const char* reason = code == 404 ? "Not Found" : code == 409 ? "Conflict" : "Bad Request";
        c.out = json_response(code, reason, error_json(err));
        return;
    }
    if (!act.value.empty()) publish("controls", controls_json(nullptr));
    c.out = json_response(202, "Accepted", json::Object().add("ok", true).add("id", id).add("value", act.value).str());
}


// ---- generator --------------------------------------------------------------

void Server::set_generator_lock(std::string reason) {
    std::lock_guard<std::mutex> lk(mu_);
    gen_lock_ = std::move(reason);
}

void Server::set_generator_state(std::string json) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        gen_state_ = json;
    }
    if (opt_.generator) publish("generator", json);
}

void Server::add_note(std::string text) {
    std::lock_guard<std::mutex> lk(mu_);
    notes_.push_back(std::move(text));
    while (notes_.size() > 256) notes_.erase(notes_.begin());
}

std::vector<std::string> Server::take_notes() {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<std::string> n;
    n.swap(notes_);
    return n;
}

void Server::set_generator_layout(LayoutFn fn) {
    // layout_mu_ is held for the whole of a layout call, so clearing the
    // function waits for one in flight: the caller (genpanel::Panel::stop)
    // may destroy what the function captures as soon as this returns.
    std::lock_guard<std::mutex> call(layout_mu_);
    std::lock_guard<std::mutex> lk(mu_);
    gen_layout_ = std::move(fn);
}

std::vector<GeneratorAction> Server::take_generator_actions() {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<GeneratorAction> a;
    a.swap(gen_actions_);
    return a;
}

namespace {

std::string percent_decode(const std::string& s, bool& ok) {
    std::string out;
    ok = true;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '%') { out += s[i]; continue; }
        if (i + 2 >= s.size() || !std::isxdigit(static_cast<unsigned char>(s[i + 1])) ||
            !std::isxdigit(static_cast<unsigned char>(s[i + 2]))) { ok = false; return {}; }
        out += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16));
        i += 2;
    }
    return out;
}

const char* font_type(const std::string& name) {
    const std::string ext = lower(name.substr(name.rfind('.')));
    return ext == ".otf" ? "font/otf" : ext == ".ttc" ? "font/collection" : "font/ttf";
}

}  // namespace

// Writes `text` to a new file and moves it into place, so a failure leaves
// the old one whole.
static bool write_file(const std::string& name, const std::string& text, bool owner_only = false) {
    if (name.empty()) return false;
    const std::filesystem::path file(name), tmp(name + ".tmp");
    std::error_code ec;
    if (file.has_parent_path()) std::filesystem::create_directories(file.parent_path(), ec);
    bool ok = false;
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        std::error_code perm;  // best effort: Windows keeps the folder's permissions
        if (owner_only)
            std::filesystem::permissions(tmp, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write, perm);
        f << text << "\n";
        f.close();
        ok = !f.fail();
    }
    if (ok) { std::filesystem::rename(tmp, file, ec); ok = !ec; }
    if (!ok) std::filesystem::remove(tmp, ec);
    return ok;
}

// ---- channel names ----------------------------------------------------------

void Server::load_labels() {
    std::error_code ec;
    if (opt_.labels_file.empty() || !std::filesystem::exists(opt_.labels_file, ec)) return;
    try {
        opt_.channel_labels = idents::parse_labels(json::parse_file(opt_.labels_file));
    } catch (const std::exception&) {
        // A damaged file is ignored (the config's names apply); the next
        // save from the page replaces it.
    }
}

std::string Server::channel_label(int channel) const {
    std::lock_guard<std::mutex> lk(mu_);
    const auto it = opt_.channel_labels.find(channel);
    return it == opt_.channel_labels.end() ? std::string() : it->second;
}

void Server::handle_labels(Client& c, const std::string& method, const std::string& body, const std::string& content_type,
                           const std::string& origin, const std::string& host, const std::string& auth) {
    if (method == "GET" || method == "HEAD") {
        const std::string access = generator_access_json(auth, c.loopback && loopback_host(host));
        std::lock_guard<std::mutex> lk(mu_);
        std::string doc = idents::labels_json(opt_.channel_labels);
        doc.pop_back();
        c.out = json_response(200, "OK", doc + ",\"can_save\":" + (opt_.labels_file.empty() ? "false" : "true") + ",\"access\":" + access + "}");
        return;
    }
    if (method != "PUT" && method != "POST") {
        c.out = response(405, "Method Not Allowed", "text/plain", "\n", "Allow: GET, HEAD, PUT\r\n");
        return;
    }
    if (opt_.labels_file.empty()) {
        c.out = json_response(409, "Conflict", error_json("saving names is turned off (web.labels_file)"));
        return;
    }
    if (!authorize_generator(c, content_type, origin, host, auth)) return;
    std::map<int, std::string> labels;
    try {
        labels = idents::parse_labels(json::parse(body));
    } catch (const json::ParseError&) {
        c.out = json_response(400, "Bad Request", error_json("body is not JSON"));
        return;
    } catch (const idents::Invalid& e) {
        c.out = json_response(400, "Bad Request", error_json(e.what()));
        return;
    }
    const std::string doc = idents::labels_json(labels);
    if (!write_file(opt_.labels_file, doc)) {
        c.out = json_response(500, "Internal Server Error", error_json("the names could not be saved"));
        return;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        opt_.channel_labels = std::move(labels);
    }
    add_note("channel names changed (" + c.peer + ")");
    c.out = json_response(200, "OK", doc);
    return;
}

// ---- generator password -----------------------------------------------------

namespace {
constexpr std::size_t kMinPassword = 4, kMaxPassword = 128;
constexpr std::size_t kMaxGenSessions = 64;
constexpr std::size_t kMaxAnswer = 128, kMaxQuestion = 200;
}  // namespace

void Server::load_generator_password() {
    gen_password_.clear();
    gen_question_.clear();
    gen_answer_.clear();
    if (opt_.generator_password_file.empty()) return;
    std::error_code ec;
    // Anything but a clear "no such file" counts as set: a file that cannot
    // be read keeps the settings locked instead of opening them.
    if (!std::filesystem::exists(opt_.generator_password_file, ec) && !ec) return;
    gen_password_ = "unreadable";
    try {
        const auto doc = json::parse_file(opt_.generator_password_file);
        const std::string record = password::record_from(doc);
        if (record.empty()) return;
        gen_password_ = record;
        const std::string question = doc.string("question").value_or("");
        const auto* a = doc.find("answer");
        if (const std::string answer = a ? password::record_from(*a) : ""; !question.empty() && !answer.empty()) {
            gen_question_ = question;
            gen_answer_ = answer;
        }
    } catch (const std::exception&) {
    }
}

// Replaces the password file, and on success what is in memory.
bool Server::save_generator_password(const std::string& record, const std::string& question, const std::string& answer) {
    std::string doc = record;
    if (!question.empty())
        doc = record.substr(0, record.size() - 1) + ",\"question\":" + json::quote(question) + ",\"answer\":" + answer + "}";
    if (!write_file(opt_.generator_password_file, doc, true)) return false;
    gen_password_ = record;
    gen_question_ = question;
    gen_answer_ = answer;
    return true;
}

bool Server::generator_unlocked(const std::string& auth) const {
    bool ok = false;
    for (const auto& t : gen_sessions_) ok |= password::same(auth, "Bearer " + t);
    return ok;
}

std::string Server::generator_access_json(const std::string& auth, bool on_appliance) const {
    if (opt_.generator_password_file.empty()) return access_json();
    json::Object o;
    o.add("mode", "password").add("password_set", !gen_password_.empty());
    if (!opt_.controls) o.add("allowed", false).add("reason", "controls are disabled in the configuration");
    else if (generator_unlocked(auth)) o.add("allowed", true);
    else o.add("allowed", false).add("reason", "the generator settings are locked");
    if (!gen_question_.empty()) o.add("question", gen_question_);
    return o.add("can_set", opt_.controls && gen_password_.empty() && on_appliance).str();
}

bool Server::authorize(Client& c, const std::string& content_type, const std::string& origin,
                               const std::string& host) {
    if (!opt_.controls) { c.out = json_response(403, "Forbidden", error_json("controls are disabled")); return false; }
    if (lower(content_type).rfind("application/json", 0) != 0) {
        c.out = json_response(415, "Unsupported Media Type", error_json("Content-Type must be application/json"));
        return false;
    }
    if (!origin.empty() && origin != "http://" + host && origin != "https://" + host) {  // https: behind a proxy
        c.out = json_response(403, "Forbidden", error_json("cross-origin request refused"));
        return false;
    }
    return true;
}

bool Server::authorize_generator(Client& c, const std::string& content_type, const std::string& origin,
                                 const std::string& host, const std::string& auth) {
    if (opt_.generator_password_file.empty()) return authorize(c, content_type, origin, host);
    if (!authorize(c, content_type, origin, host)) return false;
    if (generator_unlocked(auth)) return true;
    c.out = json_response(401, "Unauthorized", error_json("generator password required"), "WWW-Authenticate: Bearer\r\n");
    return false;
}

void Server::handle_generator_password(Client& c, const std::string& what, const std::string& body,
                                       const std::string& content_type, const std::string& origin,
                                       const std::string& host, const std::string& auth) {
    if (opt_.generator_password_file.empty()) {
        c.out = json_response(409, "Conflict", error_json("the generator password is turned off in the configuration"));
        return;
    }
    if (!authorize(c, content_type, origin, host)) return;
    if (what == "lock") {
        std::erase_if(gen_sessions_, [&](const std::string& t) { return password::same(auth, "Bearer " + t); });
        c.out = json_response(200, "OK", json::Object().add("ok", true).str());
        return;
    }

    std::string given, current, question, answer;
    try {
        const auto v = json::parse(body);
        if (v.is_object()) {
            given = v.string("password").value_or("");
            current = v.string("current").value_or("");
            question = v.string("question").value_or("");
            answer = v.string("answer").value_or("");
        }
    } catch (const std::exception&) {
        c.out = json_response(400, "Bad Request", error_json("body is not JSON"));
        return;
    }
    const auto check = [&](const std::string& pw) {
        if (pw.size() <= kMaxPassword && password::verify(gen_password_, pw)) return true;
        c.out = json_response(401, "Unauthorized", error_json("wrong password"), "WWW-Authenticate: Bearer\r\n");
        return false;
    };

    const auto refuse = [&](const char* why) { c.out = json_response(400, "Bad Request", error_json(why)); };
    const auto save = [&](const std::string& record, const std::string& q, const std::string& a, const char* note) {
        if (!save_generator_password(record, q, a)) {
            c.out = json_response(500, "Internal Server Error", error_json("the change could not be saved"));
            return false;
        }
        add_note(std::string(note) + " (" + c.peer + ")");
        return true;
    };
    const bool good_password = given.size() >= kMinPassword && given.size() <= kMaxPassword;
    const char* const bad_password = "the password must be 4 to 128 characters";
    const std::string norm = password::normalize_answer(answer);
    const char* bad_question = question.find_first_not_of(" \t\r\n") == std::string::npos || question.size() > kMaxQuestion
                                   ? "the security question must be 1 to 200 characters"
                               : norm.empty() || norm.size() > kMaxAnswer ? "the answer must be 1 to 128 characters"
                                                                          : nullptr;

    if (what == "unlock") {
        if (gen_password_.empty()) { c.out = json_response(409, "Conflict", error_json("no generator password has been set")); return; }
        if (!check(given)) return;
    } else if (what == "question") {
        if (gen_password_.empty()) { c.out = json_response(409, "Conflict", error_json("no generator password has been set")); return; }
        if (bad_question) { refuse(bad_question); return; }
        if (!check(current)) return;
        if (!save(gen_password_, question, password::make_record(norm), "generator security question set")) return;
        c.out = json_response(200, "OK", json::Object().add("ok", true).str());
        return;
    } else if (what == "reset") {
        if (gen_answer_.empty()) { c.out = json_response(409, "Conflict", error_json("no security question has been set")); return; }
        if (!good_password) { refuse(bad_password); return; }
        if (norm.size() > kMaxAnswer || !password::verify(gen_answer_, norm)) {
            c.out = json_response(401, "Unauthorized", error_json("wrong answer"), "WWW-Authenticate: Bearer\r\n");
            return;
        }
        if (!save(password::make_record(given), gen_question_, gen_answer_, "generator password reset with the security question")) return;
        gen_sessions_.clear();
    } else {
        const bool first = gen_password_.empty();
        if (first) {
            // The first password: only at the analyzer itself, so nobody on
            // the network can claim the generator first.
            if (!c.loopback || !loopback_host(host)) {
                c.out = json_response(403, "Forbidden",
                                      error_json("set the first generator password in a browser on the analyzer itself"));
                return;
            }
        } else if (!check(current)) {
            return;
        }
        if (!good_password) { refuse(bad_password); return; }
        std::string q = gen_question_, a = gen_answer_;  // a change keeps the question
        if (first && !(question.empty() && answer.empty())) {
            if (bad_question) { refuse(bad_question); return; }
            q = question;
            a = password::make_record(norm);
        }
        if (!save(password::make_record(given), q, a, first ? "generator password set" : "generator password changed")) return;
        gen_sessions_.clear();  // every other browser has to unlock again
    }
    const std::string token = password::random_hex(24);
    gen_sessions_.push_back(token);
    if (gen_sessions_.size() > kMaxGenSessions) gen_sessions_.erase(gen_sessions_.begin());
    c.out = json_response(200, "OK", json::Object().add("ok", true).add("token", token).str());
}

void Server::handle_generator(Client& c, const std::string& method, const std::string& path, const std::string& body,
                              const std::string& content_type, const std::string& origin, const std::string& host,
                              const std::string& auth) {
    // The password also guards the channel names, which need no generator.
    if (path == "/api/generator/unlock" || path == "/api/generator/lock" || path == "/api/generator/password" ||
        path == "/api/generator/question" || path == "/api/generator/reset") {
        if (method != "POST") { c.out = response(405, "Method Not Allowed", "text/plain", "\n", "Allow: POST\r\n"); return; }
        handle_generator_password(c, path.substr(path.rfind('/') + 1), body, content_type, origin, host, auth);
        return;
    }
    if (!opt_.generator) { c.out = response(404, "Not Found", "text/plain", "not found\n"); return; }
    const std::string fonts_prefix = "/api/generator/fonts/";

    if (path == "/api/generator" && (method == "GET" || method == "HEAD")) {
        std::string st;
        {
            std::lock_guard<std::mutex> lk(mu_);
            st = gen_state_;
        }
        // The stored state plus this client's access, so the page knows
        // whether to offer editing.
        if (st.size() >= 2 && st.back() == '}')
            st = st.substr(0, st.size() - 1) + (st.size() > 2 ? "," : "") + "\"access\":" + generator_access_json(auth, c.loopback && loopback_host(host)) + "}";
        c.out = json_response(200, "OK", st);
        return;
    }
    if (path.rfind(fonts_prefix, 0) == 0 && (method == "GET" || method == "HEAD")) {
        bool ok = false;
        const std::string name = percent_decode(path.substr(fonts_prefix.size()), ok);
        const auto fonts = idents::font_list(opt_.fonts_dir);
        if (!ok || !idents::safe_font_name(name) || std::find(fonts.begin(), fonts.end(), name) == fonts.end()) {
            c.out = response(404, "Not Found", "text/plain", "no such font\n");
            return;
        }
        const auto p = std::filesystem::path(opt_.fonts_dir) / name;
        std::error_code ec;
        const auto size = std::filesystem::file_size(p, ec);
        if (ec || size > kMaxFontBytes) { c.out = response(404, "Not Found", "text/plain", "no such font\n"); return; }
        std::ifstream f(p, std::ios::binary);
        std::string data((std::istreambuf_iterator<char>(f)), {});
        c.out = response(200, "OK", font_type(name), data);
        return;
    }
    if (path == "/api/generator" && (method == "PUT" || method == "POST")) {
        if (!authorize_generator(c, content_type, origin, host, auth)) return;
        idents::Text t;
        try {
            t = idents::parse(json::parse(body), idents::font_list(opt_.fonts_dir));
        } catch (const json::ParseError&) {
            c.out = json_response(400, "Bad Request", error_json("body is not JSON"));
            return;
        } catch (const idents::Invalid& e) {
            c.out = json_response(400, "Bad Request", error_json(e.what()));
            return;
        }
        const std::string norm = idents::to_json(t);
        {
            std::lock_guard<std::mutex> lk(mu_);
            gen_actions_.push_back({GeneratorAction::Kind::Text, norm, c.peer});
        }
        c.out = json_response(202, "Accepted", json::Object().add("ok", true).add_raw("text", norm).str());
        return;
    }
    if (path == "/api/generator/layout" && method == "POST") {
        // Read-only, so open to every viewer; JSON only, so another site
        // cannot make a browser spend the appliance's CPU on it.
        if (lower(content_type).rfind("application/json", 0) != 0) {
            c.out = json_response(415, "Unsupported Media Type", error_json("Content-Type must be application/json"));
            return;
        }
        std::lock_guard<std::mutex> call(layout_mu_);
        LayoutFn fn;
        {
            std::lock_guard<std::mutex> lk(mu_);
            fn = gen_layout_;
        }
        if (!fn) { c.out = json_response(503, "Service Unavailable", error_json("no generator to lay out text")); return; }
        try {
            const idents::Text t = idents::parse(json::parse(body), idents::font_list(opt_.fonts_dir));
            // The rasterizing is the cost; a request that fails validation
            // above is cheap and is not counted.
            const double now = now_s();
            if (auto it = layout_last_.find(c.peer); it != layout_last_.end() && now - it->second < kLayoutIntervalS) {
                c.out = response(429, "Too Many Requests", "text/plain", "layout requests too fast\n", "Retry-After: 1\r\n");
                return;
            }
            if (layout_last_.size() > 256) layout_last_.clear();
            layout_last_[c.peer] = now;
            c.out = json_response(200, "OK", fn(t));
        } catch (const json::ParseError&) {
            c.out = json_response(400, "Bad Request", error_json("body is not JSON"));
        } catch (const idents::Invalid& e) {
            c.out = json_response(400, "Bad Request", error_json(e.what()));
        } catch (const std::exception& e) {
            c.out = json_response(422, "Unprocessable Entity", error_json(e.what()));
        }
        return;
    }
    if (path == "/api/generator/offsets" && (method == "PUT" || method == "POST")) {
        if (!authorize_generator(c, content_type, origin, host, auth)) return;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!gen_lock_.empty()) {
                c.out = json_response(409, "Conflict", error_json(gen_lock_));
                return;
            }
        }
        idents::Offsets o;
        try {
            o = idents::parse_offsets(json::parse(body));
        } catch (const json::ParseError&) {
            c.out = json_response(400, "Bad Request", error_json("body is not JSON"));
            return;
        } catch (const idents::Invalid& e) {
            c.out = json_response(400, "Bad Request", error_json(e.what()));
            return;
        }
        const std::string norm = idents::to_json(o);
        {
            std::lock_guard<std::mutex> lk(mu_);
            gen_actions_.push_back({GeneratorAction::Kind::Offsets, norm, c.peer});
        }
        c.out = json_response(202, "Accepted", json::Object().add("ok", true).add_raw("offsets", norm).str());
        return;
    }
    if (path == "/api/generator/tones" && (method == "PUT" || method == "POST")) {
        if (!authorize_generator(c, content_type, origin, host, auth)) return;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!gen_lock_.empty()) {
                c.out = json_response(409, "Conflict", error_json(gen_lock_));
                return;
            }
        }
        idents::Tones t;
        try {
            t = idents::parse_tones(json::parse(body));
        } catch (const json::ParseError&) {
            c.out = json_response(400, "Bad Request", error_json("body is not JSON"));
            return;
        } catch (const idents::Invalid& e) {
            c.out = json_response(400, "Bad Request", error_json(e.what()));
            return;
        }
        const std::string norm = "{\"tones\":" + idents::to_json(t) + "}";
        {
            std::lock_guard<std::mutex> lk(mu_);
            gen_actions_.push_back({GeneratorAction::Kind::Tones, norm, c.peer});
        }
        c.out = json_response(202, "Accepted", json::Object().add("ok", true).add_raw("tones", idents::to_json(t)).str());
        return;
    }
    if (path == "/api/generator/voice" && (method == "PUT" || method == "POST")) {
        if (!authorize_generator(c, content_type, origin, host, auth)) return;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!gen_lock_.empty()) {
                c.out = json_response(409, "Conflict", error_json(gen_lock_));
                return;
            }
        }
        gen::VoiceConfig v;
        try {
            v = idents::parse_voice(json::parse(body));
        } catch (const json::ParseError&) {
            c.out = json_response(400, "Bad Request", error_json("body is not JSON"));
            return;
        } catch (const idents::Invalid& e) {
            c.out = json_response(400, "Bad Request", error_json(e.what()));
            return;
        }
        const std::string norm = idents::to_json(v);
        {
            std::lock_guard<std::mutex> lk(mu_);
            gen_actions_.push_back({GeneratorAction::Kind::Voice, norm, c.peer});
        }
        c.out = json_response(202, "Accepted", json::Object().add("ok", true).add_raw("voice", norm).str());
        return;
    }
    if (path == "/api/generator/qr" && (method == "PUT" || method == "POST")) {
        if (!authorize_generator(c, content_type, origin, host, auth)) return;
        bool show = true;
        try {
            const auto v = json::parse(body);
            const auto* s = v.is_object() ? v.find("show") : nullptr;
            if (!s || s->type() != json::Value::Type::Bool) {
                c.out = json_response(400, "Bad Request", error_json("expected {\"show\": true|false}"));
                return;
            }
            show = s->as_bool();
        } catch (const json::ParseError&) {
            c.out = json_response(400, "Bad Request", error_json("body is not JSON"));
            return;
        }
        const std::string norm = json::Object().add("show", show).str();
        {
            std::lock_guard<std::mutex> lk(mu_);
            gen_actions_.push_back({GeneratorAction::Kind::Qr, norm, c.peer});
        }
        c.out = json_response(202, "Accepted", json::Object().add("ok", true).add("show_qr", show).str());
        return;
    }
    if (path == "/api/generator/picture" && (method == "PUT" || method == "POST")) {
        if (!authorize_generator(c, content_type, origin, host, auth)) return;
        std::string circle;
        bool edges = true;
        try {
            const auto v = json::parse(body);
            const auto* ci = v.is_object() ? v.find("circle") : nullptr;
            const auto* em = v.is_object() ? v.find("edge_markers") : nullptr;
            static const char* modes[] = {"off", "blits", "glits", "blank", "bounce"};
            const bool ok_circle = ci && ci->is_string() &&
                std::any_of(std::begin(modes), std::end(modes), [&](const char* m) { return ci->as_string() == m; });
            if (!ok_circle || !em || em->type() != json::Value::Type::Bool) {
                c.out = json_response(400, "Bad Request",
                    error_json("expected {\"circle\": \"off\"|\"blits\"|\"glits\"|\"blank\"|\"bounce\", \"edge_markers\": true|false}"));
                return;
            }
            circle = ci->as_string();
            edges = em->as_bool();
        } catch (const json::ParseError&) {
            c.out = json_response(400, "Bad Request", error_json("body is not JSON"));
            return;
        }
        const std::string norm = json::Object().add("circle", circle).add("edge_markers", edges).str();
        {
            std::lock_guard<std::mutex> lk(mu_);
            gen_actions_.push_back({GeneratorAction::Kind::Picture, norm, c.peer});
        }
        c.out = json_response(202, "Accepted", json::Object().add("ok", true).add("circle", circle).add("edge_markers", edges).str());
        return;
    }
    c.out = response(405, "Method Not Allowed", "text/plain", "\n");
}

// ---- requests -------------------------------------------------------------

void Server::close_client(Client& c) {
    if (c.fd != kBad) close_sock(c.fd);
    c.fd = kBad;
}

// ---- page layout defaults (readout columns) -----------------------------

namespace {

constexpr std::size_t kMaxColumns = 64;

bool column_key(const std::string& k) {
    if (k.empty() || k.size() > 32) return false;
    for (const char ch : k)
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-')) return false;
    return true;
}

// {"hidden": ["key", ...]} -> the keys, deduplicated, in order. Throws
// std::invalid_argument with a message for the operator.
std::vector<std::string> parse_hidden(const json::Value& cols) {
    if (!cols.is_object()) throw std::invalid_argument("\"columns\" must be an object");
    const auto* h = cols.find("hidden");
    if (!h || !h->is_array()) throw std::invalid_argument("\"columns.hidden\" must be an array of column keys");
    if (h->as_array().size() > kMaxColumns) throw std::invalid_argument("too many columns");
    std::vector<std::string> out;
    for (const auto& v : h->as_array()) {
        if (!v.is_string() || !column_key(v.as_string()))
            throw std::invalid_argument("column keys are 1-32 characters of a-z, 0-9, _ or -");
        if (std::find(out.begin(), out.end(), v.as_string()) == out.end()) out.push_back(v.as_string());
    }
    return out;
}

std::string hidden_json(const std::vector<std::string>& hidden) {
    std::string a = "[";
    for (const auto& k : hidden) {
        if (a.size() > 1) a += ',';
        a += json::quote(k);
    }
    return a + "]";
}

}  // namespace

void Server::load_ui() {
    ui_hidden_ = opt_.default_hidden_columns;
    ui_saved_ = false;
    if (opt_.ui_file.empty()) return;
    std::error_code ec;
    if (!std::filesystem::exists(opt_.ui_file, ec)) return;
    try {
        const auto doc = json::parse_file(opt_.ui_file);
        const auto* cols = doc.find("columns");
        if (!cols) return;
        ui_hidden_ = parse_hidden(*cols);
        ui_saved_ = true;
    } catch (const std::exception&) {
        // A damaged file is ignored (the config default applies); the next
        // save from the page replaces it.
        ui_hidden_ = opt_.default_hidden_columns;
    }
}

std::string Server::ui_json(const Client* c) {
    std::vector<std::string> hidden;
    bool saved = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        hidden = ui_hidden_;
        saved = ui_saved_;
    }
    const char* source = saved ? "saved" : opt_.default_hidden_columns.empty() ? "builtin" : "config";
    json::Object cols;
    cols.add_raw("hidden", hidden_json(hidden)).add("source", source)
        .add_raw("config_hidden", hidden_json(opt_.default_hidden_columns));
    json::Object o;
    o.add_raw("columns", cols.str()).add("can_save", !opt_.ui_file.empty());
    if (c) o.add_raw("access", access_json());
    return o.str();
}

namespace {
// A host name, IPv4 address or [IPv6], with an optional :port; or empty.
bool valid_ntp_host(const std::string& h) {
    if (h.size() > 253) return false;
    for (const char ch : h)
        if (!(std::isalnum(static_cast<unsigned char>(ch)) || ch == '.' || ch == '-' || ch == ':' || ch == '[' || ch == ']'))
            return false;
    return true;
}

std::string clock_settings_json(const utc::Status& st, const std::string& cfg_primary, const std::string& cfg_fallback,
                                bool can_save) {
    json::Object o;
    o.add("ntp_server", st.primary).add("fallback_server", st.fallback).add("in_use", st.server)
        .add("on_fallback", st.on_fallback).add("synced", st.synced)
        .add("config_ntp_server", cfg_primary).add("config_fallback_server", cfg_fallback)
        .add("default_ntp_server", utc::kDefaultNtpServer).add("default_fallback_server", utc::kDefaultNtpFallback)
        .add("can_save", can_save);
    if (st.error.empty()) o.add_null("error");
    else o.add("error", st.error);
    return o.str();
}
}  // namespace

void Server::handle_clock(Client& c, const std::string& method, const std::string& body, const std::string& content_type,
                          const std::string& origin, const std::string& host) {
    utc::Clock& clock = utc::process_clock();
    auto reply = [&] {
        return clock_settings_json(clock.status(), opt_.clock_config_primary, opt_.clock_config_fallback,
                                   !opt_.clock_file.empty());
    };
    if (method == "GET" || method == "HEAD") {
        c.out = json_response(200, "OK", reply());
        return;
    }
    if (method != "PUT" && method != "POST" && method != "DELETE") {
        c.out = response(405, "Method Not Allowed", "text/plain", "\n", "Allow: GET, HEAD, PUT, DELETE\r\n");
        return;
    }
    if (!authorize(c, method == "DELETE" ? std::string("application/json") : content_type, origin, host)) return;
    std::error_code ec;
    if (method == "DELETE") {
        if (!opt_.clock_file.empty()) std::filesystem::remove(opt_.clock_file, ec);
        clock.set_servers(opt_.clock_config_primary, opt_.clock_config_fallback);
    } else {
        std::string primary, fallback;
        try {
            const auto v = json::parse(body);
            if (!v.is_object()) throw std::invalid_argument("body must be an object");
            primary = v.string("ntp_server").value_or("");
            fallback = v.string("fallback_server").value_or("");
            if (!valid_ntp_host(primary) || !valid_ntp_host(fallback))
                throw std::invalid_argument("a server is a host name or address, optionally with :port");
        } catch (const json::ParseError&) {
            c.out = json_response(400, "Bad Request", error_json("body is not JSON"));
            return;
        } catch (const std::exception& e) {
            c.out = json_response(400, "Bad Request", error_json(e.what()));
            return;
        }
        if (!opt_.clock_file.empty()) {
            const std::filesystem::path p(opt_.clock_file), tmp = opt_.clock_file + ".tmp";
            if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
            bool ok = false;
            {
                std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
                if (f) {
                    f << json::Object().add("ntp_server", primary).add("fallback_server", fallback).str() << '\n';
                    ok = static_cast<bool>(f);
                }
            }
            if (ok) {
                std::filesystem::rename(tmp, p, ec);
                ok = !ec;
            }
            if (!ok) {
                std::filesystem::remove(tmp, ec);
                c.out = json_response(500, "Internal Server Error", error_json("cannot write " + opt_.clock_file));
                return;
            }
        }
        clock.set_servers(primary, fallback);
    }
    c.out = json_response(200, "OK", reply());
}

void Server::handle_ui(Client& c, const std::string& method, const std::string& body, const std::string& content_type,
                       const std::string& origin, const std::string& host) {
    if (method == "GET" || method == "HEAD") {
        c.out = json_response(200, "OK", ui_json(&c));
        return;
    }
    if (method != "PUT" && method != "POST" && method != "DELETE") {
        c.out = response(405, "Method Not Allowed", "text/plain", "\n", "Allow: GET, HEAD, PUT, DELETE\r\n");
        return;
    }
    // DELETE carries no body; accept it without a Content-Type but keep the
    // origin and access checks.
    if (!authorize(c, method == "DELETE" ? std::string("application/json") : content_type, origin, host)) return;
    if (opt_.ui_file.empty()) {
        c.out = json_response(409, "Conflict", error_json("no web.ui_file is configured, so defaults cannot be saved"));
        return;
    }
    const std::filesystem::path p(opt_.ui_file);
    std::error_code ec;
    if (method == "DELETE") {
        std::filesystem::remove(p, ec);
        if (ec) {
            c.out = json_response(500, "Internal Server Error", error_json("cannot remove " + opt_.ui_file + ": " + ec.message()));
            return;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            ui_hidden_ = opt_.default_hidden_columns;
            ui_saved_ = false;
        }
    } else {
        std::vector<std::string> hidden;
        try {
            const auto v = json::parse(body);
            const auto* cols = v.is_object() ? v.find("columns") : nullptr;
            if (!cols) throw std::invalid_argument("body needs \"columns\": {\"hidden\": [...]}");
            hidden = parse_hidden(*cols);
        } catch (const json::ParseError&) {
            c.out = json_response(400, "Bad Request", error_json("body is not JSON"));
            return;
        } catch (const std::exception& e) {
            c.out = json_response(400, "Bad Request", error_json(e.what()));
            return;
        }
        if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
        const std::filesystem::path tmp = p.string() + ".tmp";
        bool ok = false;
        {
            std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
            if (f) {
                f << json::Object().add_raw("columns", json::Object().add_raw("hidden", hidden_json(hidden)).str()).str() << '\n';
                ok = static_cast<bool>(f);
            }
        }
        if (ok) {
            std::filesystem::rename(tmp, p, ec);
            ok = !ec;
        }
        if (!ok) {
            std::filesystem::remove(tmp, ec);
            c.out = json_response(500, "Internal Server Error", error_json("cannot write " + opt_.ui_file));
            return;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            ui_hidden_ = std::move(hidden);
            ui_saved_ = true;
        }
    }
    const std::string st = ui_json(nullptr);
    publish("ui", st);
    c.out = json_response(200, "OK", st);
}

void Server::handle_request(Client& c) {
    const auto hdr_end = c.in.find("\r\n\r\n");
    const std::string head = c.in.substr(0, hdr_end);
    const auto headers = parse_headers(head);
    const auto hv = [&](const char* k) { const auto it = headers.find(k); return it == headers.end() ? std::string() : it->second; };
    std::size_t body_len = 0;
    if (const auto cl = hv("content-length"); !cl.empty()) {
        try { body_len = static_cast<std::size_t>(std::stoul(cl)); } catch (...) { body_len = kMaxBody + 1; }
    }
    c.closing = true;
    if (body_len > kMaxBody) {
        c.in.clear();
        c.out = response(413, "Payload Too Large", "text/plain", "\n");
        return;
    }
    if (c.in.size() < hdr_end + 4 + body_len) {  // body still arriving
        c.closing = false;
        return;
    }
    const std::string body = c.in.substr(hdr_end + 4, body_len);
    std::istringstream line(head.substr(0, head.find("\r\n")));
    std::string method, target;
    line >> method >> target;
    c.in.clear();
    const auto q = target.find('?');
    const std::string path = target.substr(0, q);
    auto arg = [&](const char* key) {  // a number in the query, 0 without it
        const std::string qs = q == std::string::npos ? std::string() : "&" + target.substr(q + 1);
        const std::string k = "&" + std::string(key) + "=";
        const auto at = qs.find(k);
        return at == std::string::npos ? 0 : std::atoi(qs.c_str() + at + k.size());
    };
    int input = arg("input") - 1;
    if (!input_at(input)) input = 0;
    const std::string control_prefix = "/api/controls/";

    if (method == "POST" && path.rfind(control_prefix, 0) == 0 && path.size() > control_prefix.size()) {
        handle_control(c, path.substr(control_prefix.size()), body, hv("content-type"), hv("origin"), hv("host"));
        return;
    }
    if (path == "/api/generator" || path.rfind("/api/generator/", 0) == 0) {
        handle_generator(c, method, path, body, hv("content-type"), hv("origin"), hv("host"), hv("authorization"));
        if (method == "HEAD") {
            const auto b = c.out.find("\r\n\r\n");
            if (b != std::string::npos) c.out.resize(b + 4);
        }
        return;
    }
    if (path == "/api/clock") {
        handle_clock(c, method, body, hv("content-type"), hv("origin"), hv("host"));
        if (method == "HEAD") {
            const auto b = c.out.find("\r\n\r\n");
            if (b != std::string::npos) c.out.resize(b + 4);
        }
        return;
    }
    if (path == "/api/labels") {
        handle_labels(c, method, body, hv("content-type"), hv("origin"), hv("host"), hv("authorization"));
        if (method == "HEAD") {
            const auto b = c.out.find("\r\n\r\n");
            if (b != std::string::npos) c.out.resize(b + 4);
        }
        return;
    }
    if (path == "/api/ui") {
        handle_ui(c, method, body, hv("content-type"), hv("origin"), hv("host"));
        if (method == "HEAD") {
            const auto b = c.out.find("\r\n\r\n");
            if (b != std::string::npos) c.out.resize(b + 4);
        }
        return;
    }
    if (method != "GET" && method != "HEAD") {
        c.out = response(405, "Method Not Allowed", "text/plain", "\n", "Allow: GET, HEAD\r\n");
        return;
    }
    if (path == "/" || path == "/index.html") {
        std::string page = kIndexHtml;
        if (!opt_.static_dir.empty()) {
            std::ifstream f(std::filesystem::path(opt_.static_dir) / "index.html", std::ios::binary);
            if (f) page.assign(std::istreambuf_iterator<char>(f), {});
        }
        c.out = response(200, "OK", "text/html; charset=utf-8", page);
    } else if (path == "/api/status") {
        std::string st;
        {
            std::lock_guard<std::mutex> lk(mu_);
            st = inputs_[static_cast<std::size_t>(input)]->status;
        }
        c.out = response(200, "OK", "application/json", st);
    } else if (path == "/api/controls") {
        c.out = response(200, "OK", "application/json", controls_json(&c));
    } else if (path == "/api/events") {
        if (n_clients_.load() >= opt_.max_clients) {
            c.out = response(503, "Service Unavailable", "text/plain", "too many clients\n", "Retry-After: 5\r\n");
        } else {
            std::string st;
            {
                std::lock_guard<std::mutex> lk(mu_);
                st = inputs_[static_cast<std::size_t>(input)]->status;
            }
            c.input = input;
            c.kind = Client::Kind::Events;
            c.closing = false;
            ++n_clients_;
            setsockopt(c.fd, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&kEventSndBuf), sizeof kEventSndBuf);
            c.out = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-store\r\n"
                    "Connection: keep-alive\r\nX-Accel-Buffering: no\r\n\r\nretry: 2000\n\n"
                    "event: status\ndata: " + st + "\n\n" + alive_event(input);  // how old that status already is
        }
    } else if (path == "/api/preview.mjpg" || path == "/api/preview.stream" || path == "/api/preview.jpg") {
        if (!opt_.preview) {
            c.out = response(503, "Service Unavailable", "text/plain", "preview is off\n");
        } else if (path == "/api/preview.jpg") {
            c.kind = Client::Kind::Snapshot;  // answered by the next encoded frame
            c.input = input;
            c.preview_seq = inputs_[static_cast<std::size_t>(input)]->encoded.load();
            c.closing = false;
        } else if (n_preview_.load() >= opt_.max_preview_clients) {
            c.out = response(503, "Service Unavailable", "text/plain", "too many preview viewers\n", "Retry-After: 5\r\n");
        } else {
            c.kind = Client::Kind::Preview;
            c.closing = false;
            c.input = input;
            c.preview_seq = inputs_[static_cast<std::size_t>(input)]->encoded.load();  // from the next one on
            ++n_preview_;
            // preview.stream: the same parts as plain bytes, for the page's
            // fetch() reader (Safari refuses to stream a multipart/x-mixed-replace
            // body to fetch(); it only shows one in an <img>).
            const bool raw = path == "/api/preview.stream";
            c.out = std::string("HTTP/1.1 200 OK\r\nContent-Type: ") +
                    (raw ? std::string("application/octet-stream")
                         : std::string("multipart/x-mixed-replace; boundary=") + kBoundary) +
                    "\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n";
        }
    } else if (path == "/api/listen.stream") {
        // ?l=CH&r=CH, 1-based; r=0 (or absent) plays l on both sides.
        // ?mix=all: every channel, odd ones left, even ones right.
        const bool all = q != std::string::npos &&
                         ("&" + target.substr(q + 1) + "&").find("&mix=all&") != std::string::npos;
        const int l = all ? 1 : arg("l"), r = all ? 0 : arg("r");
        if (l < 1 || l > 64 || r < 0 || r > 64) {
            c.out = response(400, "Bad Request", "text/plain", "l must be a channel 1-64, r a channel or 0\n");
        } else if (n_listen_.load() >= kMaxListeners) {
            c.out = response(503, "Service Unavailable", "text/plain", "too many listeners\n", "Retry-After: 5\r\n");
        } else {
            c.kind = Client::Kind::Listen;
            c.closing = false;
            c.input = input;
            c.listen_l = l - 1;
            c.listen_r = (r ? r : l) - 1;
            c.listen_all = all;
            ++n_listen_;
            ++inputs_[static_cast<std::size_t>(input)]->listeners;
            c.out = "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nCache-Control: no-store\r\n"
                    "X-Content-Type-Options: nosniff\r\nX-Sample-Rate: " + std::to_string(inputs_[static_cast<std::size_t>(input)]->au_rate.load()) +
                    "\r\nX-Channels: 2\r\nAccess-Control-Expose-Headers: X-Sample-Rate\r\nConnection: close\r\n\r\n";
        }
    } else if (path == "/favicon.ico") {
        c.out = "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n";
    } else {
        c.out = response(404, "Not Found", "text/plain", "not found\n");
    }
    if (method == "HEAD" && c.kind == Client::Kind::Request) {
        const auto b = c.out.find("\r\n\r\n");
        if (b != std::string::npos) c.out.resize(b + 4);
    }
}

void Server::loop() {
    const sock_t lsock = static_cast<sock_t>(listen_);
    std::vector<Client> clients;
    char buf[4096];
    bool streaming = false;  // someone watches a preview or listens
    while (running_.load()) {
        // Distribute published events.
        std::deque<Pending> msgs;
        {
            std::lock_guard<std::mutex> lk(mu_);
            msgs.swap(pending_);
        }
        double now = now_s();
        for (auto& c : clients) {
            if (c.fd == kBad) continue;
            if (c.kind == Client::Kind::Events) {
                if (c.out.empty()) c.last_progress = now;  // nothing owed: not stalled
                for (const auto& m : msgs)
                    if (m.input == kAllInputs || m.input == c.input) c.out += m.msg;
                if (c.out.empty() && now - c.last_send > kAliveS) c.out += alive_event(c.input);  // both ends notice a dead link
            } else if (c.kind == Client::Kind::Preview || c.kind == Client::Kind::Listen) {
                if (c.out.empty()) c.last_progress = now;
            } else if (c.kind == Client::Kind::Snapshot && now - c.opened > kSnapshotWaitS) {
                c.out = response(503, "Service Unavailable", "text/plain", "no frame\n");
                c.kind = Client::Kind::Request;
                c.closing = true;
            } else if (c.kind == Client::Kind::Request &&
                       (c.out.empty() ? now - c.opened > opt_.request_timeout_s : now - c.last_progress > opt_.stall_s)) {
                close_client(c);  // no whole request in time, or not reading its response
                continue;
            }
            // A client that stopped reading: its backlog has not moved for
            // stall_s, or has grown past the cap.
            if ((c.kind == Client::Kind::Events || c.kind == Client::Kind::Preview || c.kind == Client::Kind::Listen) &&
                (c.out.size() > opt_.max_backlog_bytes || (!c.out.empty() && now - c.last_progress > opt_.stall_s)))
                close_client(c);
        }
        send_previews(clients, now);
        for (int i = 0; i < static_cast<int>(inputs_.size()); ++i) send_listen(clients, now, i);

        fd_set rd, wr;
        FD_ZERO(&rd);
        FD_ZERO(&wr);
        FD_SET(lsock, &rd);
        sock_t maxfd = lsock;
        for (auto& c : clients) {
            if (c.fd == kBad) continue;
            FD_SET(c.fd, &rd);
            if (!c.out.empty()) FD_SET(c.fd, &wr);
            maxfd = std::max(maxfd, c.fd);
        }
        // The wait bounds publish latency, and the preview's: at full rate a
        // picture arrives every 16.7 ms and must be sent before the next.
        timeval tv{0, streaming ? 4000 : 20000};
        const int n = ::select(static_cast<int>(maxfd + 1), &rd, &wr, nullptr, &tv);
        if (n < 0) {  // e.g. EINTR; never spin on a persistent error
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        now = now_s();

        if (FD_ISSET(lsock, &rd)) {
            for (;;) {
                sockaddr_in peer{};
                socklen_t plen = sizeof peer;
                sock_t fd = ::accept(lsock, reinterpret_cast<sockaddr*>(&peer), &plen);
                if (fd == kBad) break;
                if (static_cast<int>(clients.size()) >= opt_.max_clients + opt_.max_preview_clients + 8) {
                    close_sock(fd);
                    continue;
                }
                set_nonblocking(fd);
#ifdef SO_NOSIGPIPE
                int one = 1;
                setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
                Client c;
                c.fd = fd;
                char ip[INET_ADDRSTRLEN] = "?";
                inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof ip);
                c.peer = ip;
                c.loopback = (ntohl(peer.sin_addr.s_addr) >> 24) == 127;
                c.opened = c.last_send = c.last_progress = now;
                clients.push_back(std::move(c));
            }
        }
        for (auto& c : clients) {
            if (c.fd == kBad) continue;
            if (FD_ISSET(c.fd, &rd)) {
                const auto r = ::recv(c.fd, buf, sizeof buf, 0);
                if (r <= 0) {
                    if (r == 0 || !would_block()) { close_client(c); continue; }
                } else if (c.kind == Client::Kind::Request && !c.closing) {
                    c.in.append(buf, static_cast<std::size_t>(r));
                    const auto hdr_end = c.in.find("\r\n\r\n");
                    if (hdr_end != std::string::npos) {
                        handle_request(c);
                        if (c.kind == Client::Kind::Snapshot) c.opened = now;
                    } else if (c.in.size() > kMaxRequest) {
                        c.out = response(431, "Request Header Fields Too Large", "text/plain", "\n");
                        c.closing = true;
                    }
                }
            }
            if (c.fd != kBad && !c.out.empty()) {
                const auto w = ::send(c.fd, c.out.data(), static_cast<int>(std::min<std::size_t>(c.out.size(), 1 << 16)),
                                      kSendFlags);
                if (w > 0) {
                    c.out.erase(0, static_cast<std::size_t>(w));
                    c.last_send = c.last_progress = now;
                } else if (!would_block()) {
                    close_client(c);
                }
            }
            if (c.fd != kBad && c.closing && c.out.empty()) close_client(c);
        }
        clients.erase(std::remove_if(clients.begin(), clients.end(), [](const Client& c) { return c.fd == kBad; }),
                      clients.end());
        int ev = 0, pv = 0, snap = 0, ls = 0;
        std::vector<int> listeners(inputs_.size(), 0);
        for (const auto& c : clients) {
            ls += c.kind == Client::Kind::Listen;
            if (c.kind == Client::Kind::Listen) ++listeners[static_cast<std::size_t>(c.input)];
            ev += c.kind == Client::Kind::Events;
            pv += c.kind == Client::Kind::Preview;
            snap += c.kind == Client::Kind::Snapshot;
        }
        n_clients_ = ev;
        n_preview_ = pv;
        n_listen_ = ls;
        for (std::size_t i = 0; i < inputs_.size(); ++i) inputs_[i]->listeners = listeners[i];
        streaming = pv + snap + ls > 0;
    }
    // Shutting down: deliver what was published last (typically the stop
    // record), giving clients a short grace period, then close.
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& c : clients)
            if (c.kind == Client::Kind::Events && c.fd != kBad)
                for (const auto& m : pending_)
                    if (m.input == kAllInputs || m.input == c.input) c.out += m.msg;
        pending_.clear();
    }
    const double deadline = now_s() + kShutdownGraceS;
    for (bool owed = true; owed && now_s() < deadline;) {
        owed = false;
        for (auto& c : clients) {
            if (c.fd == kBad || c.out.empty() || c.kind == Client::Kind::Preview) continue;
            const auto w = ::send(c.fd, c.out.data(), static_cast<int>(std::min<std::size_t>(c.out.size(), 1 << 16)),
                                  kSendFlags);
            if (w > 0) c.out.erase(0, static_cast<std::size_t>(w));
            else if (!would_block()) { close_client(c); continue; }
            owed = owed || !c.out.empty();
        }
        if (owed) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    for (auto& c : clients) close_client(c);
    n_clients_ = 0;
    n_preview_ = 0;
    n_listen_ = 0;
}

}  // namespace valid::web
