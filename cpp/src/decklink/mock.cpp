#include "valid/decklink/mock.hpp"

#include "valid/transport.hpp"
#include "valid/utc.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <numeric>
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

    // Card clock. The mode is fixed by whichever direction starts first.
    bool clock_running = false;
    Mode mode;
    int rate = 48000;
    long long tick = 0;            // next tick to run
    Clock::time_point t0;
    std::thread clock;
    long long grid_n0 = 0;         // PTP grid frame of tick 0 (MockOptions::ptp)

    // Capture.
    bool in_active = false;
    Mode in_mode;
    int in_channels = 0;
    CaptureHandler* handler = nullptr;
    long long in_c0 = 0;           // first tick delivered to capture
    long long audio_from = -1;     // tick whose samples were held back (late_audio_every)
    bool in_format_reported = false;
    std::vector<std::uint8_t> last_frame;  // what the wire carried last
    bool have_last = false;
    std::vector<std::int32_t> in_audio;
    bool in_busy = false;          // handler running (stop() waits for it)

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
                const long long keep_from = S(c) - S(i0) - std::max(0L, opt.audio_skew_samples) - S(period());
                if (keep_from - audio_base > (long long)rate && out_channels > 0) {
                    const long long n = keep_from - audio_base;
                    audio.erase(audio.begin(), audio.begin() + n * out_channels);
                    audio_base = keep_from;
                }
            }

            if (in_active && handler && c >= in_c0) {
                CapturedFrame f;
                const bool mismatch = signal && (out_mode.width != in_mode.width || out_mode.height != in_mode.height ||
                                                 out_mode.fps_num != in_mode.fps_num || out_mode.fps_den != in_mode.fps_den);
                f.width = in_mode.width;
                f.height = in_mode.height;
                f.row_bytes = v210_row_bytes(in_mode.width);
                f.timescale = in_mode.fps_num;
                f.duration = in_mode.fps_den;
                f.time = (c - in_c0) * in_mode.fps_den;
                if (opt.ptp) {
                    f.has_rtp = true;
                    f.rtp90k = transport::rtp_at(grid_n0 + c, opt.ptp_offset_ns, in_mode.fps_num, in_mode.fps_den);
                }
                f.no_signal = !signal || cable_pulled || mismatch;
                if (f.no_signal || last_frame.size() < std::size_t(f.row_bytes) * f.height) {
                    last_frame.assign(std::size_t(f.row_bytes) * f.height, 0);
                    have_last = false;
                }
                f.v210 = last_frame.data();
                f.audio_channels = in_channels;
                f.sample_rate = rate;
                const long long a0 = audio_from >= 0 ? audio_from : c;
                f.audio_time = S(a0) - S(in_c0);
                f.audio_frames = long(S(c + 1) - S(a0));
                in_audio.resize(std::size_t(f.audio_frames) * in_channels);
                if (signal && !cable_pulled && !mismatch) {
                    read_audio(S(a0) - S(i0) - opt.audio_skew_samples, S(c + 1) - S(i0) - opt.audio_skew_samples,
                               in_channels, in_audio.data());
                } else {
                    std::fill(in_audio.begin(), in_audio.end(), 0);
                }
                f.audio = in_audio.data();
                audio_from = -1;
                if (opt.late_audio_every > 0 && (c - in_c0) % opt.late_audio_every == opt.late_audio_every - 1) {
                    audio_from = a0;  // as the SDK: no packet, and no packet time
                    f.audio = nullptr;
                    f.audio_frames = 0;
                    f.audio_time = 0;
                }
                CaptureHandler* h = handler;
                const bool report = mismatch && !in_format_reported;
                if (mismatch) in_format_reported = true;
                const Mode detected = out_mode;
                in_busy = true;
                lk.unlock();
                if (report) {
                    const Mode* known = match_mode(detected.width, detected.height, detected.fps_num, detected.fps_den,
                                                   detected.progressive);
                    h->on_format_change(known, detected.name);
                }
                h->on_frame(f);
                auto cb = completion;
                for (auto& [k, r] : done)
                    if (cb) cb(k, r, rtp_of(c));
                lk.lock();
                in_busy = false;
                cv.notify_all();
            } else if (!done.empty()) {
                auto cb = completion;
                const auto rtp = rtp_of(c);
                lk.unlock();
                for (auto& [k, r] : done)
                    if (cb) cb(k, r, rtp);
                lk.lock();
            }
            cv.notify_all();
        }
    }
};

namespace {

class MockInput final : public Input {
public:
    explicit MockInput(std::shared_ptr<MockCard::State> s) : s_(std::move(s)) {}
    ~MockInput() override { stop(); }

    void start(const Mode& mode, int channels, CaptureHandler& handler) override {
        std::lock_guard<std::mutex> lk(s_->m);
        if (s_->in_active) throw CardError("mock: capture already started");
        if (channels < 1 || channels > s_->opt.max_audio_channels)
            throw CardError("mock: " + std::to_string(channels) + " audio channels requested, card has " +
                            std::to_string(s_->opt.max_audio_channels));
        if (s_->clock_running && (s_->mode.fps_num != mode.fps_num || s_->mode.fps_den != mode.fps_den))
            throw CardError("mock: capture rate differs from the card clock (" + s_->mode.name + ")");
        s_->ensure_clock(mode);
        s_->in_mode = mode;
        s_->in_channels = channels;
        s_->handler = &handler;
        s_->in_c0 = s_->align_up(s_->tick + 1);
        s_->audio_from = -1;
        s_->in_format_reported = false;
        s_->in_active = true;
        s_->cv.notify_all();
    }

    void stop() override {
        std::unique_lock<std::mutex> lk(s_->m);
        if (!s_->in_active) return;
        s_->in_active = false;
        s_->cv.wait(lk, [&] { return !s_->in_busy; });
        s_->handler = nullptr;
        s_->cv.notify_all();
    }

private:
    std::shared_ptr<MockCard::State> s_;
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

std::unique_ptr<Input> MockCard::open_input() { return std::make_unique<MockInput>(s_); }
std::unique_ptr<Output> MockCard::open_output() { return std::make_unique<MockOutput>(s_); }

void MockCard::pull_cable(bool pulled) {
    std::lock_guard<std::mutex> lk(s_->m);
    s_->cable_pulled = pulled;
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
    const Mode md = s_->in_active ? s_->in_mode : s_->out_enabled ? s_->out_mode : find_mode("1080p59.94");
    long long id = 0;
    r.flows.push_back({id++, true, st2110::FlowType::Video,
                       st2110::example_video_sdp(md.width, md.height, md.fps_num, md.fps_den, "239.10.1.1", 5004,
                                                 ip.grandmaster)});
    if (!ip.audio_sdps.empty()) {
        for (const auto& sdp : ip.audio_sdps) r.flows.push_back({id++, true, st2110::FlowType::Audio, sdp});
    } else {
        const int ch = s_->in_active ? s_->in_channels : s_->opt.max_audio_channels;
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
