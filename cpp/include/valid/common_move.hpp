#pragma once
// What the channels' readings say about the card. It can put received sound
// somewhere else without a word (docs/FINDINGS.md 6.9, 6.16, 6.19): then every
// channel steps by the same amount, or, with the sound in pieces, each by
// another one, again and again.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace valid {

constexpr double kMovedMs = 0.5, kMovedAlikeMs = 0.1;   // a steady source varies by under 0.1 ms

// The card keeps received sound in blocks of 64 samples, and has moved it by
// whole ones, a sample more once. Two frames at 59.94 are 1.6 samples off.
constexpr double kCardBlock = 64, kCardBlockTol = 1.5;
inline std::optional<long> card_blocks(double ms) {
    const double samples = ms * 48;   // a card's sound is 48 kHz
    const double n = std::round(samples / kCardBlock);
    if (n == 0 || std::abs(samples - n * kCardBlock) > kCardBlockTol) return std::nullopt;
    return std::lround(n);
}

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
        double at_s = 0, ms = 0;               // the sound's own time; sound less picture
    };
    struct Move {
        double at_s = 0, by_ms = 0;
        std::optional<long> blocks;            // of the card's, when it is whole ones
        Values from;                           // every channel's value before it
    };
    enum class Torn { No, Suspected, Yes };

    // cycle_s: the test signal's, by the profile.
    explicit CommonMove(double cycle_s = 4.004) : cycle_s_(cycle_s) {}

    // The marks that were read together.
    std::optional<Move> add(const std::vector<Mark>& marks) {
        std::vector<Step> steps;
        for (const auto& m : marks)
            if (const auto s = step(m)) steps.push_back(*s);
        if (auto move = common(steps)) {
            move->from.clear();
            for (const auto& [key, was] : last_) move->from[key] = was.ms;
            for (const auto& [key, was] : before_) move->from[key] = was.ms;
            before_.clear();
            steps_.clear();
            for (const auto& m : marks) last_[m.key] = {m.at_s, m.ms};
            return move;
        }
        for (const auto& m : marks) {
            const auto it = last_.find(m.key);
            const double by = it != last_.end() ? m.ms - it->second.ms : 0;
            if (it != last_.end() && std::abs(by) < kMovedAlikeMs) {
                const auto s = settled_.find(m.key);
                settled_[m.key] = s != settled_.end() && std::abs(m.ms - s->second) < kMovedAlikeMs ? 0.75 * s->second + 0.25 * m.ms : m.ms;
            }
            const bool stepped = std::abs(by) >= kMovedMs;
            if (stepped) steps_[m.key].emplace_back(m.at_s, by);
            if (!before_.erase(m.key) && stepped) before_[m.key] = it->second;
            last_[m.key] = {m.at_s, m.ms};
            newest_ = std::max(newest_, m.at_s);
        }
        return std::nullopt;
    }
    std::optional<double> last(const Key& key) const {
        const auto it = last_.find(key);
        return it == last_.end() ? std::nullopt : std::optional(it->second.ms);
    }
    // Each channel's value when it last read the same twice running.
    const Values& settled() const { return settled_; }

    // The sound is in pieces: channels that step again within four cycles, at
    // the same time as others and not by what those step. One that is adjusted
    // steps with its partner or on its own, before or after the next one is.
    // Two such steps side by side are suspect; three, or two that go on, are
    // more than someone at the controls.
    Torn torn() {
        std::vector<const Steps*> ways;   // channels that step alike count once
        const auto alike = [](const Steps& a, const Steps& b) {
            return std::abs(a.back().second - b.back().second) <= kMovedAlikeMs &&
                   std::abs(a[a.size() - 2].second - b[b.size() - 2].second) <= kMovedAlikeMs;
        };
        for (auto& [key, s] : steps_) {
            while (!s.empty() && s.front().first < newest_ - 4.1 * cycle_s_) s.pop_front();
            if (s.size() >= 2 && std::none_of(ways.begin(), ways.end(), [&](const auto* w) { return alike(*w, s); })) ways.push_back(&s);
        }
        const auto beside = [](const Steps& a, const Steps& b) {
            return a.back().first >= b[b.size() - 2].first && b.back().first >= a[a.size() - 2].first;
        };
        std::size_t n = 0, long_ones = 0;
        for (const auto* a : ways)
            if (std::any_of(ways.begin(), ways.end(), [&](const auto* b) { return a != b && beside(*a, *b); })) {
                ++n;
                long_ones += a->size() >= 3;
            }
        return n >= 3 || long_ones >= 2 ? Torn::Yes : n ? Torn::Suspected : Torn::No;
    }

    void clear() {
        last_.clear();
        before_.clear();
        settled_.clear();
        steps_.clear();
        newest_ = -1e300;
    }

private:
    using Steps = std::deque<std::pair<double, double>>;   // when, by how much
    struct Was {
        double at_s = 0, ms = 0;
    };
    struct Step {
        double at_s = 0, by_ms = 0;
        std::optional<long> blocks;
    };
    std::optional<Step> step(const Mark& m) const {
        const auto b = before_.find(m.key);
        const auto l = last_.find(m.key);
        if (b == before_.end() && l == last_.end()) return std::nullopt;
        const Was& was = b != before_.end() ? b->second : l->second;
        Step s{m.at_s, m.ms - was.ms, std::nullopt};
        // The picture's reading wobbles by several samples on some sources,
        // so the sound is held against its own last mark, whole cycles
        // earlier. Unless the picture jumped as well: a new place in a clip.
        const double t = m.at_s - was.at_s;
        const double own = 1000 * (t - cycle_s_ * std::round((t - s.by_ms / 1000) / cycle_s_));
        s.blocks = card_blocks(std::abs(own - s.by_ms) < 1.0 ? own : s.by_ms);
        return s;
    }
    std::optional<Move> common(const std::vector<Step>& steps) const {
        if (steps.empty()) return std::nullopt;
        const Step& first = steps.front();
        const bool alike = std::all_of(steps.begin(), steps.end(), [&](const Step& s) {
            return std::abs(s.by_ms) >= kMovedMs && std::abs(s.by_ms - first.by_ms) <= kMovedAlikeMs;
        });
        // The card's blocks, in three channels of four.
        const Step* most = nullptr;
        for (const auto& s : steps) {
            const auto n = std::count_if(steps.begin(), steps.end(), [&](const Step& o) { return o.blocks == s.blocks; });
            if (s.blocks && std::size_t(4 * n) >= 3 * steps.size()) most = &s;
        }
        if (alike && steps.size() >= std::min<std::size_t>(2, last_.size()))
            return Move{first.at_s, first.by_ms, most ? most->blocks : std::nullopt, {}};
        // The others can be cut in pieces, but none of them stands still: in
        // a change of the source those that were not touched do.
        if (most && steps.size() >= 4 && std::none_of(steps.begin(), steps.end(), [](const Step& s) { return std::abs(s.by_ms) < kMovedAlikeMs; }))
            return Move{most->at_s, most->by_ms, most->blocks, {}};
        return std::nullopt;
    }

    double cycle_s_;
    std::map<Key, Was> last_, before_;   // before_: of those that stepped alone in their last cycle
    Values settled_;
    std::map<Key, Steps> steps_;         // those not common to all
    double newest_ = -1e300;
};

}  // namespace valid
