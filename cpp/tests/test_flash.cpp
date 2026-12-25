// video::detect_flashes: a flash is found where it is, deep or shallow, and a
// window without one gives none, however smooth the ripple in it.
#include "valid/video.hpp"

#include <cmath>
#include <cstdio>
#include <vector>

static int failures = 0;
static void expect(bool ok, const char* what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    failures += !ok;
}

// One second of pictures at 59.94: a baseline, a fine ripple as compression
// leaves it, and a dip of `depth` of the baseline, 21 pictures wide.
static std::vector<double> window(double baseline, double depth, double ripple) {
    std::vector<double> v(60, baseline);
    for (int i = 0; i < 60; ++i) {
        v[std::size_t(i)] += baseline * ripple * ((i * 7) % 5 - 2) / 2.0;
        const double x = (i - 41.0) / 10.5;
        if (std::abs(x) < 1) v[std::size_t(i)] -= baseline * depth * (1 - std::abs(x));
    }
    return v;
}

int main() {
    // The start of a real H.264 recording: read as a flash, it put the first
    // cycle 1138 ms off.
    expect(valid::video::detect_flashes(window(73, 0.00009, 0.000001)).empty(), "ripple alone is no flash");
    expect(valid::video::detect_flashes(window(73, 0.0002, 0.00001)).empty(), "nor the deepest ripple seen");
    expect(valid::video::detect_flashes(std::vector<double>(60, 73.0)).empty(), "nor a still picture");
    for (const double baseline : {200.0, 73.0, 8.0})
        for (const double depth : {0.9, 0.12, 0.085, 0.02}) {
            const auto e = valid::video::detect_flashes(window(baseline, depth, 0.0002));
            char what[96];
            std::snprintf(what, sizeof what, "a flash of %.3f on a baseline of %.0f is found in its place", depth, baseline);
            expect(e.size() == 1 && std::abs(e[0].vertex_frame - 41) < 0.05, what);
        }
    std::printf(failures ? "%d FAILED\n" : "all ok\n", failures);
    return failures ? 1 : 0;
}
