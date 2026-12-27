// TimedSender: hands the card one picture per frame at a chosen moment of
// the frame, instead of leaving the moment to the driver's schedule.
//
// Why: on the DeckLink IP HD Optical at 1080p59.94, received sound is
// damaged (pieces displaced by multiples of 32 samples, 140-260 a second)
// when the card receives two inputs and a picture is copied into it at the
// wrong moment of the frame. The driver picks such a moment for scheduled pictures. Sent
// 11.7-12.9 ms after the frame boundary the sound is clean (measured Dec 24,
// 2026; docs/FINDINGS.md 6.8). The other formats are sent the same way, so
// that picture, sound and latency are counted alike in all of them.
//
// Pictures are numbered by the card's frame clock, never by what is next in
// the queue: the slot n frames after the first one shows picture first + n.
// A slot that is missed drops its picture, so picture and sound cannot part.
// One the sender wakes too late for is missed on purpose: a picture sent
// outside the clean moments damages sound, one sent after the boundary would
// show a frame late.
// Sound is one continuous stream, started so that it leaves with the first
// picture. If the card runs out of it, slots are lost for longer than its buffer lasts,
// or the card's clock is stepped (ClockWatch), sound and picture are started
// again together: the card gives no other way to place sound in time in this mode.
//
// The sender's thread takes no lock and allocates nothing: an ordinary
// thread that is put aside by a busy PC while it holds a lock would hold up
// the sender too. Pictures and sound come in, and go back, through rings
// with one writer and one reader; a second thread hands back what is done.
//
// Plain C++, no SDK types: sdk_card.cpp gives it a Port, the tests a fake
// one (test_timed_send).
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace valid::decklink {

// When a format's pictures are sent.
struct SendTiming {
    double at_ms = 0;              // after a frame boundary
    int leaves = 2;                // the picture leaves at this boundary after that one: 1 or 2
    double late_ms = 0.5;          // later than this past at_ms: do not send
};
// nullopt: not measured, leave the format on scheduled playback.
std::optional<SendTiming> send_timing(const std::string& mode_name);

// Finds steps of the card's clock by the host's steady clock. The DeckLink
// IP HD Optical sets its output clock anew after its network was gone, by
// whole pictures, up to twice within seconds, and seems to stop it for that
// (docs/FINDINGS.md 6.24). A stop is a step back, seen as it begins. The
// pictures follow that clock, the sound already in the card does not.
class ClockWatch {
public:
    static constexpr double kSureUs = 200;   // smaller steps are not told from noise (84 us at most on the card)
    // The card's clock said card_us, at some moment between the host times
    // before_us and after_us. The size of a step since the last call that
    // was read as closely, forward positive; 0: none. Never a step for a
    // thread that was put aside, however long.
    double read(double before_us, double after_us, double card_us);

private:
    bool known_ = false;
    double lo_ = 0, hi_ = 0, at_us_ = 0;     // card less host, and when
};

// Counts since the output started.
struct SendStats {
    bool timed = false;            // false: scheduled playback, the rest is 0
    double at_ms = 0;              // the chosen moment
    long long sent = 0;
    long long missed_slots = 0;    // the sender woke too late
    long long starved = 0;         // no picture was ready for its slot
    long long restarts = 0;        // sound and picture started again together
    std::string restart_reason;    // the last one's
    long long slow_copies = 0;     // the card took over kSlowCopyMs
    long long clock_steps = 0;     // of the card's clock while sending, those too small to act on included
    double clock_step_ms = 0;      // the last one, forward positive
    double worst_copy_ms = 0;
    double worst_late_ms = 0;      // furthest past the chosen moment, of those sent
    void add(const SendStats& o) {   // the counts of an output before this one
        sent += o.sent;
        missed_slots += o.missed_slots;
        starved += o.starved;
        restarts += o.restarts;
        if (restart_reason.empty()) restart_reason = o.restart_reason;
        slow_copies += o.slow_copies;
        if (clock_steps == 0) clock_step_ms = o.clock_step_ms;
        clock_steps += o.clock_steps;
        worst_copy_ms = std::max(worst_copy_ms, o.worst_copy_ms);
        worst_late_ms = std::max(worst_late_ms, o.worst_late_ms);
    }
    // The first picture may have left a frame before its time, and all after
    // it with it: its copy ended before the card had taken up the frame
    // ahead. Only where pictures leave at the second boundary (SendTiming).
    bool early_start = false;
    double first_copy_ms = 0;
    double start_us = 0;           // the frame boundary of the first picture, on the card's clock
};

// A ring with one writer thread and one reader thread.
template <class T>
class HandoffRing {
public:
    explicit HandoffRing(std::size_t capacity) : v_(capacity) {}
    bool push(T x) {
        const std::size_t w = w_.load(std::memory_order_relaxed);
        if (w - r_.load(std::memory_order_acquire) == v_.size()) return false;
        v_[w % v_.size()] = x;
        w_.store(w + 1, std::memory_order_release);
        return true;
    }
    T* front() {
        const std::size_t r = r_.load(std::memory_order_relaxed);
        return r == w_.load(std::memory_order_acquire) ? nullptr : &v_[r % v_.size()];
    }
    void pop() { r_.store(r_.load(std::memory_order_relaxed) + 1, std::memory_order_release); }
    std::size_t size() const { return w_.load(std::memory_order_acquire) - r_.load(std::memory_order_acquire); }

private:
    std::vector<T> v_;
    std::atomic<std::size_t> w_{0}, r_{0};
};

class TimedSender {
public:
    static constexpr double kSlowCopyMs = 5.4;       // sound was damaged by copies of 5.8 ms and up
    static constexpr double kClockStepUs = 500;      // picture and sound this far apart are started again
    static constexpr int kAudioAheadFrames = 4;      // sound kept in the card (67 ms at 59.94)
    static constexpr int kMinPreroll = 8;            // pictures queued ahead that this needs
    static constexpr std::size_t kMaxQueued = 1024;  // and the most it takes

    // What the sender needs of the card. Only the sender's thread calls it.
    struct Clock {
        double now_us = 0;         // hardware clock
        double boundary_us = 0;    // the last frame boundary on it
    };
    class Port {
    public:
        virtual ~Port() = default;
        virtual void thread_started() {}
        virtual void thread_ending() {}
        virtual bool clock(Clock& c) = 0;
        virtual void sleep_ms(int ms) = 0;
        // Copies the picture to the card; returns when it is in. `frame` is
        // what push_frame() was given.
        virtual bool send(void* frame) = 0;
        virtual std::uint32_t audio_buffered() = 0;
        // Returns the samples taken.
        virtual std::uint32_t write_audio(const std::int32_t* samples, std::uint32_t frames) = 0;
        // Stops and re-enables both outputs, empty. False: the card refused.
        virtual bool reopen() = 0;
    };
    enum class Result { Sent, Dropped, Flushed };
    // Picture k is finished with. Every pushed picture gets exactly one, on a
    // thread of its own (from stop(): on the caller's), no lock held.
    using DoneFn = std::function<void(std::int64_t k, void* frame, Result r)>;

    TimedSender(Port& port, int fps_num, int fps_den, int channels, SendTiming timing, DoneFn done);
    ~TimedSender();
    TimedSender(const TimedSender&) = delete;
    TimedSender& operator=(const TimedSender&) = delete;

    // One thread, pictures in order. Picture k covers samples [S(k), S(k+1)),
    // S(k) = k * 48000 * den / num; its sound is pushed before it, without
    // gaps. Both throw std::runtime_error once the sender has failed.
    void push_audio(const std::int32_t* samples, long frames, std::int64_t first);
    void push_frame(void* frame, std::int64_t k);

    void start();
    void stop();   // returns once the thread has ended and every picture is given back

    std::uint32_t queued_frames() const;
    // Where the output is, in seconds (picture k starts leaving at k / fps):
    // from the last send, carried on by the host clock, so that asking does
    // not disturb the card. nullopt before the first picture.
    std::optional<double> stream_time_s() const;
    SendStats stats() const;

private:
    using Host = std::chrono::steady_clock;
    struct Picture { std::int64_t k = 0; void* frame = nullptr; };
    struct Sound { std::int64_t first = 0; std::int64_t frames = 0; std::vector<std::int32_t> pcm; };
    struct Done { Picture p; Result r = Result::Sent; Sound* sound = nullptr; };  // a picture or some sound
    enum class Why { None, NoSound, LostSlots, ClockStep };

    void run();
    void give_back();              // returner's thread
    void hand_over(const Done& d); // give_back() for one
    bool begin(Clock& c);          // waits until enough is queued; false: quit
    void top_up();
    void skip_sound(std::int64_t to);
    void finish(const Picture& p, Result r);
    void drop_before(std::int64_t k);
    void fail(const std::string& why);
    std::int64_t sample_of(std::int64_t k) const { return k * 48000 * den_ / num_; }
    void note_time(std::int64_t k, double leaves_us);   // picture k starts leaving then, on the card's clock
    bool wait_for(double at_us, Clock& c);
    bool read_clock(Clock& c);     // port_.clock(), watched for steps
    bool stepped() const;          // since picture and sound were started

    Port& port_;
    const int num_, den_, channels_;
    const double period_us_, at_us_, late_ms_;
    const int leaves_;
    const std::uint32_t audio_ahead_;                // samples
    DoneFn done_;

    HandoffRing<Picture> pictures_{kMaxQueued};      // caller -> sender
    HandoffRing<Sound*> sound_{kMaxQueued};
    HandoffRing<Done> done_ring_{4 * kMaxQueued};    // sender -> returner
    std::atomic<unsigned> done_posted_{0};           // the returner waits on it
    std::atomic<std::int64_t> audio_end_{0};         // one past the last sample pushed
    bool have_audio_ = false;                        // caller's thread
    std::int64_t audio_next_ = 0;                    // sender's: next sample for the card
    ClockWatch watch_;                               // sender's
    bool started_ = false;                           // sender's: picture and sound are under way
    double stepped_us_ = 0;                          // sender's: the card's clock, since they were started

    std::atomic<bool> quit_{false}, ended_{false};
    std::atomic<bool> failed_{false};
    std::string error_;                              // written before failed_ is set
    // Host time (ns) at which picture 0 started leaving, by the last send;
    // 0: not running.
    std::atomic<std::int64_t> picture0_ns_{0};
    std::atomic<long long> sent_{0}, missed_{0}, starved_{0}, restarts_{0}, slow_{0}, clock_steps_{0};
    std::atomic<double> worst_copy_ms_{0}, worst_late_ms_{0}, start_us_{0}, first_copy_ms_{0}, clock_step_ms_{0};
    std::atomic<bool> early_start_{false};
    std::atomic<Why> why_{Why::None};
    std::thread thread_, returner_;
};

}  // namespace valid::decklink
