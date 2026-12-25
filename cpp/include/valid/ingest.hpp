// Capture thread (spec 5.3, thread 1): reads the source, copies each unit,
// and enqueues it for the measurement thread -- nothing else.
//
// The measurement thread does its heavy work in bursts (the per-interval
// audio analysis of every channel). Reading on that same thread stalled the
// input for those bursts, then raced to catch up; a live capture cannot wait
// like that, and the preview stuttered. Here the source is read at its own
// pace while the measurement thread drains a bounded queue in bursts. The
// analyzer sees exactly the same units in the same order, so measurement is
// unchanged.
//
// What only shows the input (preview, meters, Listen) is fed from the capture
// thread, so it runs at the input's pace whatever the analysis is doing.
//
// Queue full (the analysis persistently slower than the input): the capture
// thread waits -- right for files, which have no deadline. A capture card
// cannot wait: its own short queue then drops frames and marks a
// discontinuity (spec 5.4 rule 5), so its queue here is sized to ride out
// the longest analysis burst (live_buffer_bytes). That discontinuity empties
// this queue too (Unit::caught_up): the reader starts again once, on the
// present, instead of staying behind a full queue and losing frames again.
#pragma once

#include "valid/source.hpp"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace valid::ingest {

// A unit that owns its data (a source's Unit is valid only until next()).
struct OwnedUnit {
    source::Unit::Kind kind = source::Unit::Kind::End;
    double t_s = 0;
    std::int64_t arrived_ns = 0;       // system time the frame came in: the source's host_ns, else when it returned it
    std::vector<std::uint8_t> pixels;  // Frame: width x height, packed
    int width = 0, height = 0;
    std::vector<double> audio;         // Audio: interleaved
    int channels = 0;
    std::size_t missing = 0;           // see source::Unit
    std::string text;
    bool clock_restarted = false;      // see source::Unit
    bool signal_lost = false;          // see source::Unit
    bool caught_up = false;            // see source::Unit
    std::optional<profile::InputFormat> format;   // see source::Unit
    std::string error;                 // End: the source threw this

    source::Unit view() const;
    std::size_t bytes() const { return pixels.size() + audio.size() * sizeof(double); }
};

// This machine's memory; 0 if the system will not say.
std::uint64_t physical_memory_bytes();

// Queue size for a live input delivering `bytes_per_s`, one of `inputs`:
// `seconds` of it, within a share of `memory` bytes. seconds <= 0 is
// automatic: kLiveBufferS, within an eighth of the memory. A length the
// operator chose may take up to half. Never below kMinBufferBytes. It is a
// limit, not an allocation: memory is used only while the analysis is behind.
inline constexpr double kLiveBufferS = 10.0;
inline constexpr std::size_t kMinBufferBytes = std::size_t(128) << 20;
std::size_t live_buffer_bytes(double seconds, double bytes_per_s, std::size_t inputs, std::uint64_t memory);

class Ingest {
public:
    // Sees every frame and audio unit as it comes in, on the capture thread.
    using UnitHook = std::function<void(const source::Unit&)>;

    // Starts the capture thread. `max_bytes` bounds the queued frame and
    // audio data (at least two units are always allowed). `cannot_wait`: a
    // capture card's thread runs ahead of the analysis threads (Windows), or
    // their bursts at a start hold it up until the card's frames are lost.
    Ingest(source::Source& src, std::size_t max_bytes, UnitHook on_unit = {}, bool cannot_wait = false);
    ~Ingest();  // interrupts the source and joins the capture thread
    Ingest(const Ingest&) = delete;
    Ingest& operator=(const Ingest&) = delete;

    // Blocks for the next unit. The last one is End (with `error` set if the
    // source threw).
    OwnedUnit pop();
    // The same, waiting at most `timeout_s`; false (and `out` untouched) if
    // nothing arrived: the service's input watchdog.
    bool pop_for(double timeout_s, OwnedUnit& out);
    // Return a popped unit's buffers for reuse (optional).
    void recycle(OwnedUnit&& u);

private:
    void run(source::Source& src, const UnitHook& on_unit);
    bool push(OwnedUnit&& u);
    void drop_waiting();   // holds mu_

    source::Source& src_;
    const std::size_t max_bytes_;
    std::mutex mu_;
    std::condition_variable not_empty_, not_full_;
    std::deque<OwnedUnit> q_;
    std::size_t bytes_ = 0;
    bool closed_ = false;
    std::vector<std::vector<std::uint8_t>> free_pixels_;
    std::thread thread_;
};

}  // namespace valid::ingest
