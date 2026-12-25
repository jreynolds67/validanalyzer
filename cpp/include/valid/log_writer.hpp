#pragma once
// The JSON log lines, written on a thread of their own: a disk that is slow
// for a moment (123 ms for one line on the appliance PC) must not hold up
// the readings, the web page or the watchdogs of the service thread.
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <ostream>
#include <string>
#include <thread>
#include <vector>

namespace valid::logfile {

class LogWriter {
public:
    // Lines waiting for a disk that does not answer; past this the new ones
    // are left out, and counted.
    static constexpr std::size_t kMaxWaitingBytes = std::size_t(32) << 20;

    // Writes to every stream of `out`; they are this object's until it is
    // destroyed. A stream that stops taking lines (a full disk, a removed
    // drive) is reported once, on the other streams and to `on_change`, and
    // so is its taking them again. Both functions run on the writer's thread:
    // make_event turns a text into an event line.
    LogWriter(std::vector<std::ostream*> out, std::function<std::string(const std::string& text)> make_event,
              std::function<void(const std::string& event_line, const std::string& text)> on_change);
    // Writes what is waiting first.
    ~LogWriter();
    LogWriter(const LogWriter&) = delete;
    LogWriter& operator=(const LogWriter&) = delete;

    // Never waits for the disk.
    void write(std::string line);
    // Why lines are not written at the moment; empty when they are.
    std::string error() const;

private:
    void run();
    void write_now(const std::string& line);

    const std::vector<std::ostream*> out_;
    const std::function<std::string(const std::string&)> make_event_;
    const std::function<void(const std::string&, const std::string&)> on_change_;
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::deque<std::string> waiting_;
    std::size_t waiting_bytes_ = 0;
    long long left_out_ = 0;
    std::string error_;
    bool quit_ = false;
    std::thread thread_;
};

}  // namespace valid::logfile
