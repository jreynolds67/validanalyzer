// The generator's QR beacon: a code in the hardware generators' format (QR Notes.md part 7),
// top left as on the first-party pattern (media/Valid with QR.png), so a
// commercial analyzer or our own reader can take absolute latency from it.
//
// Each cycle event (the epoch frame: flash and the L gap) has a time T, the
// UTC of that frame. Measured on a real commercial generator (Valid with
// QR.mp4): the code announcing T (field 07) goes up about 0.5 s before the
// event, the code carrying T (field 02) about 0.5 s after it, then two
// device-information codes, a second each. So the codes change ~0.5 s off
// the event and never on it. We do the same:
//
//   slot 0  [E - 0.5 s, E + 0.5 s)  05, 07 = T(E)
//   slot 1  [E + 0.5 s, E + 1.5 s)  05, 02 = T(E), 0b = cycle counter
//   slot 2, 3                       03, 04, 09, 0a
//
// Identity: magic MB, the model text qr::kGeneratorModel, and the per-model fields 04, 05
// and 09 copied from the real units (their meaning is unknown). The device
// ID is a locally administered address derived from the host name, so it
// stays the same across restarts of one machine and is no real address.
// Field 08 (the unit's own network address) is left out, as generator 2
// does. Clock status (qr_clock_status): 00 80 with no working clock, as
// generator 2 sends; xx 03 on NTP and xx 01 on PTP, xx being the clock's
// error estimate as log2 seconds (the phone app sends e6 to f2 with 03, which fits
// this reading; generator 1 sends 00 01). The reader scores these into
// the (n/5) clock quality (qrmon::source_quality).
//
// T is the UTC at which the event frame starts leaving: from the card's
// output RTP timestamps (PTP) if it gives them, otherwise from the
// NTP-corrected process clock and the card's stream clock. The DeckLink IP HD
// Optical gives none, so there it is NTP, also while the card is locked to PTP.
//
// T and the clock status are taken once per event, when its first slot
// begins, and held through both slots that carry them (07 and 02 always
// agree). The frame-0 UTC the output engine passes in moves a little all
// the time (wake-up jitter, NTP corrections, the card's clock against
// UTC); taking it per frame redrew the code mid-slot, so it changed more
// than 4 times a cycle at random (audit 4, F1). A change reaches the code
// at the next event, unless it moves T by more than kRelatchNs (the
// output fell far behind, a big clock step): then at once, since the held
// T would be wrong.
//
// The code changes with wall-clock time, so it is drawn by the output
// engine over the cached frames, not by Generator::video_frame().
#pragma once

#include "valid/gen/format.hpp"
#include "valid/gen/frame.hpp"
#include "valid/qr.hpp"
#include "valid/utc.hpp"

#include <array>
#include <cstdint>
#include <optional>

namespace valid::gen {

struct QrBox {
    int x0 = 0, y0 = 0, size = 0;   // the white square incl. quiet zone, plus outline
    int module = 0;                 // px per module
    int quiet = 1;                  // modules of white around the code
    int outline = 0;                // px of solid black border around the white
};

// Where the code goes on a w x h picture (scaled from Valid with QR.png:
// 224 px square at (10, 268) on 1080p).
QrBox qr_box(int width, int height);

// The 2 clock status bytes the beacon sends for a clock of this quality.
std::array<std::uint8_t, 2> qr_clock_status(const utc::Quality& q);

// A host-derived locally administered 6-byte ID (first byte 02).
std::array<std::uint8_t, 6> qr_host_device_id();

class QrBeacon {
public:
    // first_epoch_frame: stream frame of the first event (lead-in).
    QrBeacon(const VideoFormat& fmt, std::int64_t first_epoch_frame,
             std::array<std::uint8_t, 6> device_id = qr_host_device_id());

    // The message shown on stream frame k, when frame 0 was (or will be)
    // presented at utc_frame0_ns.
    qr::Message message(std::int64_t k, std::int64_t utc_frame0_ns, std::array<std::uint8_t, 2> status) const;
    // The symbol shown on stream frame k: T and status held per event (see
    // above), so it changes only on a slot boundary. Cached.
    const qr::Symbol& symbol(std::int64_t k, std::int64_t utc_frame0_ns, std::array<std::uint8_t, 2> status);
    // A T this far from the held one is taken at once, not at the next event.
    static constexpr std::int64_t kRelatchNs = 50'000'000;
    // UTC of event n's frame.
    std::int64_t event_utc(std::int64_t n, std::int64_t utc_frame0_ns) const;

    const QrBox& box() const { return box_; }
    // 10-bit frame (output) and full-range 8-bit luma (loopback).
    void draw(Frame& f, const qr::Symbol& s) const;
    void draw_luma8(std::uint8_t* luma, int stride, const qr::Symbol& s) const;
    void draw_chroma420_neutral(std::uint8_t* cb, std::uint8_t* cr, int cstride) const;

private:
    // Slot and event index of frame k.
    void place(std::int64_t k, std::int64_t& n, int& slot) const;
    std::int64_t frame_ns(std::int64_t k) const;

    VideoFormat fmt_;
    std::int64_t e0_;
    std::int64_t half_;        // frames in 0.5 s
    std::array<std::uint8_t, 6> id_;
    QrBox box_;
    // The message for slot `slot` of event n with time t.
    qr::Message message_for(std::int64_t n, int slot, std::int64_t t, std::array<std::uint8_t, 2> status) const;

    struct Key {
        std::int64_t n = -1, t = 0;   // event and its held T
        int slot = -1;
        std::array<std::uint8_t, 2> status{};
        bool operator==(const Key&) const = default;
    } key_;
    bool held_ = false;               // key_.n / t / status hold an event
    qr::Symbol sym_;
};

}  // namespace valid::gen
