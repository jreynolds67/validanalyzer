// The BLITS map painted into the clock ring (as on a commercial generator).
//
// Measured on both reference recordings (media/valid_ref_720p5994.mov and
// "VALID 1080P 16 channels prores.mov", 2026-12-11). The ring band under the
// hand's dissolving tail is not plain grey: each turn the hand repaints it
// with coloured blocks, and the blocks follow a three-turn (12 s nominal,
// 720 frames at 59.94) sequence. The whole picture outside the ring repeats
// every turn; the ring alone carries the 12 s cycle, and the audio (VALID
// tones there) has no 12 s content at all.
//
// The blocks are a timeline of a 12 s BLITS sequence, which matches EBU
// Tech 3304 except for a shorter 2 kHz section and 0.2 s silences:
//   0.0-4.8   six 0.6 s ident blocks, 0.2 s black after each, in Tech 3304
//             order L R C LFE Ls Rs (red, green, yellow, purple, lavender,
//             blue);
//   4.8-9.9   the 1 kHz section: red (L and R on) 1 s, then four times
//             0.3 s green (L interrupted, R alone) and 0.3 s red, then red
//             steady to 9.9 s;
//   9.9-10.1  black (silence; Tech 3304 has 0.3 s here);
//   10.1-11.8 grey (2 kHz on every channel; Tech 3304 has 3 s);
//   11.8-12.0 black.
// Times are nominal: on the 1000/1001 family the whole map stretches with
// the cycle (720 frames = 12.012 s). Sequence time 0 is a VALID epoch (the
// hand at 12 o'clock) whose turn shows the ident blocks.
//
// Unconfirmed: that the commercial generator's BLITS audio actually follows this map. No
// BLITS recording from a commercial generator exists yet; the map is read from video.
#pragma once

namespace valid::blits {

inline constexpr int kRingTurns = 3;
inline constexpr double kRingSeqNominalS = 12.0;     // 3 turns of 4 s
inline constexpr double kTurnNominalS = kRingSeqNominalS / kRingTurns;

// 12 s ring BLITS section edges, nominal seconds.
inline constexpr double kIdentSlotS = 0.8, kIdentBurstS = 0.6;
inline constexpr double kSec2StartS = 4.8, kSec2EndS = 9.9;
inline constexpr double kSec3StartS = 10.1, kSec3EndS = 11.8;

enum class RingColour { Black, L, R, C, Lfe, Ls, Rs, Both, Break, Ref2k };

// Block at nominal sequence time s (taken modulo 12 s).
constexpr RingColour ring_colour(double s) {
    while (s < 0) s += kRingSeqNominalS;
    while (s >= kRingSeqNominalS) s -= kRingSeqNominalS;
    if (s < kSec2StartS) {
        const int slot = int(s / kIdentSlotS);
        if (s - slot * kIdentSlotS >= kIdentBurstS) return RingColour::Black;
        constexpr RingColour order[] = {RingColour::L, RingColour::R, RingColour::C,
                                        RingColour::Lfe, RingColour::Ls, RingColour::Rs};
        return order[slot < 6 ? slot : 5];
    }
    if (s < kSec2EndS) {
        const double u = s - kSec2StartS;
        if (u >= 1.0 && u < 3.4) {  // four 0.3 s breaks at 1.0, 1.6, 2.2, 2.8 s
            const double v = u - 1.0;
            const int k = int(v / 0.6);
            if (v - k * 0.6 < 0.3) return RingColour::Break;
        }
        return RingColour::Both;
    }
    if (s >= kSec3StartS && s < kSec3EndS) return RingColour::Ref2k;
    return RingColour::Black;
}

// Narrow-range 10-bit Y'CbCr of each block, fully revealed (well behind
// the tail), the mean of the 1080p and 720p ProRes references (they agree
// within ~8 codes). The section-2 breaks use the same green as R's block.
struct RingYcc { double y, cb, cr; };
constexpr RingYcc ring_ycc(RingColour c) {
    switch (c) {
        case RingColour::L:
        case RingColour::Both: return {185, 445, 800};   // red
        case RingColour::R:
        case RingColour::Break: return {463, 292, 254};  // green
        case RingColour::C: return {577, 228, 535};      // yellow
        case RingColour::Lfe: return {284, 618, 618};    // purple
        case RingColour::Ls: return {478, 660, 497};     // lavender
        case RingColour::Rs: return {105, 800, 485};     // blue
        case RingColour::Ref2k: return {520, 512, 512};  // grey
        case RingColour::Black: break;
    }
    return {64, 512, 512};
}

// The same as full-range 8-bit luma, the unit the reader sees.
constexpr double ring_luma8(RingColour c) { return (ring_ycc(c).y - 64.0) * 255.0 / 876.0; }

}  // namespace valid::blits
