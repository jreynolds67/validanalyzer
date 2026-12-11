// Audio meters (display only): sample peak, RMS and clip per channel,
// reset on every take.
#include "valid/json.hpp"
#include "valid/meter.hpp"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

using namespace valid;

namespace {
int failures = 0;
void expect(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}
double at(const json::Value& v, const char* key, int i) {
    const auto& x = v.find(key)->as_array()[static_cast<std::size_t>(i)];
    return x.is_null() ? NAN : x.as_number();
}
}  // namespace

int main() {
    meter::Meter m;
    expect(m.empty(), "starts empty");
    // 3 channels, 48 000 frames: ch1 a -18 dBFS-peak sine, ch2 silent, ch3 hits full scale once.
    const double a = std::pow(10.0, -18.0 / 20.0);
    std::vector<double> x(3 * 48000);
    for (int f = 0; f < 48000; ++f) {
        x[3 * f] = a * std::sin(2 * M_PI * 997.0 * f / 48000.0 + 0.3);
        x[3 * f + 2] = f == 100 ? -1.0 : 0.25;
    }
    m.push(x, 3);
    const auto v = json::parse(m.take_json());
    expect(v.number("channels") == 3, "channel count");
    expect(std::fabs(at(v, "peak_dbfs", 0) + 18.0) < 0.01, "sine peak reads -18.00 dBFS");
    expect(std::fabs(at(v, "rms_dbfs", 0) + 18.0 + 3.0103) < 0.02, "sine RMS is 3.01 dB below its peak");
    expect(std::isnan(at(v, "peak_dbfs", 1)) && std::isnan(at(v, "rms_dbfs", 1)), "silence -> null");
    expect(at(v, "peak_dbfs", 2) == 0.0 && v.find("clip")->as_array()[2].as_bool() &&
               !v.find("clip")->as_array()[0].as_bool(),
           "full-scale sample -> 0 dBFS and clip");
    expect(m.empty(), "take resets");
    m.push(std::vector<double>(3 * 10, 0.5), 3);
    const auto w = json::parse(m.take_json());
    expect(std::fabs(at(w, "peak_dbfs", 2) - meter::to_dbfs(0.5)) < 0.01 && !w.find("clip")->as_array()[2].as_bool(),
           "next interval starts fresh");
    std::printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
