// Embedded web server for the operator UI (spec 9.1).
//
// Dependency-free HTTP/1.1 over plain sockets (POSIX or Winsock), one
// background thread. Read-only:
//
//   GET /             the UI page (compiled in, or from static_dir)
//   GET /api/status   the latest display model (JSON)
//   GET /api/events   Server-Sent Events: every published line, by type
//
// The measurement thread only calls set_status() and publish(), which copy
// a string under a mutex and return. A client that stops reading is
// disconnected (stalled or over its backlog cap); nothing ever waits on a
// browser.
#pragma once

#include <atomic>
#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace valid::web {

struct Options {
    std::string host = "127.0.0.1";   // "0.0.0.0" for the plant network
    int port = 8080;                  // 0: any free port (tests)
    std::string static_dir;           // serve the page from here (development)
    int max_clients = 32;
    // An event-stream client is disconnected when its unsent backlog has not
    // moved for stall_s, or exceeds max_backlog_bytes.
    std::size_t max_backlog_bytes = 8u << 20;
    double stall_s = 5.0;
};

struct WebError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class Server {
public:
    explicit Server(Options opt);
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // Binds and starts the server thread. Throws WebError if the address
    // cannot be bound.
    void start();
    void stop();
    int port() const { return port_; }
    std::string url() const;

    // The display model served at /api/status and sent to new event clients.
    void set_status(std::string json);
    // One event to every event-stream client: `type` is the SSE event name,
    // `json` the data (one line).
    void publish(const std::string& type, const std::string& json);

    int clients() const { return n_clients_.load(); }

private:
    struct Client;
    void loop();
    void handle_request(Client& c);
    void close_client(Client& c);

    Options opt_;
    int port_ = 0;
    std::intptr_t listen_ = -1;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<int> n_clients_{0};

    std::mutex mu_;
    std::string status_ = "{}";
    std::deque<std::string> pending_;  // framed SSE messages not yet distributed
};

// The page compiled into the binary.
extern const char* const kIndexHtml;

}  // namespace valid::web
