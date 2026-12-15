#include "valid/qrmon.hpp"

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
Monitor::~Monitor() = default;

void Monitor::reset() {
    sources_.clear();
    frames_ = 0;
}

void Monitor::push(const video::Frame& f, double t_s) {
    if (frames_++ % std::max(1, opt_.every_n_frames) != 0) return;
    for (const auto& found : finder_->find(f.data, f.width, f.height, static_cast<int>(f.stride)))
        if (const auto m = qr::parse(found.payload)) file(*m, found, t_s);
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

std::vector<const Source*> Monitor::sources() const {
    std::vector<const Source*> v;
    for (const auto& [id, s] : sources_) v.push_back(&s);
    std::sort(v.begin(), v.end(), [](const Source* a, const Source* b) { return a->codes > b->codes; });
    return v;
}

std::vector<std::pair<double, std::string>> Monitor::take_events() {
    std::vector<std::pair<double, std::string>> e;
    e.swap(events_);
    return e;
}

std::string Monitor::json(double now_s) const {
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
            o.add("clock_status", st).add("time_usable", s->time_usable());
        } else {
            o.add_null("clock_status").add("time_usable", false);
        }
        if (s->field04) o.add("field04", static_cast<long long>(*s->field04));
        o.add("tilted", now_s - s->tilt_seen_s < 2.0).add("x", s->cx, 1).add("y", s->cy, 1).add("codes", s->codes)
            .add("seen_s", now_s - s->first_seen_s, 1);
        if (arr.size() > 1) arr += ',';
        arr += o.str();
    }
    return json::Object().add_raw("sources", arr + "]").str();
}

}  // namespace valid::qrmon
