// In-app loopback: the generator routed straight into the reader (spec 15,
// operator requirement for bench testing without hardware).
//
// LoopbackSource is a source::Source like FileSource or the DeckLink
// binding. The reader sees only what that interface carries -- full-range
// 8-bit luma frames, interleaved f64 audio and stream timestamps derived
// from frame and sample indices -- so it must learn every offset from the
// rendered signal alone. Nothing about the generator's settings crosses
// into the analyzer: blindness is structural, not a convention.
//
// Settings can change while running (set_offsets, set_tones, set_text). A change is
// built on a worker thread, then applied at the next swap_phase() frame. The
// reader is not told (no Discontinuity unit), as on a real wire: it must
// find the step in the signal, through its step reset.
#pragma once

#include "valid/gen/generator.hpp"
#include "valid/gen/live.hpp"
#include "valid/gen/qr_beacon.hpp"
#include "valid/source.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace valid::gen {

struct LoopbackOptions {
    bool realtime = true;              // pace delivery to the wall clock
    long long max_frames = 0;          // 0 = run until stopped
    const std::atomic<bool>* stop = nullptr;
    // UTC for the QR beacon's timestamps: now, and the clock's quality
    // (sent as the code's clock status).
    std::function<std::int64_t()> utc_now;
    std::function<utc::Quality()> utc_quality;
};

class LoopbackSource final : public source::Source, public LiveGenerator {
public:
    // Builds the first sequence before returning (a few seconds at 1080p).
    // Throws std::invalid_argument / std::runtime_error on a bad config.
    LoopbackSource(const GeneratorConfig& cfg, LoopbackOptions opt);
    ~LoopbackSource() override;
    LoopbackSource(const LoopbackSource&) = delete;
    LoopbackSource& operator=(const LoopbackSource&) = delete;

    profile::InputFormat format() const override { return fmt_; }
    std::string describe() const override;
    const char* source_class() const override { return "generator"; }
    transport::Reading transport() const override {
        transport::Reading r;
        r.why = "in-app loopback: no PTP clock (needs an ST 2110 card)";
        return r;
    }
    source::Unit next() override;

    // Thread-safe. Offsets in ms, positive = audio late, |total| <= 2000.
    void set_offsets(double global_ms, const std::array<double, kChannels>& channel_ms) override;
    // Thread-safe. Same, plus per-channel polarity inversion.
    void set_offsets(double global_ms, const std::array<double, kChannels>& channel_ms,
                     const std::array<bool, kChannels>& invert) override;
    void set_offsets(double global_ms, const std::array<double, kChannels>& channel_ms,
                     const std::array<bool, kChannels>& invert,
                     const std::array<double, kChannels>& carrier_shift_samples) override;
    // Thread-safe. Per-channel tone family (VALID or a BLITS role).
    void set_tones(const std::array<ToneRole, kChannels>& tones) override;
    // Thread-safe. Empty font_path = no text.
    void set_text(const std::string& font_path, const std::vector<TextLine>& lines, bool default_idents) override;
    void set_show_qr(bool show) override;
    void set_picture(CircleMode circle, bool edge_markers) override;
    void set_voice(const VoiceConfig& voice) override;
    // The configuration currently on air, and whether a change is waiting
    // to be applied. Throws nothing; errors from a rejected change are in
    // last_error() and the previous settings stay on air.
    GeneratorConfig settings() const override;
    bool change_pending() const override;
    std::string last_error() const override;
    std::vector<std::string> warnings() const override;
    std::string live_name() const override { return "loopback input"; }
    // Calibration hold (service self-calibration): begin_hold() puts every
    // offset, inversion and phase shift to 0 and makes set_offsets and
    // set_tones throw until end_hold(), which puts the held offsets back.
    void begin_hold();
    void end_hold();
    bool held() const;

    // Builds that reused the last build's clock frames (tests).
    int reused_builds() const { return reused_builds_.load(); }

    struct Box { int x0 = 0, x1 = 0, y0 = 0, y1 = 0; };  // [x0, x1) x [y0, y1)

private:
public:
    struct Engine;  // a built sequence: generator + pre-rendered luma (+ preview chroma)
private:
    // prev: the last build, whose pre-rendered clock frames are reused when
    // they still fit (see same_patches in loopback.cpp).
    static std::shared_ptr<Engine> build(const GeneratorConfig& cfg, const std::shared_ptr<const Engine>& prev = nullptr);
    void request(const GeneratorConfig& cfg);
    void worker();
    bool stopped() const { return (opt_.stop && opt_.stop->load()) || interrupted(); }
    void paint(int phase);

    LoopbackOptions opt_;
    profile::InputFormat fmt_;
    std::string format_name_;

    // Source thread only.
    std::shared_ptr<Engine> active_;
    std::vector<std::uint8_t> frame_;
    std::vector<std::uint8_t> chroma_;  // preview colour: 4:2:0 Cb then Cr, full-range 8-bit
    Box cdirty_;                        // chroma box differing from the base
    std::vector<double> audio_;
    std::vector<std::int32_t> audio_s32_;
    long long k_ = 0;
    bool audio_pending_ = false;
    Box dirty_;                        // luma box differing from the base
    double wall_t0_ = -1;
    // QR beacon: UTC of stream frame 0, re-anchored with wall_t0_.
    std::unique_ptr<QrBeacon> qr_;
    std::int64_t utc_frame0_ = 0;
    utc::Timeline utc_sent_{10.0};      // frames' send times on UTC (realtime only); the reader's window
    std::array<std::uint8_t, 2> utc_status_{0x00, 0x80};
    double synced_checked_ = -1e9;
    bool qr_shown_ = false;
    Box qr_box_;

    // Shared with the setters and the worker.
    mutable std::mutex m_;
    std::condition_variable cv_;
    GeneratorConfig requested_;
    unsigned long long requested_version_ = 0, built_version_ = 0;
    std::shared_ptr<Engine> pending_;
    std::shared_ptr<const Engine> last_built_;  // worker only (set before it starts)
    std::atomic<int> reused_builds_{0};
    bool held_ = false;                  // m_
    AudioConfig held_audio_;             // m_: offsets to restore at end_hold()
    GeneratorConfig on_air_;
    std::vector<std::string> on_air_warnings_;
    std::string last_error_;
    bool quit_ = false;
    std::thread worker_;
};

}  // namespace valid::gen
