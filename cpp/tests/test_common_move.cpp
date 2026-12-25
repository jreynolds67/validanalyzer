// The rule for "every channel moved at once" (valid/common_move.hpp).
#include "valid/common_move.hpp"

#include <cstdio>

namespace {
int failures = 0;
void expect(bool ok, const char* what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}
// Eight left legs marked at 10 s, eight right ones at 11.1 s, a little apart.
std::vector<valid::ChannelStep> batch(double left_ms, double right_ms) {
    std::vector<valid::ChannelStep> v;
    for (int i = 0; i < 16; ++i) {
        const double by = i % 2 ? right_ms : left_ms;
        v.push_back({(i % 2 ? 11.1 : 10.0) + i * 1e-5 + by / 1000, 0, by});
    }
    return v;
}
double move_of(std::vector<valid::ChannelStep> v, std::size_t channels = 16) {
    const auto* m = valid::common_move(v, channels);
    return m ? m->by_ms : 0;
}
}  // namespace

int main() {
    expect(move_of(batch(0, 0)) == 0, "a steady source has not moved");
    expect(move_of(batch(5, 5)) == 5, "all channels in one batch");
    expect(move_of(batch(0, -1.33)) == -1.33, "the move lies between the left legs and the right ones");
    expect(move_of(batch(0, 981.35)) == 981.35, "also by a second");
    expect(move_of(batch(-1.33, 0)) == 0, "the next batch: the left legs follow, no second move");
    expect(move_of(batch(5, 3)) == 0, "different amounts are the source's");
    auto v = batch(0, 0);
    for (const int i : {13, 15}) v[std::size_t(i)].by_ms = 2, v[std::size_t(i)].at_s += 0.002;
    expect(move_of(v) == 0, "two channels alone, marked last, are the source's");
    for (const int i : {13, 15}) v[std::size_t(i)].by_ms = 900, v[std::size_t(i)].at_s += 0.898;
    expect(move_of(v) == 0, "also by almost a second");
    expect(move_of({{11, 0, 5}}) == 0, "one channel of many is not enough");
    expect(move_of({{11, 0, 5}}, 1) == 5, "a single one is all there is");
    std::printf("%s\n", failures ? "FAILED" : "passed");
    return failures ? 1 : 0;
}
