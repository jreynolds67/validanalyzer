#pragma once
// The JSON-lines log file, rotated so a service running for months stays
// bounded (audit 3 M3: ~160 MB a day, never rotated).
//
// `path` (logs/valid.jsonl) is the live file. At the first write of a new
// UTC day, or when it passes max_bytes, it is renamed to
// logs/valid-YYYY-MM-DD.jsonl (-2, -3 ... if that exists) and a new one is
// started; rotated files older than retention_days are deleted. A failed
// write sets failbit on the stream; the next write retries (re-opening
// the file), so a full disk that is cleared recovers on its own.
#include <cstdint>
#include <cstdio>
#include <ostream>
#include <streambuf>
#include <string>

namespace valid::logfile {

struct Options {
    std::string path;
    int retention_days = 30;                  // 0 = keep everything
    std::uint64_t max_bytes = 256ull << 20;   // 0 = no size limit
};

class RotatingLog final : public std::ostream {
public:
    // Opens (appends to) the live file; failbit set if it cannot.
    explicit RotatingLog(Options opt);
    ~RotatingLog() override;
    RotatingLog(const RotatingLog&) = delete;
    RotatingLog& operator=(const RotatingLog&) = delete;

    // The last write or open error ("" when the last write succeeded).
    const std::string& error() const { return buf_.error; }
    // For tests: the UTC day ("YYYY-MM-DD") the clock says it is.
    void set_today_for_test(std::string day) { buf_.fixed_day = std::move(day); }

private:
    struct Buf final : public std::streambuf {
        Options opt;
        std::FILE* f = nullptr;
        std::string day;        // UTC day of the live file's first line
        std::uint64_t size = 0;
        std::string pending, error, fixed_day;
        int overflow(int c) override;
        std::streamsize xsputn(const char* s, std::streamsize n) override;
        int sync() override;
        bool open();
        void rotate();
        void prune() const;
        std::string today() const;
    };
    Buf buf_;
};

}  // namespace valid::logfile
