#pragma once
// Did every channel's sound move at once? The card can shift received sound
// without a word (docs/FINDINGS.md 6.9, 6.16), and then all channels step by
// the same amount.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace valid {

constexpr double kMovedMs = 0.5, kMovedAlikeMs = 0.1;   // a steady source varies by under 0.1 ms

// Follows the channels' LOCKED values. A move that falls inside the short
// silence that marks the event is seen by some channels in this cycle and by
// the others in the next (one side is timed by the silence's end), so a step
// that only some made is held against the next cycle once more.
class CommonMove {
public:
    using Key = std::pair<std::string, int>;   // family, channel
    using Values = std::map<Key, double>;      // ms
    struct Mark {
        Key key;
        double at_s = 0, ms = 0;
    };
    struct Move {
        double at_s = 0, by_ms = 0;
        Values from;                           // every channel's value before it
    };

    // The marks that were read together.
    std::optional<Move> add(const std::vector<Mark>& marks) {
        std::size_t known = 0;
        bool alike = true;
        Move move;
        for (const auto& m : marks) {
            const auto by = step(m);
            if (!by) continue;
            if (!known++) move.at_s = m.at_s, move.by_ms = *by;
            alike = alike && std::abs(*by) >= kMovedMs && std::abs(*by - move.by_ms) <= kMovedAlikeMs;
        }
        if (known && alike && known >= std::min<std::size_t>(2, last_.size())) {
            move.from = last_;
            for (const auto& [key, ms] : before_) move.from[key] = ms;
            before_.clear();
            for (const auto& m : marks) last_[m.key] = m.ms;
            return move;
        }
        for (const auto& m : marks) {
            const auto it = last_.find(m.key);
            const bool stepped = it != last_.end() && std::abs(m.ms - it->second) >= kMovedMs;
            if (!before_.erase(m.key) && stepped) before_[m.key] = it->second;
            last_[m.key] = m.ms;
        }
        return std::nullopt;
    }
    const Values& last() const { return last_; }
    void clear() {
        last_.clear();
        before_.clear();
    }

private:
    std::optional<double> step(const Mark& m) const {
        if (const auto it = before_.find(m.key); it != before_.end()) return m.ms - it->second;
        if (const auto it = last_.find(m.key); it != last_.end()) return m.ms - it->second;
        return std::nullopt;
    }
    Values last_, before_;   // before_: of those that stepped alone in their last cycle
};

}  // namespace valid
