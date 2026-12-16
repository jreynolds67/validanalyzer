// The generator's QR beacon: a MatchBox-style code (QR Notes.md part 7),
// top left as on the first-party pattern (media/Valid with QR.png), so a
// MatchBox Analyser or our own reader can take absolute latency from it.
//
// Each cycle event (the epoch frame: flash and the L gap) has a time T, the
// UTC of that frame. Measured on a real MatchBox generator (Valid with
// QR.mp4): the code announcing T (field 07) goes up about 0.5 s before the
// event, the code carrying T (field 02) about 0.5 s after it, then two
// device-information codes, a second each. So the codes change ~0.5 s off
// the event and never on it. We do the same:
//
//   slot 0  [E - 0.5 s, E + 0.5 s)  05, 07 = T(E)
//   slot 1  [E + 0.5 s, E + 1.5 s)  05, 02 = T(E), 0b = cycle counter
//   slot 2, 3                       03, 04, 09, 0a
//
// Identity: magic MB, model "MatchBox", and the per-model fields 04, 05
// and 09 copied from the real units (their meaning is unknown). The device
// ID is a locally administered address derived from the host name, so it
// stays the same across restarts of one machine and is no real address.
// Field 08 (the unit's own network address) is left out, as generator 2
// does. Clock status 00 01 when synced, 00 80 when not; what the real
// units mean by these is unknown (a guess, see the notes).
//
// The code changes with wall-clock time, so it is drawn by the output
// engine over the cached frames, not by Generator::video_frame().
#pragma once

#include "valid/gen/format.hpp"
#include "valid/gen/frame.hpp"
#include "valid/qr.hpp"

#include <array>
#include <cstdint>
#include <optional>

namespace valid::gen {

struct QrBox {
    int x0 = 0, y0 = 0, size = 0;   // the whole element: black border, white quiet zone, code
    int module = 0;                 // px per module
    int quiet = 1;                  // modules of white around the code
    int outline = 0;                // px of solid black border around the white
};

// Where the code goes on a w x h picture, as the MatchBox draws it (measured
// on Valid with QR.png, 1952x1098, scaled to 1080p): a 224 px element at
// (10, 267), a solid black border 7 px thick, one module (6 px) of white
// inside it, then the version 4 code, 33 modules of 6 px. We put it at
// y 268 (even, for 4:2:0 chroma).
QrBox qr_box(int width, int height);

// A host-derived locally administered 6-byte ID (first byte 02).
std::array<std::uint8_t, 6> qr_host_device_id();

class QrBeacon {
public:
    // first_epoch_frame: stream frame of the first event (lead-in).
    QrBeacon(const VideoFormat& fmt, std::int64_t first_epoch_frame,
             std::array<std::uint8_t, 6> device_id = qr_host_device_id());

    // The message shown on stream frame k, when frame 0 was (or will be)
    // presented at utc_frame0_ns.
    qr::Message message(std::int64_t k, std::int64_t utc_frame0_ns, bool synced) const;
    // Its payload (a deterministic seed per message) and symbol, cached.
    const qr::Symbol& symbol(std::int64_t k, std::int64_t utc_frame0_ns, bool synced);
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
    struct Key {
        std::int64_t n = -1, utc0 = 0;
        int slot = -1;
        bool synced = false;
        bool operator==(const Key&) const = default;
    } key_;
    qr::Symbol sym_;
};

}  // namespace valid::gen
