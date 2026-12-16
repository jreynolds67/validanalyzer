// MockCard: a software DeckLink whose playout is wired to its own capture,
// the in-process stand-in for the spec 15.4 hardware loopback (generator
// out -> reader in on one card). It runs one card clock for both
// directions, as a real card's reference does:
//
//   card tick c          frame c, at c * fps_den / fps_num seconds
//   card sample n        n / sample_rate seconds; tick c spans samples
//                        [S(c), S(c+1)), S(c) = floor(c * rate * den / num)
//
// Playback started at tick i0 shows scheduled frame k at tick i0 + k and
// plays scheduled sample s at card sample S(i0) + s + audio_skew_samples.
// Capture delivers, for each tick, the frame on the wire and the samples of
// that tick, stamped with stream times counted from the tick capture began.
// Both i0 and the capture start are aligned to the tick period over which
// S(c) is exact (5 frames at 59.94), so every stamp is an exact integer.
//
// realtime = true paces ticks to the wall clock like hardware. realtime =
// false is lockstep: each tick waits until its frame and samples have been
// scheduled (the tests' faster-than-real-time mode); with no playback
// enabled it still paces to the wall clock so a bare capture does not spin.
#pragma once

#include "valid/decklink/card.hpp"

#include <memory>
#include <string>

namespace valid::decklink {

struct MockOptions {
    bool realtime = true;
    // Models the card's internal A/V skew (what K_in absorbs, spec 8.1):
    // positive = captured audio later than video by this many samples.
    long audio_skew_samples = 0;
    int max_audio_channels = 16;
    // Every Nth captured frame (0: never) comes with no audio packet, as
    // the SDK does at times; its samples arrive with the next frame's.
    int late_audio_every = 0;
    std::string name = "Mock DeckLink (loopback)";
    // Act as an ST 2110 card: each output completion carries an RTP
    // timestamp, PTP being the system clock plus ptp_offset_ns, and each
    // frame leaving output_latency_ns after its tick.
    bool st2110 = false;
    long long ptp_offset_ns = 0;
    long long output_latency_ns = 0;
};

class MockCard final : public Card {
public:
    explicit MockCard(MockOptions opt = {});
    ~MockCard() override;
    MockCard(const MockCard&) = delete;
    MockCard& operator=(const MockCard&) = delete;

    DeviceInfo info() const override;
    std::unique_ptr<Input> open_input() override;
    std::unique_ptr<Output> open_output() override;

    // Test hooks. pull_cable(true): capture reports no input source until
    // pull_cable(false). ticks(): card ticks elapsed.
    void pull_cable(bool pulled);
    long long ticks() const;

    struct State;

private:
    std::shared_ptr<State> s_;
};

// The process-wide mock that open_card("mock") returns, created on first
// use with `opt` (later calls ignore `opt`).
std::shared_ptr<MockCard> shared_mock(const MockOptions& opt = {});

}  // namespace valid::decklink
