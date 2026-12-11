// BLITS 5.1 channel-role detector (EBU Tech 3304 "Black & Lane's Ident
// Tones for Surround").
//
// Reads roles from the audio alone, the same way an operator would by ear:
//   * Section 1: one ~600 ms ident burst per channel, at a frequency that
//     names the role family (880 Hz L/R, 1320 Hz C, 82.5 Hz LFE, 660 Hz
//     Ls/Rs), in the order L R C LFE Ls Rs.
//   * Section 2: 1 kHz on L and R only. L is interrupted (four breaks),
//     R is steady.
//   * Section 3: 2 kHz on every channel, the cycle anchor.
// L vs R comes from section 2 (one channel at a time). Ls vs Rs has no
// per-channel cue, so it comes from the burst order: within one BLITS set
// (channels sharing a section-3 start), the earlier 660 Hz burst is Ls.
//
// Nothing assumes the cycle length. Tech 3304 says 13.40 s; Hitomi shows a
// 12 s "tone length", which the MatchBox clock ring maps as Tech 3304 with
// a 1.7 s 2 kHz section (valid/blits_ring.hpp; no audio recording of it
// exists yet). Every rule below
// is relative to the channel's own section-3 start, with wide windows, so
// both variants (and others with the same section shapes) are read. The
// period is measured from successive section-3 starts and reported.
//
// Display only: nothing here feeds the A/V measurement.
#pragma once

#include <array>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace valid::blits {

inline constexpr int kMaxChannels = 16;

// Tone classes the detector tracks (index into the frequency table).
enum class Tone { None = -1, Lfe = 0, Surround, Front, Ref1k, Centre, Ref2k, Other };

struct ChannelResult {
    std::optional<std::string> role;  // "L","R","C","LFE","Ls","Rs" when identified
    std::string family;               // "front","centre","lfe","surround" when a burst was seen
    int set = 0;                      // BLITS set number (1-based, by first channel), 0 = none
    std::optional<double> period_s;   // measured cycle period
};

class Detector {
public:
    explicit Detector(int sample_rate = 48000);
    // Interleaved samples, `channels` per frame (beyond 16 ignored).
    void push(std::span<const double> interleaved, int channels);
    // Input break: forget everything heard so far.
    void reset();
    // Current roles. Channels with no BLITS evidence in the last two cycles
    // come back empty.
    std::vector<ChannelResult> results() const;
    int channels() const { return channels_; }

    // Exposed for tests.
    struct Segment { Tone tone; double t0, t1; };
    struct Cycle {
        double t3 = 0;           // section-3 (2 kHz) start
        Tone burst = Tone::None; // ident burst family
        double lead = 0;         // t3 - burst start
        int ref_runs = 0;        // 1 kHz runs between burst and t3
        double ref_longest = 0;  // longest 1 kHz run, s
    };

private:
    struct Chan {
        std::vector<double> ring;  // last kWindow samples
        std::size_t pos = 0, filled = 0;
        int since_hop = 0;
        Tone cur = Tone::None;
        double cur_t0 = 0;
        std::deque<Segment> segs;   // closed segments, last ~30 s
        std::optional<Cycle> last;  // most recent complete cycle
        std::optional<double> prev_t3;
        std::optional<double> period;
        bool t3_done = false;       // current 2 kHz run already produced a cycle
    };
    Tone classify(const Chan& c) const;
    void hop(int ch, double t);
    void close_cycle(Chan& c, double t3);

    int fs_;
    int window_, hop_;
    int channels_ = 0;
    long long frames_ = 0;
    std::vector<double> win_;
    std::vector<std::vector<double>> cos_, sin_;
    std::array<Chan, kMaxChannels> ch_;
};

const char* tone_name(Tone t);

}  // namespace valid::blits
