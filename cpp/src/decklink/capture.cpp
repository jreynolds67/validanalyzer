#include "valid/decklink/capture.hpp"

#include "valid/decklink/v210.hpp"
#include "valid/utc.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <utility>

namespace valid::decklink {

namespace {
// After a signal loss: good frames in a row before the input is reopened
// (half a second), doubled while reopening does not bring a steady signal.
constexpr int kSettleFrames = 30, kSettleFramesMax = 480;
// After distrust(): two seconds, longer than its caller takes to repeat it.
constexpr int kDistrustFrames = 120;
// Sound this recently: its stream is switched off and on with a reopen.
constexpr std::chrono::seconds kSoundLately{10};
// An input the card has not called for this long is not waited for.
constexpr std::chrono::seconds kNoCallback{1};
// resetting() at most.
constexpr std::chrono::seconds kLongestReset{15};
// The card's word on a new format stands this long before it is followed: a
// source being switched can go through several.
constexpr std::chrono::milliseconds kFormatStands{500};
// Good frames after a reopen that count as steady again.
constexpr int kSteadyFrames = 120;
// Sound missing for at most two pictures at 59.94 is filled with silence, this
// often in a minute; more often, something is wrong and the reading restarts.
constexpr double kFillMaxS = 0.034;
constexpr std::size_t kFillsPerMinute = 3;
// An input whose signal came back this often within this time is closed for a
// while (InputGroup::rest), twice as long each time until it held for
// kTrial (one more loss before that is enough). Someone going through sources makes fewer takes than that.
constexpr std::size_t kReturns = 5;
constexpr std::chrono::seconds kReturnsWithin{90}, kTrial{120};
constexpr double kRestMaxS = 240;
// Between tries to switch a refused stream on.
constexpr std::chrono::seconds kSwitchOnEvery{5};
}  // namespace

DeckLinkSource::DeckLinkSource(CaptureOptions opt) : opt_(std::move(opt)) {
    try {
        const Mode mode = find_mode(opt_.mode);
        card_ = opt_.card ? opt_.card : open_card(opt_.device);
        dev_ = card_->info();
        if (!dev_.can_capture) throw CardError(dev_.describe() + " cannot capture");
        // Spec 5.2b: fewer channels than the profile needs is a configuration
        // error to name at startup, never a silent NO_TONE later.
        if (dev_.max_audio_channels && dev_.max_audio_channels < opt_.audio_channels)
            throw CardError(dev_.describe() + " delivers at most " + std::to_string(dev_.max_audio_channels) +
                            " audio channels on one input; " + std::to_string(opt_.audio_channels) +
                            " are required (check the ST 2110-30 flow in Desktop Video Setup)");
        class_ = dev_.id == "mock" ? "mock" : "decklink";
        use_mode(mode);
        if (opt_.reopen_after_start_frames > 0) {
            realign_ = starting_ = resetting_ = true;
            resetting_from_ = std::chrono::steady_clock::now();
            settle_need_ = opt_.reopen_after_start_frames;
        }
        input_ = card_->open_input();
        open_input(mode_);
    } catch (const CardError& e) {
        throw source::SourceError(std::string("decklink: ") + e.what());
    }
    if (!opt_.group) opt_.group = std::make_shared<InputGroup>();
    opt_.group->add(*this);
}

void DeckLinkSource::use_mode(const Mode& m) {
    mode_ = m;
    fmt_.width = m.width;
    fmt_.height = m.height;
    fmt_.fps_num = m.fps_num * fields();
    fmt_.fps_den = m.fps_den;
    fmt_.progressive = m.progressive;
    fmt_.by_field = !m.progressive;
    fmt_.sample_rate = 48000;
    fmt_.audio_channels = opt_.audio_channels;
    luma_.assign(std::size_t(m.width) * m.height, 0);
    timer_ = transport::Timer(m.width, m.height, m.fps_num, m.fps_den);
}

DeckLinkSource::~DeckLinkSource() {
    opt_.group->remove(*this);
    {
        std::lock_guard<std::mutex> lk(m_);
        opt_.block_when_full = false;  // release a callback waiting for room
    }
    cv_.notify_all();
    if (input_) input_->stop();
}

profile::InputFormat DeckLinkSource::format() const {
    std::lock_guard<std::mutex> lk(m_);
    return fmt_;
}

std::string DeckLinkSource::describe() const {
    std::lock_guard<std::mutex> lk(m_);
    return std::string(class_ == std::string("mock") ? "mock card " : "DeckLink ") + dev_.describe() + ", " + mode_.name +
           ", " + std::to_string(opt_.audio_channels) + " ch";
}

transport::Reading DeckLinkSource::transport() const {
    std::lock_guard<std::mutex> lk(m_);
    return timer_.reading();
}

void DeckLinkSource::set_ptp_status(std::optional<bool> locked, std::optional<long long> margin_ns) {
    std::lock_guard<std::mutex> lk(m_);
    timer_.set_ptp(locked, margin_ns);
}

DeckLinkSource::Stats DeckLinkSource::stats() const {
    std::lock_guard<std::mutex> lk(m_);
    return stats_;
}

std::optional<double> DeckLinkSource::closed_for_s() const {
    std::lock_guard<std::mutex> lk(m_);
    if (!resting_) return std::nullopt;
    return std::max(0.0, std::chrono::duration<double>(rest_until_ - std::chrono::steady_clock::now()).count());
}

void DeckLinkSource::push_discontinuity(const std::string& why, std::int64_t time, std::int64_t timescale) {
    Item it;
    it.kind = Item::Kind::Discontinuity;
    it.time = time;
    it.timescale = timescale;
    it.text = why;
    it.base_s = base_s_;
    q_.push_back(std::move(it));
    cv_.notify_all();
}

// The reader is so far behind that the queue is full. Dropping only the
// newest frame would leave it behind: the next one would be lost as well, and
// each loss restarts the measurement. Everything waiting is dropped instead,
// and one discontinuity puts the reader on the present.
void DeckLinkSource::catch_up(std::int64_t time, std::int64_t timescale) {
    long long dropped = 0;
    std::erase_if(q_, [&](Item& i) {
        if (i.kind == Item::Kind::Discontinuity) return false;
        pool_.push_back(std::move(i));
        ++dropped;
        return true;
    });
    frames_queued_ = 0;   // on_frame() is the only one to reserve slots, and has none open
    stats_.dropped_overflow += dropped;
    // Not read yet since the last time: still one.
    for (const Item& i : q_)
        if (i.caught_up) dropped += i.dropped;
    std::erase_if(q_, [](const Item& i) { return i.caught_up; });
    push_discontinuity("capture overflow: " + std::to_string(dropped) + " frame(s) dropped, reader behind", time, timescale);
    q_.back().caught_up = true;
    q_.back().dropped = dropped;
}

long DeckLinkSource::fill_for(const CapturedFrame& f) {
    const std::int64_t gap = f.audio_time - next_audio_;
    if (no_sound_ < 1 || f.timescale <= 0 || f.audio_channels != opt_.audio_channels) return 0;
    const double expected = double(no_sound_) * double(f.duration) / double(f.timescale) * f.sample_rate;
    if (expected > kFillMaxS * f.sample_rate || std::abs(double(gap) - expected) > 1.5) return 0;
    const auto now = std::chrono::steady_clock::now();
    while (!fills_.empty() && now - fills_.front() > std::chrono::minutes(1)) fills_.pop_front();
    if (fills_.size() >= kFillsPerMinute) return 0;
    fills_.push_back(now);
    ++stats_.sound_filled;
    return long(gap);
}

void DeckLinkSource::on_frame(const CapturedFrame& f) {
    // The card calls back once the whole frame is in: its first line came
    // in a frame earlier (Latency is timed from there, as the QR's T is).
    // The card layer's own time is better: it leaves out the handover too.
    const std::int64_t host_ns = f.host_ns != 0 ? f.host_ns
        : utc::system_ns() - (f.timescale > 0 && f.duration > 0 ? f.duration * 1'000'000'000LL / f.timescale : 0);
    const std::size_t samples = f.audio ? std::size_t(f.audio_frames) * std::size_t(f.audio_channels) : 0;
    const bool sound = std::any_of(f.audio, f.audio + samples, [](std::int32_t s) { return s != 0; });
    bool sound_counts = true;
    long fill = 0;
    Item it;
    {
        std::unique_lock<std::mutex> lk(m_);
        last_callback_ = std::chrono::steady_clock::now();
        if (sound) last_sound_ = last_callback_;
        if (f.timescale > 0) end_s_ = double(f.time + f.duration) / double(f.timescale);
        // Transport timing: every frame the card stamps, before any frame is
        // dropped for the reader's sake (it does not depend on the picture).
        if (f.no_signal) timer_.reset();
        else if (f.has_rtp) timer_.on_frame(f.rtp90k, transport::host_tai_s());
        else timer_.on_unstamped_frame();
        if (f.no_signal) {
            ++stats_.no_signal_frames;
            if (!in_no_signal_) {
                in_no_signal_ = true;
                push_discontinuity("no input signal", f.time, f.timescale);
                q_.back().signal_lost = true;
            }
            have_prev_ = false;
            settled_ = 0;
            return;
        }
        if (in_no_signal_) {
            in_no_signal_ = false;
            push_discontinuity("input signal restored", f.time, f.timescale);
            if (last_callback_ - trial_from_ > kTrial) on_trial_ = false;
            if (had_signal_) returns_.push_back(last_callback_);
            while (!returns_.empty() && last_callback_ - returns_.front() > kReturnsWithin) returns_.pop_front();
            want_rest_ = on_trial_ ? had_signal_ : returns_.size() >= kReturns;
            if (want_rest_) cv_.notify_all();
            // Measured on the DeckLink IP HD Optical: when the picture is
            // interrupted while capture runs, the card's audio and video
            // stream times come back apart by whole frames, a steady but
            // wrong A/V reading. Only reopening the input realigns them, so
            // nothing is read until next() has done that.
            if (!realign_) {
                settle_need_ = steady_ < kSteadyFrames && reopened_ ? std::min(2 * settle_need_, kSettleFramesMax)
                                                                    : kSettleFrames;
                realign_ = true;
            }
            settled_ = 0;
        }
        had_signal_ = true;
        if (realign_) {
            have_prev_ = false;
            if (++settled_ == settle_need_) cv_.notify_all();
            return;
        }
        if (steady_ < kSteadyFrames) ++steady_;
        if (f.width != mode_.width || f.height != mode_.height) {
            push_discontinuity("card delivered " + std::to_string(f.width) + "x" + std::to_string(f.height) +
                                   ", expected " + mode_.name + "; frame ignored",
                               f.time, f.timescale);
            have_prev_ = false;
            return;
        }
        // A frame can arrive without an audio packet (the SDK passes none at
        // times). It moves no audio clock: the next packet is checked
        // against the last one that came, so a lost packet is one gap, and a
        // late-delivered one is no gap at all. Seen on the DeckLink IP HD
        // Optical every few minutes: the sound of a picture or two is lost
        // and the rest is in its place. Silence takes its place then, which
        // the reader is told not to time (source::Unit::missing); any other
        // gap starts the measurement again.
        // While its sound stream comes back (restart_sound) an input
        // delivers pictures only: what sound there is can be the old.
        if (sound_from_s_ > 0) {
            sound_counts = f.timescale > 0 && double(f.time) / double(f.timescale) >= sound_from_s_;
            if (sound_counts && sound_again_) sound_counts = false;   // next() switches it first
            if (sound_counts) {
                sound_from_s_ = 0;
                have_audio_prev_ = false;
                push_discontinuity("the input's sound counts again, its stream was switched off and on", f.time, f.timescale);
            }
        }
        if (steady_ > kSettleFrames && sound_counts) resetting_ = false;
        const bool has_audio = sound_counts && f.audio && f.audio_frames > 0;
        if (!have_prev_) have_audio_prev_ = false;
        if (have_prev_) {
            if (f.time != next_time_ && f.duration > 0) {
                const long long missing = (f.time - next_time_) / f.duration;
                stats_.dropped_card += missing > 0 ? missing : 0;
                push_discontinuity("card stream time jumped by " + std::to_string(missing) + " frame(s)", f.time,
                                   f.timescale);
                have_audio_prev_ = false;  // that discontinuity covers the audio too
            } else if (has_audio && have_audio_prev_ && f.audio_time != next_audio_ && (fill = fill_for(f)) == 0) {
                ++stats_.audio_gaps;
                push_discontinuity("audio packet time not contiguous (" + std::to_string(f.audio_time - next_audio_) +
                                       " samples)",
                                   f.time, f.timescale);
            }
        }
        have_prev_ = true;
        next_time_ = f.time + f.duration;
        no_sound_ = has_audio ? 0 : no_sound_ + 1;
        if (has_audio) {
            next_audio_ = f.audio_time + f.audio_frames;
            have_audio_prev_ = true;
        }

        if (frames_queued_ >= opt_.queue_frames) {
            if (opt_.block_when_full) {
                cv_.wait(lk, [&] { return frames_queued_ < opt_.queue_frames || !opt_.block_when_full || stopped(); });
            }
            if (frames_queued_ >= opt_.queue_frames) {
                catch_up(f.time, f.timescale);
                fill = 0;   // the sound starts here
            }
        }
        if (!pool_.empty()) {
            it = std::move(pool_.back());
            pool_.pop_back();
        }
        ++frames_queued_;  // reserve the slot; filled outside the lock
        ++stats_.frames;
        it.base_s = base_s_;
    }
    // Copy only (spec 5.3).
    it.kind = Item::Kind::Frame;
    it.host_ns = host_ns;
    it.time = f.time;
    it.timescale = f.timescale;
    it.row_bytes = f.row_bytes;
    it.v210.assign(f.v210, f.v210 + std::size_t(f.row_bytes) * f.height);
    it.audio_frames = f.audio && sound_counts ? f.audio_frames : 0;
    it.sample_rate = f.sample_rate;
    it.audio.assign(std::size_t(fill) * f.audio_channels, 0);
    it.audio.insert(it.audio.end(), f.audio, f.audio + std::size_t(it.audio_frames) * f.audio_channels);
    it.audio_frames += fill;
    it.audio_missing = fill;
    it.audio_time = f.audio_time - fill;
    if (f.audio_channels != opt_.audio_channels) it.audio_frames = 0;  // refused at start; never mix layouts
    {
        std::lock_guard<std::mutex> lk(m_);
        q_.push_back(std::move(it));
    }
    cv_.notify_all();
}

void DeckLinkSource::on_format_change(const Mode* detected, const std::string& what) {
    std::lock_guard<std::mutex> lk(m_);
    const std::string got = detected ? detected->name : what;
    timer_.reset();
    have_prev_ = false;
    const bool ours = detected && detected->name == mode_.name;
    const bool follow = detected && !ours && detected->name != refused_;
    if (ours || follow) refused_.clear();
    if (follow) {
        detected_ = *detected;
        detected_from_ = std::chrono::steady_clock::now();
        cv_.notify_all();
    } else {
        detected_.reset();
    }
    push_discontinuity(ours     ? "the card detected the input's format again: " + got
                       : follow ? "input format changed to " + got
                                : "input format changed to " + got + ", which this input cannot take; it stays at " + mode_.name,
                       next_time_, mode_.fps_num);
}

void DeckLinkSource::on_status(const std::string& what) {
    std::lock_guard<std::mutex> lk(m_);
    push_discontinuity(what, next_time_, mode_.fps_num);
}

void DeckLinkSource::distrust(const std::string& why, bool launch) {
    std::lock_guard<std::mutex> lk(m_);
    if (launch) {
        resetting_ = true;
        resetting_from_ = std::chrono::steady_clock::now();
    }
    // One without a signal is reopened when that comes back, and must count
    // as the one that lost it (InputGroup::reopen).
    if (in_no_signal_ && !launch) return;
    if (!realign_) {
        push_discontinuity(why, next_time_, mode_.fps_num);
        settle_need_ = kDistrustFrames;
        realign_ = true;
        distrusted_ = true;
    }
    settled_ = 0;
}

bool DeckLinkSource::resetting() const {
    std::lock_guard<std::mutex> lk(m_);
    return resetting_ && std::chrono::steady_clock::now() - resetting_from_ < kLongestReset;
}

void InputGroup::add(DeckLinkSource& s) {
    std::lock_guard<std::mutex> lk(m_);
    members_.push_back(&s);
}

void InputGroup::remove(DeckLinkSource& s) {
    std::lock_guard<std::mutex> lk(m_);
    std::erase(members_, &s);
}

bool InputGroup::reopen(DeckLinkSource& first) {
    std::lock_guard<std::mutex> lk(m_);
    // Another one's call may have reopened it, or its signal is gone again.
    if (const auto r = first.ready(); r != DeckLinkSource::Ready::Yes) return r == DeckLinkSource::Ready::Running;
    std::vector<DeckLinkSource*> now;
    bool all = true;
    for (auto* s : members_) {
        const auto r = s->ready();
        if (r == DeckLinkSource::Ready::Yes) now.push_back(s);
        else if (r != DeckLinkSource::Ready::Dark) all = false;
        if (r == DeckLinkSource::Ready::Running)
            s->distrust("the card's other input was interrupted, which can put received sound out of place");
    }
    if (!all) return false;
    // Not under a source's m_: stop() waits for a callback in progress. No
    // callback runs between stop() and start().
    for (auto* s : now) s->input_->stop();
    // One whose signal never went, beside one whose signal did.
    const auto kept = [](DeckLinkSource* s) {
        std::lock_guard<std::mutex> ls(s->m_);
        return s->distrusted_ && !s->resetting_;
    };
    const bool lost = std::any_of(now.begin(), now.end(), [&](DeckLinkSource* s) { return !kept(s); });
    for (auto* s : now) s->restart_sound(lost && kept(s));
    for (auto* s : now) s->reset_clock();
    for (auto* s : now) s->restart();
    return true;
}

bool InputGroup::rest(DeckLinkSource& s) {
    std::lock_guard<std::mutex> lk(m_);
    if (std::none_of(members_.begin(), members_.end(), [&](DeckLinkSource* o) { return o != &s && o->ready() != DeckLinkSource::Ready::Dark; }))
        return false;
    s.input_->stop();
    {
        std::lock_guard<std::mutex> ls(s.m_);
        s.rest_for_s_ = s.on_trial_ ? std::min(2 * s.rest_for_s_, kRestMaxS) : s.opt_.rest_s;
        s.rest_until_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::llround(1e3 * s.rest_for_s_));
        s.resting_ = true;
        s.settled_ = 0;
        s.push_discontinuity("this input's signal keeps coming and going: the input is closed for " +
                                 std::to_string(std::lround(s.rest_for_s_)) + " s, so that the other one can be read",
                             s.next_time_, s.mode_.fps_num);
    }
    // Its last return may have moved their sound without a reopen after it.
    for (auto* o : members_)
        if (o != &s && o->ready() == DeckLinkSource::Ready::Running)
            o->distrust("the card's other input was interrupted, which can put received sound out of place");
    return true;
}

void InputGroup::wake(DeckLinkSource& s) {
    std::lock_guard<std::mutex> lk(m_);
    s.reset_clock("this input is opened again, to see if its signal holds");
    {
        std::lock_guard<std::mutex> ls(s.m_);
        s.resting_ = false;
        s.detected_.reset();   // the card says it again
        s.on_trial_ = true;
        s.trial_from_ = std::chrono::steady_clock::now();
        s.had_signal_ = false;
        s.returns_.clear();
        s.in_no_signal_ = false;
        s.realign_ = true;   // reopened with the others once it was steady
        s.settle_need_ = kSettleFrames;
    }
    s.restart();
}

void InputGroup::follow(DeckLinkSource& s) {
    std::lock_guard<std::mutex> lk(m_);
    Mode to, from;
    {
        std::lock_guard<std::mutex> ls(s.m_);
        if (!s.detected_) return;
        to = *std::exchange(s.detected_, std::nullopt);
        from = s.mode_;
    }
    s.input_->stop();   // no callback from here to start()
    s.reset_clock("the input is opened in its source's new format, " + to.name);
    const auto open = [&](const Mode& m) {
        {
            std::lock_guard<std::mutex> ls(s.m_);
            s.use_mode(m);
            s.had_signal_ = s.in_no_signal_ = false;
            s.realign_ = true;   // reopened with the others once it is steady
            s.settle_need_ = kSettleFrames;
        }
        s.open_input(m);
    };
    try {
        open(to);
        std::lock_guard<std::mutex> ls(s.m_);
        s.push_discontinuity("input format is now " + to.name, 0, to.fps_num);
        s.q_.back().format = s.fmt_;
        // It interrupts the others like a signal that comes back.
        const auto now = std::chrono::steady_clock::now();
        s.returns_.push_back(now);
        while (now - s.returns_.front() > kReturnsWithin) s.returns_.pop_front();
        s.want_rest_ = s.returns_.size() >= kReturns;
    } catch (const CardError& e) {
        s.input_->stop();
        {
            std::lock_guard<std::mutex> ls(s.m_);
            s.refused_ = to.name;
            s.push_discontinuity("the card refused " + to.name + " (" + e.what() + "); the input stays at " + from.name, 0, from.fps_num);
        }
        try {
            open(from);
        } catch (const CardError& again) {
            std::lock_guard<std::mutex> ls(s.m_);
            s.reopen_error_ = std::string("decklink: reopening the input failed: ") + again.what();
        }
    }
}

DeckLinkSource::Ready DeckLinkSource::ready() const {
    std::lock_guard<std::mutex> lk(m_);
    if (resting_) return Ready::Dark;
    if (in_no_signal_ || std::chrono::steady_clock::now() - last_callback_ > kNoCallback) return Ready::Dark;
    if (!realign_) return Ready::Running;
    return settled_ >= settle_need_ ? Ready::Yes : Ready::No;
}

void DeckLinkSource::reset_clock(const std::string& why) {
    std::lock_guard<std::mutex> lk(m_);
    // The card's stream clock starts again at 0: carry the source's on,
    // by a number of frames that is also a whole number of samples.
    long long step = 1;
    while (step * mode_.fps_den * fmt_.sample_rate % mode_.fps_num != 0) ++step;
    const double step_s = double(step) * mode_.fps_den / mode_.fps_num;
    base_s_ += std::ceil(end_s_ / step_s - 1e-6) * step_s;
    end_s_ = 0;
    realign_ = false;
    settled_ = 0;
    steady_ = 0;
    reopened_ = !starting_;
    have_prev_ = false;
    have_audio_prev_ = false;
    next_time_ = 0;
    timer_.reset();
    ++stats_.reopens;
    push_discontinuity(!why.empty()  ? why
                       : starting_   ? "input reopened once after the start"
                       : distrusted_ ? "input reopened to put its sound back in place"
                                     : "input reopened after the signal came back", 0, mode_.fps_num);
    q_.back().clock_restarted = true;
    starting_ = distrusted_ = false;
    last_callback_ = std::chrono::steady_clock::now();
}

void DeckLinkSource::restart_sound(bool again) {
    {
        std::lock_guard<std::mutex> lk(m_);
        sound_from_s_ = 0;
        sound_again_ = false;
        // Silent because the card refused to switch it on: not the router's doing.
        if (!input_->streams_off() && (!last_sound_ || std::chrono::steady_clock::now() - *last_sound_ > kSoundLately)) return;
    }
    std::string error;
    bool done = false;
    try {
        std::lock_guard<std::mutex> one(sound_m_);
        done = input_->restart_sound();
    } catch (const CardError& e) {
        error = e.what();
    }
    std::lock_guard<std::mutex> lk(m_);
    if (done) {
        sound_from_s_ = kSoundBackS;
        sound_again_ = again;
        ++stats_.sound_restarts;
    }
    if (!error.empty()) push_discontinuity("switching the input's sound stream off and on failed: " + error, next_time_, mode_.fps_num);
}

std::optional<double> DeckLinkSource::restart_sound_running(std::string& why) {
    why.clear();
    {
        std::lock_guard<std::mutex> lk(m_);
        if (realign_ || in_no_signal_ || sound_from_s_ > 0) return std::nullopt;   // a reopen does it
    }
    try {
        std::lock_guard<std::mutex> one(sound_m_);
        if (!input_->restart_sound()) return std::nullopt;
    } catch (const CardError& e) {
        why = e.what();
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lk(m_);
    ++stats_.sound_restarts;
    return base_s_ + end_s_;
}

void DeckLinkSource::restart_sound_again() {
    std::string error;
    bool done = false;
    try {
        std::lock_guard<std::mutex> one(sound_m_);
        done = input_->restart_sound();
    } catch (const CardError& e) {
        error = e.what();
    }
    std::lock_guard<std::mutex> lk(m_);
    sound_again_ = false;
    if (done) {
        sound_from_s_ = end_s_ + kSoundBackS;
        ++stats_.sound_restarts;
    }
    if (!error.empty()) push_discontinuity("switching the input's sound stream off and on failed: " + error, next_time_, mode_.fps_num);
}

void DeckLinkSource::switch_on() {
    const auto now = std::chrono::steady_clock::now();
    if (!input_->streams_off() || now < switch_on_at_) return;
    switch_on_at_ = now + kSwitchOnEvery;
    bool on = false;
    try {
        std::lock_guard<std::mutex> one(sound_m_);
        on = input_->switch_on();
    } catch (const CardError&) {
    }
    if (!on) return;
    std::lock_guard<std::mutex> lk(m_);
    sound_from_s_ = end_s_ + kSoundBackS;
    last_sound_ = now;   // a reopen before it is heard does not take it for the router's
    push_discontinuity("the card switched the input's stream on again, which it had refused", next_time_, mode_.fps_num);
}

void DeckLinkSource::restart() {
    std::lock_guard<std::mutex> one(sound_m_);
    try {
        open_input(mode_);
    } catch (const CardError& e) {
        std::lock_guard<std::mutex> lk(m_);
        reopen_error_ = std::string("decklink: reopening the input failed: ") + e.what();
    }
}

void DeckLinkSource::open_input(const Mode& m) {
    if (opt_.last_routes) input_->remember(opt_.last_routes(input_id()));
    input_->start(m, opt_.audio_channels, *this);
}

std::optional<st2110::CardReport> DeckLinkSource::ip_report() const {
    auto r = card_->ip_report();
    if (opt_.note_routes)
        if (const auto now = routes_of(r); now != Routes{}) opt_.note_routes(input_id(), now);
    return r;
}

source::Unit DeckLinkSource::picture(int field) {
    source::Unit u;
    const int only = mode_.progressive ? -1 : field;
    unpack_luma8(current_.v210.data(), current_.row_bytes, mode_.width, mode_.height, luma_.data(), only);
    u.kind = source::Unit::Kind::Frame;
    u.t_s = current_.base_s + double(current_.time) / double(current_.timescale);
    u.host_ns = current_.host_ns;
    if (field > 0) {   // half a frame after the first
        const double half_s = 0.5 * mode_.fps_den / mode_.fps_num;
        u.t_s += half_s;
        u.host_ns += std::llround(1e9 * half_s);
    }
    u.frame = {luma_.data(), mode_.width, mode_.height, mode_.width};
    if (want_color()) {
        const int cw = mode_.width / 2, ch = (mode_.height + 1) / 2;
        chroma_.resize(2 * std::size_t(cw) * std::size_t(ch));
        unpack_chroma420_8(current_.v210.data(), current_.row_bytes, mode_.width, mode_.height, chroma_.data(),
                           chroma_.data() + std::size_t(cw) * std::size_t(ch), only);
        u.frame.cb = chroma_.data();
        u.frame.cr = chroma_.data() + std::size_t(cw) * std::size_t(ch);
        u.frame.chroma_width = cw;
        u.frame.chroma_height = ch;
        u.frame.chroma_stride = cw;
    }
    return u;
}

source::Unit DeckLinkSource::next() {
    source::Unit u;
    if (field_pending_) {
        field_pending_ = false;
        return picture(1);
    }
    if (audio_pending_) {
        audio_pending_ = false;
        if (current_.audio_frames > 0) {
            const std::size_t n = current_.audio.size();
            audio_.resize(n);
            // 24-bit samples left-justified in int32 -> [-1, 1), as the
            // loopback and ffmpeg's s24 decode do.
            for (std::size_t i = 0; i < n; ++i) audio_[i] = current_.audio[i] / 2147483648.0;
            u.kind = source::Unit::Kind::Audio;
            u.t_s = current_.base_s + double(current_.audio_time) / current_.sample_rate;
            u.audio = std::span<const double>(audio_.data(), n);
            u.channels = opt_.audio_channels;
            u.missing = std::size_t(current_.audio_missing);
            return u;
        }
    }

    std::unique_lock<std::mutex> lk(m_);
    if (current_.kind == Item::Kind::Frame && !current_.v210.empty()) {
        pool_.push_back(std::move(current_));
        current_ = Item{};
    }
    for (;;) {
        if (!reopen_error_.empty()) throw source::SourceError(reopen_error_);
        if (input_->streams_off()) {
            lk.unlock();
            switch_on();
            lk.lock();
        }
        if (sound_again_ && !realign_ && !in_no_signal_ && end_s_ >= sound_from_s_) {
            lk.unlock();
            restart_sound_again();
            lk.lock();
        }
        if (!q_.empty()) break;
        if (stopped()) {
            u.text = "stopped";
            return u;
        }
        if (want_rest_ || (resting_ && std::chrono::steady_clock::now() >= rest_until_)) {
            const bool rest = std::exchange(want_rest_, false);
            lk.unlock();
            if (rest) opt_.group->rest(*this);
            else opt_.group->wake(*this);
            lk.lock();
            continue;
        }
        if (detected_ && !resting_ && std::chrono::steady_clock::now() - detected_from_ >= kFormatStands) {
            lk.unlock();
            opt_.group->follow(*this);
            lk.lock();
            continue;
        }
        // The queue is empty: everything from before the loss was read.
        if (realign_ && settled_ >= settle_need_) {
            lk.unlock();
            const bool done = opt_.group->reopen(*this);
            lk.lock();
            if (done) continue;
        }
        cv_.wait_for(lk, std::chrono::milliseconds(50));
    }
    current_ = std::move(q_.front());
    q_.pop_front();
    if (current_.kind == Item::Kind::Discontinuity) {
        u.kind = source::Unit::Kind::Discontinuity;
        u.t_s = current_.base_s + double(current_.time) / double(current_.timescale);
        u.text = current_.text;
        u.clock_restarted = current_.clock_restarted;
        u.signal_lost = current_.signal_lost;
        u.caught_up = current_.caught_up;
        u.format = current_.format;
        return u;
    }
    --frames_queued_;
    lk.unlock();
    cv_.notify_all();  // room for a blocked lockstep callback

    audio_pending_ = true;
    field_pending_ = !mode_.progressive;
    return picture(0);
}

}  // namespace valid::decklink
