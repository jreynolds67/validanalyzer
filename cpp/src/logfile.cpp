#include "valid/logfile.hpp"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <system_error>

namespace fs = std::filesystem;

namespace valid::logfile {

RotatingLog::RotatingLog(Options opt) : std::ostream(nullptr) {
    buf_.opt = std::move(opt);
    rdbuf(&buf_);
    if (!buf_.open()) setstate(std::ios::failbit);
}

RotatingLog::~RotatingLog() {
    buf_.pubsync();
    if (buf_.f) std::fclose(buf_.f);
}

std::string RotatingLog::Buf::today() const {
    if (!fixed_day.empty()) return fixed_day;
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char b[16];
    std::strftime(b, sizeof b, "%Y-%m-%d", &tm);
    return b;
}

bool RotatingLog::Buf::open() {
    std::error_code ec;
    const fs::path p(opt.path);
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
    f = std::fopen(opt.path.c_str(), "ab");
    if (!f) {
        error = "cannot open log file '" + opt.path + "': " + std::strerror(errno);
        return false;
    }
    size = fs::file_size(p, ec);
    if (ec) size = 0;
    // An existing file is dated by its last change (a restart the next day
    // rotates yesterday's lines out at the first write).
    day = today();
    if (size > 0) {
        const auto mt = fs::last_write_time(p, ec);
        if (!ec) {
            const auto sys = std::chrono::time_point_cast<std::chrono::seconds>(
                mt - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
            const std::time_t t = std::chrono::system_clock::to_time_t(sys);
            std::tm tm{};
#ifdef _WIN32
            gmtime_s(&tm, &t);
#else
            gmtime_r(&t, &tm);
#endif
            char b[16];
            std::strftime(b, sizeof b, "%Y-%m-%d", &tm);
            if (fixed_day.empty()) day = b;
        }
    }
    return true;
}

void RotatingLog::Buf::rotate() {
    if (f) { std::fclose(f); f = nullptr; }
    const fs::path p(opt.path);
    const std::string stem = p.stem().string(), ext = p.extension().string();
    std::error_code ec;
    fs::path target;
    for (int k = 1;; ++k) {
        const std::string name = stem + "-" + day + (k > 1 ? "-" + std::to_string(k) : "") + ext;
        target = p.parent_path() / name;
        if (!fs::exists(target, ec)) break;
    }
    fs::rename(p, target, ec);  // on failure keep appending to the live file
    prune();
    open();
}

// Deletes rotated files (stem-YYYY-MM-DD[-k].ext) dated before today
// minus retention_days. Dates come from the name, not the file time.
void RotatingLog::Buf::prune() const {
    if (opt.retention_days <= 0) return;
    const fs::path p(opt.path);
    const std::string stem = p.stem().string() + "-", ext = p.extension().string();
    const std::string now = today();
    std::tm tm{};
    tm.tm_year = std::stoi(now.substr(0, 4)) - 1900;
    tm.tm_mon = std::stoi(now.substr(5, 2)) - 1;
    tm.tm_mday = std::stoi(now.substr(8, 2)) - opt.retention_days;
    tm.tm_hour = 12;
    std::mktime(&tm);  // normalises the day
    char cut[16];
    std::strftime(cut, sizeof cut, "%Y-%m-%d", &tm);
    std::error_code ec;
    const fs::path dir = p.has_parent_path() ? p.parent_path() : fs::path(".");
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.size() < stem.size() + 10 + ext.size() || name.compare(0, stem.size(), stem) != 0) continue;
        if (name.compare(name.size() - ext.size(), ext.size(), ext) != 0) continue;
        const std::string date = name.substr(stem.size(), 10);
        if (date.size() == 10 && date[4] == '-' && date[7] == '-' && date < cut) {
            std::error_code rm;
            fs::remove(it->path(), rm);
        }
    }
}

int RotatingLog::Buf::overflow(int c) {
    if (c != traits_type::eof()) pending.push_back(static_cast<char>(c));
    return traits_type::not_eof(c);
}

std::streamsize RotatingLog::Buf::xsputn(const char* s, std::streamsize n) {
    pending.append(s, static_cast<std::size_t>(n));
    return n;
}

int RotatingLog::Buf::sync() {
    if (pending.empty()) return 0;
    const std::string now = today();
    if (f && size > 0 && (now != day || (opt.max_bytes > 0 && size + pending.size() > opt.max_bytes))) rotate();
    if (!f && !open()) return -1;  // lines are kept and retried
    const std::size_t n = std::fwrite(pending.data(), 1, pending.size(), f);
    const bool ok = n == pending.size() && std::fflush(f) == 0;
    size += n;
    if (!ok) {
        error = "write to log file '" + opt.path + "' failed: " + std::strerror(errno);
        // Drop what was written; re-open on the next write.
        pending.erase(0, n);
        std::clearerr(f);
        std::fclose(f);
        f = nullptr;
        if (pending.size() > (1u << 20)) pending.clear();  // never hold more than 1 MB
        return -1;
    }
    if (size == n) day = now;  // first line of a fresh file
    pending.clear();
    error.clear();
    return 0;
}

}  // namespace valid::logfile
