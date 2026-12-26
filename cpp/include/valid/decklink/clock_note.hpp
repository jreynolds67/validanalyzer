// TEST ONLY, not to be merged: the card's clock, its frame boundary and this
// machine's time, noted with each picture and logged with the status, to find
// why Latency once sat 0.25 ms low until the output was opened again.
//
// The card's threads only store numbers they have read anyway: no call to the
// card, no lock, no wait.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <optional>

namespace valid::decklink {

struct ClockNote {
    std::int64_t card_us = 0;      // the card's hardware clock
    std::int64_t boundary_us = 0;  // the last frame boundary on it
    std::int64_t stamp_us = 0;     // input: the picture's stamp on it; output: when the picture leaves
    std::int64_t pc_ns = 0;        // utc::system_ns() at card_us
};

// One writer; a reader that meets it writing tries again.
class ClockNoteBox {
public:
    void put(const ClockNote& n) {
        const auto s = seq_.load(std::memory_order_relaxed);
        seq_.store(s + 1);
        v_[0].store(n.card_us);
        v_[1].store(n.boundary_us);
        v_[2].store(n.stamp_us);
        v_[3].store(n.pc_ns);
        seq_.store(s + 2);
    }
    std::optional<ClockNote> get() const {
        for (int i = 0; i < 100; ++i) {
            const auto s = seq_.load();
            if (s == 0) return std::nullopt;
            const ClockNote n{v_[0].load(), v_[1].load(), v_[2].load(), v_[3].load()};
            if (s % 2 == 0 && seq_.load() == s) return n;
        }
        return std::nullopt;
    }

private:
    std::atomic<std::uint64_t> seq_{0};
    std::array<std::atomic<std::int64_t>, 4> v_{};
};

}  // namespace valid::decklink
