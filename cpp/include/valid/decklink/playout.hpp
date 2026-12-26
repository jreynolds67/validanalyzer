// GeneratorOutput: the generator played out of a DeckLink (spec 15.3).
//
// Scheduled playback on the card's clock: frame k is scheduled at stream
// time k frame durations and its audio, samples [S(k), S(k+1)) with
// S(k) = floor(k * 48000 * den / num), at the same stream clock, so video
// and audio advance in exact integer lockstep and cannot drift. (On an
// ST 2110 card the formats in timed_send.hpp are sent at a chosen moment of
// each frame instead, numbered by the same clock.) A feeder
// thread keeps `preroll_frames` scheduled ahead and refills as the card
// completes frames; a late or dropped frame is counted as an underrun and
// reported in stats() (spec 15.3: an underrun invalidates the A/V contract).
//
// Frames are pre-rendered once per sequence as v210: the background and
// idents in full, and per phase only the six-pixel groups the clock and
// crosshair touch, patched over a working frame. A 1080p59.94 sequence
// builds in a few seconds and costs ~30 MB.
//
// Settings can change while playing (LiveGenerator): a change is built on a
// worker thread and swapped in at the next epoch frame, as the loopback does.
#pragma once

#include "valid/decklink/card.hpp"
#include "valid/gen/qr_beacon.hpp"
#include "valid/gen/generator.hpp"
#include "valid/gen/live.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace valid::decklink {

// Most that is scheduled ahead: half of what the card's sound buffer holds.
inline constexpr double kMaxPrerollS = 0.5;

struct PlayoutOptions {
    std::string device = "0";           // see open_card()
    std::shared_ptr<Card> card;         // use this card instead of opening `device`
    int preroll_frames = 60;            // at most kMaxPrerollS of them are used (spec 15.3)
    SendMode send = SendMode::Auto;     // how pictures reach the card (card.hpp)
    // UTC for the QR beacon (gen/qr_beacon.hpp): now, and the clock's
    // quality. Frame k is taken to leave k frames into the card's own stream
    // clock (Output::stream_time_s), read against UTC once a second. A card
    // that does not give it: playback start + k frames, corrected from when
    // it reports frames done. One that gives output RTP timestamps: from
    // those, on PTP (the DeckLink IP HD Optical does not).
    std::function<std::int64_t()> utc_now;
    std::function<utc::Quality()> utc_quality;
};

class GeneratorOutput final : public gen::LiveGenerator {
public:
    // Builds the first sequence, pre-rolls and starts playback. Throws
    // CardError (the card refused) or std::invalid_argument (bad config).
    GeneratorOutput(const gen::GeneratorConfig& cfg, PlayoutOptions opt);
    ~GeneratorOutput() override;
    GeneratorOutput(const GeneratorOutput&) = delete;
    GeneratorOutput& operator=(const GeneratorOutput&) = delete;

    std::string describe() const;

    void set_offsets(double global_ms, const std::array<double, gen::kChannels>& channel_ms) override;
    void set_offsets(double global_ms, const std::array<double, gen::kChannels>& channel_ms,
                     const std::array<bool, gen::kChannels>& invert) override;
    void set_offsets(double global_ms, const std::array<double, gen::kChannels>& channel_ms,
                     const std::array<bool, gen::kChannels>& invert,
                     const std::array<double, gen::kChannels>& carrier_shift_samples) override;
    void set_tones(const std::array<gen::ToneRole, gen::kChannels>& tones) override;
    void set_show_qr(bool show) override;
    void set_picture(gen::CircleMode circle, bool edge_markers) override;
    void set_voice(const gen::VoiceConfig& voice) override;
    void set_text(const std::string& font_path, const std::vector<gen::TextLine>& lines, bool default_idents) override;
    gen::GeneratorConfig settings() const override;
    bool change_pending() const override;
    std::string last_error() const override;
    std::vector<std::string> warnings() const override;
    std::string live_name() const override { return "DeckLink output"; }

    struct Stats {
        long long scheduled = 0, displayed = 0, late = 0, dropped = 0;
        std::string error;       // the output has stopped on this; it is started again until it runs
        long long refused = 0;   // pictures the card did not take, one here and there: its last one stays on
        bool stream_off = false; // it runs, but the card refused to switch its stream on: tried again
        long long reopens = 0;   // times it was started again
        std::string reopen_reason;   // the last time's
        // The QR beacon's T: from the card's output RTP timestamps (PTP),
        // or the process clock; and frame 0's UTC either way.
        bool qr_time_ptp = false;
        std::int64_t qr_utc_frame0_ns = 0;
        SendStats send;
    };
    Stats stats() const;

    // One pre-rendered sequence (public for the tests' frame comparison).
    struct Program;
    // `prev`: the program before it, for a change while on air: drawn in the
    // background, and only what differs.
    static std::shared_ptr<Program> build(const gen::GeneratorConfig& cfg, const std::shared_ptr<const Program>& prev = nullptr);
    // The two use one set of clock pictures (for the tests).
    static bool share_pictures(const Program& a, const Program& b);
    // v210 bytes of stream frame k as the program plays it.
    static void frame_bytes(Program& p, std::int64_t k, std::vector<std::uint8_t>& out);

private:
    void request(const gen::GeneratorConfig& cfg);
    void worker();
    void feeder();
    std::unique_ptr<Output> open();  // enabled, not playing
    void play(Output& out);          // pre-roll and start, from frame 0
    void close();                    // feeder thread: the output, its counts are kept
    bool open_again();               // feeder thread: the same from the start; false: ends
    void switch_on(Output& out);     // its stream; stats_.stream_off if the card refuses
    void schedule(std::int64_t k);  // feeder thread only

    PlayoutOptions opt_;
    Mode mode_;
    DeviceInfo dev_;
    std::shared_ptr<Card> card_;
    // The feeder thread's once it runs; it changes it under out_m_.
    std::unique_ptr<Output> out_;
    mutable std::mutex out_m_;
    SendStats closed_;                     // counts of the outputs closed so far (out_m_)
    std::optional<std::chrono::steady_clock::time_point> switch_on_at_;   // the next try, once refused
    int refused_in_a_row_ = 0;
    bool playing_ = false;                 // feeder thread, once it runs

    // Feeder thread only.
    std::shared_ptr<Program> active_;
    std::vector<std::uint8_t> frame_;
    std::vector<std::int32_t> audio_;
    int dirty_y0_ = 0, dirty_y1_ = 0, dirty_g0_ = 0, dirty_g1_ = 0;
    std::int64_t next_k_ = 0;
    // QR beacon: drawn on a copy of the program's base, packed over the box.
    void draw_qr(std::int64_t k);
    void note_rtp(std::int64_t k, std::uint32_t rtp);   // card thread
    void note_done(std::int64_t k);                     // card thread: frame k was played
    static constexpr std::int64_t kPtpStaleNs = 2'000'000'000;   // RTP stamps stopped: back to NTP
    static constexpr std::int64_t kPtpSlackNs = 200'000;        // re-anchor past this
    std::unique_ptr<gen::QrBeacon> qr_;
    gen::Frame qr_canvas_;
    const qr::Symbol* qr_last_ = nullptr;
    qr::Symbol qr_sym_copy_;
    std::vector<std::uint8_t> qr_bytes_;
    int qr_y0_ = 0, qr_y1_ = 0, qr_g0_ = 0, qr_g1_ = 0;
    bool qr_shown_ = false;
    std::int64_t utc_frame0_ = 0;          // from the process clock at start
    // Frame 0's UTC corrected from the card's completions (audit 4, F2):
    // the card's frame clock is not UTC, so a start-time anchor drifts
    // without limit (10 ppm is 0.86 s a day), and NTP corrections never
    // reached it. The completions give frame 0's UTC as the earliest
    // completion over 10 s (one never comes before its frame ends), but
    // late by the card's completion latency, which is unknown; so only
    // their change is used: start anchor + (estimate now - estimate when
    // following began). Followed once 10 s of completions run at real
    // time (within 0.1 %; a mock card running faster is not), from 3 s
    // after start, so 13 s in. 0 = not yet.
    // Used only when the card does not give its stream time (frame0_utc()).
    static constexpr std::int64_t kUtcSlackNs = 200'000;        // re-anchor past this
    static constexpr double kFollowAfterS = 10.0;
    static constexpr double kSettleS = 3.0;         // completions before this are not used
    std::mutex done_mu_;
    utc::Timeline done_utc_{kFollowAfterS};
    double done_first_t_ = -1;
    std::int64_t done_first_utc_ = 0;
    std::int64_t done_base_ = 0;           // the estimate when following began (0 = not yet)
    std::atomic<std::int64_t> start_frame0_{0};   // utc_frame0_, for the card thread
    std::atomic<std::int64_t> clk_frame0_{0};
    // Frame 0's UTC from the card's stream clock: now, less where playback
    // is. The card starts at its next frame slot, up to a frame after the
    // start call (1-17 ms measured on the DeckLink IP HD Optical), so the
    // time of that call is not when frame 0 left. nullopt: card gives none.
    std::optional<std::int64_t> frame0_utc();
    std::array<std::uint8_t, 2> qr_status_{0x00, 0x80};
    std::int64_t qr_frame0_ = 0;           // what the codes now use
    bool qr_ptp_ = false;
    bool qr_streamed_ = false;             // qr_frame0_ is from frame0_utc()
    std::int64_t synced_checked_k_ = -1000000;
    // From the card's output RTP timestamps (card thread): frame 0's UTC on
    // PTP, and the process-clock time of the last stamp (0 = none yet).
    std::atomic<std::int64_t> ptp_frame0_{0}, ptp_seen_ns_{0};

    mutable std::mutex m_;
    std::condition_variable cv_;
    bool quit_ = false;
    gen::GeneratorConfig requested_;
    unsigned long long requested_version_ = 0, built_version_ = 0;
    std::shared_ptr<Program> pending_;
    std::shared_ptr<const Program> last_built_;  // worker only (set before it starts)
    gen::GeneratorConfig on_air_;
    std::vector<std::string> on_air_warnings_;
    std::string last_error_;
    Stats stats_;
    long long lost_ = 0;                   // scheduled on an output that is closed, never done
    std::thread worker_, feeder_;
};

}  // namespace valid::decklink
