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
// Nothing assumes the cycle length. Tech 3304 says 13.40 s; a commercial generator shows a
// 12 s "tone length", which the commercial generator's clock ring maps as Tech 3304 with
// a 1.7 s 2 kHz section (valid/blits_ring.hpp; no audio recording of it
// exists yet). Every rule below
// is relative to the channel's own section-3 start, with wide windows, so
// both variants (and others with the same section shapes) are read. The
// period is measured from successive section-3 starts and reported.
//
// Group (BLITS1/BLITS2): the section-3 anchor is 2 kHz for group 1
// and 1.5 kHz for group 2, so two 5.1 groups can be told apart.
//
// Downmix: a channel that carries several stems (Lo = L + C + Ls, a mono
// sum, ...) plays several ident bursts in one cycle. Each burst's slot in
// the sequence (L R C LFE Ls Rs, 0.8 s apart) follows from its frequency
// and its spacing to the others; every slot heard is reported, as
// A commercial analyzer lights several roles on a downmixed channel.
//
// Level: each ident burst's tone is fitted (frequency refined, then
// amplitude) and its true peak reported in dBFS, as a commercial analyzer measures level
// on the stem ident section.
//
// Timing: the end of each channel's section-3 tone is timed to a fraction
// of a sample (the same gate-edge fit the VALID reader uses) and handed to
// the live reader (take_edges), which times the 12 s sequence against the
// picture (spec: A/V timing on BLITS, +/-6 s).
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
enum class Tone { None = -1, Lfe = 0, Surround, Front, Ref1k, Centre, Ref2k, Ref1k5, Other };

struct ChannelResult {
    std::optional<std::string> role;  // "L","R","C","LFE","Ls","Rs" when identified
    // A downmix: every role whose ident burst was heard on this channel, in
    // sequence order (two or more). Empty for a single stem.
    std::vector<std::string> roles;
    std::string family;               // "front","centre","lfe","surround"; "mix" for several bursts
    int set = 0;                      // BLITS set number (1-based, by first channel), 0 = none
    int variant = 0;                  // BLITS group: 1 = 2 kHz section 3, 2 = 1.5 kHz; 0 = none
    std::optional<double> period_s;   // measured cycle period
    // True peak of the ident burst tone(s) of the last cycle, dBFS (median
    // over the bursts heard).
    std::optional<double> level_dbfs;
};

// The end of one channel's section-3 tone, timed to a fraction of a
// sample, in detector seconds (sample index / sample rate since the last
// restart()).
struct Edge {
    int channel = 0;      // 1-based
    double t_end = 0;     // fitted end of the section-3 tone
    double length = 0;    // section-3 length, s (1.7 x scale ring, 3.0 Tech 3304)
    int variant = 0;      // 1 = 2 kHz, 2 = 1.5 kHz
};

// True peak (fitted sine amplitude) of a steady tone near f_hz in x: the
// frequency is refined from the phase drift across the window first, so a
// tone a little off nominal (a rate converter) still reads its full level.
// nullopt when x is not a clean tone (residual above 5 %).
std::optional<double> tone_peak(std::span<const double> x, int fs, double f_hz);

class Detector {
public:
    explicit Detector(int sample_rate = 48000);
    // Interleaved samples, `channels` per frame (beyond 16 ignored).
    void push(std::span<const double> interleaved, int channels);
    // Input break: forget everything heard so far.
    void reset();
    // reset(), and the clock starts again at 0 (the live reader restarts
    // its sample count at the same time).
    void restart();
    // Section-3 ends timed since the last call (each about 0.1 s after the
    // end itself).
    std::vector<Edge> take_edges();
    double now_s() const { return double(frames_) / fs_; }
    // Current roles. Channels with no BLITS evidence in the last two cycles
    // come back empty.
    std::vector<ChannelResult> results() const;
    int channels() const { return channels_; }

    // Exposed for tests.
    struct Segment {
        Tone tone;
        double t0, t1;
        double peak = 0;         // ident bursts: fitted true peak (0: none)
    };
    struct Cycle {
        double t3 = 0;           // section-3 (2 kHz / 1.5 kHz) start
        int variant = 1;         // 1 = 2 kHz, 2 = 1.5 kHz
        Tone burst = Tone::None; // ident burst family (single stem)
        double lead = 0;         // t3 - burst start
        int ref_runs = 0;        // 1 kHz runs between burst and t3
        double ref_longest = 0;  // longest 1 kHz run, s
        int bursts = 0;          // ident bursts heard this cycle
        std::vector<int> slots;  // downmix: sequence slots (0-5) heard, when resolved
        std::optional<double> level_dbfs;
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
        std::vector<double> hist;   // last kHistS of samples, for edge and level fits
        std::size_t hpos = 0;
        std::vector<Segment> pending;  // section-3 ends waiting for audio after them
    };
    Tone classify(const Chan& c) const;
    void hop(int ch, double t);
    void close_cycle(Chan& c, double t3, int variant);
    void closed(int ch, Segment& s);  // a segment just closed: fits
    void time_end(int ch, const Segment& s);
    std::vector<double> history(const Chan& c, double from_t, double& t_first) const;

    int fs_;
    int window_, hop_;
    int channels_ = 0;
    long long frames_ = 0;
    std::vector<double> win_;
    std::vector<std::vector<double>> cos_, sin_;
    std::array<Chan, kMaxChannels> ch_;
    std::vector<Edge> edges_;
};

}  // namespace valid::blits
