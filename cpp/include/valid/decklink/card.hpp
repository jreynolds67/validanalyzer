// DeckLink card abstraction (spec 5.2, 5.2b, 15.3).
//
// This is the narrow seam between the appliance and a capture/playout card.
// Everything above it -- DeckLinkSource (capture into the reader) and
// GeneratorOutput (scheduled playback of the generator) -- is plain C++ and
// is tested against MockCard, a software card whose output is wired to its
// own input. Only sdk_card.cpp, compiled when VALID_DECKLINK is on, talks to
// the Blackmagic SDK; no SDK or COM header is visible from here (5.2b).
//
// Pixels cross the seam as v210 (10-bit 4:2:2, the native format of an
// ST 2110-20 / SDI stream) and audio as 32-bit integer PCM (24-bit samples
// left-justified), both exactly as IDeckLinkInput/IDeckLinkOutput carry
// them, so nothing is converted twice.
//
// Times are the card's stream clock: a frame time in `timescale` units and
// an audio packet time in samples. They are the only times the reader may
// use for measurement (spec 5.4).
#pragma once

#include "valid/decklink/clock_note.hpp"
#include "valid/decklink/timed_send.hpp"
#include "valid/st2110.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace valid::decklink {

struct CardError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// Display modes the appliance uses. Names match gen::VideoFormat names.
struct Mode {
    std::string name;      // "1080p59.94"
    int width = 0, height = 0;
    int fps_num = 0, fps_den = 1;   // frames, also when interlaced
    bool progressive = true;        // false: two fields a frame, upper first
    double fps() const { return double(fps_num) / fps_den; }
};

const std::vector<Mode>& modes();
// Throws CardError listing the supported names.
Mode find_mode(const std::string& name);
// Nullptr if no supported mode matches.
const Mode* match_mode(int width, int height, int fps_num, int fps_den, bool progressive);

struct DeviceInfo {
    std::string id;            // what open_card() accepts: "mock" or an index
    std::string model, name;   // e.g. "DeckLink IP HD Optical", "DeckLink IP HD Optical (1)"
    std::string persistent_id;
    bool can_capture = false, can_playout = false;
    int max_audio_channels = 0;
    std::string describe() const;
};

// One captured frame and the audio that arrived with it. Pointers are valid
// only for the duration of CaptureHandler::on_frame.
struct CapturedFrame {
    const std::uint8_t* v210 = nullptr;
    long row_bytes = 0;
    int width = 0, height = 0;
    std::int64_t time = 0, duration = 0, timescale = 1;  // stream time of the frame
    bool no_signal = false;                             // card reports no input source
    // Host clock (utc::system_ns) when the frame's first line came in, if
    // the card layer knows it (first_line_ns()). 0: it does not, and a frame
    // duration before the callback is used, which leaves the card's
    // handover in Latency. Never used for A/V.
    std::int64_t host_ns = 0;
    ClockNote clock;                                    // TEST ONLY; pc_ns 0: none
    const std::int32_t* audio = nullptr;                // interleaved, audio_channels per sample
    long audio_frames = 0;
    int audio_channels = 0;
    std::int64_t audio_time = 0;                         // stream time of the first sample, in samples
    int sample_rate = 48000;
    // ST 2110 cards: the 32-bit 90 kHz RTP timestamp locked to PTP, sampled
    // at the start of the frame (bmdDeckLinkFrameMetadataInputRTPTimestamp).
    // For transport timing only (valid/transport.hpp), never for A/V. The
    // DeckLink IP HD Optical gives none (docs/FINDINGS.md 6.11).
    bool has_rtp = false;
    std::uint32_t rtp90k = 0;
};

// CapturedFrame::host_ns from the card's own time stamp of the frame: the
// card stamps a frame when it is complete and hands it over some ms later.
// Measured on the DeckLink IP HD Optical at 1080p59.94: 2.0 ms, and 3.8 ms
// on the second input when both run. `handover_ns` is the card's hardware
// clock in the callback less that stamp. `host_ns` must be read after that
// clock: a thread put aside between the two then gives a time too late,
// never too early, and utc::Timeline keeps the earliest of 10 s.
//
// 0 (not known) unless the handover is within a frame. Longer is a callback
// held up by a busy PC, too late by either reckoning, or a card that stamps
// the start of a frame, where a frame would be taken off twice.
//
// `held_frames`: whole frames the card keeps a received picture before that
// stamp. An ST 2110 card keeps one (kHeldFramesIp): packet captures of the
// DeckLink IP HD Optical's own output in 1080p59.94, 1080p29.97, 720p59.94
// and 1080i59.94 put the event picture's frame on the network within 0.04 ms of its QR T, and
// the loop read T + one frame. It read one frame in the other formats too.
inline constexpr int kHeldFramesIp = 1;
std::int64_t first_line_ns(std::int64_t host_ns, std::int64_t handover_ns, std::int64_t frame_ns, int held_frames = 0);

// Called on the card's thread. Copy, stamp and enqueue only (spec 5.3).
class CaptureHandler {
public:
    virtual ~CaptureHandler() = default;
    virtual void on_frame(const CapturedFrame& f) = 0;
    // The card detected a different input format. `detected` is null if it
    // is not one the appliance supports; `what` names it either way.
    virtual void on_format_change(const Mode* detected, const std::string& what) = 0;
    // Card-level status worth logging and treating as a discontinuity
    // (e.g. PTP lock lost on an ST 2110 card).
    virtual void on_status(const std::string& what) { (void)what; }
};

// The streams connected to one input of an ST 2110 card, as SDP texts; empty:
// none, or an SDI card.
struct Routes {
    std::string video, audio;
    bool operator==(const Routes&) const = default;
};
// Of a card's report. The router's switching a stream off cannot be seen in
// it: the card then still names the stream (docs/FINDINGS.md 6.23).
Routes routes_of(const st2110::CardReport& r);
// What an input says (CaptureHandler::on_status) after Input::remember().
std::string connected_again(bool picture, bool sound);
inline constexpr const char* kNotConnectedAgain =
    "nothing is connected to this input, and the card refused the stream it had before; it is tried again every few seconds";

class Input {
public:
    virtual ~Input() = default;
    // What this input was last connected to. start() connects a stream of it
    // again if the card says that nothing is connected in its place, as after
    // a restart of Windows; what is connected is never touched.
    virtual void remember(const Routes& r) { (void)r; }
    // Throws CardError if the mode, pixel format or channel count is refused.
    virtual void start(const Mode& mode, int audio_channels, CaptureHandler& handler) = 0;
    virtual void stop() = 0;
    // An ST 2110 card can take this input's sound stream afresh, which puts
    // sound right that a short break displaced (docs/FINDINGS.md 6.9). For
    // kSoundBackS after restart_sound() a running input delivers silence
    // with its times and pictures going on; one started after it can deliver
    // the old, displaced sound.
    virtual bool can_restart_sound() const { return false; }
    // From one thread at a time, start() and switch_on() included. False:
    // there is none. Throws CardError if the card refuses.
    virtual bool restart_sound() { return false; }
    // A stream that restart_sound() or start() had to switch off for a moment
    // stayed off, because the card refused to switch it on again, or it
    // refused what start() had to connect again.
    virtual bool streams_off() const { return false; }
    // Tries once more. True: none is off any longer.
    virtual bool switch_on() { return true; }
};

// Measured on the DeckLink IP HD Optical: 2.1 s, every time.
constexpr double kSoundBackS = 3.0;

// How pictures reach the card. Auto: at a chosen moment of the frame
// (timed_send.hpp) on an ST 2110 card, else by the driver's scheduled
// playback. Timed: CardError in a format whose moment is not known.
enum class SendMode { Auto, Scheduled, Timed };

enum class Completion { Displayed, Late, Dropped, Flushed };
using CompletionFn = std::function<void(std::int64_t k, Completion c, std::optional<std::uint32_t> rtp90k)>;

class Output {
public:
    virtual ~Output() = default;
    // Before enable(). A card without a choice ignores it.
    virtual void set_send_mode(SendMode m) { (void)m; }
    // Fewest frames that must be scheduled ahead, once enabled.
    virtual int min_preroll() const { return 1; }
    virtual SendStats send_stats() { return {}; }
    // Throws CardError if refused.
    virtual void enable(const Mode& mode, int audio_channels) = 0;
    // Once enabled: switches on this output's picture and sound streams, which
    // an ST 2110 card has off after a restart of Windows, taking pictures and
    // saying nothing (docs/FINDINGS.md 6.23). False: the card refused.
    virtual bool switch_on() { return true; }
    // Copies one v210 frame into the schedule, to be displayed at stream time
    // k frame durations. Throws CardError if the card refuses it.
    virtual void schedule_frame(const std::uint8_t* v210, long row_bytes, std::int64_t k) = 0;
    // Copies `frames` interleaved samples into the schedule at stream sample
    // `first_sample`. The audio and video stream clocks are one clock: sample
    // s plays at s / sample_rate seconds, frame k at k / fps.
    virtual void schedule_audio(const std::int32_t* samples, long frames, std::int64_t first_sample) = 0;
    // Starts scheduled playback at frame `first_frame` (after pre-roll).
    virtual void start(std::int64_t first_frame) = 0;
    virtual void stop() = 0;
    virtual std::uint32_t buffered_frames() = 0;
    // Where playback is now on the stream clock, in seconds (frame k starts
    // at k / fps); nullopt before it starts or when the card does not say.
    virtual std::optional<double> stream_time_s() { return std::nullopt; }
    // Called on the card's thread as each scheduled frame leaves the queue.
    // rtp90k: on an ST 2110 card, the frame's output RTP timestamp (a
    // rolling 90 kHz count of PTP time at the start of the frame, see
    // utc::rtp90k_to_utc_ns); nullopt on SDI or when the card gives none, as
    // the DeckLink IP HD Optical does.
    virtual void on_completion(CompletionFn cb) = 0;
};

// One DeckLink sub-device (a card exposes each stream it can run as one).
class Card {
public:
    virtual ~Card() = default;
    virtual DeviceInfo info() const = 0;
    virtual std::unique_ptr<Input> open_input() = 0;    // throws CardError
    virtual std::unique_ptr<Output> open_output() = 0;  // throws CardError
    // ST 2110 state for the diagnostics line: PTP lock, margin of error and
    // each flow's SDP. An SDI card reports ip = false (the default). May be
    // called from any thread, about once a second; never throws.
    virtual st2110::CardReport ip_report() { return {}; }
};

// True if this build includes the Blackmagic SDK binding.
bool sdk_compiled();
// Every device the driver reports, then the mock. Never throws; a missing
// driver just means no hardware entries (and a note in `why`, if given).
std::vector<DeviceInfo> list_devices(std::string* why = nullptr);
// "mock", a device index from list_devices ("0", "1", ...) or a substring of
// a device's display name. Throws CardError naming what is available.
std::shared_ptr<Card> open_card(const std::string& device);

// v210 row size for a width (48-pixel blocks of 128 bytes).
inline long v210_row_bytes(int width) { return long((width + 47) / 48) * 128; }

}  // namespace valid::decklink
