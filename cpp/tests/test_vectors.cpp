// Acceptance test: the C++ audio decoder against vectors exported from the
// frozen Python reference (python_deprecated/tests/export_vectors.py, spec 5.2c).
//
//   test_vectors <vectors-dir>
//
// Every case directory under <vectors-dir> holds audio.f64 and
// expected.txt. Pass criterion: identical structure (leg, gap and epoch
// counts) and every epoch within kEpochTolS of the reference. Exits 77
// (CTest "skipped") if the vectors have not been generated.

#include "valid/audio.hpp"

#include <algorithm>
#include <array>
#include <span>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace valid;

namespace {

constexpr double kEpochTolS = 1e-6;  // 0.001 ms acceptance (spec 5.2c)

struct ExpectedChannel {
    int channel = 0;
    double f0 = NAN;
    std::string leg;
    std::vector<std::array<double, 4>> gaps;  // coarse start, coarse end, stage1, final
    std::vector<double> epochs;
};

struct Case {
    std::string name;
    int fs = 0, channels = 0, lead = 0;
    std::size_t n = 0;
    std::vector<ExpectedChannel> expected;
};

bool load_case(const fs::path& dir, Case& c) {
    std::ifstream in(dir / "expected.txt");
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        std::string tag;
        ls >> tag;
        if (tag == "case") {
            ls >> c.name >> c.fs >> c.channels >> c.n >> c.lead;
        } else if (tag == "channel") {
            ExpectedChannel e;
            std::string f0s;
            std::size_t ng, ne;
            ls >> e.channel >> f0s >> e.leg >> ng >> ne;
            e.f0 = f0s == "nan" ? NAN : std::stod(f0s);
            c.expected.push_back(e);
        } else if (tag == "gap") {
            std::array<double, 4> g{};
            for (auto& v : g) ls >> v;
            c.expected.back().gaps.push_back(g);
        } else if (tag == "epoch") {
            double e;
            ls >> e;
            c.expected.back().epochs.push_back(e);
        }
    }
    return c.fs > 0;
}

std::vector<double> load_audio(const fs::path& file, std::size_t count) {
    std::vector<double> data(count);
    std::ifstream in(file, std::ios::binary);
    in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(count * sizeof(double)));
    if (static_cast<std::size_t>(in.gcount()) != count * sizeof(double)) data.clear();
    return data;  // little-endian float64; all supported targets are little-endian
}

bool run_case(const fs::path& dir) {
    Case c;
    if (!load_case(dir, c)) {
        std::cout << "  " << dir.filename().string() << ": cannot read expected.txt\n";
        return false;
    }
    const auto audio = load_audio(dir / "audio.f64", c.n * static_cast<std::size_t>(c.channels));
    if (audio.empty()) {
        std::cout << "  " << c.name << ": cannot read audio.f64\n";
        return false;
    }

    std::cout << "\n=== " << c.name << " (" << c.channels << " ch, " << c.n << " samples, lead "
              << c.lead << ") ===\n";
    std::printf("  %-3s %-6s %12s %14s %14s %14s  %s\n", "ch", "leg", "df0 Hz", "max d stage1",
                "max d final", "max d epoch", "result");
    bool ok = true;
    double worst_epoch = 0;
    const auto t_start = std::chrono::steady_clock::now();

    for (const auto& e : c.expected) {
        const std::span<const double> x(audio.data() + static_cast<std::size_t>(e.channel - 1) * c.n, c.n);
        const auto got = audio::audio_epochs(x, c.fs, c.lead);

        // Per-stage comparison, to localise any disagreement.
        double d_stage1 = 0, d_final = 0;
        std::size_t n_gaps = 0;
        if (got.f0_hz) {
            const auto env = audio::narrowband_envelope(x, c.fs, *got.f0_hz);
            const auto gaps = audio::find_gaps(env, c.fs);
            n_gaps = gaps.size();
            for (std::size_t i = 0; i < std::min(gaps.size(), e.gaps.size()); ++i) {
                const double s1 = audio::refine_gap_start(x, c.fs, gaps[i].start_s, *got.f0_hz);
                const double fin = audio::fit_gap_start(x, c.fs, s1, *got.f0_hz);
                d_stage1 = std::max(d_stage1, std::abs(s1 - e.gaps[i][2]));
                d_final = std::max(d_final, std::abs(fin - e.gaps[i][3]));
            }
        }

        bool ch_ok = std::string(audio::leg_name(got.leg)) == e.leg &&
                     got.epochs_s.size() == e.epochs.size() && n_gaps == e.gaps.size();
        double d_epoch = 0;
        if (ch_ok)
            for (std::size_t i = 0; i < e.epochs.size(); ++i)
                d_epoch = std::max(d_epoch, std::abs(got.epochs_s[i] - e.epochs[i]));
        ch_ok = ch_ok && d_epoch <= kEpochTolS;
        worst_epoch = std::max(worst_epoch, d_epoch);
        ok = ok && ch_ok;

        const double df0 = got.f0_hz ? *got.f0_hz - e.f0 : NAN;
        std::printf("  %-3d %-6s %12.3e %11.4f us %11.4f us %11.4f us  %s\n", e.channel,
                    audio::leg_name(got.leg), df0, d_stage1 * 1e6, d_final * 1e6, d_epoch * 1e6,
                    ch_ok ? "ok" : "FAIL");
        if (!ch_ok && (got.epochs_s.size() != e.epochs.size() || n_gaps != e.gaps.size()))
            std::printf("      structure: got %zu gaps / %zu epochs / %s, expected %zu / %zu / %s\n",
                        n_gaps, got.epochs_s.size(), audio::leg_name(got.leg), e.gaps.size(),
                        e.epochs.size(), e.leg.c_str());
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
    std::printf("  worst epoch disagreement %.4f us (limit %.1f us) -> %s   [%.1f s incl. per-stage re-run]\n",
                worst_epoch * 1e6, kEpochTolS * 1e6, ok ? "PASS" : "FAIL", secs);
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    const fs::path root = argc > 1 ? fs::path(argv[1]) : fs::path("build/vectors");
    if (!fs::is_directory(root)) {
        std::cout << "vectors not found at " << root.string()
                  << " -- run: .venv/bin/python python_deprecated/tests/export_vectors.py\n";
        return 77;
    }
    std::vector<fs::path> cases;
    for (const auto& entry : fs::directory_iterator(root))
        if (entry.is_directory() && fs::exists(entry.path() / "expected.txt")) cases.push_back(entry.path());
    std::sort(cases.begin(), cases.end());
    if (cases.empty()) {
        std::cout << "no vector cases under " << root.string() << "\n";
        return 77;
    }
    bool ok = true;
    for (const auto& c : cases) ok = run_case(c) && ok;
    std::cout << "\n" << (ok ? "ALL CASES PASS" : "FAILURES") << "\n";
    return ok ? 0 : 1;
}
