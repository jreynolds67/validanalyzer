// The rule for "every channel moved at once" (valid/common_move.hpp).
#include "valid/common_move.hpp"

#include <cstdio>

namespace {
int failures = 0;
void expect(bool ok, const char* what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}
// Sixteen channels, each with an offset of its own; even and odd ones step apart.
struct Source {
    valid::CommonMove moves;
    double t = 0;
    std::vector<valid::CommonMove::Mark> marks(double even_ms, double odd_ms, int from = 0, int step = 1) {
        std::vector<valid::CommonMove::Mark> v;
        for (int i = from; i < 16; i += step) v.push_back({{"VALID", i + 1}, t, i * 3.0 + (i % 2 ? odd_ms : even_ms)});
        return v;
    }
    // One cycle read in one go: by how much all moved, 0 for no such move.
    double cycle(double even_ms, double odd_ms) {
        t += 4.004;
        last = moves.add(marks(even_ms, odd_ms));
        return last ? last->by_ms : 0;
    }
    std::optional<valid::CommonMove::Move> last;
};
bool is(double a, double b) { return std::abs(a - b) < 1e-6; }
}  // namespace

int main() {
    {
        Source s;
        expect(is(s.cycle(0, 0), 0) && is(s.cycle(0.05, 0), 0), "a steady source has not moved");
        expect(std::abs(s.cycle(5, 5) - 5) < 0.1, "all channels in one cycle");
        expect(is(s.cycle(5, 5), 0), "once");
    }
    for (const double by : {-4.0 / 3, 981.35}) {
        Source s;
        s.cycle(0, 0);
        expect(is(s.cycle(0, by), 0), "half of the channels in one cycle");
        expect(is(s.cycle(by, by), by), "the others in the next: one move of all");
        expect(is(s.last->from.at({"VALID", 1}), 0) && is(s.last->from.at({"VALID", 2}), 3), "with the values from before it");
        expect(is(s.cycle(by, by), 0), "once");
    }
    {
        Source s;
        s.cycle(0, 0);
        s.cycle(0, -4);
        s.t += 4.004;
        const auto even = s.moves.add(s.marks(-4, -4, 0, 2)), odd = s.moves.add(s.marks(-4, -4, 1, 2));
        expect(even && is(even->by_ms, -4) && !odd, "the others read on their own");
    }
    {
        Source s;
        s.cycle(0, 0);
        expect(is(s.cycle(0, 5), 0) && is(s.cycle(0, 5), 0) && is(s.cycle(0, 5), 0), "a step of half the channels alone is the source's");
        expect(is(s.cycle(2, 7), 2), "and a later move of all is noticed");
        expect(is(s.cycle(7, 10), 0) && is(s.cycle(7, 10), 0), "different amounts are the source's");
    }
    {
        valid::CommonMove one;
        one.add({{{"VALID", 1}, 0, 0}});
        expect(one.add({{{"VALID", 1}, 4, 5}}).has_value(), "a single channel is all there is");
        one.add({{{"VALID", 2}, 4, 5}});
        expect(!one.add({{{"VALID", 1}, 8, 9}}), "one of two is not enough");
    }
    std::printf("%s\n", failures ? "FAILED" : "passed");
    return failures ? 1 : 0;
}
