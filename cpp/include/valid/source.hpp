// Capture sources (spec 5.2): where frames and audio come from.
//
// A Source delivers a stream of units, each stamped with a time in seconds
// on one clock (spec 5.4): luma frames, interleaved audio blocks, and
// discontinuities the source itself knows about (signal lost, file looped).
// The DeckLink binding implements this interface with hardware timestamps;
// FileSource implements it for recordings, with timestamps derived from
// frame and sample counts.
//
// Every source declares its class. K_cal measured on one class is never
// applied to another (spec 5.2a): a file cannot observe the card's A/V skew.
#pragma once

#include "valid/profile.hpp"
#include "valid/transport.hpp"
#include "valid/st2110.hpp"
#include "valid/video.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace valid::source {

struct Unit {
    enum class Kind { Frame, Audio, Discontinuity, End };
    Kind kind = Kind::End;
    double t_s = 0;
    video::Frame frame;              // Frame: valid until the next call to next()
    std::span<const double> audio;   // Audio: interleaved, `channels` per sample
    int channels = 0;
    // Audio: a capture card left out the first `missing` samples (per
    // channel); they are silence here, and nothing may be timed on them.
    std::size_t missing = 0;
    std::string text;                // Discontinuity: why; End: why the input ended
    // Frame: host clock time (utc::system_ns) the frame's first line came
    // in, when the source knows it (a capture card stamps its callback and
    // takes off the frame it waited for). 0: unknown, the time next()
    // returned it is used.
    std::int64_t host_ns = 0;
    // Discontinuity: t_s stood still for a while of real time here (a card's
    // input was closed and opened again), so what tied it to UTC before does
    // not hold after. Whoever keeps a utc::Timeline resets it.
    bool clock_restarted = false;
    // Discontinuity: the input lost its signal. What comes after can be another
    // source, so nothing read from the one before says anything about it.
    bool signal_lost = false;
    // Discontinuity: the reader fell behind and the source skipped to the
    // present. Pictures and sound from before it still waiting to be measured
    // are not worth measuring: whoever holds some drops them.
    bool caught_up = false;
    // Discontinuity: what follows is in this format (a card's input followed
    // its source to another one). format() says the same from here on.
    std::optional<profile::InputFormat> format;
};

class Source {
public:
    virtual ~Source() = default;
    virtual profile::InputFormat format() const = 0;
    virtual std::string describe() const = 0;
    virtual const char* source_class() const = 0;  // "file" | "decklink"
    // Blocks until the next unit. Returns End when the input is exhausted
    // or the stop flag given at construction is set.
    virtual Unit next() = 0;
    // Transport timing against the PTP frame grid (valid/transport.hpp).
    // Only an ST 2110 card has a PTP clock; every other source says why
    // not. May be called from any thread.
    virtual transport::Reading transport() const {
        transport::Reading r;
        r.why = std::string("no PTP clock on a ") + source_class() + " input";
        return r;
    }
    // The capture card's ST 2110 report (PTP, flow SDPs) for the
    // diagnostics line; nullopt for a source that is not a card (file,
    // in-app loopback). Display only. May be called from any thread.
    virtual std::optional<st2110::CardReport> ip_report() const { return std::nullopt; }

    // Display colour (the web preview): while set, frames carry Cb/Cr
    // planes where the source has them (video::Frame). Off by default so a
    // source spends nothing on chroma nobody is watching. May be called
    // from any thread; takes effect from a following frame.
    void set_want_color(bool on) { want_color_.store(on, std::memory_order_relaxed); }
    bool want_color() const { return want_color_.load(std::memory_order_relaxed); }
    // Ends the source from another thread: a next() blocked waiting for
    // input returns End within ~50 ms, and so does every later call. For
    // shutdown on an error path, where the stop flag is not set and a
    // capture with no input signal would otherwise block forever.
    void interrupt() { interrupted_.store(true, std::memory_order_relaxed); }
    bool interrupted() const { return interrupted_.load(std::memory_order_relaxed); }

private:
    std::atomic<bool> want_color_{false};
    std::atomic<bool> interrupted_{false};
};

struct SourceError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct FileOptions {
    std::string path;
    std::string audio_path;  // empty: the same file
    bool realtime = false;   // pace delivery to the wall clock, as a capture would
    bool loop = false;       // replay from the start; each pass is a new stream
    const std::atomic<bool>* stop = nullptr;
};

// Decodes through ffmpeg/ffprobe on PATH, as python_deprecated/filemode does: full-range
// 8-bit luma on the coded raster (with 4:2:0 chroma decoded alongside for
// the preview) (a QuickTime clean-aperture crop is
// undone), audio as f64. Audio may be one multichannel track or several
// (e.g. 16 mono tracks), concatenated in track order into one channel list
// as a 2110-30 flow delivers them. Frame k is stamped k/fps; each frame's
// audio follows it, stamped by its first sample's index. An interlaced file
// (as its field order tag says) gives each field as a picture, the second
// half a frame after the first, both before the frame's audio.
//
// Throws SourceError if the file cannot be probed or decoded.
class FileSource final : public Source {
public:
    explicit FileSource(FileOptions opt);
    ~FileSource() override;
    FileSource(const FileSource&) = delete;
    FileSource& operator=(const FileSource&) = delete;

    profile::InputFormat format() const override { return fmt_; }
    std::string describe() const override;
    const char* source_class() const override { return "file"; }
    Unit next() override;


private:
    double audio_shift_s_ = 0;  // audio start minus video start, applied
    void open_video();
    void close_video();
    bool stopped() const { return (opt_.stop && opt_.stop->load()) || interrupted(); }

    FileOptions opt_;
    profile::InputFormat fmt_;
    int tracks_ = 0;
    std::vector<double> audio_;      // whole file, interleaved
    std::size_t n_samples_ = 0;      // per channel
    std::FILE* video_ = nullptr;
    std::vector<std::uint8_t> frame_;  // Y rows, then chroma_rows_ rows of Cb|Cr
    int chroma_rows_ = 0;              // 0: no preview chroma (odd size)
    long long k_ = 0;                // frame index within this pass
    std::vector<double> pts_;        // VFR file: each frame's time from frame 0 (empty: CFR, k/fps)
    double pass_len_ = 0;            // VFR: one pass's length (last frame + one frame period)
    double frame_time(long long k) const;
    int pass_ = 0;
    double pass_t0_ = 0;             // stream time of this pass's frame 0
    // Interlaced: pictures are fields, k_ still counts frames.
    int fields_ = 1;
    int first_field_ = 0;            // the field shown first: 0 upper, 1 lower
    bool field_pending_ = false;     // the frame's second field, before its audio
    std::vector<std::uint8_t> picture_;  // one field as a whole picture
    double frame_fps() const { return fmt_.fps() / fields_; }
    double frame_t_ = 0;             // stream time of the frame in frame_
    Unit picture(int nth);           // of frame_
    void pace(double t);             // realtime: wait for t
    bool audio_pending_ = false;
    bool pending_discontinuity_ = false;
    double wall_t0_ = -1;            // realtime pacing origin
};

// Quote one argument for the platform shell used by popen.
std::string shell_quote(const std::string& s);

}  // namespace valid::source
