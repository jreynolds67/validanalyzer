#include "valid/qrmon.hpp"

#include "valid/gen/qr_beacon.hpp"
#include "valid/json.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace valid::qrmon {

bool Source::time_usable() const {
    if (!last_time || last_time->ns == 0) return false;
    return is_glass() ? last_time->glass_synced() : true;
}

std::string describe(const Source& s) {
    std::string out = s.is_glass() ? "Glass " : "";
    if (s.device) {
        out += s.device->model;
        if (s.is_glass())
            out += " (" + std::string(s.device->model.rfind("iPad", 0) == 0 || s.device->model.rfind("iPhone", 0) == 0 ? "iOS " : "OS ") +
                   s.device->os_string() + ", Glass " + s.device->software_string() + ")";
        else
            out += " " + s.device->software_string() + (s.device->serial != 0xffff ? " #" + std::to_string(s.device->serial) : "");
    } else {
        out += s.is_glass() ? "phone" : "MatchBox generator";
    }
    return out + " [" + s.id + "]";
}

Monitor::Monitor(Options o) : opt_(o), finder_(std::make_unique<qr::Finder>()) {}
Monitor::~Monitor() {
    {
        std::lock_guard lk(m_);
        quit_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void Monitor::search_loop() {
    std::unique_lock lk(m_);
    for (;;) {
        cv_.wait(lk, [&] { return quit_ || (busy_ && !ready_); });
        if (quit_) return;
        lk.unlock();
        std::vector<qr::Found> found;
        try {
            found = finder_->find(pixels_.data(), width_, height_, width_);
        } catch (const std::exception&) {
            // As a frame with no code in it.
        }
        lk.lock();
        found_ = std::move(found);
        ready_ = true;
        cv_.notify_all();
    }
}

void Monitor::reset() {
    {
        // A search still running is of a frame from before.
        std::unique_lock lk(m_);
        cv_.wait(lk, [&] { return !busy_ || ready_; });
        busy_ = ready_ = false;
        found_.clear();
    }
    sources_.clear();
    epochs_.clear();
    frames_ = 0;
    latest_s_ = 0;
}

void Monitor::file_all(const std::vector<qr::Found>& found, double t_s) {
    for (const auto& w : found)
        if (const auto m = qr::parse(w.payload)) file(*m, w, t_s);
}

void Monitor::push(const video::Frame& f, double t_s) {
    const bool due = frames_++ % std::max(1, opt_.every_n_frames) == 0;
    if (opt_.background) {
        std::vector<qr::Found> found;
        double found_t = 0;
        bool idle = false;
        {
            std::lock_guard lk(m_);
            if (ready_) {
                found.swap(found_);
                found_t = search_t_;
                busy_ = ready_ = false;
            }
            idle = !busy_;
        }
        file_all(found, found_t);
        if (due && idle) {
            // The thread does not touch these until busy_ is set.
            width_ = f.width;
            height_ = f.height;
            search_t_ = t_s;
            pixels_.resize(static_cast<std::size_t>(f.width) * static_cast<std::size_t>(f.height));
            for (int y = 0; y < f.height; ++y)
                std::copy_n(f.data + y * f.stride, f.width, pixels_.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(f.width));
            if (!thread_.joinable()) thread_ = std::thread([this] { search_loop(); });
            {
                std::lock_guard lk(m_);
                busy_ = true;
            }
            cv_.notify_all();
        }
    }
    latest_s_ = t_s;
    if (!due) return;
    if (!opt_.background) file_all(finder_->find(f.data, f.width, f.height, static_cast<int>(f.stride)), t_s);
    for (auto it = sources_.begin(); it != sources_.end();) {
        if (t_s - it->second.last_seen_s > opt_.forget_s || t_s < it->second.last_seen_s - 1.0) {
            events_.emplace_back(t_s, describe(it->second) + " out of picture");
            it = sources_.erase(it);
        } else {
            ++it;
        }
    }
}

void Monitor::file(const qr::Message& m, const qr::Found& where, double t_s) {
    if (m.is_tilt_warning()) {
        Source* near = nullptr;
        double best = 1e18;
        for (auto& [id, s] : sources_) {
            const double d = std::hypot(s.cx - where.cx(), s.cy - where.cy());
            if (d < best) {
                best = d;
                near = &s;
            }
        }
        if (near) {
            if (t_s - near->tilt_seen_s > 5) events_.emplace_back(t_s, describe(*near) + " tilted too far");
            near->tilt_seen_s = t_s;
        }
        return;
    }
    const std::string id = qr::hex(m.device_id, ":");
    auto [it, fresh] = sources_.try_emplace(id);
    Source& s = it->second;
    if (fresh) {
        s.id = id;
        s.magic = m.magic;
        s.first_seen_s = t_s;
    }
    s.last_seen_s = t_s;
    s.cx = where.cx();
    s.cy = where.cy();
    ++s.codes;
    bool described = false;
    for (const auto& f : m.fields) {
        switch (f.type) {
            case qr::field::kDevice:
                if (auto d = qr::device_of(f)) {
                    described = !s.device;
                    s.device = d;
                }
                break;
            case qr::field::kNetwork:
                if (!f.data.empty()) s.network = f.data[0];
                break;
            case qr::field::kCal:
                if (m.is_glass()) s.field04 = qr::field04_number(f);
                break;
            case qr::field::kTime:
            case qr::field::kNextTime: {
                const auto t = qr::time_of(f);
                if (!t) break;
                if (f.type == qr::field::kTime) {
                    const bool was = s.time_usable();
                    s.last_time = t;
                    if (was != s.time_usable() && s.device)
                        events_.emplace_back(t_s, describe(s) + (s.time_usable() ? " clock synced" : " clock not synced"));
                }
                // Usable times only, each once. A repeat of an older T is
                // Glass showing a stale code (the notes): skip it.
                const bool usable = t->ns != 0 && (m.is_glass() ? t->glass_synced() : true);
                const auto ns = static_cast<std::int64_t>(t->ns);
                if (usable && std::find(s.events.begin(), s.events.end(), ns) == s.events.end() &&
                    (s.events.empty() || ns > s.events.back())) {
                    s.events.push_back(ns);
                    while (s.events.size() > 8) s.events.pop_front();
                }
                break;
            }
            default:
                break;
        }
    }
    if (described) events_.emplace_back(t_s, describe(s) + " in picture");
}

namespace {

// An event seen here this long before T, or this long after, is not T's:
// clocks a little apart can put the picture slightly ahead, and a chain
// longer than this is not measured.
constexpr std::int64_t kEarliestNs = -200'000'000;
constexpr std::int64_t kLatestNs = 2'500'000'000;
// T is due (its event should have been measured) this long after it.
constexpr std::int64_t kDueNs = 3'000'000'000;
// Channels' epochs of one cycle share the picture's epoch to well within this.
constexpr std::int64_t kSameEpochNs = 20'000'000;

double median_of(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    const std::size_t n = v.size();
    return n % 2 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

}  // namespace

void Monitor::epoch(std::int64_t video_ns, std::optional<std::int64_t> audio_ns) {
    Epoch* e = nullptr;
    for (auto& x : epochs_)
        if (std::llabs(x.video_ns - video_ns) < kSameEpochNs) e = &x;
    if (!e) {
        // Older than all of a full list: the clock was set back, or stream
        // time was put on it anew. The events kept lie ahead of the present
        // ones, which would find no room.
        if (epochs_.size() >= 2 * kTimingCycles && video_ns < epochs_.front().video_ns) epochs_.clear();
        epochs_.push_back({video_ns, {}});
        std::sort(epochs_.begin(), epochs_.end(), [](const Epoch& a, const Epoch& b) { return a.video_ns < b.video_ns; });
        while (epochs_.size() > 2 * kTimingCycles) epochs_.pop_front();
        for (auto& x : epochs_)
            if (x.video_ns == video_ns) e = &x;
    }
    if (audio_ns && e->audio_ns.size() < 64) e->audio_ns.push_back(*audio_ns);
}

Timing Monitor::timing(const Source& s, std::int64_t now_utc_ns) const {
    Timing out;
    std::vector<double> video, audio;
    int due = 0;
    for (auto it = s.events.rbegin(); it != s.events.rend() && due < kTimingCycles; ++it) {
        const std::int64_t t = *it;
        const Epoch* best = nullptr;
        for (const auto& e : epochs_) {
            const std::int64_t d = e.video_ns - t;
            if (d >= kEarliestNs && d <= kLatestNs && (!best || d < best->video_ns - t)) best = &e;
        }
        if (!best && now_utc_ns - t < kDueNs) continue;  // not measured yet, and not due
        ++due;
        if (!best) continue;
        ++out.n;
        const double v = static_cast<double>(best->video_ns - t) / 1e6;
        video.push_back(v);
        if (!best->audio_ns.empty()) {
            std::vector<double> a;
            for (const auto ns : best->audio_ns) a.push_back(static_cast<double>(ns - t) / 1e6);
            const double am = median_of(std::move(a));
            audio.push_back(am);
        }
    }
    out.of = kTimingCycles;
    if (!video.empty()) out.video_ms = median_of(video);
    if (!audio.empty()) out.audio_ms = median_of(audio);
    return out;
}

const Source* Monitor::primary() const {
    const Source* best = nullptr;
    for (const auto* s : current())   // most codes first
        if (!best || (s->time_usable() && !best->time_usable())) best = s;
    return best;
}

std::vector<std::int64_t> Monitor::picture_events() const {
    std::vector<std::int64_t> v;
    for (const auto& e : epochs_) v.push_back(e.video_ns);
    return v;
}

std::optional<double> content_ms(const std::vector<std::int64_t>& input, const std::vector<std::int64_t>& ref) {
    std::vector<std::int64_t> in = input;
    std::sort(in.begin(), in.end());
    std::vector<double> d;
    for (auto it = in.rbegin(); it != in.rend() && static_cast<int>(d.size()) < kTimingCycles; ++it) {
        std::optional<std::int64_t> best;
        for (const auto r : ref)
            if (std::llabs(*it - r) <= kContentRangeNs && (!best || std::llabs(*it - r) < std::llabs(*it - *best))) best = r;
        if (best) d.push_back(static_cast<double>(*it - *best) / 1e6);
    }
    if (d.empty()) return std::nullopt;
    return median_of(std::move(d));
}

std::optional<double> content_ms(const Monitor& input, const Monitor& ref) {
    const auto a = input.current(), b = ref.current();
    if (!a.empty() || !b.empty()) {
        bool shared = false;
        for (const auto* x : a)
            for (const auto* y : b) shared = shared || x->id == y->id;
        if (!shared) return std::nullopt;
    }
    return content_ms(input.picture_events(), ref.picture_events());
}

utc::Quality source_quality(const Source& s) {
    utc::Quality q;
    if (!s.last_time || s.last_time->ns == 0) return q;
    const auto st = s.last_time->status;
    if (st[1] == 0x80) return q;
    q.kind = st[1] == 0x01 ? utc::Quality::Kind::Ptp : utc::Quality::Kind::Ntp;
    if (st[0] >= 0x80 && st[0] != 0xff) q.error_s = std::ldexp(1.0, static_cast<std::int8_t>(st[0]));
    return q;
}

utc::Quality source_quality(const Source& s, const utc::Quality& ours) {
    static const std::string own = qr::hex(gen::qr_host_device_id(), ":");
    return s.id == own ? ours : source_quality(s);
}

int clock_score(const Source& s, const utc::Quality& ours) {
    return std::min(utc::score(source_quality(s, ours)), utc::score(ours));
}

std::vector<const Source*> Monitor::sources() const {
    std::vector<const Source*> v;
    for (const auto& [id, s] : sources_) v.push_back(&s);
    std::sort(v.begin(), v.end(), [](const Source* a, const Source* b) { return a->codes > b->codes; });
    return v;
}

std::vector<const Source*> Monitor::current() const {
    auto v = sources();
    const auto unread = [&](const Source* s) { return latest_s_ - s->last_seen_s > kReadS; };
    if (!std::all_of(v.begin(), v.end(), unread)) std::erase_if(v, unread);
    return v;
}

std::vector<std::pair<double, std::string>> Monitor::take_events() {
    std::vector<std::pair<double, std::string>> e;
    e.swap(events_);
    return e;
}

std::string Monitor::json(double now_s, std::optional<std::int64_t> now_utc_ns, const utc::Quality& ours) const {
    std::string arr = "[";
    for (const auto* s : sources()) {
        json::Object o;
        o.add("id", s->id).add("kind", s->is_glass() ? "GLASS" : "MATCHBOX").add("description", describe(*s));
        if (s->device) {
            o.add("model", s->device->model).add("os", s->device->os_string()).add("software", s->device->software_string());
            if (s->device->serial != 0xffff) o.add("serial", static_cast<int>(s->device->serial));
        } else {
            o.add_null("model");
        }
        if (s->network) o.add("network", *s->network == 0x80 ? "offline" : *s->network == 0x02 ? "wifi" : *s->network == 0x01 ? "wired" : "other");
        else o.add_null("network");
        if (s->last_time) {
            char st[8];
            std::snprintf(st, sizeof st, "%02x %02x", s->last_time->status[0], s->last_time->status[1]);
            const auto sq = source_quality(*s, ours);
            o.add("clock_status", st).add("time_usable", s->time_usable())
                .add("clock", sq.kind == utc::Quality::Kind::Ptp ? "PTP" : sq.kind == utc::Quality::Kind::Ntp ? "NTP" : "none");
        } else {
            o.add_null("clock_status").add("time_usable", false);
        }
        if (s->field04) o.add("field04", static_cast<long long>(*s->field04));
        o.add("tilted", now_s - s->tilt_seen_s < 2.0).add("x", s->cx, 1).add("y", s->cy, 1).add("codes", s->codes)
            .add("seen_s", now_s - s->first_seen_s, 1);
        if (now_utc_ns && s->time_usable()) {
            const Timing tm = timing(*s, *now_utc_ns);
            o.add_raw("timing", json::Object().add("n", tm.n).add("of", tm.of).add("latency_ms", tm.video_ms, 2)
                                    .add("audio_ms", tm.audio_ms, 2).add("quality", clock_score(*s, ours))
                                    .add("source_score", utc::score(source_quality(*s, ours))).add("our_score", utc::score(ours)).str());
        } else {
            o.add_null("timing");
        }
        if (arr.size() > 1) arr += ',';
        arr += o.str();
    }
    return json::Object().add_raw("sources", arr + "]").str();
}

}  // namespace valid::qrmon
