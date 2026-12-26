// Repair of the DeckLink IP HD Optical's repeated audio packets: found and
// redrawn whatever the block sizes, clean and self-repeating audio untouched,
// no sample or time lost.
#include "valid/repeat_repair.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

using namespace valid::repair;

namespace {
constexpr double kFs = 48000;
constexpr double kPi = 3.14159265358979323846;
int failures = 0;
void expect(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}
double s24(double v) { return std::round(v * 8388608.0) / 8388608.0; }

// Tones at -20 dBFS near 1 kHz, one frequency a pair, with a 100 ms gap a second.
std::vector<double> tones(std::size_t n, int ch, double f0 = 979.52) {
    std::vector<double> x(n * ch);
    for (std::size_t i = 0; i < n; ++i)
        for (int c = 0; c < ch; ++c) {
            const bool gap = i % 48000 >= 40000 && i % 48000 < 44800;
            x[i * ch + c] = gap ? 0.0 : s24(0.1 * std::sin(2 * kPi * (f0 + 5 * (c / 2)) * double(i) / kFs));
        }
    return x;
}
std::vector<double> with_repeats(const std::vector<double>& x, int ch, const std::vector<std::size_t>& at) {
    auto y = x;
    for (auto p : at)
        std::copy_n(x.begin() + std::ptrdiff_t((p - kDistance) * ch), kPacket * ch, y.begin() + std::ptrdiff_t(p * ch));
    return y;
}
// The first `early` channels one sample ahead of the rest, as at some openings.
std::vector<double> split(const std::vector<double>& x, int ch, int early) {
    auto y = x;
    const std::size_t n = x.size() / std::size_t(ch);
    for (std::size_t i = 0; i + 1 < n; ++i)
        for (int c = 0; c < early; ++c) y[i * ch + c] = x[(i + 1) * ch + c];
    return y;
}
struct Result {
    std::vector<double> x;
    bool times_ok = true;
    long long repaired = 0;
};
// sizes: 0 = 800/801 as the card delivers at 59.94, else random up to `sizes`.
Result run(const std::vector<double>& in, int ch, std::size_t sizes, unsigned seed = 1) {
    Result r;
    RepeatRepair rr;
    std::mt19937 rng(seed);
    auto sink = [&](std::span<const double> b, int c, double t) {
        if (c != ch || std::abs(t - (5.0 + double(r.x.size() / ch) / kFs)) > 1e-7) r.times_ok = false;
        r.x.insert(r.x.end(), b.begin(), b.end());
    };
    const std::size_t n = in.size() / ch;
    for (std::size_t i = 0, k = 0; i < n; ++k) {
        const std::size_t m = std::min(n - i, sizes ? 1 + rng() % sizes : std::size_t(800 + (k % 5 != 0)));
        rr.push(std::span<const double>(in.data() + i * ch, m * ch), ch, 5.0 + double(i) / kFs, kFs, sink);
        i += m;
    }
    rr.flush(sink);
    r.repaired = rr.repaired();
    return r;
}
double worst(const std::vector<double>& a, const std::vector<double>& b) {
    double w = 0;
    for (std::size_t i = 0; i < a.size(); ++i) w = std::max(w, std::abs(a[i] - b[i]));
    return w;
}
}  // namespace

int main() {
    const auto clean = tones(6 * 48000, 16);
    // The card's spacing: multiples of about 656.3 samples, on the 6-sample packets.
    std::vector<std::size_t> at;
    for (std::size_t p = 3300, k = 0; p + 20 < 6 * 48000; p += 6 * ((656 * (11 + 7 * (k++ % 5))) / 6)) {
        const auto in_s = p % 48000;
        if (in_s < 39000 || in_s > 48000 - 20) at.push_back(p);  // the gap's own cases are below
    }
    const auto faulty = with_repeats(clean, 16, at);
    for (std::size_t sizes : {std::size_t(0), std::size_t(5), std::size_t(40), std::size_t(3000)}) {
        const auto r = run(faulty, 16, sizes, unsigned(sizes) + 1);
        const std::string s = sizes ? "blocks up to " + std::to_string(sizes) : std::string("blocks of 800/801");
        expect(r.repaired == (long long)at.size(), s + ": " + std::to_string(r.repaired) + " of " + std::to_string(at.size()) + " repaired");
        expect(r.x.size() == clean.size() && r.times_ok, s + ": every sample passed on, times exact");
        const double e = r.x.size() == clean.size() ? worst(r.x, clean) : 1;
        std::printf("       largest error %.6f (before: %.4f)\n", e, worst(faulty, clean));
        expect(e < 0.002, s + ": redrawn within 2% of the tone's peak");
    }
    {
        const auto r = run(clean, 16, 0);
        expect(r.repaired == 0 && r.x == clean, "clean audio: nothing repaired, bit for bit the same");
    }
    for (int early : {2, 4, 10, 14}) {  // The card gave these channels one sample ahead of the rest.
        const auto want = split(clean, 16, early);
        const auto in = split(faulty, 16, early);
        for (std::size_t sizes : {std::size_t(0), std::size_t(5)}) {
            const auto r = run(in, 16, sizes, 3);
            const std::string s = "first " + std::to_string(early) + " channels one sample ahead, " + (sizes ? "small blocks" : "800/801");
            expect(r.repaired == (long long)at.size(), s + ": " + std::to_string(r.repaired) + " of " + std::to_string(at.size()) + " repaired");
            expect(r.x.size() == want.size() && r.times_ok && worst(r.x, want) < 0.002, s + ": redrawn, times exact");
        }
        const auto c = run(want, 16, 0);
        expect(c.repaired == 0 && c.x == want, "the same, clean: left alone");
    }
    {   // Some channels silent: the repeat shows in the others only, and counts once.
        auto quiet = clean;
        for (std::size_t i = 0; i < quiet.size() / 16; ++i)
            for (int c : {0, 1, 2, 3, 12, 13, 14, 15}) quiet[i * 16 + c] = 0;
        for (int early : {0, 2, 8}) {
            const auto want = split(quiet, 16, early);
            const auto r = run(split(with_repeats(quiet, 16, at), 16, early), 16, 0);
            expect(r.repaired == (long long)at.size() && worst(r.x, want) < 0.002,
                   "silent channels, first " + std::to_string(early) + " ahead: " + std::to_string(r.repaired) + " of " + std::to_string(at.size()));
        }
    }
    {   // Silence inside a tone and tone inside a gap, as seen on the SPG9000.
        const std::vector<std::size_t> g = {40000 + 300, 44800 + 306, 88000 + 1200};
        const auto r = run(with_repeats(clean, 16, g), 16, 0);
        expect(r.repaired == 3 && worst(r.x, clean) < 0.002, "a repeat across a gap's edge is found and redrawn");
    }
    {   // 1 kHz repeats every 64 ms by itself; random last bits make single packets match by chance.
        std::mt19937 rng(7);
        std::vector<double> x(4 * 48000 * 2);
        for (std::size_t i = 0; i < x.size() / 2; ++i)
            x[2 * i] = x[2 * i + 1] = s24(0.1 * std::sin(2 * kPi * 1000.0 * double(i) / kFs)) + double(rng() % 4 == 0) / 8388608.0;
        const auto r = run(x, 2, 0);
        expect(r.repaired == 0 && r.x == x, "steady 1 kHz tone left alone");
        const std::vector<double> quiet(3 * 48000 * 16, 0.0);
        const auto q = run(quiet, 16, 0);
        expect(q.repaired == 0 && q.x == quiet, "silence left alone");
    }
    {   // A break in time: held samples come out first, and the past is not compared across it.
        RepeatRepair rr;
        std::vector<double> times;
        std::size_t n = 0;
        auto sink = [&](std::span<const double> b, int, double t) { times.push_back(t); n += b.size() / 16; };
        rr.push(std::span<const double>(clean.data(), 4000 * 16), 16, 0.0, kFs, sink);
        rr.push(std::span<const double>(clean.data(), 4000 * 16), 16, 1.0, kFs, sink);
        rr.flush(sink);
        expect(n == 8000 && times.size() == 4 && std::abs(times[1] - double(4000 - kHold) / kFs) < 1e-9 && std::abs(times[2] - 1.0) < 1e-9 &&
                   rr.repaired() == 0,
               "a jump in time passes on what was held, then starts again");
    }
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
