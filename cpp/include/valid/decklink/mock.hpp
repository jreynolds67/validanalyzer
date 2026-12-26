// MockCard: a software DeckLink whose playout is wired to its own capture
// (and to up to three more delayed captures, mock_tap),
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
#include <optional>
#include <string>
#include <vector>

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
    // timestamp the SDK describes for a PTP-locked card (valid/transport.hpp;
    // the DeckLink IP HD Optical does not give it). Card
    // tick 0 is put on the PTP frame grid from the host clock; the source's
    // frames sit ptp_offset_ns after the grid (+ = late against house timing).
    bool ptp = false;
    long long ptp_offset_ns = 0;
    // An ST 2110 card as the SDK describes it (the DeckLink IP HD Optical
    // gives no output timestamps): each output completion carries an RTP
    // timestamp, PTP being the system clock plus st2110_clock_offset_ns, and each
    // frame leaving output_latency_ns after its tick.
    bool st2110 = false;
    long long st2110_clock_offset_ns = 0;
    long long output_latency_ns = 0;
    // The output says where playback is (Output::stream_time_s, realtime
    // only), as a DeckLink does.
    bool stream_clock = true;
};

// Makes the mock pretend to be an ST 2110 card (DeckLink IP) for the
// diagnostics line: PTP state and flow SDPs. The SDPs are built from the
// running mode and channel count unless given here.
struct MockIp {
    bool ptp_locked = true;
    long long margin_ns = 25;          // the mock adds a few ns of wander
    long long loss_of_lock = 0;
    std::string grandmaster = "08-00-11-FF-FE-21-E4-74";
    // Input audio layout when no SDPs are given: one flow of every captured
    // channel with this ST 2110-30 channel-order ("" = none in the SDP).
    std::string channel_order;         // default: SMPTE2110.(ST,ST,...) to the channel count
    double ptime_ms = 1.0;
    // Real SDP texts to present as the input audio flows instead (in order).
    std::vector<std::string> audio_sdps;
};

// Hands a tap's frames over as a DeckLink does (realtime only): with one
// frame of delay a frame is complete at the tick, and the callback comes
// `after_ns` later. Taps are served in the order they were started, so give
// a later one no smaller a time.
struct MockHandover {
    long long after_ns = 0;
    bool stamped = true;   // false: a card without hardware time stamps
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
    st2110::CardReport ip_report() override;

    // Test hooks. pull_cable(true): capture reports no input source until
    // pull_cable(false). ticks(): card ticks elapsed.
    void pull_cable(bool pulled);
    // All received sound is later by `samples` from now on. By the card, as an
    // ST 2110 one after a short break in the sound: without a word, through
    // reopened inputs, until 2.1 s after Input::restart_sound() (set_ip()
    // first), silent until then if the input runs. Not by the card: the
    // signal itself is so, for good.
    void displace_sound(long samples, bool by_card = true);
    // The next Input::restart_sound() leaves the sound this much later, until
    // the one after it.
    void misplace_restart(long samples);
    // Every one from now on leaves it `samples` later than the one before; 0: ends that.
    void misplace_restarts(long samples);
    long long sound_restarts() const;
    // The next pictures come without their sound, on every input, and it does
    // not come later either; what follows is in its place.
    void lose_sound(int pictures);
    // nullopt (the default): an SDI card. Otherwise an ST 2110 card.
    void set_ip(std::optional<MockIp> ip);
    // A restart of Windows, to an ST 2110 card (set_ip() first): nothing is
    // connected to its input and the output's stream is off, until
    // Input::start() connects it again and Output::switch_on(). The first
    // tries at each are refused.
    void windows_restart(int refuse_input = 0, int refuse_output = 0);
    // What the input was connected to again with; empty: it was not.
    Routes connected_again() const;
    long long ticks() const;
    // System UTC at which the output's frame 0 left (realtime); 0: not playing.
    long long out_frame0_utc_ns() const;
    // ST 2110 model (MockOptions::ptp): move the source against the grid,
    // or stop stamping frames (as a card that lost its 2110 flow).
    void set_ptp(bool on, long long offset_ns);

    struct State;

private:
    friend std::shared_ptr<Card> mock_tap(std::shared_ptr<MockCard> card, int delay_frames, double audio_delay_ms,
                                           std::optional<MockHandover> handover);
    std::shared_ptr<State> s_;
};

// Another input of the same mock (up to 4 in all): a Card whose capture
// sees the wire `delay_frames` ticks late, as a second path from the same
// generator with a frame sync in it, its sound by the same time plus
// `audio_delay_ms`. Same card clock and PTP stamps (transport timing does
// not move; content timing does). Throws CardError on a bad delay.
std::shared_ptr<Card> mock_tap(std::shared_ptr<MockCard> card, int delay_frames, double audio_delay_ms = 0,
                               std::optional<MockHandover> handover = std::nullopt);

// The process-wide mock that open_card("mock") returns, created on first
// use with `opt` (later calls ignore `opt`).
std::shared_ptr<MockCard> shared_mock(const MockOptions& opt = {});

}  // namespace valid::decklink
