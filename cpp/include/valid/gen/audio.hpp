// VALID 16-channel tone sequence synthesis (spec 15.1, FINDINGS.md 1-2).
//
// One cycle of every channel is rendered once into a buffer of exactly
// samples_per_cycle() samples and looped. Carriers are integer cycles per
// buffer, so the loop is bit-exact phase-continuous -- the property
// measured in the reference recording. Gates are hard mutes on both edges.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "valid/gen/format.hpp"
#include "valid/gen/voice.hpp"

namespace valid::gen {

constexpr int kChannels = 16;

// Measured group carriers as integer cycles per 4.004 s sequence
// (FINDINGS.md section 1). Kept as integers: the integer relationship is
// what must be preserved exactly.
constexpr std::array<int, 8> kCyclesPerSeq5994 = {
    3922, 1732, 3962, 1748, 4025, 1779, 4060, 1796};

// Per-channel tone family. Valid is the VALID/GLITS lip-sync sequence that
// the reader measures. The Blits* roles carry the EBU Tech 3304 BLITS 5.1
// line-up ident instead (L/R 880 Hz, C 1320, LFE 82.5, Ls/Rs 660; then a
// 1 kHz stereo section and a 2 kHz phase check). BLITS is an experimental
// option: it is line-up, not lip-sync, so our reader does not measure A/V
// offset on those channels, and how a commercial analyzer treats it is
// untested.
//
// Downmixes, to test the reader's downmix lights (a commercial analyzer lights every
// stem heard on a downmixed channel):
//   BlitsLo   -- L + 0.707 C + 0.707 Ls (ITU fold-down, no LFE)
//   BlitsRo   -- R + 0.707 C + 0.707 Rs
//   BlitsMono -- (Lo + Ro) / 2
//   ValidMono -- the channel's VALID group, left and right legs summed and
//                halved: the gaps become -6 dB dips (spec 6.3 mono sum).
//
// BLITS2 (the Blits2* roles) is the commercial generator's second BLITS variant: the
// same sequence with the last section at 1.5 kHz instead of 2 kHz, so two
// 5.1 groups can be told apart (commercial generator's manual 7.2.1).
enum class ToneRole {
    Valid, BlitsL, BlitsR, BlitsC, BlitsLFE, BlitsLs, BlitsRs, BlitsLo, BlitsRo, BlitsMono, ValidMono,
    Blits2L, Blits2R, Blits2C, Blits2LFE, Blits2Ls, Blits2Rs
};

// True for the BLITS roles (either variant) and BLITS downmixes (12 s / 13.4 s loop).
constexpr bool is_blits(ToneRole r) { return r != ToneRole::Valid && r != ToneRole::ValidMono; }

// 1 or 2 for a BLITS role or downmix (BLITS1 ends on 2 kHz, BLITS2 on
// 1.5 kHz), 0 for VALID; and a BLITS stem's 5.1 slot, 0..5 in the order
// L R C LFE Ls Rs (-1 for VALID and the downmixes).
int blits_variant_of(ToneRole r);
int blits_slot_of(ToneRole r);
inline constexpr double kBlits1EndHz = 2000.0, kBlits2EndHz = 1500.0;

// Which BLITS timing the BLITS channels follow.
//   Ring12 -- the 12 s sequence the commercial generator's clock ring paints
//               (valid/blits_ring.hpp): Tech 3304 with a 1.7 s 2 kHz
//               section and 0.2 s silences. Its loop is exactly three
//               VALID cycles (12.012 s at 59.94), so it stays locked to the
//               ring. Default. Read from video only; unconfirmed in audio.
//   Ebu13_4  -- EBU Tech 3304 as published: 13.40 s loop, 3 s of 2 kHz.
enum class BlitsVariant { Ring12, Ebu13_4 };

constexpr double kBlitsPeriodS = 13.4;  // Tech 3304

// "ring" or "ebu" (case-insensitive); throws std::invalid_argument.
BlitsVariant parse_blits_variant(const std::string& s);

// "valid", "L", "R", "C", "LFE", "Ls", "Rs" (BLITS1), "L2" .. "Rs2"
// (BLITS2), "Lo", "Ro", "Mono", "validmono" (case-insensitive). Throws
// std::invalid_argument on anything else.
ToneRole parse_tone_role(const std::string& s);
const char* tone_role_name(ToneRole r);

// Preset names: "valid" (all VALID), "blits" (channels 1-6 =
// L R C LFE Ls Rs, channels 7-16 stay VALID so lip-sync is still
// measurable) and "blits2" (BLITS1 on 1-6, BLITS2 on 7-12, VALID on
// 13-16). Throws std::invalid_argument on an unknown name.
std::array<ToneRole, 16> tone_preset(const std::string& name);

// Tone level range (peak dBFS), for every way a level is set.
inline constexpr double kMinToneDbfs = -30.0, kMaxToneDbfs = -12.0;

struct AudioConfig {
    int sample_rate = 48000;
    double tone_dbfs = -20.0;        // peak; Jack normalized to -20 dBFS (2026-12-11); range -30..-12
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
    // Carrier phase shift per channel, in samples (+ = carrier later),
    // with the gates left where they are: a test impairment for the
    // reader's coherence readout, which must see it while a plain delay
    // (channel_offset_ms) reads 0. VALID carriers only; not in the UI.
    std::array<double, kChannels> carrier_shift_samples{};
    std::array<bool, kChannels> enabled = [] {
        std::array<bool, kChannels> a{};
        a.fill(true);
        return a;
    }();
    std::array<ToneRole, kChannels> tone{};  // default: all Valid
    BlitsVariant blits = BlitsVariant::Ring12;
    bool dither = false;             // TPDF at the 24-bit LSB
    uint32_t dither_seed = 1;
    // Spoken idents between runs of tone (voice.hpp); off by default.
    VoiceConfig voice;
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

    // Loop length of one channel's buffer: samples_per_cycle() for VALID
    // channels, three cycles (Ring12) or 13.40 s (Ebu13_4) for BLITS
    // channels. Every loop starts at the epoch.
    int64_t period(int channel) const { return period_[channel - 1]; }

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

    // With voice idents on: the whole loop (tone, then the ident block) and
    // its parts; 0 with them off. The loop starts at the epoch and is a
    // whole number of BLITS lengths (three VALID cycles).
    int64_t voice_loop() const { return voice_on_ ? voice_.loop() : 0; }
    const VoicePlan& voice_plan() const { return voice_; }

private:
    VideoFormat fmt_;
    AudioConfig cfg_;
    int64_t spc_;
    std::vector<int64_t> period_;  // per channel: spc_ or the BLITS period
    std::vector<std::vector<double>> raw_;
    std::vector<std::vector<double>> delayed_;
    bool voice_on_ = false;
    VoicePlan voice_;
    std::array<int64_t, kChannels> voice_shift_{};  // channel delay, whole samples
    uint64_t rng_;
};

// Circular band-limited fractional delay of one period of a periodic
// signal: y[n] = x[(n - d) mod N]. The integer part is an exact index
// shift; the fractional part uses a Kaiser-windowed sinc (64 taps), the
// same thing a real delay line approximates. Exposed for tests.
std::vector<double> circular_delay(const std::vector<double>& x, double d);

}  // namespace valid::gen
