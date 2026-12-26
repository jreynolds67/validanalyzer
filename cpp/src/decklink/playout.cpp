#include "valid/decklink/playout.hpp"

#include "valid/decklink/v210.hpp"
#include "valid/low_priority.hpp"
#include "valid/utc.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace valid::decklink {

namespace {
constexpr int kMaxRefused = 10;   // pictures in a row the card may refuse
constexpr std::chrono::seconds kReopenFirst{1}, kReopenMost{30};
// Between tries to switch a refused stream on.
constexpr std::chrono::seconds kSwitchOnEvery{5};
}  // namespace

struct GeneratorOutput::Program {
    explicit Program(const gen::GeneratorConfig& cfg) : gen(cfg) {}
    gen::Generator gen;
    long row_bytes = 0;
    std::vector<std::uint8_t> base;  // background + idents, whole frame
    struct Patch {
        int y0 = 0, y1 = 0, g0 = 0, g1 = 0;  // rows, six-pixel groups
        std::vector<std::uint8_t> bytes;     // (y1 - y0) rows of (g1 - g0) * 16 bytes
    };
    // Shared with the next build when its clock and the base under every box
    // are the same (an offset or tone change): rendering them is most of a
    // build.
    std::shared_ptr<const std::vector<Patch>> phases;
};

// prev's patches fit p unchanged: same clock, same epoch alignment, and the
// same base under every patch.
static bool same_patches(const GeneratorOutput::Program& prev, const GeneratorOutput::Program& p) {
    const auto& a = prev.gen.config();
    const auto& b = p.gen.config();
    if (!(a.format == b.format) || !(a.clock == b.clock) || a.lead_in_frames != b.lead_in_frames) return false;
    if (prev.row_bytes != p.row_bytes || prev.base.size() != p.base.size()) return false;
    std::vector<std::array<int, 4>> seen;   // boxes repeat: check each once
    for (const auto& ph : *prev.phases) {
        const std::array<int, 4> box{ph.y0, ph.y1, ph.g0, ph.g1};
        if (std::find(seen.begin(), seen.end(), box) != seen.end()) continue;
        seen.push_back(box);
        for (int y = ph.y0; y < ph.y1; ++y) {
            const std::size_t at = std::size_t(p.row_bytes) * y + std::size_t(ph.g0) * 16;
            if (std::memcmp(prev.base.data() + at, p.base.data() + at, std::size_t(ph.g1 - ph.g0) * 16)) return false;
        }
    }
    return true;
}

std::shared_ptr<GeneratorOutput::Program> GeneratorOutput::build(const gen::GeneratorConfig& cfg,
                                                                 const std::shared_ptr<const Program>& prev) {
    auto p = std::make_shared<Program>(cfg);
    const gen::Generator& g = p->gen;
    const int W = g.format().width, H = g.format().height, F = g.frames_per_sequence();
    p->row_bytes = v210_row_bytes(W);
    const int groups = int(p->row_bytes / 16);
    p->base.resize(std::size_t(p->row_bytes) * H);
    pack_rows(g.base(), 0, H, p->base.data(), p->row_bytes);

    // One patch per frame of the repeat (three turns with the BLITS ring
    // map): what the clock and the crosshair cover in it.
    if (prev && same_patches(*prev, *p)) {
        p->phases = prev->phases;
        return p;
    }
    auto phases = std::make_shared<std::vector<Program::Patch>>(std::size_t(F));
    // A change while on air is in no hurry: it must not take the machine
    // from the analysis or from the output itself.
    const unsigned n_threads = std::clamp(std::thread::hardware_concurrency(), 1u, prev ? gen::kLiveBuildThreads : 8u);
    std::vector<std::thread> pool;
    std::atomic<int> next{0};
    for (unsigned t = 0; t < n_threads; ++t)
        pool.emplace_back([&] {
            if (prev) this_thread_can_wait();
            for (int ph; (ph = next.fetch_add(1)) < F;) {
                const gen::Frame f = g.video_frame(cfg.lead_in_frames + ph);
                auto& patch = (*phases)[std::size_t(ph)];
                const auto box = g.moving_box(cfg.lead_in_frames + ph);
                const int y0 = box.y0, y1 = box.y1;
                patch.y0 = y0;
                patch.y1 = y1;
                patch.g0 = box.x0 / 6;
                patch.g1 = std::min(groups, (box.x1 + 5) / 6);
                const long pb = long(patch.g1 - patch.g0) * 16;
                patch.bytes.resize(std::size_t(pb) * (y1 - y0));
                pack_region(f, y0, y1, patch.g0, patch.g1, patch.bytes.data(), pb, y0, patch.g0);
            }
        });
    for (auto& t : pool) t.join();
    p->phases = std::move(phases);
    return p;
}

bool GeneratorOutput::share_pictures(const Program& a, const Program& b) { return a.phases == b.phases; }

void GeneratorOutput::frame_bytes(Program& p, std::int64_t k, std::vector<std::uint8_t>& out) {
    out = p.base;
    const auto& patch = (*p.phases)[std::size_t(p.gen.ring_phase_of(k))];
    const long pb = long(patch.g1 - patch.g0) * 16;
    for (int y = patch.y0; y < patch.y1; ++y)
        std::memcpy(out.data() + std::size_t(p.row_bytes) * y + std::size_t(patch.g0) * 16,
                    patch.bytes.data() + std::size_t(pb) * (y - patch.y0), std::size_t(pb));
}

GeneratorOutput::GeneratorOutput(const gen::GeneratorConfig& cfg, PlayoutOptions opt)
    : opt_(std::move(opt)), requested_(cfg), on_air_(cfg) {
    mode_ = find_mode(cfg.format.name);
    card_ = opt_.card ? opt_.card : open_card(opt_.device);
    dev_ = card_->info();
    if (!dev_.can_playout) throw CardError(dev_.describe() + " cannot play out");
    if (dev_.max_audio_channels && dev_.max_audio_channels < gen::kChannels)
        throw CardError(dev_.describe() + " plays at most " + std::to_string(dev_.max_audio_channels) +
                        " audio channels; the generator needs " + std::to_string(gen::kChannels));
    if (cfg.audio.sample_rate != 48000) throw std::invalid_argument("DeckLink playout is 48 kHz only");
    active_ = build(cfg);
    last_built_ = active_;
    on_air_warnings_ = active_->gen.warnings();
    frame_ = active_->base;
    out_ = open();
    // By time, not frames: the card holds one second of sound, which 60 frames
    // are more than, and 30 too at 1080i59.94, 1080i50 and the slow p rates.
    const int most = int(kMaxPrerollS * mode_.fps());
    opt_.preroll_frames = std::max({1, std::min(opt_.preroll_frames, most), out_->min_preroll()});
    if (!opt_.utc_now) opt_.utc_now = utc::system_ns;
    if (!opt_.utc_quality) opt_.utc_quality = [] { return utc::Quality{}; };
    qr_ = std::make_unique<gen::QrBeacon>(cfg.format, cfg.lead_in_frames);
    {
        const auto b = qr_->box();
        qr_y0_ = b.y0;
        qr_y1_ = std::min(cfg.format.height, b.y0 + b.size);
        qr_g0_ = b.x0 / 6;
        qr_g1_ = std::min(int(active_->row_bytes / 16), (b.x0 + b.size + 5) / 6);
    }
    play(*out_);
    worker_ = std::thread([this] {
        this_thread_can_wait();
        worker();
    });
    feeder_ = std::thread([this] { feeder(); });
}

std::unique_ptr<Output> GeneratorOutput::open() {
    std::unique_ptr<Output> out = card_->open_output();
    out->on_completion([this](std::int64_t k, Completion c, std::optional<std::uint32_t> rtp) {
        if (rtp && k >= 0) note_rtp(k, *rtp);
        if (k >= 0 && (c == Completion::Displayed || c == Completion::Late)) note_done(k);
        {
            std::lock_guard<std::mutex> lk(m_);
            switch (c) {
                case Completion::Displayed: ++stats_.displayed; break;
                case Completion::Late: ++stats_.late; break;
                case Completion::Dropped: ++stats_.dropped; break;
                case Completion::Flushed: break;
            }
        }
        cv_.notify_all();
    });
    out->set_send_mode(opt_.send);
    out->enable(mode_, gen::kChannels);
    switch_on(*out);
    return out;
}

void GeneratorOutput::switch_on(Output& out) {
    const bool on = out.switch_on();
    if (on) switch_on_at_.reset();
    else switch_on_at_ = std::chrono::steady_clock::now() + kSwitchOnEvery;
    std::lock_guard<std::mutex> lk(m_);
    stats_.stream_off = !on;
}

void GeneratorOutput::play(Output& out) {
    // Frame 0 leaves when playback starts. The pre-roll (under a second of
    // codes) is stamped from just before it is queued, the rest from start.
    utc_frame0_ = opt_.utc_now();
    // Pre-roll, then start on the card clock (spec 15.3).
    for (int i = 0; i < opt_.preroll_frames; ++i) schedule(next_k_++);
    utc_frame0_ = opt_.utc_now();
    start_frame0_.store(utc_frame0_);
    out.start(0);
    playing_ = true;
}

GeneratorOutput::~GeneratorOutput() {
    {
        std::lock_guard<std::mutex> lk(m_);
        quit_ = true;
    }
    cv_.notify_all();
    if (feeder_.joinable()) feeder_.join();
    if (worker_.joinable()) worker_.join();
    if (out_) {
        out_->stop();
        out_->on_completion(nullptr);
    }
}

std::string GeneratorOutput::describe() const {
    return std::string(dev_.id == "mock" ? "mock card " : "DeckLink ") + dev_.describe() + ", " + mode_.name +
           ", 16 ch";
}

void GeneratorOutput::schedule(std::int64_t k) {
    gen::Generator& g = active_->gen;
    // Swap in a pending change at swap_phase(), clear of the audio gaps. Formats cannot change: the
    // card's output mode is fixed while playing.
    if (g.phase_of(k) == g.swap_phase()) {
        std::shared_ptr<Program> e;
        {
            std::lock_guard<std::mutex> lk(m_);
            if (pending_) {
                e = std::move(pending_);
                on_air_ = e->gen.config();
                on_air_warnings_ = e->gen.warnings();
            }
        }
        if (e) {
            active_ = std::move(e);
            frame_ = active_->base;
            dirty_y0_ = dirty_y1_ = 0;
            qr_canvas_ = gen::Frame{};
            qr_last_ = nullptr;
        }
    }
    gen::Generator& gg = active_->gen;
    // Audio first, so a lockstep card never waits on a frame's samples.
    const std::int64_t s0 = gg.samples_before_frame(k), s1 = gg.samples_before_frame(k + 1);
    audio_.resize(std::size_t(s1 - s0) * gen::kChannels);
    gg.audio_s32(s0, s1 - s0, audio_.data());
    out_->schedule_audio(audio_.data(), long(s1 - s0), s0);

    const long rb = active_->row_bytes;
    const auto& patch = (*active_->phases)[std::size_t(gg.ring_phase_of(k))];
    // Restore what the previous patch changed outside this one, then patch.
    for (int y = dirty_y0_; y < dirty_y1_; ++y) {
        const std::size_t at = std::size_t(rb) * y + std::size_t(dirty_g0_) * 16;
        std::memcpy(frame_.data() + at, active_->base.data() + at, std::size_t(dirty_g1_ - dirty_g0_) * 16);
    }
    const long pb = long(patch.g1 - patch.g0) * 16;
    for (int y = patch.y0; y < patch.y1; ++y)
        std::memcpy(frame_.data() + std::size_t(rb) * y + std::size_t(patch.g0) * 16,
                    patch.bytes.data() + std::size_t(pb) * (y - patch.y0), std::size_t(pb));
    dirty_y0_ = patch.y0;
    dirty_y1_ = patch.y1;
    dirty_g0_ = patch.g0;
    dirty_g1_ = patch.g1;
    draw_qr(k);
    bool taken = true;
    try {
        out_->schedule_frame(frame_.data(), rb, k);
        refused_in_a_row_ = 0;
    } catch (const CardError&) {
        // The card keeps its last picture on for that long, and the sound goes
        // on. Again and again, and the output is started anew.
        if (!playing_ || ++refused_in_a_row_ >= kMaxRefused) throw;   // no start without its first pictures
        taken = false;
    }
    std::lock_guard<std::mutex> lk(m_);
    ++stats_.scheduled;
    if (!taken) {
        ++stats_.refused;
        ++stats_.dropped;
    }
}

void GeneratorOutput::note_rtp(std::int64_t k, std::uint32_t rtp) {
    // Frame k started leaving at this PTP time: frame 0's UTC follows. RTP
    // ticks are 11 us, so the anchor moves only past kPtpSlackNs (a real
    // step), keeping the codes' T steady frame to frame.
    const std::int64_t now = opt_.utc_now();
    const auto k_ns = static_cast<std::int64_t>(
        std::llround(static_cast<long double>(k) * 1e9L * mode_.fps_den / mode_.fps_num));
    const std::int64_t f0 = utc::rtp90k_to_utc_ns(rtp, now) - k_ns;
    const std::int64_t was = ptp_frame0_.load();
    if (was == 0 || std::llabs(f0 - was) > kPtpSlackNs) ptp_frame0_.store(f0);
    ptp_seen_ns_.store(now);
}

void GeneratorOutput::note_done(std::int64_t k) {
    const std::int64_t now = opt_.utc_now();
    // Frame k has finished leaving: the start of frame k + 1.
    const double t = static_cast<double>(k + 1) * mode_.fps_den / mode_.fps_num;
    if (t < kSettleS) return;   // the first completions come in a burst after pre-roll
    std::lock_guard<std::mutex> lk(done_mu_);
    done_utc_.observe(t, now);
    if (done_first_t_ < 0 || t < done_first_t_) {   // the first, or the stream restarted
        done_first_t_ = t;
        done_first_utc_ = now;
        done_base_ = 0;
        return;
    }
    const double span = t - done_first_t_;
    if (span < kFollowAfterS) return;
    const double rate = static_cast<double>(now - done_first_utc_) / (span * 1e9);
    if (std::fabs(rate - 1.0) > 1e-3) return;   // not real time (a fast mock card)
    const auto est = done_utc_.to_utc(0);
    if (!est) return;
    if (done_base_ == 0) done_base_ = *est;
    const std::int64_t f0 = start_frame0_.load() + (*est - done_base_);
    const std::int64_t was = clk_frame0_.load();
    if (was == 0 || std::llabs(f0 - was) > kUtcSlackNs) clk_frame0_.store(f0);
}

std::optional<std::int64_t> GeneratorOutput::frame0_utc() {
    // The clock is read before and after the card; the closest pair of three.
    std::optional<std::int64_t> best;
    std::int64_t best_gap = 0;
    for (int i = 0; i < 3; ++i) {
        const std::int64_t a = opt_.utc_now();
        const auto t = out_->stream_time_s();
        const std::int64_t b = opt_.utc_now();
        if (!t) return std::nullopt;
        if (!best || b - a < best_gap) {
            best_gap = b - a;
            best = a + (b - a) / 2 - static_cast<std::int64_t>(std::llround(*t * 1e9));
        }
    }
    return best;
}

void GeneratorOutput::draw_qr(std::int64_t k) {
    const long rb = active_->row_bytes;
    const long pb = long(qr_g1_ - qr_g0_) * 16;
    if (!active_->gen.config().show_qr) {
        if (qr_shown_)
            for (int y = qr_y0_; y < qr_y1_; ++y) {
                const std::size_t at = std::size_t(rb) * y + std::size_t(qr_g0_) * 16;
                std::memcpy(frame_.data() + at, active_->base.data() + at, std::size_t(pb));
            }
        qr_shown_ = false;
        return;
    }
    if (k - synced_checked_k_ >= 60) {
        // Once a second: PTP from the card's RTP stamps while they keep
        // coming, else the process clock (NTP).
        const std::int64_t seen = ptp_seen_ns_.load();
        qr_ptp_ = seen != 0 && opt_.utc_now() - seen < kPtpStaleNs;
        if (qr_ptp_) {
            qr_frame0_ = ptp_frame0_.load();
            qr_streamed_ = false;
            qr_status_ = gen::qr_clock_status({utc::Quality::Kind::Ptp, std::nullopt});
        } else {
            if (const auto f0 = frame0_utc()) {
                if (!qr_streamed_ || std::llabs(*f0 - qr_frame0_) > kUtcSlackNs) qr_frame0_ = *f0;
                qr_streamed_ = true;
            } else {
                const std::int64_t followed = clk_frame0_.load();
                qr_frame0_ = followed != 0 ? followed : utc_frame0_;
                qr_streamed_ = false;
            }
            qr_status_ = gen::qr_clock_status(opt_.utc_quality());
        }
        synced_checked_k_ = k;
        std::lock_guard<std::mutex> lk(m_);
        stats_.qr_time_ptp = qr_ptp_;
        stats_.qr_utc_frame0_ns = qr_frame0_;
    }
    const qr::Symbol& sym = qr_->symbol(k, qr_frame0_, qr_status_);
    // symbol() returns the same object; re-pack only when its content changed.
    if (qr_canvas_.width == 0) qr_canvas_ = active_->gen.base();
    if (qr_last_ != &sym || qr_bytes_.empty() || qr_sym_copy_.dark != sym.dark) {
        qr_->draw(qr_canvas_, sym);
        qr_bytes_.resize(std::size_t(pb) * (qr_y1_ - qr_y0_));
        decklink::pack_region(qr_canvas_, qr_y0_, qr_y1_, qr_g0_, qr_g1_, qr_bytes_.data(), pb, qr_y0_, qr_g0_);
        qr_last_ = &sym;
        qr_sym_copy_ = sym;
    }
    for (int y = qr_y0_; y < qr_y1_; ++y)
        std::memcpy(frame_.data() + std::size_t(rb) * y + std::size_t(qr_g0_) * 16,
                    qr_bytes_.data() + std::size_t(pb) * (y - qr_y0_), std::size_t(pb));
    qr_shown_ = true;
}

void GeneratorOutput::feeder() {
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(m_);
            cv_.wait(lk, [&] {
                const long long done = stats_.displayed + stats_.late + stats_.dropped + lost_;
                return quit_ || stats_.scheduled - done < opt_.preroll_frames;
            });
            if (quit_) return;
        }
        try {
            schedule(next_k_++);
            if (switch_on_at_ && std::chrono::steady_clock::now() >= *switch_on_at_) switch_on(*out_);
        } catch (const std::exception& e) {
            {
                std::lock_guard<std::mutex> lk(m_);
                stats_.error = e.what();
            }
            if (!open_again()) return;
        }
    }
}

void GeneratorOutput::close() {
    playing_ = false;
    if (!out_) return;
    out_->stop();
    out_->on_completion(nullptr);   // nothing of it is counted any longer
    const SendStats s = out_->send_stats();
    std::unique_ptr<Output> old;
    {
        std::lock_guard<std::mutex> lk(out_m_);
        closed_.add(s);
        old = std::move(out_);
    }
    old.reset();                    // before the card opens another
    std::lock_guard<std::mutex> lk(m_);
    lost_ = stats_.scheduled - stats_.displayed - stats_.late - stats_.dropped;
}

// The generator is meant to run for months unattended, so whatever stopped the
// output, it is tried again: after a second, then less and less often.
bool GeneratorOutput::open_again() {
    for (auto wait = kReopenFirst;; wait = std::min(2 * wait, kReopenMost)) {
        close();
        {
            std::unique_lock<std::mutex> lk(m_);
            if (cv_.wait_for(lk, wait, [&] { return quit_; })) return false;
        }
        try {
            auto out = open();
            {
                std::lock_guard<std::mutex> lk(out_m_);
                out_ = std::move(out);
            }
            // A new stream from frame 0, on its own time.
            next_k_ = 0;
            refused_in_a_row_ = 0;
            ptp_frame0_ = 0;
            ptp_seen_ns_ = 0;
            clk_frame0_ = 0;
            qr_frame0_ = 0;
            qr_streamed_ = false;
            synced_checked_k_ = -1000000;
            {
                std::lock_guard<std::mutex> lk(done_mu_);
                done_utc_.reset();
                done_first_t_ = -1;
                done_base_ = 0;
            }
            play(*out_);
            std::lock_guard<std::mutex> lk(m_);
            ++stats_.reopens;
            stats_.reopen_reason = std::exchange(stats_.error, {});
            return true;
        } catch (const std::exception& e) {
            std::lock_guard<std::mutex> lk(m_);
            stats_.error = e.what();
        }
    }
}

void GeneratorOutput::request(const gen::GeneratorConfig& cfg) {
    {
        std::lock_guard<std::mutex> lk(m_);
        requested_ = cfg;
        ++requested_version_;
    }
    cv_.notify_all();
}

void GeneratorOutput::set_offsets(double global_ms, const std::array<double, gen::kChannels>& channel_ms) {
    // Keep the requested inversion, not the one on air: a change still
    // queued would be lost otherwise.
    std::array<bool, gen::kChannels> invert;
    {
        std::lock_guard<std::mutex> lk(m_);
        invert = requested_.audio.invert;
    }
    set_offsets(global_ms, channel_ms, invert);
}

void GeneratorOutput::set_voice(const gen::VoiceConfig& voice) {
    gen::validate(voice);
    gen::GeneratorConfig c;
    {
        std::lock_guard<std::mutex> lk(m_);
        c = requested_;
    }
    c.audio.voice = voice;
    request(c);
}

void GeneratorOutput::set_show_qr(bool show) {
    gen::GeneratorConfig c;
    {
        std::lock_guard<std::mutex> lk(m_);
        c = requested_;
    }
    c.show_qr = show;
    request(c);
}

void GeneratorOutput::set_picture(gen::CircleMode circle, bool edge_markers) {
    gen::GeneratorConfig c;
    {
        std::lock_guard<std::mutex> lk(m_);
        c = requested_;
    }
    c.clock.circle = circle;
    c.edge_markers = edge_markers;
    request(c);
}

void GeneratorOutput::set_tones(const std::array<gen::ToneRole, gen::kChannels>& tones) {
    gen::GeneratorConfig c;
    {
        std::lock_guard<std::mutex> lk(m_);
        c = requested_;
    }
    c.audio.tone = tones;
    request(c);
}

void GeneratorOutput::set_offsets(double global_ms, const std::array<double, gen::kChannels>& channel_ms,
                                  const std::array<bool, gen::kChannels>& invert) {
    // Keep the requested carrier shift, as above for the inversion.
    std::array<double, gen::kChannels> shift;
    {
        std::lock_guard<std::mutex> lk(m_);
        shift = requested_.audio.carrier_shift_samples;
    }
    set_offsets(global_ms, channel_ms, invert, shift);
}

void GeneratorOutput::set_offsets(double global_ms, const std::array<double, gen::kChannels>& channel_ms,
                                  const std::array<bool, gen::kChannels>& invert,
                                  const std::array<double, gen::kChannels>& carrier_shift_samples) {
    for (double v : channel_ms)
        if (!(std::abs(global_ms + v) <= 6000.0))
            throw std::invalid_argument("total channel offset must be within +/-6000 ms");
    for (double v : carrier_shift_samples)
        if (!(std::abs(v) <= 20.0)) throw std::invalid_argument("carrier phase shift must be within +/-20 samples");
    gen::GeneratorConfig c;
    {
        std::lock_guard<std::mutex> lk(m_);
        c = requested_;
    }
    c.audio.global_offset_ms = global_ms;
    c.audio.channel_offset_ms = channel_ms;
    c.audio.invert = invert;
    c.audio.carrier_shift_samples = carrier_shift_samples;
    request(c);
}

void GeneratorOutput::set_text(const std::string& font_path, const std::vector<gen::TextLine>& lines,
                               bool default_idents) {
    gen::GeneratorConfig c;
    {
        std::lock_guard<std::mutex> lk(m_);
        c = requested_;
    }
    c.font_path = font_path;
    c.text = lines;
    c.default_idents = default_idents;
    request(c);
}

void GeneratorOutput::worker() {
    std::unique_lock<std::mutex> lk(m_);
    for (;;) {
        cv_.wait(lk, [&] { return quit_ || requested_version_ != built_version_; });
        if (quit_) return;
        const auto version = requested_version_;
        const gen::GeneratorConfig cfg = requested_;
        lk.unlock();
        std::shared_ptr<Program> e;
        std::string err;
        try {
            if (cfg.format.name != mode_.name) throw std::invalid_argument("output format cannot change while playing");
            e = build(cfg, last_built_);
            last_built_ = e;
        } catch (const std::exception& ex) {
            err = ex.what();
        }
        lk.lock();
        built_version_ = version;
        if (version != requested_version_) continue;
        if (e) {
            pending_ = std::move(e);
            last_error_.clear();
        } else {
            last_error_ = err;
            requested_ = on_air_;
        }
    }
}

gen::GeneratorConfig GeneratorOutput::settings() const {
    std::lock_guard<std::mutex> lk(m_);
    return on_air_;
}

bool GeneratorOutput::change_pending() const {
    std::lock_guard<std::mutex> lk(m_);
    return pending_ != nullptr || requested_version_ != built_version_;
}

std::string GeneratorOutput::last_error() const {
    std::lock_guard<std::mutex> lk(m_);
    return last_error_;
}

std::vector<std::string> GeneratorOutput::warnings() const {
    std::lock_guard<std::mutex> lk(m_);
    return on_air_warnings_;
}

GeneratorOutput::Stats GeneratorOutput::stats() const {
    SendStats send;
    {
        std::lock_guard<std::mutex> lk(out_m_);
        if (out_) send = out_->send_stats();
        send.add(closed_);
    }
    std::lock_guard<std::mutex> lk(m_);
    Stats s = stats_;
    s.send = send;
    return s;
}

}  // namespace valid::decklink
