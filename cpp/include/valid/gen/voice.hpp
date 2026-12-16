// Voice idents (MatchBox manual 7.2.2-7.2.4): spoken channel names played
// out between runs of line-up tone.
//
// The loop is the tone for `tone_units` BLITS lengths (three VALID cycles,
// 12.012 s at 59.94, so the clock ring's BLITS map stays in step), then an
// ident block, also a whole number of BLITS lengths. In the block every
// channel's tone is off. First the group intros play on all channels at
// once (each channel speaks its group's intro text); then each channel
// speaks its own ident. With stagger on, the channels of a group speak one
// after another in channel order, so each is heard on its own in a
// downmix; groups run side by side. With stagger off they all speak at
// once.
//
// The speech is pre-rendered word clips compiled into the program
// (cpp/assets/voice/words.bin, made by cpp/tools/render_voice.py with the
// Kokoro-82M voice, Apache-2.0). Ident text is said with those words:
// phrases and words from the vocabulary, numbers as words, and anything
// else spelled out letter by letter.
//
// The reader never sees any of this as data: it hears tone stop and
// speech start, exactly as it would from a real MatchBox.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace valid::gen {

inline constexpr int kVoiceChannels = 16;
inline constexpr int kIntroGroups = 4;
// Tone length limits in BLITS lengths (12 s). Under 24 s a reader starting
// cold cannot lock a left leg (an f0 estimate, then three gaps a cycle
// apart) before the tone stops again.
inline constexpr int kMinToneUnits = 2;           // 24 s of tone
inline constexpr int kMaxToneUnits = 10;          // 120 s of tone
inline constexpr std::size_t kMaxIdentBytes = 64; // per text field

struct VoiceConfig {
    bool enabled = false;      // "Idents"
    bool common_intro = true;  // play the group intros
    bool stagger = true;       // a group's channels speak one after another
    int tone_units = 4;        // tone length in BLITS lengths (12 s): 4 = 48 s
    // Intro text per group (MatchBox Intro #1-#4).
    std::array<std::string, kIntroGroups> intro{"stereo main", "stereo C F X", "5.1 main", "5.1 C F X"};
    // Group of each channel, 1-4, or 0 for none (no intro; staggered on
    // its own). The default follows the MatchBox manual's figure 8.
    std::array<int, kVoiceChannels> group{1, 1, 2, 2, 3, 3, 3, 3, 3, 3, 4, 4, 4, 4, 4, 4};
    std::array<std::string, kVoiceChannels> ident{
        "left", "right", "left", "right", "left", "right", "centre", "L F E",
        "left surround", "right surround", "left", "right", "centre", "L F E",
        "left surround", "right surround"};
    bool operator==(const VoiceConfig&) const = default;
};

// Throws std::invalid_argument naming the bad field.
void validate(const VoiceConfig& v);

// How the text will be said: the vocabulary entries in order, with
// spelled-out letters for unknown words ("left surround" -> {"left
// surround"}; "5.1 main" -> {"five", "point", "one", "main"}).
std::vector<std::string> voice_tokens(const std::string& text);

// The text spoken as mono samples at `sample_rate`, normalised so the
// speech's RMS (voiced part) is `rms`. Empty text gives no samples.
std::vector<float> speak(const std::string& text, int sample_rate, double rms);

// Every vocabulary entry, sorted (for the UI's hint and tests).
const std::vector<std::string>& voice_vocabulary();

// Gaps in the ident block, in seconds. The silences either side of the
// speech are over a second, longer than any VALID gap (375 ms), so a reader
// sees the tone stop and start again, never a gap it could time.
inline constexpr double kVoiceLeadS = 1.2;       // block start (tone stops) to the intros
inline constexpr double kVoiceIntroGapS = 0.4;   // intros' end to the first stem
inline constexpr double kVoiceStemGapS = 0.2;    // between staggered stems
inline constexpr double kVoiceTailS = 1.2;       // last word to the block's end (tone back)

// The ident block laid out for one configuration.
struct VoicePlan {
    struct Clip {
        int64_t start = 0;                 // samples from the block start
        std::vector<float> samples;
    };
    int64_t unit = 0;        // one BLITS length in samples (3 VALID cycles)
    int64_t tone_len = 0;    // tone_units * unit
    int64_t block_len = 0;   // ident block, whole units
    std::array<std::vector<Clip>, kVoiceChannels> clips;
    int64_t loop() const { return tone_len + block_len; }
};

// `cycle` is one VALID cycle in samples; `rms` the speech level;
// `enabled` the generator's per-channel enables (a disabled channel stays
// silent).
VoicePlan plan_voice(const VoiceConfig& v, int64_t cycle, int sample_rate, double rms,
                     const std::array<bool, kVoiceChannels>& enabled);

}  // namespace valid::gen
