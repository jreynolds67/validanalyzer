#include "valid/log_writer.hpp"

#include "valid/logfile.hpp"

#include <utility>

namespace valid::logfile {

LogWriter::LogWriter(std::vector<std::ostream*> out, std::function<std::string(const std::string&)> make_event,
                     std::function<void(const std::string&, const std::string&)> on_change)
    : out_(std::move(out)), make_event_(std::move(make_event)), on_change_(std::move(on_change)) {
    thread_ = std::thread([this] { run(); });
}

LogWriter::~LogWriter() {
    {
        std::lock_guard lk(m_);
        quit_ = true;
    }
    cv_.notify_all();
    thread_.join();
}

void LogWriter::write(std::string line) {
    {
        std::lock_guard lk(m_);
        if (waiting_bytes_ + line.size() > kMaxWaitingBytes) {
            ++left_out_;
            return;
        }
        waiting_bytes_ += line.size();
        waiting_.push_back(std::move(line));
    }
    cv_.notify_one();
}

std::string LogWriter::error() const {
    std::lock_guard lk(m_);
    return error_;
}

void LogWriter::run() {
    for (;;) {
        std::string line;
        long long left_out = 0;
        {
            std::unique_lock lk(m_);
            cv_.wait(lk, [&] { return quit_ || !waiting_.empty(); });
            if (waiting_.empty()) return;
            line = std::move(waiting_.front());
            waiting_.pop_front();
            waiting_bytes_ -= line.size();
            if (waiting_.empty()) left_out = std::exchange(left_out_, 0);
        }
        write_now(line);
        if (left_out > 0) write_now(make_event_(std::to_string(left_out) + " log lines left out: the disk was too slow"));
    }
}

void LogWriter::write_now(const std::string& line) {
    std::string failed;
    for (auto* os : out_) {
        *os << line << '\n';
        os->flush();
        if (!os->good()) {
            failed = "log write failed";
            if (auto* rl = dynamic_cast<RotatingLog*>(os); rl && !rl->error().empty()) failed = rl->error();
            os->clear();  // retried with the next line
        }
    }
    bool changed;
    {
        std::lock_guard lk(m_);
        changed = failed.empty() != error_.empty();
        error_ = failed;
    }
    if (!changed) return;
    const std::string text = failed.empty() ? "log writes resumed" : failed;
    const std::string event = make_event_(text);
    for (auto* os : out_) {
        *os << event << '\n';
        os->flush();
        os->clear();
    }
    on_change_(event, text);
}

}  // namespace valid::logfile
