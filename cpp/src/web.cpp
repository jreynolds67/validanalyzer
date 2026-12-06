#include "valid/web.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#ifndef FD_SETSIZE
#define FD_SETSIZE 256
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
constexpr double kPingS = 15.0;
constexpr double kShutdownGraceS = 0.3;

double now_s() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

std::string response(int code, const char* reason, const char* type, const std::string& body,
                     const char* extra = "") {
    std::ostringstream o;
    o << "HTTP/1.1 " << code << ' ' << reason << "\r\nContent-Type: " << type
      << "\r\nContent-Length: " << body.size() << "\r\nCache-Control: no-store\r\n"
      << "X-Content-Type-Options: nosniff\r\nConnection: close\r\n" << extra << "\r\n" << body;
    return o.str();
}

}  // namespace

struct Server::Client {
    sock_t fd = kBad;
    std::string in, out;
    bool events = false;   // an event-stream client
    bool closing = false;  // close once `out` is flushed
    double last_send = 0;      // last byte sent (keepalive pings)
    double last_progress = 0;  // last time the backlog was empty or shrank (stall detection)
};

Server::Server(Options opt) : opt_(std::move(opt)) {}

Server::~Server() { stop(); }

std::string Server::url() const {
    const std::string host = opt_.host == "0.0.0.0" ? "localhost" : opt_.host;
    return "http://" + host + ":" + std::to_string(port_) + "/";
}

void Server::start() {
#ifdef _WIN32
    static WsaInit wsa;
#endif
    sock_t s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == kBad) throw WebError("web: cannot create socket");
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof yes);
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
    thread_ = std::thread([this] { loop(); });
}

void Server::stop() {
    if (!running_.exchange(false)) return;
    if (thread_.joinable()) thread_.join();
    close_sock(static_cast<sock_t>(listen_));
    listen_ = -1;
}

void Server::set_status(std::string json) {
    std::lock_guard<std::mutex> lk(mu_);
    status_ = std::move(json);
}

void Server::publish(const std::string& type, const std::string& json) {
    std::string msg = "event: " + type + "\ndata: " + json + "\n\n";
    std::lock_guard<std::mutex> lk(mu_);
    pending_.push_back(std::move(msg));
    while (pending_.size() > 4096) pending_.pop_front();  // server thread stalled: drop oldest
}

void Server::close_client(Client& c) {
    if (c.fd != kBad) close_sock(c.fd);
    c.fd = kBad;
}

void Server::handle_request(Client& c) {
    const auto eol = c.in.find("\r\n");
    std::istringstream line(c.in.substr(0, eol));
    std::string method, target;
    line >> method >> target;
    c.in.clear();
    const auto q = target.find('?');
    const std::string path = target.substr(0, q);
    c.closing = true;
    if (method != "GET" && method != "HEAD") {
        c.out = response(405, "Method Not Allowed", "text/plain", "read-only\n", "Allow: GET, HEAD\r\n");
    } else if (path == "/" || path == "/index.html") {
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
            st = status_;
        }
        c.out = response(200, "OK", "application/json", st);
    } else if (path == "/api/events") {
        if (n_clients_.load() > opt_.max_clients) {
            c.out = response(503, "Service Unavailable", "text/plain", "too many clients\n", "Retry-After: 5\r\n");
        } else {
            std::string st;
            {
                std::lock_guard<std::mutex> lk(mu_);
                st = status_;
            }
            c.events = true;
            c.closing = false;
            c.out = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-store\r\n"
                    "Connection: keep-alive\r\nX-Accel-Buffering: no\r\n\r\nretry: 2000\n\n"
                    "event: status\ndata: " + st + "\n\n";
        }
    } else if (path == "/favicon.ico") {
        c.out = "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n";
    } else {
        c.out = response(404, "Not Found", "text/plain", "not found\n");
    }
    if (method == "HEAD" && !c.events) {
        const auto body = c.out.find("\r\n\r\n");
        if (body != std::string::npos) c.out.resize(body + 4);
    }
}

void Server::loop() {
    const sock_t lsock = static_cast<sock_t>(listen_);
    std::vector<Client> clients;
    char buf[4096];
    while (running_.load()) {
        // Distribute published events.
        std::deque<std::string> msgs;
        {
            std::lock_guard<std::mutex> lk(mu_);
            msgs.swap(pending_);
        }
        const double now = now_s();
        for (auto& c : clients) {
            if (!c.events || c.fd == kBad) continue;
            if (c.out.empty()) c.last_progress = now;  // nothing owed: not stalled
            for (const auto& m : msgs) c.out += m;
            if (c.out.empty() && now - c.last_send > kPingS) c.out += ": ping\n\n";  // detects dead peers
            // A client that stopped reading: its backlog has not moved for
            // stall_s, or has grown past the cap.
            if (c.out.size() > opt_.max_backlog_bytes || (!c.out.empty() && now - c.last_progress > opt_.stall_s))
                close_client(c);
        }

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
        timeval tv{0, 50000};  // also the publish latency bound
        const int n = ::select(static_cast<int>(maxfd + 1), &rd, &wr, nullptr, &tv);
        if (n < 0) continue;

        if (FD_ISSET(lsock, &rd)) {
            for (;;) {
                sock_t fd = ::accept(lsock, nullptr, nullptr);
                if (fd == kBad) break;
                if (static_cast<int>(clients.size()) >= opt_.max_clients + 4) { close_sock(fd); continue; }
                set_nonblocking(fd);
#ifdef SO_NOSIGPIPE
                int one = 1;
                setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
                Client c;
                c.fd = fd;
                c.last_send = c.last_progress = now;
                clients.push_back(std::move(c));
            }
        }
        for (auto& c : clients) {
            if (c.fd == kBad) continue;
            if (FD_ISSET(c.fd, &rd)) {
                const auto r = ::recv(c.fd, buf, sizeof buf, 0);
                if (r <= 0) {
                    if (r == 0 || !would_block()) { close_client(c); continue; }
                } else if (!c.events) {
                    c.in.append(buf, static_cast<std::size_t>(r));
                    if (c.in.find("\r\n\r\n") != std::string::npos) handle_request(c);
                    else if (c.in.size() > kMaxRequest) {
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
        n_clients_ = static_cast<int>(std::count_if(clients.begin(), clients.end(), [](const Client& c) { return c.events; }));
    }
    // Shutting down: deliver what was published last (typically the stop
    // record), giving clients a short grace period, then close.
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& c : clients)
            if (c.events && c.fd != kBad)
                for (const auto& m : pending_) c.out += m;
        pending_.clear();
    }
    const double deadline = now_s() + kShutdownGraceS;
    for (bool owed = true; owed && now_s() < deadline;) {
        owed = false;
        for (auto& c : clients) {
            if (c.fd == kBad || c.out.empty()) continue;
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
}

}  // namespace valid::web
