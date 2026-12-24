// Repairs a DeckLink IP HD Optical input fault in the measurement audio.
//
// Measured on the card: two to three times a second, on any ST 2110-30
// sender, one received 6-sample audio packet is replaced on every channel by
// the packet from exactly 3072 samples (512 packets, 64 ms) earlier. The
// samples on both sides are right. Those 6 samples upset the tone and gap
// fits, so they are found and drawn again between their neighbours.
//
// A packet is a repeat when exactly 6 samples equal those from 3072 samples
// earlier on all channels, bit for bit, while the 6 samples before and the 6
// after differ clearly from theirs. Sound that itself repeats every 64 ms (a
// steady 1 kHz tone, silence) never meets that, and a repeat there does no
// harm. Clean audio passes through bit for bit.
//
// To see the samples after a packet, the last kHold samples are held back
// until the next push. Times stay exact; nothing is lost or added.
#pragma once

#include <cstddef>
#include <functional>
#include <span>
#include <vector>

namespace valid::repair {

inline constexpr std::size_t kPacket = 6;            // samples: 0.125 ms at 48 kHz
inline constexpr std::size_t kDistance = 512 * kPacket;
inline constexpr std::size_t kHold = 2 * kPacket - 1;
inline constexpr double kClearDifference = 1e-4;     // full scale = 1 (-80 dBFS)

class RepeatRepair {
public:
    // Receives interleaved audio and the stream time of its first sample.
    using Sink = std::function<void(std::span<const double>, int channels, double t_s)>;

    // One block of interleaved audio. A break in time or a new channel count
    // passes on what was held and starts again.
    void push(std::span<const double> interleaved, int channels, double t_s, double sample_rate, const Sink& sink);
    // Passes on what was held and forgets the past: at a discontinuity and at
    // the end.
    void flush(const Sink& sink);
    long long repaired() const { return repaired_; }

private:
    bool equals_past(std::size_t i) const;
    bool differs_clearly(std::size_t from) const;
    void redraw(std::size_t p);

    std::vector<double> raw_, out_;  // same samples; out_ has the repairs
    std::size_t ch_ = 0;
    std::size_t frames_ = 0;         // held in raw_ and out_
    std::size_t sent_ = 0;           // of those, passed on
    std::size_t scanned_ = 0;        // of those, compared with the past
    std::size_t run_ = 0;            // equal samples just before scanned_
    std::vector<std::size_t> candidates_;
    double fs_ = 0;
    double next_t_ = 0;              // expected time of the next push
    long long repaired_ = 0;
};

}  // namespace valid::repair
