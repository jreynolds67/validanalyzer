// Transport timing against the PTP frame grid (build plan item 15).
//
// An ST 2110 card can give every captured frame a 32-bit RTP timestamp:
// a 90 kHz counter locked to PTP, sampled at the start of the frame
// (DeckLink bmdDeckLinkFrameMetadataInputRTPTimestamp). SMPTE ST 2059-1
// puts the frame grid ("house timing") at whole frame periods counted from
// the PTP epoch, and ST 2110-10 stamps a frame with the 90 kHz media clock
// at its alignment point, truncated to 32 bits. So how far a frame's stamp
// sits from the nearest grid point is how far the source's frames sit from
// house timing: the transport timing a commercial analyzer shows in lines
// and pixels. One 90 kHz tick is 11.1 us, under one line at 1080p59.94.
//
// It says nothing about network or arrival delay, and needs the card's PTP
// to be locked. Inputs with no PTP clock (a file, the in-app loopback, a
// card with no RTP stamps) report NoPtp with the reason.
//
// The DeckLink IP HD Optical gives no such stamps (E_NOTIMPL on every frame,
// Desktop Video 16.6, 2026-12-23), so on it this always reports NoPtp and has
// only been tested with the mock card. If a driver or another card does give
// them, first find out whether the stamp is the sender's or the card's own at
// arrival, with a source known to be on the grid (it should read 0 lines
// 0 px).
#pragma once

#include <cstdint>
#include <deque>
#include <optional>
#include <string>

namespace valid::transport {

constexpr std::int64_t kRtpRate = 90000;      // ST 2110-20 video media clock, Hz
constexpr std::int64_t kRtpWrap = 1LL << 32;  // RTP timestamps are 32-bit
// TAI - UTC in seconds (PTP runs on TAI). Only used to choose which 32-bit
// wrap of the counter the host is in (a wrap is 13.3 h), so a host clock
// hours off, or a missed leap second, cannot change a reading.
constexpr double kTaiMinusUtc = 37;

// 90 kHz media-clock count at grid frame n's alignment point, floored as an
// RTP stamp is (n counted from the PTP epoch, frame period den/num s).
std::int64_t grid_ticks(std::int64_t n, int fps_num, int fps_den);
// The RTP stamp of a frame that starts offset_ns after grid frame n
// (what a source that far from house timing sends; the mock card uses it).
std::uint32_t rtp_at(std::int64_t n, std::int64_t offset_ns, int fps_num, int fps_den);
// The full 90 kHz count whose low 32 bits are `rtp`, nearest approx_tai_s.
std::int64_t unwrap(std::uint32_t rtp, double approx_tai_s);
// Signed distance in 90 kHz ticks from the nearest grid point
// (+ = the frame starts after the grid point, i.e. late).
std::int64_t offset_ticks(std::int64_t ticks, int fps_num, int fps_den);
// Grid frame nearest a TAI time (the mock card's start).
std::int64_t grid_frame_at(double tai_s, int fps_num, int fps_den);
// Host clock as TAI seconds (system clock + kTaiMinusUtc).
double host_tai_s();

// The raster around a format's active picture (SMPTE 274M / 296M): total
// lines per frame and total samples per line, for lines + pixels.
struct Raster {
    int total_lines = 0, samples_per_line = 0;
};
// Nullopt for a format with no SMPTE raster we know.
std::optional<Raster> raster_for(int width, int height, int fps_num, int fps_den);

enum class State {
    NoPtp,      // this input has no PTP clock
    Waiting,    // PTP stamps arriving; not enough frames yet
    Unlocked,   // the card says its PTP is not locked: no reading
    Measuring,  // a reading
};
const char* state_name(State s);

struct Reading {
    State state = State::NoPtp;
    std::string why;                 // NoPtp / Waiting / Unlocked: why there is no reading
    // Measuring (and the last values held while Waiting after a reset):
    double offset_us = 0;            // median over the window, + = late against the grid
    double min_us = 0, max_us = 0;   // spread over the window
    long long lines = 0, pixels = 0; // offset_us as whole lines then pixels, both carrying its sign
    int frames = 0;                  // stamps in the window
    double resolution_us = 1e6 / kRtpRate;
    std::optional<bool> ptp_locked;  // nullopt: the card does not say
    std::optional<long long> margin_ns;
};

// Transport timing for one input. on_frame() is called from the card's
// thread for each stamped frame; reading() from any thread (the caller
// serialises: DeckLinkSource holds its lock around both).
class Timer {
public:
    Timer() = default;
    Timer(int width, int height, int fps_num, int fps_den, std::size_t window = 60);

    // Input class with no PTP: reading() is NoPtp with this reason.
    void set_no_ptp(std::string why);
    // From the card's PTP status, when it reports one.
    void set_ptp(std::optional<bool> locked, std::optional<long long> margin_ns);
    // A stamped frame. host_tai_s only picks the wrap (see kTaiMinusUtc).
    void on_frame(std::uint32_t rtp, double host_tai_s);
    // A frame with no stamp (card gives none): counts towards NoPtp.
    void on_unstamped_frame();
    // Discontinuity (no signal, format change): the window restarts.
    void reset();

    Reading reading() const;

private:
    int num_ = 60, den_ = 1;
    std::optional<Raster> raster_;
    std::size_t window_ = 60;
    std::deque<std::int64_t> offsets_;  // ticks
    std::string no_ptp_why_ = "no frames yet";
    bool stamped_ = false;              // a stamp has ever arrived
    long long unstamped_run_ = 0;
    std::optional<bool> locked_;
    std::optional<long long> margin_ns_;
};

}  // namespace valid::transport
