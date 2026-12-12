// The rotating JSON-lines log (logfile.hpp): daily rotation, the size cap,
// retention, and recovery from a write failure.
#include "valid/logfile.hpp"

#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;
using namespace valid;

static int failures = 0;
#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            ++failures;                                                              \
        }                                                                            \
    } while (0)

static std::string slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

int main() {
    const fs::path dir = fs::temp_directory_path() / ("valid_logfile_test_" + std::to_string(::time(nullptr)));
    fs::remove_all(dir);
    fs::create_directories(dir);

    {   // Daily rotation and retention.
        std::ofstream(dir / "valid-2025-11-01.jsonl") << "old\n";   // past retention: deleted
        std::ofstream(dir / "valid-2025-12-20.jsonl") << "kept\n";  // within 30 days: kept
        std::ofstream(dir / "other-2025-01-01.jsonl") << "x\n";     // not ours: kept
        logfile::Options o;
        o.path = (dir / "valid.jsonl").string();
        o.retention_days = 30;
        logfile::RotatingLog log(o);
        log.set_today_for_test("2026-01-01");
        CHECK(log.good());
        log << "{\"a\":1}\n" << std::flush;
        log << "{\"a\":2}\n" << std::flush;
        log.set_today_for_test("2026-01-02");
        log << "{\"a\":3}\n" << std::flush;
        CHECK(log.good());
        CHECK(slurp(dir / "valid-2026-01-01.jsonl") == "{\"a\":1}\n{\"a\":2}\n");
        CHECK(slurp(dir / "valid.jsonl") == "{\"a\":3}\n");
        CHECK(!fs::exists(dir / "valid-2025-11-01.jsonl"));
        CHECK(fs::exists(dir / "valid-2025-12-20.jsonl"));
        CHECK(fs::exists(dir / "other-2025-01-01.jsonl"));
    }
    {   // Size cap: a second file on the same day gets a -2 suffix.
        logfile::Options o;
        o.path = (dir / "cap.jsonl").string();
        o.max_bytes = 100;
        logfile::RotatingLog log(o);
        log.set_today_for_test("2026-01-05");
        const std::string line(59, 'x');
        for (int i = 0; i < 3; ++i) log << line << '\n' << std::flush;
        CHECK(fs::file_size(dir / "cap.jsonl") == 60);
        CHECK(fs::file_size(dir / "cap-2026-01-05.jsonl") == 60);
        CHECK(fs::file_size(dir / "cap-2026-01-05-2.jsonl") == 60);
    }
    {   // A write that fails (the folder is a file) sets failbit and an
        // error; once the folder is back, the next line gets through.
        const fs::path bad = dir / "blocked";
        std::ofstream(bad) << "not a folder\n";
        logfile::Options o;
        o.path = (bad / "valid.jsonl").string();
        logfile::RotatingLog log(o);
        CHECK(!log.good());
        CHECK(!log.error().empty());
        log.clear();
        log << "{\"lost\":1}\n" << std::flush;
        CHECK(!log.good());
        log.clear();
        fs::remove(bad);
        fs::create_directories(bad);
        log << "{\"ok\":1}\n" << std::flush;
        CHECK(log.good());
        CHECK(log.error().empty());
        const std::string got = slurp(bad / "valid.jsonl");
        std::printf("after recovery the file holds: %s", got.c_str());
        CHECK(got.find("{\"ok\":1}\n") != std::string::npos);
    }
    fs::remove_all(dir);
    if (failures) { std::printf("%d failures\n", failures); return 1; }
    std::printf("logfile: all checks passed\n");
    return 0;
}
