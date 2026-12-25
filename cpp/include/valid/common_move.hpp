#pragma once
// Did every channel's sound move at once? The card can shift received sound
// without a word (docs/FINDINGS.md 6.9, 6.16), and then all channels step by
// the same amount.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace valid {

// One LOCKED channel's new value against its last one.
struct ChannelStep {
    double at_s = 0;      // its new mark in the sound
    double from_ms = 0;
    double by_ms = 0;
    double expected_s() const { return at_s - by_ms / 1000; }   // the mark, had nothing moved
};

constexpr double kMovedMs = 0.5, kMovedAlikeMs = 0.1;   // a steady source varies by under 0.1 ms
// The left legs' marks and the right legs' lie about a second apart; those of
// one kind come together.
constexpr double kOtherLegsS = 0.25;

// The first one that moved, or null. `channels`: how many are LOCKED in all.
// The left and the right legs can come in one batch with the move between
// their marks: channels marked well before the first one that moved say
// nothing against it.
inline const ChannelStep* common_move(std::vector<ChannelStep>& steps, std::size_t channels) {
    std::stable_sort(steps.begin(), steps.end(),
                     [](const ChannelStep& a, const ChannelStep& b) { return a.expected_s() < b.expected_s(); });
    const auto first = std::find_if(steps.begin(), steps.end(),
                                    [](const ChannelStep& s) { return std::abs(s.by_ms) >= kMovedMs; });
    if (first == steps.end()) return nullptr;
    std::size_t moved = 0;
    for (const auto& s : steps) {
        if (std::abs(s.by_ms - first->by_ms) <= kMovedAlikeMs) ++moved;
        else if (s.expected_s() > first->expected_s() - kOtherLegsS) return nullptr;
    }
    return moved >= std::min<std::size_t>(2, channels) ? &*first : nullptr;
}

}  // namespace valid
