// DeckLinkSource: live capture into the reader (spec 5.2 CaptureEngine).
//
// A source::Source like FileSource or the in-app loopback. The card's
// callback only copies the v210 frame and its audio packet into a small
// pool and enqueues them (spec 5.3); luma extraction and the int32 -> f64
// audio conversion happen in next(), on the ingest thread.
//
// Times are the card's stream clock only (spec 5.4): a frame is stamped
// GetStreamTime / timescale, its audio GetPacketTime / sample rate. The
// host clock is never read for a timestamp.
//
// Discontinuities (spec 5.4 rule 5), each delivered as a Discontinuity unit
// so the reader re-locks rather than blending across the break:
//   - the card reports no input source (cable pull, flow stopped), and again
//     when the signal returns. The input is then reopened once the signal has
//     been steady for half a second, and nothing is delivered until it is: the
//     card's audio and video stream times can come back frames apart. The
//     source's own times carry on across the reopen. On an ST 2110 card the
//     input's sound stream is switched off and on with it, and the sound is
//     left out for the kSoundBackS that takes. The same is done once
//     after the start (CaptureOptions::reopen_after_start_frames);
//   - the card detects a different input format: the input is closed and
//     opened in that one (InputGroup::follow), and the unit says which it is.
//     A format the card table does not have, or the card refuses, is reported
//     and the input stays as it was;
//   - a gap in frame stream time (the card dropped frames) or in audio
//     packet time (audio no longer contiguous with the samples counted);
//   - the queue overflowed because the reader fell behind: frames are
//     dropped, never allowed to stall the card's callback;
//   - card status events such as PTP lock lost;
//   - distrust(): the input is reopened in the same way.
#pragma once

#include "valid/decklink/card.hpp"
#include "valid/source.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace valid::decklink {

class DeckLinkSource;

// Inputs that are reopened together. Measured on the DeckLink IP HD Optical
// while it also sends 1080p59.94: when one input's signal comes back, the
// other's sound moves by 64 samples or more and stays there. Only reopening
// that one too puts it right, with all of them stopped first.
class InputGroup {
public:
    // Reopens every input that has a signal, `first` among them. False: one
    // of them is not ready (it is held from now on, see distrust()); ask
    // again. From next() of `first`, not under its m_.
    bool reopen(DeckLinkSource& first);
    // `s` loses its signal again and again, and every return costs the others
    // their reading: closes it for a while. False: there is no other one with
    // a signal to protect. From next() of `s`.
    bool rest(DeckLinkSource& s);
    void wake(DeckLinkSource& s);   // opens it again
    // The card says the source of `s` has another format: opens it in that
    // one. All inputs are reopened together once it is steady. From next() of `s`.
    void follow(DeckLinkSource& s);
    void add(DeckLinkSource& s);
    void remove(DeckLinkSource& s);

private:
    std::mutex m_;   // taken before a source's own
    std::vector<DeckLinkSource*> members_;
};

struct CaptureOptions {
    std::string device = "0";         // see open_card()
    std::string mode = "1080p59.94";  // to start with; the input follows its source
    int audio_channels = 16;
    // Frames buffered between the card callback and next(). The ingest
    // queue behind next() holds seconds more (ingest::live_buffer_bytes), at
    // under half the memory per frame; this only absorbs callback jitter.
    std::size_t queue_frames = 16;
    // Tests with a lockstep mock only: wait for room instead of dropping.
    bool block_when_full = false;
    // Reopen the input once, after this many good frames in a row from the
    // start (0: do not), and deliver nothing until then. An input opened
    // while its signal is still settling (our own output just started, a
    // route just made) can keep audio and video apart with no signal loss
    // to show for it: 58 ms once on the DeckLink IP HD Optical.
    int reopen_after_start_frames = 0;
    std::shared_ptr<InputGroup> group;  // null: reopened alone
    double rest_s = 30;                 // the first rest of an input that comes and goes (InputGroup::rest)
    const std::atomic<bool>* stop = nullptr;
    std::shared_ptr<Card> card;       // use this card instead of opening `device`
    // Keeps what each input was last connected to, for a card that forgets it
    // when Windows restarts (Input::remember). `input` tells a card's inputs
    // apart. last_routes: before every opening, on the thread that opens it;
    // note_routes: about once a second while something is connected, from
    // ip_report()'s.
    std::function<Routes(const std::string& input)> last_routes;
    std::function<void(const std::string& input, const Routes& now)> note_routes;
};

class DeckLinkSource final : public source::Source, private CaptureHandler {
public:
    // Opens the card and starts capture. Throws source::SourceError naming
    // the device, mode or channel count the card refused.
    explicit DeckLinkSource(CaptureOptions opt);
    ~DeckLinkSource() override;
    DeckLinkSource(const DeckLinkSource&) = delete;
    DeckLinkSource& operator=(const DeckLinkSource&) = delete;

    profile::InputFormat format() const override;   // the present one
    std::string describe() const override;
    // "decklink" for hardware; "mock" for the software card, so a K_cal
    // measured through the mock is never applied to a real card (5.2a).
    const char* source_class() const override { return class_; }
    source::Unit next() override;
    // Transport timing from the card's per-frame RTP stamps (NoPtp when the
    // card gives none: an SDI card, or an ST 2110 card without them).
    transport::Reading transport() const override;
    // The card's PTP lock and margin, from its status poll; a reading is
    // withheld while unlocked.
    void set_ptp_status(std::optional<bool> locked, std::optional<long long> margin_ns);
    std::optional<st2110::CardReport> ip_report() const override;
    // Something happened that can leave this input's sound out of place for
    // good without the card saying so (service.cpp: pictures copied slowly
    // to the card's output). Nothing more is delivered until the input was
    // steady for two seconds after the last call and has been reopened. `launch`:
    // this is the launch's second reset (resetting()). Any thread.
    void distrust(const std::string& why, bool launch = false);

    // The launch reset is under way: the reopen after the start, or one asked
    // for with `launch`. True until pictures come steadily and the sound counts
    // again, for 15 s at most (an input with nothing on it is not resetting).
    // Any thread.
    bool resetting() const;
    // The card can put displaced sound right (Input::restart_sound).
    bool can_restart_sound() const { return input_->can_restart_sound(); }
    // Does so while the input runs: the picture goes on, the sound is silent
    // and back in its place within kSoundBackS. The stream time (as in
    // Unit::t_s) at which it was switched; nullopt: it was not, `why` says so
    // if that is a failure. Any thread.
    std::optional<double> restart_sound_running(std::string& why);

    struct Stats {
        long long frames = 0, no_signal_frames = 0, dropped_overflow = 0, dropped_card = 0;
        long long audio_gaps = 0, reopens = 0, sound_restarts = 0;
        long long sound_filled = 0;   // gaps in the sound filled with silence
    };
    Stats stats() const;
    // Seconds until an input that keeps losing its signal is opened again
    // (InputGroup::rest); nullopt: it is not closed.
    std::optional<double> closed_for_s() const;
    std::optional<ClockNote> clock_note() const { return clock_note_.get(); }   // TEST ONLY

private:
    struct Item {
        enum class Kind { Frame, Discontinuity } kind = Kind::Frame;
        std::int64_t time = 0, timescale = 1;
        std::vector<std::uint8_t> v210;
        long row_bytes = 0;
        std::vector<std::int32_t> audio;
        long audio_frames = 0;
        std::int64_t audio_time = 0;
        long audio_missing = 0;        // see source::Unit::missing
        int sample_rate = 48000;
        std::string text;
        bool clock_restarted = false;  // see source::Unit
        bool signal_lost = false;      // see source::Unit
        bool caught_up = false;        // see source::Unit
        long long dropped = 0;         // caught_up: frames
        std::optional<profile::InputFormat> format;  // see source::Unit
        std::int64_t host_ns = 0;  // see source::Unit::host_ns
        double base_s = 0;         // added to the card's stream time, see base_s_
    };

    void on_frame(const CapturedFrame& f) override;
    void on_format_change(const Mode* detected, const std::string& what) override;
    void on_status(const std::string& what) override;
    void push_discontinuity(const std::string& why, std::int64_t time, std::int64_t timescale);  // holds m_
    void catch_up(std::int64_t time, std::int64_t timescale);   // holds m_: the queue is full
    // Holds m_. The sound of a picture or two did not come and the rest is in
    // its place: how many samples of silence stand in for it, 0: do not.
    long fill_for(const CapturedFrame& f);
    // For InputGroup, without m_. Dark: no signal, or no word from the card.
    friend class InputGroup;
    enum class Ready { Yes, No, Running, Dark };
    Ready ready() const;
    void restart_sound(bool again);   // between stop() and start() of the input
    void restart_sound_again();        // with the input running, from next()
    void reset_clock(const std::string& why = {});   // between stop() and start() of the input
    void switch_on();     // streams the card refused to switch on, from next()
    void restart();       // on failure reopen_error_ says why
    ClockNoteBox clock_note_;
    void open_input(const Mode& m);    // input_->start(), throws CardError
    std::string input_id() const { return dev_.persistent_id.empty() ? dev_.id : dev_.persistent_id; }
    int fields() const { return mode_.progressive ? 1 : 2; }
    void use_mode(const Mode& m);      // holds m_, or before the start: mode_ and what follows from it
    source::Unit picture(int field);   // of current_
    bool stopped() const { return (opt_.stop && opt_.stop->load()) || interrupted(); }

    CaptureOptions opt_;
    Mode mode_;
    profile::InputFormat fmt_;
    DeviceInfo dev_;
    const char* class_ = "decklink";
    std::shared_ptr<Card> card_;
    std::unique_ptr<Input> input_;

    mutable std::mutex m_;
    std::condition_variable cv_;
    std::deque<Item> q_;
    std::vector<Item> pool_;
    std::size_t frames_queued_ = 0;
    bool in_no_signal_ = false;
    bool have_prev_ = false;
    bool have_audio_prev_ = false;  // next_audio_ is from a packet since the last reset
    std::int64_t next_time_ = 0, next_audio_ = 0;
    int no_sound_ = 0;               // pictures in a row, up to the last, that came without sound
    std::deque<std::chrono::steady_clock::time_point> fills_;   // the last ones, see fill_for()
    // Reopening after a signal loss.
    bool realign_ = false;    // the signal is back; drop frames until next() reopens
    bool starting_ = false;   // realign_ is the reopen after the start
    bool distrusted_ = false; // realign_ is from distrust()
    bool resetting_ = false;  // see resetting(); since resetting_from_
    std::chrono::steady_clock::time_point resetting_from_;
    bool reopened_ = false;
    int settled_ = 0, settle_need_ = 0;  // good frames since it came back, and how many to wait for
    int steady_ = 0;          // good frames delivered since the last reopen (capped)
    double base_s_ = 0;       // stream time of the inputs closed so far
    double end_s_ = 0;        // end of the last frame on the card's stream clock
    std::string reopen_error_;
    // The format the card detected, when it is not mode_, and since when.
    std::optional<Mode> detected_;
    std::chrono::steady_clock::time_point detected_from_;
    std::string refused_;     // the format the card would not open
    // An input that keeps losing its signal is closed for a while, see
    // InputGroup::rest().
    std::deque<std::chrono::steady_clock::time_point> returns_;   // of the signal, lately
    bool want_rest_ = false, resting_ = false;
    bool had_signal_ = false;            // since it was opened (after a rest: again)
    bool on_trial_ = false;   // opened again after a rest, at trial_from_
    std::chrono::steady_clock::time_point trial_from_;
    double rest_for_s_ = 0;   // the last rest
    std::chrono::steady_clock::time_point rest_until_;
    std::chrono::steady_clock::time_point switch_on_at_{};   // next()'s own: the next try
    // The sound stream is switched off and on only if it carried sound lately:
    // one the router has switched off stays off.
    std::optional<std::chrono::steady_clock::time_point> last_sound_;
    std::mutex sound_m_;       // one Input::restart_sound() at a time
    double sound_from_s_ = 0;  // stream time from which the sound counts, after such a switch (0: all)
    // Then it is switched once more, and counts kSoundBackS after that. The card
    // displaces the sound of an input when another one joins the stream it
    // receives, and the switch while it is closed does not put that right
    // (docs/FINDINGS.md 6.21).
    bool sound_again_ = false;
    std::chrono::steady_clock::time_point last_callback_ = std::chrono::steady_clock::now();
    Stats stats_;
    transport::Timer timer_;

    // next() state: the frame handed out is valid until the following call.
    Item current_;
    bool field_pending_ = false;        // interlaced: its second field, before the audio
    bool audio_pending_ = false;
    std::vector<std::uint8_t> luma_;
    std::vector<std::uint8_t> chroma_;  // preview colour, only while wanted (Cb then Cr)
    std::vector<double> audio_;
};

}  // namespace valid::decklink
