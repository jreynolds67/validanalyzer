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
    // ST 2110 model: stamp every captured frame with the 90 kHz RTP
    // timestamp a PTP-locked card would give (valid/transport.hpp). Card
    // tick 0 is put on the PTP frame grid from the host clock; the source's
    // frames sit ptp_offset_ns after the grid (+ = late against house timing).
    bool ptp = false;
    long long ptp_offset_ns = 0;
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
    // ST 2110 model (MockOptions::ptp): move the source against the grid,
    // or stop stamping frames (as a card that lost its 2110 flow).
    void set_ptp(bool on, long long offset_ns);

    struct State;

private:
    std::shared_ptr<State> s_;
};

// The process-wide mock that open_card("mock") returns, created on first
// use with `opt` (later calls ignore `opt`).
std::shared_ptr<MockCard> shared_mock(const MockOptions& opt = {});

}  // namespace valid::decklink
