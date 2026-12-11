#include "valid/gen/loopback.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <stdexcept>

namespace valid::gen {

namespace {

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

// One built sequence. Only the rows the clock and crosshair touch change
// from frame to frame, so each phase stores just those rows; frames are
// assembled by patching them over the base.
struct LoopbackSource::Engine {
    explicit Engine(const GeneratorConfig& cfg) : gen(cfg) {}
    Generator gen;
    std::vector<std::uint8_t> base;                 // full frame, 8-bit
    struct Patch { int y0 = 0, y1 = 0; std::vector<std::uint8_t> rows; };
    std::vector<Patch> phases;                      // one per sequence frame
};

std::shared_ptr<LoopbackSource::Engine> LoopbackSource::build(const GeneratorConfig& cfg) {
    auto e = std::make_shared<Engine>(cfg);
    const Generator& g = e->gen;
    const int W = g.format().width, H = g.format().height, F = g.format().frames_per_cycle;

    e->base.resize(size_t(W) * H);
    for (size_t i = 0; i < e->base.size(); ++i) e->base[i] = full8(g.base().y[i]);

    // Rows touched by the ring (every phase) and by the crosshair (seven
    // phases around the epoch).
    const auto& clk = g.clock();
    const int ring_y0 = std::max(0, int(std::floor(clk.center_y() - clk.outer_radius() - 2)));
    const int ring_y1 = std::min(H, int(std::ceil(clk.center_y() + clk.outer_radius() + 2)));

    e->phases.resize(size_t(F));
    // Phases are independent and Generator::video_frame is const: render
    // them in parallel so a 1080p sequence builds in a few seconds.
    const unsigned n_threads = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
    std::vector<std::thread> pool;
    std::atomic<int> next{0};
    for (unsigned t = 0; t < n_threads; ++t)
        pool.emplace_back([&] {
            for (int p; (p = next.fetch_add(1)) < F;) {
                // Stream frame whose phase is p.
                const Frame f = g.video_frame(cfg.lead_in_frames + p);
                int y0 = ring_y0, y1 = ring_y1;
                if (auto cross = clk.crosshair(p)) {
                    y0 = std::min(y0, cross->y0);
                    y1 = std::max(y1, cross->y0 + cross->height);
                }
                auto& patch = e->phases[size_t(p)];
                patch.y0 = y0;
                patch.y1 = y1;
                patch.rows.resize(size_t(y1 - y0) * W);
                for (int y = y0; y < y1; ++y)
                    for (int x = 0; x < W; ++x)
                        patch.rows[size_t(y - y0) * W + x] = full8(f.Y(x, y));
            }
        });
    for (auto& t : pool) t.join();
    return e;
}

LoopbackSource::LoopbackSource(const GeneratorConfig& cfg, LoopbackOptions opt)
    : opt_(opt), requested_(cfg), on_air_(cfg) {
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
    worker_ = std::thread([this] { worker(); });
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
    set_offsets(global_ms, channel_ms, settings().audio.invert);
}

void LoopbackSource::set_offsets(double global_ms, const std::array<double, kChannels>& channel_ms,
                                 const std::array<bool, kChannels>& invert) {
    for (double v : channel_ms)
        if (!(std::abs(global_ms + v) <= 2000.0))
            throw std::invalid_argument("total channel offset must be within +/-2000 ms");
    GeneratorConfig c;
    {
        std::lock_guard<std::mutex> lk(m_);
        c = requested_;
    }
    c.audio.global_offset_ms = global_ms;
    c.audio.channel_offset_ms = channel_ms;
    c.audio.invert = invert;
    request(c);
}

void LoopbackSource::set_tones(const std::array<ToneRole, kChannels>& tones) {
    GeneratorConfig c;
    {
        std::lock_guard<std::mutex> lk(m_);
        c = requested_;
    }
    c.audio.tone = tones;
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
            e = build(cfg);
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

void LoopbackSource::paint(int phase) {
    const int W = fmt_.width;
    const auto& patch = active_->phases[size_t(phase)];
    // Restore rows the previous frame patched that this one does not.
    for (int y = dirty_y0_; y < dirty_y1_; ++y)
        if (y < patch.y0 || y >= patch.y1)
            std::memcpy(frame_.data() + size_t(y) * W, active_->base.data() + size_t(y) * W, size_t(W));
    std::memcpy(frame_.data() + size_t(patch.y0) * W, patch.rows.data(), patch.rows.size());
    dirty_y0_ = patch.y0;
    dirty_y1_ = patch.y1;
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

    // Settings change: swap at an epoch frame, announced as a discontinuity.
    if (active_->gen.phase_of(k_) == 0) {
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
            dirty_y0_ = dirty_y1_ = 0;
            u.kind = source::Unit::Kind::Discontinuity;
            u.t_s = static_cast<double>(k_) / fps;
            u.text = "generator settings changed";
            return u;
        }
    }

    const double t = static_cast<double>(k_) / fps;
    if (opt_.realtime) {
        if (wall_t0_ < 0) wall_t0_ = wall_now() - t;
        for (double wait; (wait = wall_t0_ + t - wall_now()) > 0;) {
            if (stopped()) { u.text = "stopped"; return u; }
            std::this_thread::sleep_for(std::chrono::duration<double>(std::min(wait, 0.05)));
        }
    }
    paint(active_->gen.phase_of(k_));
    ++k_;
    audio_pending_ = true;
    u.kind = source::Unit::Kind::Frame;
    u.t_s = t;
    u.frame = {frame_.data(), fmt_.width, fmt_.height, fmt_.width};
    return u;
}

}  // namespace valid::gen
