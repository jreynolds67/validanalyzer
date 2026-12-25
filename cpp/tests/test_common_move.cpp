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
    // The card's blocks of 64 samples (4/3 ms each).
    constexpr double kBlock = 4.0 / 3;
    {
        // Picture and sound times as the card gives them: the reading is the
        // sound less the picture, less the source's own offset.
        const auto marks = [](int cycle, double sound_ms, double picture_ms) {
            std::vector<valid::CommonMove::Mark> v;
            for (int i = 0; i < 16; ++i) v.push_back({{"VALID", i + 1}, 4.004 * cycle + (sound_ms + i * 3.0) / 1000, sound_ms - picture_ms + i * 3.0});
            return v;
        };
        valid::CommonMove m;
        m.add(marks(1, 0, 0));
        const auto slip = m.add(marks(2, -kBlock, 0.12));
        expect(slip && slip->blocks == -1, "a block, though the picture's reading wobbled in the same cycle");
        const auto real = m.add(marks(3, -kBlock + 5, 0.12));
        expect(real && !real->blocks, "5 ms are no whole blocks");
        m.add(marks(4, -kBlock + 5, 0.12));
        const auto jump = m.add(marks(5, -kBlock + 5 + 300, 0.12 + 300 + kBlock));
        expect(jump && jump->blocks == -1, "picture and sound both jumped: what is left between them counts");
        m.add(marks(6, 0, 0));
        const auto far = m.add(marks(7, 981.35, 0));
        expect(far && far->blocks == 736, "736 blocks and a sample");
        expect(!valid::card_blocks(1000 * 2 / 59.94) && !valid::card_blocks(0.02) && !valid::card_blocks(1.0), "two frames at 59.94, noise and 1 ms are none");
    }
    // Every channel's own step, one cycle after the other.
    struct Steps {
        valid::CommonMove moves;
        std::vector<double> at = std::vector<double>(16, 0);
        double t = 0;
        bool moved = false;
        std::optional<long> blocks;
        valid::CommonMove::Torn cycle(const std::vector<std::pair<int, double>>& by = {}) {
            t += 4.004;
            for (const auto& [c, ms] : by) at[std::size_t(c)] += ms;
            std::vector<valid::CommonMove::Mark> v;
            for (int i = 0; i < 16; ++i) v.push_back({{"VALID", i + 1}, t + at[std::size_t(i)] / 1000, at[std::size_t(i)]});
            const auto m = moves.add(v);
            moved = m.has_value();
            blocks = m ? m->blocks : std::nullopt;
            return moves.torn();
        }
    };
    using Torn = valid::CommonMove::Torn;
    {
        Steps s;
        s.cycle();
        std::vector<std::pair<int, double>> most, half;
        for (int i = 0; i < 16; ++i) most.emplace_back(i, i < 13 ? -kBlock : -0.7 - 0.2 * i);
        for (int i = 0; i < 8; ++i) half.emplace_back(i, -kBlock);
        s.cycle(most);
        expect(s.moved && s.blocks == -1, "nearly every channel by a block, the others in pieces");
        s.cycle();
        s.cycle(half);
        const bool first = s.moved;
        s.cycle();
        expect(!first && !s.moved, "half of them by a block, the others still: the source's");
    }
    {
        Steps s;
        s.cycle();
        expect(s.cycle({{0, 2.1}, {1, -1.3}, {4, 0.8}}) == Torn::No, "channels changed once, each by its own amount: the source's");
        expect(s.cycle({{0, -1.7}, {1, 2.2}}) == Torn::Suspected, "two of them again: suspect");
        expect(s.cycle({{4, 1.9}}) == Torn::Yes, "a third: in pieces");
        for (int i = 0; i < 5; ++i) s.cycle();
        expect(s.moves.torn() == Torn::No, "steady again");
    }
    {
        Steps s;
        s.cycle();
        Torn worst = Torn::No;
        for (int i = 0; i < 6; ++i) worst = std::max(worst, s.cycle({{2, 1.0 + i}}));
        for (int i = 0; i < 6; ++i) worst = std::max(worst, s.cycle({{6, 1.0 + i}, {7, 1.0 + i}}));
        expect(worst == Torn::No, "one channel adjusted again and again, then a pair: the source's");
    }
    std::printf("%s\n", failures ? "FAILED" : "passed");
    return failures ? 1 : 0;
}
