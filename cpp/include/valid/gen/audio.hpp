// VALID 16-channel tone sequence synthesis (spec 15.1, FINDINGS.md 1-2).
//
// One cycle of every channel is rendered once into a buffer of exactly
// samples_per_cycle() samples and looped. Carriers are integer cycles per
// buffer, so the loop is bit-exact phase-continuous -- the property
// measured in the reference recording. Gates are hard mutes on both edges.
#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "valid/gen/format.hpp"

namespace valid::gen {

constexpr int kChannels = 16;

// Measured group carriers as integer cycles per 4.004 s sequence
// (FINDINGS.md section 1). Kept as integers: the integer relationship is
// what must be preserved exactly.
constexpr std::array<int, 8> kCyclesPerSeq5994 = {
    3922, 1732, 3962, 1748, 4025, 1779, 4060, 1796};

struct AudioConfig {
    int sample_rate = 48000;
    double tone_dbfs = -20.0;        // peak level; spec range -30..-12
    double gap_s = 0.375;            // decay start to attack start
    double right_leg_gap1_s = 0.750; // right legs' two gap starts
    double right_leg_gap2_s = 1.500;
    // Deliberate offsets (spec 15.3). Positive = audio late, the
    // first-party sign convention. Per-channel values add to the global.
    double global_offset_ms = 0.0;
    std::array<double, kChannels> channel_offset_ms{};
    // Polarity inversion per channel, a test impairment for the reader's
    // polarity readout.
    std::array<bool, kChannels> invert{};
    std::array<bool, kChannels> enabled = [] {
        std::array<bool, kChannels> a{};
        a.fill(true);
        return a;
    }();
    bool dither = false;             // TPDF at the 24-bit LSB
    uint32_t dither_seed = 1;
};

// Integer carrier cycles for a 1-based channel in a given format. On the
// 4.000 s family the measured 4.004 s integers cannot carry over exactly,
// so they are rescaled to the nearest integer (frequency error < 0.13 Hz).
// UNVERIFIED against a real 50 Hz VALID source.
int carrier_cycles(const VideoFormat& fmt, int channel, int sample_rate = 48000);

inline bool is_left_leg(int channel) { return channel % 2 == 1; }

class AudioSequence {
public:
    AudioSequence(const VideoFormat& fmt, const AudioConfig& cfg);

    int64_t samples_per_cycle() const { return spc_; }
    const AudioConfig& config() const { return cfg_; }

    // Undelayed one-cycle sequence for a 1-based channel, as floats in
    // [-1, 1]. Sample 0 is the epoch: the first muted sample of the
    // left-leg gap.
    const std::vector<double>& raw_cycle(int channel) const { return raw_[channel - 1]; }
    // The same cycle with that channel's offset applied (circularly).
    const std::vector<double>& delayed_cycle(int channel) const { return delayed_[channel - 1]; }

    // Interleaved signed 24-bit samples (left-justified in int32 so any
    // s32 consumer sees full scale) for stream samples
    // [first, first + count). `epoch_sample` is the stream sample at which
    // a cycle epoch falls when no offset is applied.
    void render_s32(int64_t first, int64_t count, int64_t epoch_sample,
                    int32_t* interleaved);

    // Total delay of a channel in samples (may be fractional).
    double delay_samples(int channel) const;

private:
    VideoFormat fmt_;
    AudioConfig cfg_;
    int64_t spc_;
    std::vector<std::vector<double>> raw_;
    std::vector<std::vector<double>> delayed_;
    uint64_t rng_;
};

// Circular band-limited fractional delay of one period of a periodic
// signal: y[n] = x[(n - d) mod N]. The integer part is an exact index
// shift; the fractional part uses a Kaiser-windowed sinc (64 taps), the
// same thing a real delay line approximates. Exposed for tests.
std::vector<double> circular_delay(const std::vector<double>& x, double d);

}  // namespace valid::gen
