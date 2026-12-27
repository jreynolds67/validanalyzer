#include "valid/decklink/mock.hpp"

#include "valid/transport.hpp"
#include "valid/utc.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <numeric>
#include <utility>
#include <thread>
#include <vector>

namespace valid::decklink {

namespace {

using Clock = std::chrono::steady_clock;

}  // namespace

struct MockCard::State {
    MockOptions opt;
    mutable std::mutex m;
    std::condition_variable cv;
    bool quit = false;
    bool cable_pulled = false;
    std::optional<MockIp> ip;
    // windows_restart()
    bool unconnected = false, out_off = false;
    int refuse_input = 0, refuse_output = 0;
    Routes again;

    // Card clock. The mode is fixed by whichever direction starts first.
    bool clock_running = false;
    Mode mode;
    int rate = 48000;
    long long tick = 0;            // next tick to run
    Clock::time_point t0;
    std::thread clock;
    long long grid_n0 = 0;         // PTP grid frame of tick 0 (MockOptions::ptp)

    // Capture: up to kMaxCaptures inputs on the one card clock. Input 0
    // (open_input) sees the wire as it is; a tap (mock_tap) sees it
    // delay_frames ticks late, its sound by the same time plus
    // audio_delay_samples: two paths from one generator, one with a frame
    // sync in it (commercial generator's manual 8.3.10's example).
    struct Cap {
        bool active = false;
        Mode mode;
        int channels = 0;
        CaptureHandler* handler = nullptr;
        long long c0 = 0;              // first tick delivered
        int lose_sound = 0;            // pictures still to come without their sound
        long long audio_from = -1;     // tick whose samples were held back (late_audio_every)
        bool format_reported = false;
        std::vector<std::int32_t> audio;
        std::vector<std::uint8_t> blank;  // the picture with no signal
        bool busy = false;             // handler running (stop() waits for it)
        int delay_frames = 0;
        long audio_delay_samples = 0;
        std::optional<MockHandover> handover;
        long long silent_until = -1;   // its sound stream was switched while it ran
    };
    // displace_sound(): at first the card's, ending at a tick; then the signal's.
    long displaced = 0, displaced_signal = 0;
    long after_restart = 0, after_next_restart = 0;   // misplace_restart()
    long each_restart = 0;         // misplace_restarts()
    long long displaced_until = -1, sound_restarts = 0;
    static constexpr int kMaxCaptures = 4;
    Cap caps[kMaxCaptures];
    std::vector<std::uint8_t> last_frame;  // what the wire carried last
    bool have_last = false;
    // The wire's recent ticks, for delayed taps: (tick, signal, picture).
    struct Past {
        long long tick = 0;
        bool signal = false;
        std::vector<std::uint8_t> v210;
    };
    std::deque<Past> past;
    int max_delay_frames = 0;          // of every tap made (history kept)
    long long max_delay_samples = 0;   // likewise, sound kept
    long long delay_samples(const Cap& k) const {
        return std::llround(double(k.delay_frames) * rate * mode.fps_den / mode.fps_num) + k.audio_delay_samples;
    }
    const Cap* first_active() const {
        for (const auto& k : caps)
            if (k.active) return &k;
        return nullptr;
    }

    // Playout.
    bool out_enabled = false, out_playing = false;
    Mode out_mode;
    int out_channels = 0;
    long long i0 = 0, k0 = 0;      // frame k0 shows at tick i0
    std::map<long long, std::vector<std::uint8_t>> frames;
    std::vector<std::vector<std::uint8_t>> pool;
    std::vector<std::int32_t> audio;  // interleaved, out_channels
    long long audio_base = 0;      // output sample at audio[0]
    long long audio_end = 0;       // one past the last scheduled output sample
    CompletionFn completion;
    std::int64_t utc_t0 = 0;       // system UTC at tick 0 (st2110 RTP stamps)

    // Tick period over which S(c) is exact.
    long long period() const {
        const long long num = mode.fps_num, step = (long long)rate * mode.fps_den;
        return num / std::gcd(num, step);
    }
    long long S(long long c) const { return c * rate * mode.fps_den / mode.fps_num; }
    long long align_up(long long c) const {
        const long long p = period();
        return (c + p - 1) / p * p;
    }

    void ensure_clock(const Mode& md) {
        // Caller holds m.
        if (clock_running) return;
        mode = md;
        clock_running = true;
        tick = 0;
        t0 = Clock::now();
        grid_n0 = transport::grid_frame_at(transport::host_tai_s(), md.fps_num, md.fps_den);
        utc_t0 = utc::system_ns();
        clock = std::thread([this] { run(); });
    }

    // Output sample range [a, b) into dst (zeros where nothing is scheduled).
    void read_audio(long long a, long long b, int ch, std::int32_t* dst) const {
        const int oc = out_channels;
        for (long long s = a; s < b; ++s, dst += ch) {
            const long long i = s - audio_base;
            if (out_playing && oc > 0 && i >= 0 && s < audio_end && (std::size_t)((i + 1) * oc) <= audio.size()) {
                const std::int32_t* src = audio.data() + i * oc;
                for (int c = 0; c < ch; ++c) dst[c] = c < oc ? src[c] : 0;
            } else {
                std::fill(dst, dst + ch, 0);
            }
        }
    }

    bool tick_ready(long long c) const {
        // Lockstep: may tick c run? Caller holds m.
        if (!out_enabled) return true;                 // paced by wall clock below
        if (!out_playing) return false;                // waiting for pre-roll to finish
        const long long k = k0 + (c - i0);
        if (k < k0) return true;
        if (!frames.count(k) && (frames.empty() || frames.rbegin()->first < k)) return false;
        const long long need = S(c + 1) - S(i0) - opt.audio_skew_samples;
        return audio_end >= need;
    }

    // The RTP stamp of the frame leaving at tick c (st2110 only). Caller holds m.
    std::optional<std::uint32_t> rtp_of(long long c) const {
        if (!opt.st2110) return std::nullopt;
        const long double ns = static_cast<long double>(c) * 1e9L * mode.fps_den / mode.fps_num;
        return utc::utc_ns_to_rtp90k(utc_t0 + static_cast<std::int64_t>(ns) + opt.st2110_clock_offset_ns + opt.output_latency_ns);
    }

    void run() {
        std::unique_lock<std::mutex> lk(m);
        while (!quit) {
            const long long c = tick;
            const double dur = double(mode.fps_den) / mode.fps_num;
            const bool pace = opt.realtime || !out_enabled;
            if (pace) {
                const auto due = t0 + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(c * dur));
                if (cv.wait_until(lk, due, [&] { return quit; })) break;
                if (Clock::now() < due) continue;
            } else {
                cv.wait(lk, [&] { return quit || tick_ready(c) || !out_enabled; });
                if (quit) break;
                if (!out_enabled) {
                    t0 = Clock::now() - std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(c * dur));
                    continue;
                }
            }
            ++tick;

            // What the wire carries this tick.
            bool signal = false;
            std::vector<std::pair<long long, Completion>> done;
            if (out_playing && c >= i0) {
                const long long k = k0 + (c - i0);
                for (auto it = frames.begin(); it != frames.end() && it->first < k;) {
                    done.emplace_back(it->first, Completion::Late);
                    pool.push_back(std::move(it->second));
                    it = frames.erase(it);
                }
                auto it = frames.find(k);
                if (it != frames.end()) {
                    last_frame.swap(it->second);
                    pool.push_back(std::move(it->second));
                    frames.erase(it);
                    have_last = true;
                    done.emplace_back(k, Completion::Displayed);
                }
                signal = have_last;  // an underrun repeats the last frame, as a card does
                // Drop audio no longer reachable.
                const long long keep_from =
                    S(c) - S(i0) - std::max(0L, opt.audio_skew_samples) - S(period()) - max_delay_samples;
                if (keep_from - audio_base > (long long)rate && out_channels > 0) {
                    const long long n = keep_from - audio_base;
                    audio.erase(audio.begin(), audio.begin() + n * out_channels);
                    audio_base = keep_from;
                }
            }

            if (max_delay_frames > 0) {
                Past p;
                if (past.size() > std::size_t(max_delay_frames)) {
                    p.v210 = std::move(past.front().v210);
                    past.pop_front();
                }
                p.tick = c;
                p.signal = signal;
                if (signal) p.v210.assign(last_frame.begin(), last_frame.end());
                past.push_back(std::move(p));
            }

            bool delivered = false;
            for (int ci = 0; ci < kMaxCaptures; ++ci) {
                Cap& k = caps[ci];
                if (!k.active || !k.handler || c < k.c0) continue;
                // What this input sees: the wire delay_frames ticks ago.
                bool sig = signal;
                const std::vector<std::uint8_t>* pic = &last_frame;
                if (k.delay_frames > 0) {
                    sig = false;
                    pic = nullptr;
                    for (const auto& p : past)
                        if (p.tick == c - k.delay_frames) {
                            sig = p.signal;
                            pic = &p.v210;
                        }
                }
                CapturedFrame f;
                f.host_ns = utc::system_ns();  // the mock delivers a frame as it starts
                const bool mismatch = sig && (out_mode.width != k.mode.width || out_mode.height != k.mode.height ||
                                              out_mode.fps_num != k.mode.fps_num || out_mode.fps_den != k.mode.fps_den ||
                                              out_mode.progressive != k.mode.progressive);
                f.width = k.mode.width;
                f.height = k.mode.height;
                f.row_bytes = v210_row_bytes(k.mode.width);
                f.timescale = k.mode.fps_num;
                f.duration = k.mode.fps_den;
                f.time = (c - k.c0) * k.mode.fps_den;
                if (opt.ptp) {
                    f.has_rtp = true;
                    f.rtp90k = transport::rtp_at(grid_n0 + c, opt.ptp_offset_ns, k.mode.fps_num, k.mode.fps_den);
                }
                if (unconnected || out_off) sig = false;
                f.no_signal = !sig || cable_pulled || mismatch;
                const std::size_t need = std::size_t(f.row_bytes) * f.height;
                if (f.no_signal || !pic || pic->size() < need) {
                    // As a card: no picture, and (on the live wire) nothing
                    // to repeat until the next frame is displayed.
                    if (k.delay_frames == 0) have_last = false;
                    k.blank.assign(need, 0);
                    f.v210 = k.blank.data();
                } else {
                    f.v210 = pic->data();
                }
                f.audio_channels = k.channels;
                f.sample_rate = rate;
                const long long a0 = k.audio_from >= 0 ? k.audio_from : c;
                f.audio_time = S(a0) - S(k.c0);
                f.audio_frames = long(S(c + 1) - S(a0));
                k.audio.resize(std::size_t(f.audio_frames) * k.channels);
                if (sig && !cable_pulled && !mismatch && c >= k.silent_until) {
                    const long long d = opt.audio_skew_samples + delay_samples(k) + displaced_signal +
                                        (displaced_until < 0 || c < displaced_until ? displaced : after_restart);
                    read_audio(S(a0) - S(i0) - d, S(c + 1) - S(i0) - d, k.channels, k.audio.data());
                } else {
                    std::fill(k.audio.begin(), k.audio.end(), 0);
                }
                f.audio = k.audio.data();
                k.audio_from = -1;
                if (opt.late_audio_every > 0 && (c - k.c0) % opt.late_audio_every == opt.late_audio_every - 1) {
                    k.audio_from = a0;  // as the SDK: no packet, and no packet time
                    f.audio = nullptr;
                    f.audio_frames = 0;
                    f.audio_time = 0;
                } else if (k.lose_sound > 0) {
                    --k.lose_sound;
                    f.audio = nullptr;
                    f.audio_frames = 0;
                    f.audio_time = 0;
                }
                CaptureHandler* h = k.handler;
                const bool report = mismatch && !k.format_reported;
                if (mismatch) k.format_reported = true;
                const Mode detected = out_mode;
                const bool late = opt.realtime && k.handover.has_value();
                const MockHandover handover = k.handover.value_or(MockHandover{});
                k.busy = true;
                lk.unlock();
                if (late) {
                    const auto boundary = t0 + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(c * dur));
                    std::this_thread::sleep_until(boundary + std::chrono::nanoseconds(handover.after_ns));
                    const std::int64_t frame_ns = std::llround(dur * 1e9);
                    const std::int64_t since = std::chrono::nanoseconds(Clock::now() - boundary).count();
                    f.host_ns = handover.stamped ? first_line_ns(utc::system_ns(), since, frame_ns) : 0;
                }
                if (report) {
                    const Mode* known = match_mode(detected.width, detected.height, detected.fps_num, detected.fps_den,
                                                   detected.progressive);
                    h->on_format_change(known, detected.name);
                }
                h->on_frame(f);
                if (!delivered) {
                    auto cb = completion;
                    for (auto& [kk, r] : done)
                        if (cb) cb(kk, r, rtp_of(c));
                }
                lk.lock();
                delivered = true;
                k.busy = false;
                cv.notify_all();
            }
            if (!delivered && !done.empty()) {
                auto cb = completion;
                const auto rtp = rtp_of(c);
                lk.unlock();
                for (auto& [kk, r] : done)
                    if (cb) cb(kk, r, rtp);
                lk.lock();
            }
            cv.notify_all();
        }
    }
};

namespace {

class MockInput final : public Input {
public:
    MockInput(std::shared_ptr<MockCard::State> s, int delay_frames, long audio_delay_samples,
              std::optional<MockHandover> handover)
        : s_(std::move(s)), delay_frames_(delay_frames), audio_delay_samples_(audio_delay_samples), handover_(handover) {}
    ~MockInput() override { stop(); }

    void remember(const Routes& r) override { before_ = r; }

    void start(const Mode& mode, int channels, CaptureHandler& handler) override {
        connect_again(handler);
        std::lock_guard<std::mutex> lk(s_->m);
        if (slot_ >= 0) throw CardError("mock: capture already started");
        if (channels < 1 || channels > s_->opt.max_audio_channels)
            throw CardError("mock: " + std::to_string(channels) + " audio channels requested, card has " +
                            std::to_string(s_->opt.max_audio_channels));
        if (s_->clock_running && (s_->mode.fps_num != mode.fps_num || s_->mode.fps_den != mode.fps_den))
            throw CardError("mock: capture rate differs from the card clock (" + s_->mode.name + ")");
        int slot = -1;
        for (int i = 0; i < MockCard::State::kMaxCaptures && slot < 0; ++i)
            if (!s_->caps[i].active && !s_->caps[i].busy) slot = i;
        if (slot < 0) throw CardError("mock: every capture is in use");
        s_->ensure_clock(mode);
        auto& k = s_->caps[slot];
        k.mode = mode;
        k.channels = channels;
        k.handler = &handler;
        k.c0 = s_->align_up(s_->tick + 1);
        k.audio_from = -1;
        k.silent_until = -1;
        k.format_reported = false;
        k.delay_frames = delay_frames_;
        k.audio_delay_samples = audio_delay_samples_;
        k.handover = handover_;
        s_->max_delay_frames = std::max(s_->max_delay_frames, delay_frames_);
        s_->max_delay_samples = std::max(s_->max_delay_samples, s_->delay_samples(k));
        k.active = true;
        slot_ = slot;
        s_->cv.notify_all();
    }

    void stop() override {
        std::unique_lock<std::mutex> lk(s_->m);
        if (slot_ < 0) return;
        auto& k = s_->caps[slot_];
        k.active = false;
        s_->cv.wait(lk, [&] { return !k.busy; });
        k.handler = nullptr;
        slot_ = -1;
        s_->cv.notify_all();
    }

    bool can_restart_sound() const override {
        std::lock_guard<std::mutex> lk(s_->m);
        return s_->ip.has_value();
    }
    bool restart_sound() override {
        std::lock_guard<std::mutex> lk(s_->m);
        if (!s_->ip) return false;
        ++s_->sound_restarts;
        s_->after_restart = s_->each_restart ? s_->after_restart + s_->each_restart : std::exchange(s_->after_next_restart, 0);
        s_->displaced_until = s_->tick + std::llround(2.1 * s_->mode.fps());
        if (slot_ >= 0) s_->caps[slot_].silent_until = s_->displaced_until;
        return true;
    }
    bool streams_off() const override { return refused_; }
    bool switch_on() override {
        std::lock_guard<std::mutex> lk(s_->m);
        refused_ = !connect();
        return !refused_;
    }

private:
    bool connect() {   // holds m
        if (s_->refuse_input > 0) {
            --s_->refuse_input;
            return false;
        }
        s_->unconnected = false;
        s_->again = before_;
        return true;
    }
    void connect_again(CaptureHandler& handler) {
        bool done = false;
        {
            std::lock_guard<std::mutex> lk(s_->m);
            if (!s_->ip || !s_->unconnected || before_ == Routes{}) return;
            done = connect();
            refused_ = !done;
        }
        handler.on_status(done ? connected_again(!before_.video.empty(), !before_.audio.empty()) : kNotConnectedAgain);
    }

    std::shared_ptr<MockCard::State> s_;
    Routes before_;
    std::atomic<bool> refused_{false};
    int delay_frames_ = 0;
    long audio_delay_samples_ = 0;
    std::optional<MockHandover> handover_;
    int slot_ = -1;
};

// A second input of the mock (mock_tap): the same card and clock, the
// wire seen late.
class MockTap final : public Card {
public:
    MockTap(std::shared_ptr<MockCard> card, std::shared_ptr<MockCard::State> s, int delay_frames, long audio_delay_samples,
            std::optional<MockHandover> handover)
        : card_(std::move(card)), s_(std::move(s)), delay_frames_(delay_frames), audio_delay_samples_(audio_delay_samples),
          handover_(handover) {}
    DeviceInfo info() const override {
        DeviceInfo d = card_->info();
        d.name += " (input delayed " + std::to_string(delay_frames_) + " frame" + (delay_frames_ == 1 ? "" : "s") + ")";
        d.can_playout = false;
        return d;
    }
    std::unique_ptr<Input> open_input() override {
        return std::make_unique<MockInput>(s_, delay_frames_, audio_delay_samples_, handover_);
    }
    std::unique_ptr<Output> open_output() override { throw CardError("mock tap: no output"); }
    st2110::CardReport ip_report() override { return card_->ip_report(); }

private:
    std::shared_ptr<MockCard> card_;
    std::shared_ptr<MockCard::State> s_;
    int delay_frames_;
    long audio_delay_samples_;
    std::optional<MockHandover> handover_;
};

class MockOutput final : public Output {
public:
    explicit MockOutput(std::shared_ptr<MockCard::State> s) : s_(std::move(s)) {}
    ~MockOutput() override {
        stop();
        std::lock_guard<std::mutex> lk(s_->m);
        s_->out_enabled = false;
        s_->completion = nullptr;
        s_->cv.notify_all();
    }

    void enable(const Mode& mode, int channels) override {
        std::lock_guard<std::mutex> lk(s_->m);
        if (channels < 1 || channels > s_->opt.max_audio_channels)
            throw CardError("mock: " + std::to_string(channels) + " audio channels requested, card has " +
                            std::to_string(s_->opt.max_audio_channels));
        if (s_->clock_running && (s_->mode.fps_num != mode.fps_num || s_->mode.fps_den != mode.fps_den))
            throw CardError("mock: playout rate differs from the card clock (" + s_->mode.name + ")");
        s_->out_mode = mode;
        s_->out_channels = channels;
        s_->out_enabled = true;
        s_->frames.clear();
        s_->audio.clear();
        s_->audio_base = s_->audio_end = 0;
        s_->ensure_clock(mode);
        s_->cv.notify_all();
    }

    bool switch_on() override {
        std::lock_guard<std::mutex> lk(s_->m);
        if (s_->out_off && s_->refuse_output > 0) {
            --s_->refuse_output;
            return false;
        }
        s_->out_off = false;
        return true;
    }

    void schedule_frame(const std::uint8_t* v210, long row_bytes, std::int64_t k) override {
        std::lock_guard<std::mutex> lk(s_->m);
        if (!s_->out_enabled) throw CardError("mock: output not enabled");
        const long rb = v210_row_bytes(s_->out_mode.width);
        if (row_bytes != rb) throw CardError("mock: row bytes " + std::to_string(row_bytes) + ", expected " + std::to_string(rb));
        std::vector<std::uint8_t> buf;
        if (!s_->pool.empty()) {
            buf = std::move(s_->pool.back());
            s_->pool.pop_back();
        }
        buf.assign(v210, v210 + std::size_t(rb) * s_->out_mode.height);
        s_->frames[k] = std::move(buf);
        s_->cv.notify_all();
    }

    void schedule_audio(const std::int32_t* samples, long frames, std::int64_t first) override {
        std::lock_guard<std::mutex> lk(s_->m);
        if (!s_->out_enabled) throw CardError("mock: output not enabled");
        const int ch = s_->out_channels;
        if (s_->audio.empty() && s_->audio_end == 0) s_->audio_base = first;
        if (first < s_->audio_base) return;  // already played
        // As the card: it holds one second of sound that has not played yet.
        const long long played = s_->out_playing && s_->tick > s_->i0 ? s_->S(s_->tick) - s_->S(s_->i0) : 0;
        if (first + frames - played > s_->rate)
            throw CardError("mock: audio buffer full: " + std::to_string(first + frames - played) + " samples ahead, it holds " +
                            std::to_string(s_->rate));
        const std::size_t at = std::size_t(first - s_->audio_base) * ch;
        if (s_->audio.size() < at + std::size_t(frames) * ch) s_->audio.resize(at + std::size_t(frames) * ch, 0);
        std::memcpy(s_->audio.data() + at, samples, std::size_t(frames) * ch * sizeof(std::int32_t));
        s_->audio_end = std::max<long long>(s_->audio_end, first + frames);
        s_->cv.notify_all();
    }

    void start(std::int64_t first_frame) override {
        std::lock_guard<std::mutex> lk(s_->m);
        if (!s_->out_enabled) throw CardError("mock: output not enabled");
        s_->k0 = first_frame;
        s_->i0 = s_->align_up(s_->tick + 1);
        s_->have_last = false;
        s_->out_playing = true;
        s_->cv.notify_all();
    }

    void stop() override {
        std::lock_guard<std::mutex> lk(s_->m);
        if (!s_->out_playing) return;
        s_->out_playing = false;
        for (auto& [k, buf] : s_->frames) s_->pool.push_back(std::move(buf));
        s_->frames.clear();
        s_->cv.notify_all();
    }

    std::uint32_t buffered_frames() override {
        std::lock_guard<std::mutex> lk(s_->m);
        return std::uint32_t(s_->frames.size());
    }

    std::optional<double> stream_time_s() override {
        std::lock_guard<std::mutex> lk(s_->m);
        if (!s_->out_playing || !s_->opt.realtime || !s_->opt.stream_clock) return std::nullopt;
        const double t = std::chrono::duration<double>(Clock::now() - s_->t0).count() -
                         double(s_->i0) * s_->mode.fps_den / s_->mode.fps_num;
        if (t <= 0) return std::nullopt;
        return t;
    }

    void on_completion(CompletionFn cb) override {
        std::lock_guard<std::mutex> lk(s_->m);
        s_->completion = std::move(cb);
    }

private:
    std::shared_ptr<MockCard::State> s_;
};

}  // namespace

MockCard::MockCard(MockOptions opt) : s_(std::make_shared<State>()) { s_->opt = std::move(opt); }

MockCard::~MockCard() {
    {
        std::lock_guard<std::mutex> lk(s_->m);
        s_->quit = true;
    }
    s_->cv.notify_all();
    if (s_->clock.joinable()) s_->clock.join();
}

DeviceInfo MockCard::info() const {
    DeviceInfo d;
    d.id = "mock";
    d.model = "Mock DeckLink";
    d.name = s_->opt.name;
    d.persistent_id = "mock";
    d.can_capture = d.can_playout = true;
    d.max_audio_channels = s_->opt.max_audio_channels;
    return d;
}

std::unique_ptr<Input> MockCard::open_input() { return std::make_unique<MockInput>(s_, 0, 0, std::nullopt); }

std::shared_ptr<Card> mock_tap(std::shared_ptr<MockCard> card, int delay_frames, double audio_delay_ms,
                               std::optional<MockHandover> handover) {
    if (!card) throw CardError("mock tap: no card");
    if (delay_frames < 0 || delay_frames > 600) throw CardError("mock tap: delay_frames must be 0-600");
    if (!(audio_delay_ms >= 0 && audio_delay_ms <= 1000)) throw CardError("mock tap: audio delay must be 0-1000 ms");
    auto s = card->s_;
    return std::make_shared<MockTap>(std::move(card), std::move(s), delay_frames, std::lround(audio_delay_ms * 48.0), handover);
}
std::unique_ptr<Output> MockCard::open_output() { return std::make_unique<MockOutput>(s_); }

void MockCard::pull_cable(bool pulled) {
    std::lock_guard<std::mutex> lk(s_->m);
    s_->cable_pulled = pulled;
}

void MockCard::lose_sound(int pictures) {
    std::lock_guard<std::mutex> lk(s_->m);
    for (auto& k : s_->caps) k.lose_sound = pictures;
}

void MockCard::displace_sound(long samples, bool by_card) {
    std::lock_guard<std::mutex> lk(s_->m);
    s_->max_delay_samples = std::max<long long>(s_->max_delay_samples, std::abs(samples));
    if (!by_card) {
        s_->displaced_signal = samples;
        return;
    }
    s_->displaced = samples;
    s_->displaced_until = -1;
}

void MockCard::misplace_restart(long samples) {
    std::lock_guard<std::mutex> lk(s_->m);
    s_->max_delay_samples = std::max<long long>(s_->max_delay_samples, std::abs(samples));
    s_->after_next_restart = samples;
}

void MockCard::misplace_restarts(long samples) {
    std::lock_guard<std::mutex> lk(s_->m);
    s_->max_delay_samples = std::max<long long>(s_->max_delay_samples, 8 * std::abs(samples));
    s_->each_restart = samples;
}

long long MockCard::sound_restarts() const {
    std::lock_guard<std::mutex> lk(s_->m);
    return s_->sound_restarts;
}

void MockCard::set_ptp(bool on, long long offset_ns) {
    std::lock_guard<std::mutex> lk(s_->m);
    s_->opt.ptp = on;
    s_->opt.ptp_offset_ns = offset_ns;
}

void MockCard::set_ip(std::optional<MockIp> ip) {
    std::lock_guard<std::mutex> lk(s_->m);
    s_->ip = std::move(ip);
}

void MockCard::windows_restart(int refuse_input, int refuse_output) {
    std::lock_guard<std::mutex> lk(s_->m);
    s_->unconnected = s_->out_off = true;
    s_->refuse_input = refuse_input;
    s_->refuse_output = refuse_output;
    s_->again = {};
}

Routes MockCard::connected_again() const {
    std::lock_guard<std::mutex> lk(s_->m);
    return s_->again;
}

st2110::CardReport MockCard::ip_report() {
    std::lock_guard<std::mutex> lk(s_->m);
    st2110::CardReport r;
    if (!s_->ip) return r;
    const MockIp& ip = *s_->ip;
    r.ip = true;
    r.ptp.available = true;
    r.ptp.locked = ip.ptp_locked;
    r.ptp.loss_of_lock = ip.loss_of_lock;
    if (ip.ptp_locked) {
        r.ptp.grandmaster = ip.grandmaster;
        // A few ns of DPLL wander, deterministic in the card clock.
        static const int wander[] = {0, 3, 5, 4, 1, -2, -4, -3};
        r.ptp.margin_ns = ip.margin_ns + wander[(s_->tick / 60) % 8];
    }
    const auto* cap = s_->first_active();
    const Mode md = cap ? cap->mode : s_->out_enabled ? s_->out_mode : find_mode("1080p59.94");
    long long id = 0;
    r.flows.push_back({id++, true, st2110::FlowType::Video,
                       st2110::example_video_sdp(md.width, md.height, md.fps_num, md.fps_den, "239.10.1.1", 5004,
                                                 ip.grandmaster)});
    if (!ip.audio_sdps.empty()) {
        for (const auto& sdp : ip.audio_sdps) r.flows.push_back({id++, true, st2110::FlowType::Audio, sdp});
    } else {
        const int ch = cap ? cap->channels : s_->opt.max_audio_channels;
        std::string order = ip.channel_order;
        if (order.empty()) {
            order = "SMPTE2110.(";
            for (int i = 0; i < ch / 2; ++i) order += i ? ",ST" : "ST";
            if (ch % 2) order += ch > 1 ? ",M" : "M";
            order += ")";
        }
        r.flows.push_back({id++, true, st2110::FlowType::Audio,
                           st2110::example_audio_sdp(ch, order, "239.10.1.2", 5004, ip.grandmaster, ip.ptime_ms)});
    }
    r.flows.push_back({id++, true, st2110::FlowType::Ancillary, ""});
    if (s_->unconnected)
        for (auto& f : r.flows) f.sdp.clear();
    if (s_->out_enabled) {
        r.flows.push_back({id++, false, st2110::FlowType::Video,
                           st2110::example_video_sdp(s_->out_mode.width, s_->out_mode.height, s_->out_mode.fps_num,
                                                     s_->out_mode.fps_den, "239.10.2.1", 5004, ip.grandmaster)});
        r.flows.push_back({id++, false, st2110::FlowType::Audio,
                           st2110::example_audio_sdp(s_->out_channels, "", "239.10.2.2", 5004, ip.grandmaster,
                                                     ip.ptime_ms)});
    }
    return r;
}

long long MockCard::out_frame0_utc_ns() const {
    std::lock_guard<std::mutex> lk(s_->m);
    if (!s_->out_playing) return 0;
    return s_->utc_t0 + (s_->i0 - s_->k0) * 1'000'000'000LL * s_->mode.fps_den / s_->mode.fps_num;
}

long long MockCard::ticks() const {
    std::lock_guard<std::mutex> lk(s_->m);
    return s_->tick;
}

std::shared_ptr<MockCard> shared_mock(const MockOptions& opt) {
    static std::mutex m;
    static std::weak_ptr<MockCard> w;
    std::lock_guard<std::mutex> lk(m);
    auto p = w.lock();
    if (!p) {
        p = std::make_shared<MockCard>(opt);
        w = p;
    }
    return p;
}

}  // namespace valid::decklink
