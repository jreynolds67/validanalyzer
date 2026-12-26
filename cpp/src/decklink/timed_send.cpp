#include "valid/decklink/timed_send.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <stdexcept>

namespace valid::decklink {

namespace {
// Sound starts leaving at the second frame boundary after the first of it was
// written. A picture that leaves at the first one after it was sent (sent in
// time for that: SendTiming) therefore needs its sound a slot earlier.
constexpr int kSoundLeaves = 2;
constexpr double kWakeMarginUs = 1500;     // a slot closer than this is left for the next one
constexpr long long kLostSlots = 4;        // past this the card's sound has run out (kAudioAheadFrames)
// With pictures leaving at the second boundary: a copy that ends this long
// before the first one can leave there instead. Measured about 1 ms.
constexpr double kEdgeUs = 1000;
constexpr int kMaxFailures = 120;          // sends or clock reads refused in a row

void raise(std::atomic<double>& worst, double v) {   // one writer
    if (v > worst.load(std::memory_order_relaxed)) worst.store(v, std::memory_order_relaxed);
}
}  // namespace

std::optional<SendTiming> send_timing(const std::string& mode_name) {
    // Measured on the DeckLink IP HD Optical, output looped to both inputs
    // (docs/FINDINGS.md 6.8). 12.65 ms is too late there for the next
    // boundary, and nothing earlier is clean.
    if (mode_name == "1080p59.94") return SendTiming{12.65, 2};
    // No moment damages sound in these. But a copy that ends after the
    // boundary makes its picture leave a frame later, and every one after it
    // too, until a copy ends in the first half of a frame. Sent this early,
    // each one does: the next picture is back in its place.
    for (const char* m : {"1080p50", "1080p29.97", "1080p25", "1080p24", "1080p23.98", "1080i59.94", "1080i50",
                          "720p59.94", "720p50"})
        if (mode_name == m) return SendTiming{3.0, 1, 2.0};
    return std::nullopt;
}

TimedSender::TimedSender(Port& port, int fps_num, int fps_den, int channels, SendTiming timing, DoneFn done)
    : port_(port), num_(fps_num), den_(fps_den), channels_(channels), period_us_(1e6 * fps_den / fps_num),
      at_us_(timing.at_ms * 1000.0), late_ms_(timing.late_ms), leaves_(timing.leaves),
      audio_ahead_(std::uint32_t(kAudioAheadFrames * (std::int64_t(48000) * fps_den / fps_num))),
      done_(std::move(done)) {}

TimedSender::~TimedSender() { stop(); }

void TimedSender::push_audio(const std::int32_t* samples, long frames, std::int64_t first) {
    if (failed_.load(std::memory_order_acquire)) throw std::runtime_error(error_);
    const std::int64_t end = audio_end_.load(std::memory_order_relaxed);
    if (have_audio_ && first != end)
        throw std::runtime_error("timed sending: sound at sample " + std::to_string(first) + ", expected " +
                                 std::to_string(end));
    have_audio_ = true;
    auto s = std::make_unique<Sound>();
    s->first = first;
    s->frames = frames;
    s->pcm.assign(samples, samples + std::size_t(frames) * channels_);
    if (!sound_.push(s.get())) throw std::runtime_error("timed sending: too much sound queued");
    s.release();
    audio_end_.store(first + frames, std::memory_order_release);
}

void TimedSender::push_frame(void* frame, std::int64_t k) {
    if (failed_.load(std::memory_order_acquire)) throw std::runtime_error(error_);
    if (!pictures_.push({k, frame})) throw std::runtime_error("timed sending: too many pictures queued");
}

void TimedSender::start() {
    if (thread_.joinable()) return;
    quit_ = ended_ = false;
    returner_ = std::thread([this] { give_back(); });
    thread_ = std::thread([this] {
        run();
        picture0_ns_ = 0;
        ended_ = true;
        ++done_posted_;
        done_posted_.notify_one();
    });
}

void TimedSender::stop() {
    quit_ = true;
    if (thread_.joinable()) thread_.join();
    if (returner_.joinable()) returner_.join();
    // Both threads have ended: the rings are this thread's.
    for (Picture* p; (p = pictures_.front()) != nullptr; pictures_.pop()) hand_over({*p, Result::Flushed, nullptr});
    for (Sound** s; (s = sound_.front()) != nullptr; sound_.pop()) delete *s;
}

std::uint32_t TimedSender::queued_frames() const { return std::uint32_t(pictures_.size()); }

std::optional<double> TimedSender::stream_time_s() const {
    const std::int64_t p0 = picture0_ns_.load();
    if (p0 == 0) return std::nullopt;
    const double t = double(std::chrono::duration_cast<std::chrono::nanoseconds>(Host::now().time_since_epoch()).count() - p0) / 1e9;
    if (t <= 0) return std::nullopt;
    return t;
}

SendStats TimedSender::stats() const {
    SendStats s;
    s.timed = true;
    s.at_ms = at_us_ / 1000.0;
    s.sent = sent_;
    s.missed_slots = missed_;
    s.starved = starved_;
    s.restarts = restarts_;
    s.slow_copies = slow_;
    s.worst_copy_ms = worst_copy_ms_;
    s.worst_late_ms = worst_late_ms_;
    s.start_us = start_us_;
    s.early_start = early_start_;
    s.first_copy_ms = first_copy_ms_;
    if (have_sound_) s.sound = SendStats::SoundPlace{sound_mean_ms_, sound_min_ms_, sound_max_ms_};
    switch (why_.load()) {
        case Why::None: break;
        case Why::NoSound: s.restart_reason = "the card ran out of sound"; break;
        case Why::LostSlots: s.restart_reason = "sending was held up for too long"; break;
        case Why::ClockStep: s.restart_reason = "the card's clock was stepped"; break;
    }
    return s;
}

// ------------------------------------------------------- returner's thread

void TimedSender::hand_over(const Done& d) {
    if (d.sound) delete d.sound;
    else if (done_) done_(d.p.k, d.p.frame, d.r);
}

void TimedSender::give_back() {
    for (;;) {
        const unsigned seen = done_posted_.load();
        const bool last = ended_.load();
        for (Done* d; (d = done_ring_.front()) != nullptr;) {
            const Done x = *d;
            done_ring_.pop();
            hand_over(x);
        }
        if (last) return;
        done_posted_.wait(seen);
    }
}

// --------------------------------------------------------- sender's thread

void TimedSender::finish(const Picture& p, Result r) {
    // Never full: at most kMaxQueued pictures and as much sound are out.
    done_ring_.push({p, r, nullptr});
    ++done_posted_;
    done_posted_.notify_one();
}

void TimedSender::fail(const std::string& why) {
    error_ = why;
    failed_.store(true, std::memory_order_release);
    picture0_ns_ = 0;
    // Giving them back wakes the feeder, whose next push reports the error.
    for (Picture* p; (p = pictures_.front()) != nullptr; pictures_.pop()) finish(*p, Result::Dropped);
}

void TimedSender::drop_before(std::int64_t k) {
    for (Picture* p; (p = pictures_.front()) != nullptr && p->k < k; pictures_.pop()) finish(*p, Result::Dropped);
}

// Forgets the sound before sample `to`.
void TimedSender::skip_sound(std::int64_t to) {
    audio_next_ = std::max(audio_next_, to);
    for (Sound** s; (s = sound_.front()) != nullptr && (*s)->first + (*s)->frames <= audio_next_; sound_.pop()) {
        done_ring_.push({{}, Result::Sent, *s});
        ++done_posted_;   // no hurry: freed with the next picture
    }
}

void TimedSender::top_up() {
    std::uint32_t have = port_.audio_buffered();
    while (have < audio_ahead_) {
        Sound** s = sound_.front();
        if (!s) return;
        const std::int64_t at = audio_next_ - (*s)->first;
        const auto n = std::uint32_t((*s)->frames - at);
        const std::uint32_t took = std::min(n, port_.write_audio((*s)->pcm.data() + at * channels_, n));
        if (took == 0) return;
        have += took;
        skip_sound(audio_next_ + took);
    }
}

// The card's clock and this machine's, read together: held between the two,
// the QR codes' time would be late by as much. Better the last one than that.
void TimedSender::note_time(std::int64_t k, double leaves_us) {
    Clock c;
    for (int i = 0; i < 4; ++i) {
        const auto before = Host::now();
        if (!port_.clock(c)) return;
        const auto took = Host::now() - before;
        if (took > std::chrono::microseconds(200) && (i < 3 || picture0_ns_ != 0)) continue;
        picture0_ns_ = std::chrono::duration_cast<std::chrono::nanoseconds>((before + took / 2).time_since_epoch()).count() +
                       std::llround(1e3 * (leaves_us - c.now_us) - 1e9 * double(k) * den_ / num_);
        return;
    }
}

void TimedSender::note_sound(std::int64_t k, double boundary_us) {
    Clock before, after;
    if (!port_.clock(before)) return;
    const std::uint32_t have = port_.audio_buffered();
    if (!port_.clock(after) || after.now_us - before.now_us > 200) return;   // held up in between
    const double now_us = (before.now_us + after.now_us) / 2;
    // Picture k starts leaving with sample S(k), `leaves_` frames after that boundary.
    const double due = double(k) * 48000 * den_ / num_ + (now_us - boundary_us - leaves_ * period_us_) * 0.048;
    const double ms = (due - double(audio_next_ - std::int64_t(have))) / 48;
    place_.min_ms = placed_ ? std::min(place_.min_ms, ms) : ms;
    place_.max_ms = placed_ ? std::max(place_.max_ms, ms) : ms;
    place_.mean_ms = (placed_ ? place_.mean_ms : 0) + ms;
    if (++placed_ < kSoundOver) return;
    sound_mean_ms_ = place_.mean_ms / placed_;
    sound_min_ms_ = place_.min_ms;
    sound_max_ms_ = place_.max_ms;
    have_sound_ = true;
    placed_ = 0;
}

bool TimedSender::wait_for(double at_us, Clock& c) {
    // Sleep to within 1.6 ms, then watch the clock. The host clock ends the
    // wait if the card's clock is stepped back meanwhile. No yielding: it
    // gives a waiting ordinary thread this processor for milliseconds.
    const auto give_up = Host::now() + std::chrono::microseconds(std::int64_t(4 * period_us_));
    const double w = at_us - c.now_us;
    if (w > 1800) port_.sleep_ms(int((w - 1600) / 1000));
    do {
        if (quit_ || Host::now() > give_up || !port_.clock(c)) return false;
    } while (c.now_us < at_us);
    return true;
}

bool TimedSender::begin(Clock& c) {
    // Start at a picture that begins exactly on a sample and whose sound has
    // not gone to the card already (after a restart), once the sound from
    // there on fills the card's buffer.
    while (!quit_) {
        const Picture* p = pictures_.front();
        if (!p) {
            port_.sleep_ms(1);
            continue;
        }
        const std::int64_t s = sample_of(p->k);
        const Sound* const* first = sound_.front();
        if (s < audio_next_ || p->k * 48000 * den_ % num_ != 0 || (first && s < (*first)->first)) {
            drop_before(p->k + 1);   // the feeder sends a later one for each
        } else if (audio_end_.load(std::memory_order_acquire) - s >= std::int64_t(audio_ahead_)) {
            skip_sound(s);
            return port_.clock(c);
        } else {
            port_.sleep_ms(1);
        }
    }
    return false;
}

void TimedSender::run() {
    port_.thread_started();
    struct End { Port& p; ~End() { p.thread_ending(); } } end{port_};
    Clock c;
    bool started = false;
    std::int64_t k = 0;            // picture of the last slot
    double last_us = 0;            // that slot's moment
    int failures = 0;

    // TEST ONLY, never to be merged: after VALID_TEST_SLIP_S seconds of
    // sending the card's sound buffer is once left to run dry for two
    // pictures, and filled again without a restart.
    const char* slip = std::getenv("VALID_TEST_SLIP_S");
    long long slip_at = slip ? std::llround(std::atof(slip) * num_ / den_) : 0;
    int dry = 0;

    auto restart = [&](Why why) {
        why_ = why;
        ++restarts_;
        picture0_ns_ = 0;
        started = false;
        have_sound_ = false;
        placed_ = 0;
        if (port_.reopen()) return true;
        fail("the card refused to start its output again (" + stats().restart_reason + ")");
        return false;
    };

    while (!quit_) {
        const bool first = !started;
        if (!first) {
            const bool slipping = slip_at > 0 && sent_ >= slip_at;
            if (slipping && dry < 2) {
                if (port_.audio_buffered() == 0) ++dry;
            } else if (slipping) {
                slip_at = 0;
                top_up();
            } else if (port_.audio_buffered() == 0) {
                if (!restart(Why::NoSound)) return;
                continue;
            } else {
                top_up();
            }
        }
        if (first ? !begin(c) : !port_.clock(c)) {
            if (quit_) break;
            port_.sleep_ms(5);
            if (++failures > kMaxFailures) return fail("the card gives no frame clock");
            continue;
        }
        // The first slot is the one the sound is started in, ahead of the
        // first picture's own where the sound takes longer to leave.
        const int lead = kSoundLeaves - leaves_;
        if (first) k = pictures_.front()->k - lead;

        // The next slot that can still be met.
        double at = c.boundary_us + at_us_;
        while (at < c.now_us + kWakeMarginUs || (!first && at < last_us + period_us_ / 2)) at += period_us_;
        if (!first) {
            const long long step = std::llround((at - last_us) / period_us_);
            if (step > kLostSlots || at > c.now_us + 3 * period_us_) {
                if (!restart(step > kLostSlots ? Why::LostSlots : Why::ClockStep)) return;
                continue;
            }
            k += step;
            missed_ += step - 1;
            drop_before(k);
        }

        const bool met = wait_for(at, c);
        const double late_ms = (c.now_us - at) / 1000.0;
        if (first) {
            if (!met || late_ms > late_ms_) continue;
            // Written at the slot's moment, just ahead of a picture sent in
            // the same one, the sound leaves with the first picture.
            top_up();
            start_us_ = at - at_us_ + lead * period_us_;
        } else if (!met) {
            if (!quit_ && !restart(Why::ClockStep)) return;
            continue;
        }
        started = true;
        last_us = at;
        if (first && lead > 0) continue;

        const Picture* front = pictures_.front();
        if (!front || front->k != k) {
            ++starved_;            // the card repeats its last picture
            continue;
        }
        const Picture p = *front;
        pictures_.pop();
        if (late_ms > late_ms_) {
            ++missed_;
            finish(p, Result::Dropped);
            continue;
        }

        const auto t0 = Host::now();
        const bool ok = port_.send(p.frame);
        const double copy_ms = std::chrono::duration<double, std::milli>(Host::now() - t0).count();
        note_time(k, at - at_us_ + leaves_ * period_us_);
        note_sound(k, at - at_us_);
        if (first && ok) {
            first_copy_ms_ = copy_ms;
            early_start_ = leaves_ > 1 && c.now_us + 1000 * copy_ms < at - at_us_ + period_us_ - kEdgeUs;
        }
        if (ok) ++sent_;
        if (copy_ms > kSlowCopyMs) ++slow_;
        raise(worst_copy_ms_, copy_ms);
        raise(worst_late_ms_, late_ms);
        finish(p, ok ? Result::Sent : Result::Dropped);
        failures = ok ? 0 : failures + 1;
        if (failures > kMaxFailures) return fail("the card refused " + std::to_string(failures) + " pictures in a row");
    }
}

}  // namespace valid::decklink
