#include "valid/gen/loopback.hpp"
#include "valid/low_priority.hpp"
#include "valid/utc.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <stdexcept>

namespace valid::gen {

namespace {

// Lag behind real time beyond which pacing re-anchors to now.
constexpr double kMaxLagS = 0.5;
constexpr std::int64_t kUtcSlackNs = 200'000;   // re-anchor the QR's T past this

double wall_now() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// Narrow-range 10-bit luma to the full-range 8-bit luma every source hands
// the reader (FileSource gets the same from ffmpeg's tv->pc scale).
std::uint8_t full8(std::uint16_t y10) {
    const long v = std::lround((double(y10) - 64.0) * 255.0 / 876.0);
    return std::uint8_t(std::clamp<long>(v, 0, 255));
}

}  // namespace

// One built sequence. Only the box the clock and crosshair touch changes
// from frame to frame, so each frame of the repeat (three turns with the
// BLITS ring map) stores just that box; frames are assembled by patching
// it over the base.
struct LoopbackSource::Engine {
    explicit Engine(const GeneratorConfig& cfg) : gen(cfg) {}
    Generator gen;
    std::vector<std::uint8_t> base;                 // full frame, 8-bit
    // Box [x0, x1) x [y0, y1), row-major; chroma patches hold Cb rows then
    // Cr rows of the box in 4:2:0 units.
    struct Patch { int x0 = 0, x1 = 0, y0 = 0, y1 = 0; std::vector<std::uint8_t> rows; };
    // Shared with the next build when its clock and the base under every
    // box are the same (an offset or tone change): rendering them is most
    // of a build (1.5 s at 720p, 4 s at 1080p on 4 cores).
    std::shared_ptr<const std::vector<Patch>> phases;  // one per ring_phase_of()
    // Preview colour (display only): the base's chroma at 4:2:0, Cb plane
    // then Cr plane. A phase whose box changes no chroma keeps an empty
    // chroma patch.
    int cw = 0, ch = 0;
    std::vector<std::uint8_t> base_c;
    std::shared_ptr<const std::vector<Patch>> phases_c;
};

namespace {

// Chroma box [cx0, cx1) x [cy0, cy1) of a 4:2:2 frame at 4:2:0: Cb rows
// then Cr rows.
void chroma420(const Frame& f, int cx0, int cx1, int cy0, int cy1, std::vector<std::uint8_t>& out) {
    const int w = cx1 - cx0, n = cy1 - cy0;
    out.resize(2 * size_t(n) * w);
    for (int cy = cy0; cy < cy1; ++cy) {
        const int y0 = 2 * cy, y1 = std::min(2 * cy + 1, f.height - 1);
        std::uint8_t* b = out.data() + size_t(cy - cy0) * w;
        std::uint8_t* r = b + size_t(n) * w;
        for (int cx = cx0; cx < cx1; ++cx) {
            b[cx - cx0] = full8_from_c10_pair(unsigned(f.Cb(cx, y0)) + f.Cb(cx, y1));
            r[cx - cx0] = full8_from_c10_pair(unsigned(f.Cr(cx, y0)) + f.Cr(cx, y1));
        }
    }
}

}  // namespace

// prev's patches fit e unchanged: same clock, same epoch alignment, and
// the same base (luma and preview chroma) under every patch box.
static bool same_patches(const LoopbackSource::Engine& prev, const LoopbackSource::Engine& e) {
    const auto& a = prev.gen.config();
    const auto& b = e.gen.config();
    if (!(a.format == b.format) || !(a.clock == b.clock) || a.lead_in_frames != b.lead_in_frames) return false;
    if (prev.base.size() != e.base.size() || prev.base_c.size() != e.base_c.size()) return false;
    const int W = b.format.width;
    for (const auto* set : {prev.phases.get(), prev.phases_c.get()}) {
        const bool chroma = set == prev.phases_c.get();
        // Boxes repeat (the ring box, the crosshair boxes): check each once.
        std::vector<std::array<int, 4>> seen;
        for (const auto& p : *set) {
            if (p.rows.empty()) continue;
            const std::array<int, 4> box{p.x0, p.x1, p.y0, p.y1};
            if (std::find(seen.begin(), seen.end(), box) != seen.end()) continue;
            seen.push_back(box);
            const int w = p.x1 - p.x0;
            if (!chroma) {
                for (int y = p.y0; y < p.y1; ++y)
                    if (std::memcmp(prev.base.data() + size_t(y) * W + p.x0, e.base.data() + size_t(y) * W + p.x0, size_t(w)))
                        return false;
            } else {
                for (std::size_t o : {std::size_t(0), std::size_t(e.ch) * e.cw})
                    for (int y = p.y0; y < p.y1; ++y)
                        if (std::memcmp(prev.base_c.data() + o + size_t(y) * e.cw + p.x0,
                                        e.base_c.data() + o + size_t(y) * e.cw + p.x0, size_t(w)))
                            return false;
            }
        }
    }
    return true;
}

std::shared_ptr<LoopbackSource::Engine> LoopbackSource::build(const GeneratorConfig& cfg,
                                                             const std::shared_ptr<const Engine>& prev) {
    auto e = std::make_shared<Engine>(cfg);
    const Generator& g = e->gen;
    const int W = g.format().width, H = g.format().height;

    const int S = g.frames_per_sequence();
    e->base.resize(size_t(W) * H);
    for (size_t i = 0; i < e->base.size(); ++i) e->base[i] = full8(g.base().y[i]);
    e->cw = W / 2;
    e->ch = (H + 1) / 2;
    chroma420(g.base(), 0, e->cw, 0, e->ch, e->base_c);
    if (prev && same_patches(*prev, *e)) {
        e->phases = prev->phases;
        e->phases_c = prev->phases_c;
        return e;
    }
    auto phases = std::make_shared<std::vector<Engine::Patch>>(size_t(S));
    auto phases_c = std::make_shared<std::vector<Engine::Patch>>(size_t(S));

    // The box the circle touches (the ring's, the same every phase; the
    // bouncing ball's, which moves), widened by the crosshair's (seven
    // phases around each epoch).
    const auto& clk = g.clock();

    // Phases are independent and Generator::video_frame is const: render
    // them in parallel so a 1080p sequence builds in a few seconds.
    // A change while on air is in no hurry: it must not take the machine
    // from the analysis.
    const unsigned n_threads = std::clamp(std::thread::hardware_concurrency(), 1u, prev ? kLiveBuildThreads : 8u);
    std::vector<std::thread> pool;
    std::atomic<int> next{0};
    for (unsigned t = 0; t < n_threads; ++t)
        pool.emplace_back([&] {
            if (prev) this_thread_can_wait();
            for (int p; (p = next.fetch_add(1)) < S;) {
                // Stream frame whose ring phase is p.
                const Frame f = g.video_frame(cfg.lead_in_frames + p);
                const auto cb = clk.box(g.phase_of(cfg.lead_in_frames + p));
                const bool any = cb.x1 > cb.x0 && cb.y1 > cb.y0;
                int x0 = any ? cb.x0 : W, x1 = any ? cb.x1 : 0, y0 = any ? cb.y0 : H, y1 = any ? cb.y1 : 0;
                if (auto cross = clk.crosshair(g.phase_of(cfg.lead_in_frames + p))) {
                    x0 = std::min(x0, std::max(0, cross->x0) & ~1);
                    x1 = std::max(x1, std::min(W, (cross->x0 + cross->width + 1) & ~1));
                    y0 = std::min(y0, std::max(0, cross->y0));
                    y1 = std::max(y1, std::min(H, cross->y0 + cross->height));
                }
                if (x1 <= x0 || y1 <= y0) x0 = x1 = y0 = y1 = 0;  // nothing drawn this phase
                auto& patch = (*phases)[size_t(p)];
                patch = {x0, x1, y0, y1, {}};
                const int w = x1 - x0;
                patch.rows.resize(size_t(y1 - y0) * w);
                for (int y = y0; y < y1; ++y)
                    for (int x = x0; x < x1; ++x)
                        patch.rows[size_t(y - y0) * w + (x - x0)] = full8(f.Y(x, y));
                // Chroma: kept only where it differs from the base's.
                const int cx0 = x0 / 2, cx1 = std::min(e->cw, (x1 + 1) / 2);
                const int cy0 = y0 / 2, cy1 = std::min(e->ch, (y1 + 1) / 2);
                const int cwb = cx1 - cx0, nrow = cy1 - cy0;
                std::vector<std::uint8_t> c;
                chroma420(f, cx0, cx1, cy0, cy1, c);
                bool same = true;
                for (int cy = cy0; cy < cy1 && same; ++cy)
                    for (size_t o : {size_t(0), size_t(e->ch) * e->cw})
                        same = same && std::memcmp(c.data() + (o ? size_t(nrow) * cwb : 0) + size_t(cy - cy0) * cwb,
                                                   e->base_c.data() + o + size_t(cy) * e->cw + cx0, size_t(cwb)) == 0;
                if (!same) (*phases_c)[size_t(p)] = {cx0, cx1, cy0, cy1, std::move(c)};
            }
        });
    for (auto& t : pool) t.join();
    e->phases = std::move(phases);
    e->phases_c = std::move(phases_c);
    return e;
}

LoopbackSource::LoopbackSource(const GeneratorConfig& cfg, LoopbackOptions opt)
    : opt_(opt), requested_(cfg), on_air_(cfg) {
    if (cfg.format.interlaced)
        throw std::invalid_argument(cfg.format.name + " needs a DeckLink card: the in-app loopback is progressive only");
    active_ = build(cfg);
    const auto& f = active_->gen.format();
    fmt_.width = f.width;
    fmt_.height = f.height;
    fmt_.fps_num = f.fps_num;
    fmt_.fps_den = f.fps_den;
    fmt_.progressive = true;
    fmt_.sample_rate = cfg.audio.sample_rate;
    fmt_.audio_channels = kChannels;
    format_name_ = f.name;
    on_air_warnings_ = active_->gen.warnings();
    frame_ = active_->base;
    chroma_ = active_->base_c;
    last_built_ = active_;
    if (!opt_.utc_now) opt_.utc_now = utc::system_ns;
    if (!opt_.utc_quality) opt_.utc_quality = [] { return utc::Quality{}; };
    qr_ = std::make_unique<QrBeacon>(active_->gen.format(), cfg.lead_in_frames);
    utc_frame0_ = opt_.utc_now();
    const auto qb = qr_->box();
    qr_box_ = {qb.x0, qb.x0 + qb.size, qb.y0, qb.y0 + qb.size};
    worker_ = std::thread([this] {
        this_thread_can_wait();
        worker();
    });
}

LoopbackSource::~LoopbackSource() {
    {
        std::lock_guard<std::mutex> lk(m_);
        quit_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

std::string LoopbackSource::describe() const {
    // Deliberately says nothing about offsets: describe() is logged and
    // shown, and the reader's output must stand on the signal alone.
    return "internal generator loopback, " + format_name_;
}

void LoopbackSource::request(const GeneratorConfig& cfg) {
    {
        std::lock_guard<std::mutex> lk(m_);
        requested_ = cfg;
        ++requested_version_;
    }
    cv_.notify_all();
}

void LoopbackSource::set_offsets(double global_ms, const std::array<double, kChannels>& channel_ms) {
    // Keep the requested inversion, not the one on air: a change still
    // queued would be lost otherwise.
    std::array<bool, kChannels> invert;
    {
        std::lock_guard<std::mutex> lk(m_);
        invert = requested_.audio.invert;
    }
    set_offsets(global_ms, channel_ms, invert);
}

void LoopbackSource::set_offsets(double global_ms, const std::array<double, kChannels>& channel_ms,
                                 const std::array<bool, kChannels>& invert) {
    // Keep the requested carrier shift, as above for the inversion.
    std::array<double, kChannels> shift;
    {
        std::lock_guard<std::mutex> lk(m_);
        shift = requested_.audio.carrier_shift_samples;
    }
    set_offsets(global_ms, channel_ms, invert, shift);
}

void LoopbackSource::set_offsets(double global_ms, const std::array<double, kChannels>& channel_ms,
                                 const std::array<bool, kChannels>& invert,
                                 const std::array<double, kChannels>& carrier_shift_samples) {
    for (double v : channel_ms)
        if (!(std::abs(global_ms + v) <= 6000.0))
            throw std::invalid_argument("total channel offset must be within +/-6000 ms");
    for (double v : carrier_shift_samples)
        if (!(std::abs(v) <= 20.0)) throw std::invalid_argument("carrier phase shift must be within +/-20 samples");
    GeneratorConfig c;
    {
        std::lock_guard<std::mutex> lk(m_);
        if (held_) throw std::runtime_error("the VALID system is still booting (measuring its path bias); try again in a few seconds");
        c = requested_;
    }
    c.audio.global_offset_ms = global_ms;
    c.audio.channel_offset_ms = channel_ms;
    c.audio.invert = invert;
    c.audio.carrier_shift_samples = carrier_shift_samples;
    request(c);
}

void LoopbackSource::set_tones(const std::array<ToneRole, kChannels>& tones) {
    GeneratorConfig c;
    {
        std::lock_guard<std::mutex> lk(m_);
        if (held_) throw std::runtime_error("the VALID system is still booting (measuring its path bias); try again in a few seconds");
        c = requested_;
    }
    c.audio.tone = tones;
    request(c);
}

void LoopbackSource::set_voice(const VoiceConfig& voice) {
    validate(voice);
    GeneratorConfig c;
    {
        std::lock_guard<std::mutex> lk(m_);
        if (held_) throw std::runtime_error("the VALID system is still booting (measuring its path bias); try again in a few seconds");
        c = requested_;
    }
    c.audio.voice = voice;
    request(c);
}

void LoopbackSource::set_show_qr(bool show) {
    GeneratorConfig c;
    {
        std::lock_guard<std::mutex> lk(m_);
        c = requested_;
    }
    c.show_qr = show;
    request(c);
}

void LoopbackSource::set_picture(CircleMode circle, bool edge_markers) {
    GeneratorConfig c;
    {
        std::lock_guard<std::mutex> lk(m_);
        c = requested_;
    }
    c.clock.circle = circle;
    c.edge_markers = edge_markers;
    request(c);
}

void LoopbackSource::set_text(const std::string& font_path, const std::vector<TextLine>& lines,
                              bool default_idents) {
    GeneratorConfig c;
    {
        std::lock_guard<std::mutex> lk(m_);
        c = requested_;
    }
    c.font_path = font_path;
    c.text = lines;
    c.default_idents = default_idents;
    request(c);
}

void LoopbackSource::begin_hold() {
    GeneratorConfig c;
    {
        std::lock_guard<std::mutex> lk(m_);
        if (held_) return;
        held_ = true;
        held_audio_ = requested_.audio;
        c = requested_;
    }
    c.audio.global_offset_ms = 0;
    c.audio.channel_offset_ms = {};
    c.audio.invert = {};
    c.audio.carrier_shift_samples = {};
    c.audio.voice.enabled = false;  // self-calibration needs unbroken tone
    if (c.audio.global_offset_ms != held_audio_.global_offset_ms || c.audio.channel_offset_ms != held_audio_.channel_offset_ms ||
        c.audio.invert != held_audio_.invert || c.audio.carrier_shift_samples != held_audio_.carrier_shift_samples ||
        held_audio_.voice.enabled)
        request(c);
}

void LoopbackSource::end_hold() {
    GeneratorConfig c;
    {
        std::lock_guard<std::mutex> lk(m_);
        if (!held_) return;
        held_ = false;
        c = requested_;
    }
    const bool restore = c.audio.global_offset_ms != held_audio_.global_offset_ms ||
                         c.audio.channel_offset_ms != held_audio_.channel_offset_ms ||
                         c.audio.invert != held_audio_.invert ||
                         c.audio.carrier_shift_samples != held_audio_.carrier_shift_samples ||
                         c.audio.voice != held_audio_.voice;
    c.audio.global_offset_ms = held_audio_.global_offset_ms;
    c.audio.voice = held_audio_.voice;
    c.audio.channel_offset_ms = held_audio_.channel_offset_ms;
    c.audio.invert = held_audio_.invert;
    c.audio.carrier_shift_samples = held_audio_.carrier_shift_samples;
    if (restore) request(c);
}

bool LoopbackSource::held() const {
    std::lock_guard<std::mutex> lk(m_);
    return held_;
}

void LoopbackSource::worker() {
    std::unique_lock<std::mutex> lk(m_);
    for (;;) {
        cv_.wait(lk, [&] { return quit_ || requested_version_ != built_version_; });
        if (quit_) return;
        const auto version = requested_version_;
        const GeneratorConfig cfg = requested_;
        lk.unlock();
        std::shared_ptr<Engine> e;
        std::string err;
        try {
            e = build(cfg, last_built_);
            if (last_built_ && e->phases == last_built_->phases) ++reused_builds_;
            last_built_ = e;
        } catch (const std::exception& ex) {
            err = ex.what();
        }
        lk.lock();
        built_version_ = version;
        if (version != requested_version_) continue;  // superseded while building
        if (e) {
            pending_ = std::move(e);
            last_error_.clear();
        } else {
            last_error_ = err;
            requested_ = on_air_;  // a rejected change leaves the air untouched
        }
    }
}

GeneratorConfig LoopbackSource::settings() const {
    std::lock_guard<std::mutex> lk(m_);
    return on_air_;
}

bool LoopbackSource::change_pending() const {
    std::lock_guard<std::mutex> lk(m_);
    return pending_ != nullptr || requested_version_ != built_version_;
}

std::string LoopbackSource::last_error() const {
    std::lock_guard<std::mutex> lk(m_);
    return last_error_;
}

std::vector<std::string> LoopbackSource::warnings() const {
    std::lock_guard<std::mutex> lk(m_);
    return on_air_warnings_;
}

namespace {

// Copy box `from` (row-major, its own width) into a plane of width W.
void put_box(std::uint8_t* plane, int W, const LoopbackSource::Box& b, const std::uint8_t* from) {
    const int w = b.x1 - b.x0;
    for (int y = b.y0; y < b.y1; ++y)
        std::memcpy(plane + size_t(y) * W + b.x0, from + size_t(y - b.y0) * w, size_t(w));
}

// Restore box `b` of a plane of width W from the same box of `base`.
void restore_box(std::uint8_t* plane, const std::uint8_t* base, int W, const LoopbackSource::Box& b) {
    for (int y = b.y0; y < b.y1; ++y)
        std::memcpy(plane + size_t(y) * W + b.x0, base + size_t(y) * W + b.x0, size_t(b.x1 - b.x0));
}

}  // namespace

void LoopbackSource::paint(int phase) {
    const int W = fmt_.width;
    const auto& patch = (*active_->phases)[size_t(phase)];
    // Restore what the previous frame patched, then patch this one.
    restore_box(frame_.data(), active_->base.data(), W, dirty_);
    const Box pb{patch.x0, patch.x1, patch.y0, patch.y1};
    put_box(frame_.data(), W, pb, patch.rows.data());
    dirty_ = pb;

    // Preview chroma, the same way.
    const auto& pc = (*active_->phases_c)[size_t(phase)];
    const int cw = active_->cw, ch = active_->ch;
    const size_t plane = size_t(cw) * ch;
    for (size_t o : {size_t(0), plane})
        restore_box(chroma_.data() + o, active_->base_c.data() + o, cw, cdirty_);
    cdirty_ = {};
    if (!pc.rows.empty()) {
        const Box cb{pc.x0, pc.x1, pc.y0, pc.y1};
        const size_t n = size_t(pc.y1 - pc.y0) * (pc.x1 - pc.x0);
        put_box(chroma_.data(), cw, cb, pc.rows.data());
        put_box(chroma_.data() + plane, cw, cb, pc.rows.data() + n);
        cdirty_ = cb;
    }
}

source::Unit LoopbackSource::next() {
    source::Unit u;
    if (stopped()) { u.text = "stopped"; return u; }
    const double fps = fmt_.fps();
    const double fs = fmt_.sample_rate;

    if (audio_pending_) {
        audio_pending_ = false;
        // Samples belonging to frame k-1: [floor((k-1) fs/fps), floor(k fs/fps)).
        const long long s0 = active_->gen.samples_before_frame(k_ - 1);
        const long long s1 = active_->gen.samples_before_frame(k_);
        const auto n = static_cast<std::size_t>(s1 - s0);
        audio_s32_.resize(n * kChannels);
        audio_.resize(n * kChannels);
        active_->gen.audio_s32(s0, static_cast<int64_t>(n), audio_s32_.data());
        // 24-bit left-justified in int32 -> [-1, 1), as ffmpeg decodes s24.
        for (std::size_t i = 0; i < audio_.size(); ++i) audio_[i] = audio_s32_[i] / 2147483648.0;
        u.kind = source::Unit::Kind::Audio;
        u.t_s = static_cast<double>(s0) / fs;
        u.audio = std::span<const double>(audio_.data(), audio_.size());
        u.channels = kChannels;
        return u;
    }

    if (opt_.max_frames > 0 && k_ >= opt_.max_frames) { u.text = "end of generator run"; return u; }

    // Settings change: swap at swap_phase(), clear of the gaps. Not announced to the reader:
    // a change on a real wire is not either, so the reader must find the
    // step from the signal (its step reset), as it would live.
    if (active_->gen.phase_of(k_) == active_->gen.swap_phase()) {
        std::shared_ptr<Engine> e;
        {
            std::lock_guard<std::mutex> lk(m_);
            if (pending_) {
                e = std::move(pending_);
                on_air_ = e->gen.config();
                on_air_warnings_ = e->gen.warnings();
            }
        }
        if (e) {
            if (e->gen.format().width != fmt_.width || e->gen.format().height != fmt_.height ||
                e->gen.format().fps_num != fmt_.fps_num || e->gen.format().fps_den != fmt_.fps_den)
                throw source::SourceError("generator format cannot change while running");
            active_ = std::move(e);
            frame_ = active_->base;
            chroma_ = active_->base_c;
            dirty_ = cdirty_ = {};
        }
    }

    const double t = static_cast<double>(k_) / fps;
    if (opt_.realtime) {
        // Far behind the wall clock (the computer slept, the process was
        // paused): pick up from now instead of racing through the backlog,
        // which played the preview at ~3x until it caught up (Jack, Dec 13).
        if (wall_t0_ < 0 || wall_now() - (wall_t0_ + t) > kMaxLagS) {
            wall_t0_ = wall_now() - t;
            // Frame k goes out at wall_t0_ + k / fps: frame 0's UTC.
            utc_frame0_ = opt_.utc_now() - static_cast<std::int64_t>(std::llround(t * 1e9));
            utc_sent_.reset();
        }
        for (double wait; (wait = wall_t0_ + t - wall_now()) > 0;) {
            if (stopped()) { u.text = "stopped"; return u; }
            std::this_thread::sleep_for(std::chrono::duration<double>(std::min(wait, 0.05)));
        }
        // Frame k leaves now, on the process clock. Pacing runs on the
        // steady clock, so when the UTC clock steps (a new NTP server) or
        // slews (the OS's own time sync), frame 0's UTC follows: the
        // earliest send time over 10 s (wake-up delay is never negative;
        // the same window as the reader's input timeline, so after a clock
        // step both sides move together), moved only past kUtcSlackNs. The
        // beacon holds each event's T, so a move never redraws the code
        // mid-slot (audit 4, F1).
        utc_sent_.observe(t, opt_.utc_now());
        if (const auto f0 = utc_sent_.to_utc(0); f0 && std::llabs(*f0 - utc_frame0_) > kUtcSlackNs) utc_frame0_ = *f0;
    }
    paint(active_->gen.ring_phase_of(k_));
    if (active_->gen.config().show_qr) {
        if (t - synced_checked_ >= 1.0) {
            utc_status_ = qr_clock_status(opt_.utc_quality());
            synced_checked_ = t;
        }
        const auto& sym = qr_->symbol(k_, utc_frame0_, utc_status_);
        qr_->draw_luma8(frame_.data(), fmt_.width, sym);
        if (want_color())
            qr_->draw_chroma420_neutral(chroma_.data(), chroma_.data() + size_t(active_->cw) * active_->ch, active_->cw);
    } else if (qr_shown_) {
        restore_box(frame_.data(), active_->base.data(), fmt_.width, qr_box_);
    }
    qr_shown_ = active_->gen.config().show_qr;
    ++k_;
    audio_pending_ = true;
    u.kind = source::Unit::Kind::Frame;
    u.t_s = t;
    u.frame = {frame_.data(), fmt_.width, fmt_.height, fmt_.width};
    if (want_color()) {
        u.frame.cb = chroma_.data();
        u.frame.cr = chroma_.data() + size_t(active_->cw) * active_->ch;
        u.frame.chroma_width = active_->cw;
        u.frame.chroma_height = active_->ch;
        u.frame.chroma_stride = active_->cw;
    }
    return u;
}

}  // namespace valid::gen
