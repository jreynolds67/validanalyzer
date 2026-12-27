// The generator's QR beacon (gen/qr_beacon.hpp).
//
//   - the box sits where Valid with QR.png puts it, and the code is always
//     version 4 so the box never changes size
//   - the 4-slot schedule around each event, the times carried (T = UTC of
//     the event frame) and the counter, as on the commercial generator's recording
//   - T and the clock status are held per event: a frame-0 UTC that moves
//     or a status that changes mid-slot never redraws the code before the
//     next slot boundary (audit 4, F1); a jump past kRelatchNs does
//   - through the loopback (1080p59.94 and 720p59.94, not real time, a
//     fixed clock), every frame's code is found and read back by the QR
//     reader, and its time matches the event frame
#include "valid/gen/loopback.hpp"
#include "valid/gen/qr_beacon.hpp"
#include "valid/qr.hpp"
#include "valid/qrmon.hpp"

#include <cmath>
#include <cstdio>
#include <string>

using namespace valid;

namespace {

int failures = 0;
void expect(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}

std::vector<int> types(const qr::Message& m) {
    std::vector<int> t;
    for (const auto& f : m.fields) t.push_back(f.type);
    return t;
}

constexpr std::array<std::uint8_t, 2> kSynced{0xf6, 0x03};   // NTP, ~1 ms
constexpr std::int64_t kUtc0 = 1797310000000000000ll;   // 2026-12-15T04:46:40Z

std::int64_t frame_ns(std::int64_t k) { return static_cast<std::int64_t>(std::llround(k * 1e9 * 1001 / 60000)); }

void test_schedule() {
    std::printf("Schedule (59.94, first event at frame 60)\n");
    const auto fmt = gen::find_format("1080p59.94");
    const auto b = gen::qr_box(1920, 1080);
    expect(b.x0 == 10 && b.y0 == 268 && b.size == 224 && b.module == 6 && b.outline == 7 && b.quiet == 1,
           "1080p box: (10, 268), 224 px, 6 px per module, 7 px black border, 1 module quiet zone");
    const auto b7 = gen::qr_box(1280, 720);
    expect(b7.module == 4 && std::abs(b7.size - 150) <= 2, "720p box: 4 px per module, " + std::to_string(b7.size) + " px");

    const std::array<std::uint8_t, 6> id{0x02, 1, 2, 3, 4, 5};
    gen::QrBeacon q(fmt, 60, id);
    const auto T0 = kUtc0 + frame_ns(60), T1 = kUtc0 + frame_ns(300);
    expect(q.event_utc(0, kUtc0) == T0 && q.event_utc(1, kUtc0) == T1, "T is the UTC of the event frame");

    auto time_in = [&](std::int64_t k, std::uint8_t type) -> std::int64_t {
        const auto m = q.message(k, kUtc0, kSynced);
        const auto* f = m.find(type);
        return f ? static_cast<std::int64_t>(qr::time_of(*f)->ns) : -1;
    };
    expect(types(q.message(30, kUtc0, kSynced)) == std::vector<int>{5, 7} && time_in(30, 7) == T0 &&
               types(q.message(89, kUtc0, kSynced)) == std::vector<int>{5, 7},
           "0.5 s before the event to 0.5 s after: 05, 07 = T");
    expect(types(q.message(90, kUtc0, kSynced)) == std::vector<int>{5, 2, 11} && time_in(90, 2) == T0 &&
               q.message(149, kUtc0, kSynced).find(qr::field::kCounter)->data[0] == 0,
           "then 05, 02 = T, counter 0");
    expect(types(q.message(150, kUtc0, kSynced)) == std::vector<int>{3, 4, 9, 10} &&
               types(q.message(269, kUtc0, kSynced)) == std::vector<int>{3, 4, 9, 10},
           "then two seconds of 03, 04, 09, 0a");
    expect(time_in(270, 7) == T1 && q.message(330, kUtc0, kSynced).find(qr::field::kCounter)->data[0] == 1,
           "next cycle: 07 = T1, counter 1");
    expect(types(q.message(0, kUtc0, kSynced)) == std::vector<int>{3, 4, 9, 10} &&
               q.message(90 - 240, kUtc0, kSynced).find(qr::field::kTime) &&
               time_in(90 - 240, 2) == kUtc0 + frame_ns(60 - 240),
           "before the first event: the previous cycle's slots");
    const auto m = q.message(150, kUtc0, kSynced);
    const auto d = qr::device_of(*m.find(qr::field::kDevice));
    expect(m.magic == "MB" && d && d->model == qr::kGeneratorModel && m.device_id == id, "MB, the generator model text, our device ID");
    using Q = utc::Quality;
    auto st_of = [&](std::array<std::uint8_t, 2> st) { return qr::time_of(*q.message(90, kUtc0, st).find(qr::field::kTime))->status; };
    expect(st_of(gen::qr_clock_status(Q{})) == std::array<std::uint8_t, 2>{0x00, 0x80} &&
               st_of(gen::qr_clock_status(Q{Q::Kind::Ntp, 0.004})) == std::array<std::uint8_t, 2>{0xf8, 0x03} &&
               st_of(gen::qr_clock_status(Q{Q::Kind::Ptp, std::nullopt})) == std::array<std::uint8_t, 2>{0x00, 0x01} &&
               st_of(gen::qr_clock_status(Q{Q::Kind::Ptp, 50e-9})) == std::array<std::uint8_t, 2>{0xe8, 0x01},
           "status: 00 80 no clock, f8 03 NTP at 4 ms, 00 01 PTP, e8 01 PTP at 50 ns");
    for (std::int64_t k : {0, 90, 150})
        expect(q.symbol(k, kUtc0, kSynced).version == 4, "slot at frame " + std::to_string(k) + " is version 4");
    const auto host = gen::qr_host_device_id();
    expect(host[0] == 0x02 && host == gen::qr_host_device_id(), "host ID: locally administered and stable");
}

void test_loopback(const char* format) {
    std::printf("Loopback %s: every frame's code read back\n", format);
    gen::GeneratorConfig cfg;
    cfg.format = gen::find_format(format);
    gen::LoopbackOptions o;
    o.realtime = false;
    o.max_frames = 600;
    o.utc_now = [] { return kUtc0; };
    o.utc_quality = [] { return utc::Quality{utc::Quality::Kind::Ntp, 1e-3}; };
    gen::LoopbackSource src(cfg, o);
    qr::Finder finder;
    int frames = 0, read = 0, timed = 0, bad = 0, changes = 0;
    qr::Bytes last;
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind != source::Unit::Kind::Frame) continue;
        const auto k = static_cast<std::int64_t>(std::llround(u.t_s * cfg.format.fps()));
        ++frames;
        const auto got = finder.find(u.frame.data, u.frame.width, u.frame.height, static_cast<int>(u.frame.stride));
        if (got.size() != 1) continue;
        const auto m = qr::parse(got[0].payload);
        if (!m) continue;
        ++read;
        if (got[0].payload != last) ++changes;
        last = got[0].payload;
        for (auto type : {qr::field::kTime, qr::field::kNextTime})
            if (const auto* f = m->find(type)) {
                ++timed;
                // The event this frame's slot belongs to.
                const std::int64_t P = cfg.format.frames_per_cycle, half = std::llround(0.5 * cfg.format.fps());
                const std::int64_t r = k - (60 - half);
                const std::int64_t n = r >= 0 ? r / P : -((-r + P - 1) / P);
                const auto want = kUtc0 + static_cast<std::int64_t>(std::llround((60 + n * P) * 1e9 * cfg.format.fps_den /
                                                                                 cfg.format.fps_num));
                if (static_cast<std::int64_t>(qr::time_of(*f)->ns) != want) ++bad;
            }
    }
    expect(frames == 600 && read == frames, std::to_string(read) + " of " + std::to_string(frames) + " frames read");
    expect(timed > 250 && bad == 0, std::to_string(timed) + " timed codes, " + std::to_string(bad) + " wrong");
    expect(changes >= 9 && changes <= 12, std::to_string(changes) + " code changes in 10 s (about one a second)");
}

// The reader's QR monitor on the loopback: one generator source, described,
// its event times one cycle apart; then phone codes (the notes' vectors)
// drawn into a picture, including the tilt warning and an unsynced time.
void test_monitor() {
    std::printf("QR monitor\n");
    gen::GeneratorConfig cfg;
    cfg.format = gen::find_format("720p59.94");
    gen::LoopbackOptions o;
    o.realtime = false;
    o.max_frames = 60 + 3 * 240;
    o.utc_now = [] { return kUtc0; };
    o.utc_quality = [] { return utc::Quality{utc::Quality::Kind::Ntp, 1e-3}; };
    gen::LoopbackSource src(cfg, o);
    qrmon::Monitor mon;
    std::vector<std::string> events;
    double t_end = 0;
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind != source::Unit::Kind::Frame) continue;
        mon.push(u.frame, u.t_s);
        t_end = u.t_s;
        for (auto& [t, e] : mon.take_events()) events.push_back(e);
    }
    const auto srcs = mon.sources();
    expect(srcs.size() == 1 && !srcs[0]->is_phone() && srcs[0]->device && srcs[0]->device->model == qr::kGeneratorModel,
           "one generator source");
    bool steps = !srcs.empty() && srcs[0]->events.size() >= 3;
    for (size_t i = 1; steps && i < srcs[0]->events.size(); ++i)
        steps = srcs[0]->events[i] - srcs[0]->events[i - 1] == 4004000000ll;
    expect(steps, "event times one cycle apart (" + std::to_string(srcs.empty() ? 0 : srcs[0]->events.size()) + ")");
    expect(!srcs.empty() && srcs[0]->events.front() == kUtc0 + frame_ns(60), "the first event is frame 60's UTC");
    std::string evs;
    for (const auto& e : events) evs += e + "; ";
    expect(!events.empty() && events[0].find(std::string(qr::kGeneratorModel) + " 1.13.2") != std::string::npos &&
               events[0].find("in picture") != std::string::npos,
           "first event is in picture: " + evs);
    int in_picture = 0;
    for (const auto& e : events) in_picture += e.find("in picture") != std::string::npos;
    expect(in_picture == 1, "one in-picture event: " + evs);
    const auto js = mon.json(t_end);
    expect(js.find("\"kind\":\"GENERATOR\"") != std::string::npos && js.find("\"network\":\"wired\"") != std::string::npos,
           "json: kind and network");

    // Latency: this input saw each event 3 ms (picture) and 5 ms (sound,
    // two channels at 4 and 6) after its T, except the first, unmeasured.
    if (!srcs.empty()) {
        const qrmon::Source& s = *srcs[0];
        for (std::size_t i = 1; i < s.events.size(); ++i) {
            const std::int64_t t = s.events[i];
            mon.epoch(t + 3'000'000, t + 4'000'000);
            mon.epoch(t + 3'000'100, t + 6'000'000);
        }
        const std::int64_t last = s.events.back();
        const auto early = mon.timing(s, last + 1'000'000'000);
        const auto due = mon.timing(s, last + 10'000'000'000);
        char b[200];
        std::snprintf(b, sizeof b, "timing n %d/%d video %.3f audio %.3f (events %zu)", due.n, due.of,
                      due.video_ms.value_or(-1), due.audio_ms.value_or(-1), s.events.size());
        const int want = static_cast<int>(std::min<std::size_t>(s.events.size(), 5)) - (s.events.size() <= 5 ? 1 : 0);
        expect(due.n == want && due.of == 5 && due.video_ms && std::fabs(*due.video_ms - 3.0) < 0.01 && due.audio_ms &&
                   std::fabs(*due.audio_ms - 5.0) < 0.01,
               b);
        expect(early.n == due.n, "paired events count before they are due");
        mon.epoch(last + 4'004'000'000 + 9'000'000, std::nullopt);  // the next cycle's picture, T not yet read
        expect(mon.timing(s, last + 10'000'000'000).n == due.n, "an epoch with no T is not paired with an old T");
        const auto js2 = mon.json(t_end, last + 10'000'000'000);
        expect(js2.find("\"latency_ms\":3") != std::string::npos, "json: latency " + js2);
        // Our generator on NTP at ~1 ms (status f6 03) scores 4; with our
        // own clock at 3 (NTP, 4 ms) the shown quality is 3; none is 0.
        using Q = utc::Quality;
        expect(utc::score(qrmon::source_quality(s)) == 4 && qrmon::clock_score(s, Q{Q::Kind::Ntp, 4e-3}) == 3 &&
                   qrmon::clock_score(s, Q{}) == 0 && qrmon::clock_score(s, Q{Q::Kind::Ptp, 50e-9}) == 5 &&
                   utc::score(qrmon::source_quality(s, Q{Q::Kind::Ntp, 6.7e-3})) == 2 && qrmon::clock_score(s, Q{Q::Kind::Ntp, 4.5e-3}) == 3,
               "quality: our own generator shares our clock, so it scores as ours (not its rounded status byte)");
        const auto js3 = mon.json(t_end, last + 10'000'000'000, Q{Q::Kind::Ntp, 4e-3});
        expect(js3.find("\"quality\":3") != std::string::npos && js3.find("\"clock\":\"NTP\"") != std::string::npos,
               "json: quality 3, clock NTP");
        // Content: this input is its own reference (0.0), and a second input
        // seeing the same source 20 ms later reads +20.0.
        qrmon::Monitor other;
        gen::LoopbackSource src2(cfg, o);
        for (int i = 0; i < 400; ++i) {
            const auto u = src2.next();
            if (u.kind == source::Unit::Kind::End) break;
            if (u.kind == source::Unit::Kind::Frame) other.push(u.frame, u.t_s);
        }
        for (const auto ns : mon.picture_events()) other.epoch(ns + 20'000'000, std::nullopt);
        const auto c_self = qrmon::content_ms(mon, mon), c_other = qrmon::content_ms(other, mon);
        expect(c_self && *c_self == 0.0 && c_other && std::fabs(*c_other - 20.0) < 1e-6,
               "content: ref 0.0, other input +20.0 (" + std::to_string(c_other.value_or(-1)) + ")");
        qrmon::Monitor no_qr;
        for (const auto ns : mon.picture_events()) no_qr.epoch(ns - 5'000'000, std::nullopt);
        expect(!qrmon::content_ms(no_qr, mon), "content: no reading for an input without the reference's QR source");
    }

    {
        // The clock steps back by more than the events kept reach: those
        // from before the step go, and the present ones are kept.
        qrmon::Monitor back;
        constexpr std::int64_t kCycle = 4'004'000'000, kFrom = 1'700'000'000'000'000'000;
        for (int k = 0; k < 12; ++k) back.epoch(kFrom + k * kCycle, kFrom + k * kCycle);
        expect(back.picture_events().size() == 10 && back.picture_events().front() == kFrom + 2 * kCycle, "the last ten events are kept");
        for (int k = 0; k < 2; ++k) back.epoch(kFrom - 100 * kCycle + k * kCycle, kFrom - 100 * kCycle + k * kCycle);
        expect(back.picture_events() == std::vector<std::int64_t>{kFrom - 100 * kCycle, kFrom - 99 * kCycle},
               "after a step back only the events since");
    }

    // Phone app: a synced timestamp code, a device code, an NTP-off code and
    // the tilt warning, from the notes, one after another at one place.
    const char* hexes[] = {
        "474c133cbcd28bc96d4ec9b41405941e66c48e0506938f4d2786954710bbeb6af045221a07a0cbf159bf77ff0085ccf2f95f8c462332996f140a0521333a",
        "474c705fae5b6c1985bab3096918651721236a68133a76d8afc2b7d67b2d202cd3773bb5731a163c1cbed48d393a300c068362b1fbdeefd4ea7519aff47a",
        "474c694681efa1af28c8b880e75f20abc7bcde68132a95e9d7c8e4f2799f6c361b2e1728148ac541836231bb7e3f3c1e8f64b2590f24924987e0f0783c1e"};
    qrmon::Monitor g({1, 10});
    std::vector<std::uint8_t> pic(1280 * 720);
    std::vector<std::string> gev;
    double t = 0;
    for (const char* h : hexes) {
        qr::Bytes raw;
        for (std::size_t i = 0; h[i] && h[i + 1]; i += 2) raw.push_back(static_cast<std::uint8_t>(std::stoi(std::string(h + i, 2), nullptr, 16)));
        const auto sym = qr::encode(raw);
        std::fill(pic.begin(), pic.end(), std::uint8_t(120));
        for (int y = 0; y < (sym.size + 4) * 4; ++y)
            for (int x = 0; x < (sym.size + 4) * 4; ++x) {
                const int mx = x / 4 - 2, my = y / 4 - 2;
                const bool dark = mx >= 0 && my >= 0 && mx < sym.size && my < sym.size && sym.at(mx, my);
                pic[static_cast<std::size_t>(300 + y) * 1280 + 700 + x] = dark ? 0 : 255;
            }
        video::Frame f{pic.data(), 1280, 720, 1280};
        g.push(f, t += 1.0);
        for (auto& [et, e] : g.take_events()) gev.push_back(e);
    }
    const auto gs = g.sources();
    expect(gs.size() == 1 && gs[0]->is_phone() && gs[0]->device && gs[0]->device->model == "iPhone17,1", "one iPhone17,1");
    expect(!gs.empty() && gs[0]->events.size() == 1 && gs[0]->events[0] == 1797120398491801407ll,
           "only the synced time is kept (the 7f 80 one is not)");
    expect(!gs.empty() && !gs[0]->time_usable() && gs[0]->tilt_seen_s == t, "now unsynced, and tilted");
    std::string all;
    for (const auto& e : gev) all += e + "; ";
    expect(all.find("iPhone17,1 (iOS 27.2.1, app 1.2.16)") != std::string::npos && all.find("tilted") != std::string::npos &&
               all.find("not synced") != std::string::npos,
           all);
}

}  // namespace


// Clock quality, RTP timestamps and Content pairing, on their own.
void test_clock() {
    std::printf("Clock quality, RTP, Content pairing\n");
    using Q = utc::Quality;
    expect(utc::score(Q{}) == 0 && utc::score(Q{Q::Kind::Ptp, std::nullopt}) == 5 && utc::score(Q{Q::Kind::Ptp, 1e-6}) == 5 &&
               utc::score(Q{Q::Kind::Ntp, std::nullopt}) == 4 && utc::score(Q{Q::Kind::Ntp, 1e-5}) == 4 &&
               utc::score(Q{Q::Kind::Ntp, 3e-3}) == 3 && utc::score(Q{Q::Kind::Ntp, 15e-3}) == 2 &&
               utc::score(Q{Q::Kind::Ntp, 60e-3}) == 1 && utc::score(Q{Q::Kind::Ntp, 0.2}) == 0,
           "scores: none 0, PTP 5, NTP 4/3/2/1/0 by error");
    utc::Status ntp;
    ntp.server = "time.example";
    ntp.synced = true;
    ntp.delay_ms = 8;
    expect(utc::score(utc::quality(ntp)) == 3 && utc::score(utc::quality(ntp, utc::PtpLock{true, 40.0})) == 5 &&
               utc::score(utc::quality(ntp, utc::PtpLock{false, std::nullopt})) == 3,
           "ours: NTP 8 ms round trip 3, PTP locked 5, PTP unlocked falls back to NTP");
    ntp.synced = false;
    expect(utc::score(utc::quality(ntp)) == 0 && utc::score(utc::quality(utc::Status{})) == 0, "ours: unsynced or NTP off 0");

    // Phone status bytes (QR Notes part 6).
    auto src = [](std::uint8_t a, std::uint8_t b, bool phone) {
        qrmon::Source s;
        s.magic = phone ? "GL" : "MB";
        s.last_time = qr::Time{1797120398491801407ull, {a, b}};
        return s;
    };
    expect(utc::score(qrmon::source_quality(src(0xeb, 0x03, true))) == 4 &&
               utc::score(qrmon::source_quality(src(0x7f, 0x80, true))) == 0 &&
               utc::score(qrmon::source_quality(src(0x00, 0x01, false))) == 5 &&
               utc::score(qrmon::source_quality(src(0x00, 0x80, false))) == 0 &&
               qrmon::source_quality(src(0xf8, 0x03, false)).error_s == 1.0 / 256,
           "sources: phone eb 03 4, 7f 80 0; generator 00 01 5, 00 80 0; f8 = 2^-8 s");

    // RTP: 90 kHz of TAI, unwrapped from a coarse clock hours away.
    const std::int64_t t = kUtc0 + 123'456'789;
    const auto r = utc::utc_ns_to_rtp90k(t);
    const auto back = utc::rtp90k_to_utc_ns(r, t + 3'600'000'000'000ll);
    const auto back2 = utc::rtp90k_to_utc_ns(r, t - 5 * 3'600'000'000'000ll);
    expect(std::llabs(back - t) < 11'112 && back == back2,
           "RTP round trip within one tick, unwrapped 1 h and -5 h away (" + std::to_string(back - t) + " ns)");
    expect(static_cast<std::uint32_t>(utc::utc_ns_to_rtp90k(1'000'000'000) - utc::utc_ns_to_rtp90k(0)) == 90000,
           "one second is 90000 ticks");

    // Content pairing: nearest within 2 s, median of the last 5.
    const std::vector<std::int64_t> ref{0, 4'004'000'000, 8'008'000'000, 12'012'000'000};
    std::vector<std::int64_t> in;
    for (auto x : ref) in.push_back(x + 1'500'000'000);
    const auto c = qrmon::content_ms(in, ref);
    std::vector<std::int64_t> late;
    for (auto x : ref) late.push_back(x + 1'904'000'000);   // 2.1 s before the next event: nearer this one
    const auto c2 = qrmon::content_ms(late, ref);
    expect(c && *c == 1500.0 && c2 && std::fabs(*c2 - 1904.0) < 1e-6 && !qrmon::content_ms(in, {}),
           "pairing: +1500 ms; 2.1 s early pairs with the previous event at +1904 ms; none without a reference");
}

// The picture is switched from one source to another without a break: the name,
// the Latency and Content are the new one's as soon as the old one's codes have
// not been read for two seconds.
void test_switch() {
    std::printf("switch to another source\n");
    const auto fmt = gen::find_format("720p59.94");
    gen::QrBeacon a(fmt, 60, {2, 1, 1, 1, 1, 1}), b(fmt, 60, {2, 2, 2, 2, 2, 2});
    qrmon::Monitor mon, only_a;
    std::vector<std::uint8_t> px(std::size_t(fmt.width) * fmt.height, 128);
    const auto at = [](long k) { return double(k) * 1001 / 60000; };
    constexpr long kSwitch = 3600, kCovered = kSwitch + 1200, kEnd = kCovered + 300;
    double renamed = -1;
    bool held = true;
    for (long k = 0; k < kEnd; ++k) {
        const bool second = k >= kSwitch;
        if (k == kCovered) std::fill(px.begin(), px.end(), std::uint8_t(128));
        if (k % 4 == 0 && k < kCovered)   // A's picture is 20 ms old when seen, B's 60 ms
            (second ? b : a).draw_luma8(px.data(), fmt.width, (second ? b : a).symbol(k, kUtc0 - (second ? 60'000'000 : 20'000'000), {0xf6, 0x03}));
        const video::Frame f{px.data(), fmt.width, fmt.height, fmt.width};
        mon.push(f, at(k));
        if (!second) only_a.push(f, at(k));
        if (k >= 60 && (k - 60) % 240 == 0) {
            mon.epoch(kUtc0 + std::llround(at(k) * 1e9), std::nullopt);
            only_a.epoch(kUtc0 + std::llround(at(k) * 1e9), std::nullopt);
        }
        const auto* p = mon.primary();
        if (second && k < kCovered && renamed < 0 && p && p->id == "02:02:02:02:02:02") renamed = at(k - kSwitch);
        if (k == kSwitch + 150) expect(!qrmon::content_ms(mon, only_a), "content: none against the source that is gone");
        // Codes covered: the source is kept, as long as it always was.
        if (k >= kCovered) held = held && p && p->id == "02:02:02:02:02:02";
    }
    const auto* p = mon.primary();
    const auto t = p ? mon.timing(*p, kUtc0 + std::llround(at(kEnd) * 1e9)).video_ms : std::nullopt;
    char s[120];
    std::snprintf(s, sizeof s, "new source shown %.2f s after the switch, latency %.1f ms (want 60)", renamed, t.value_or(-1));
    expect(renamed > 0 && renamed < 2.2 && t && std::fabs(*t - 60) < 0.01, s);
    expect(held, "a source whose codes are covered is kept");
}

// The code changes only on slot boundaries, whatever the anchor does.
void test_hold() {
    std::printf("T and status held per event\n");
    const auto fmt = gen::find_format("720p59.94");
    const std::array<std::uint8_t, 2> other{0xf9, 0x03};
    auto sym = [&](gen::QrBeacon& q, std::int64_t k, std::int64_t u0, std::array<std::uint8_t, 2> st) {
        const auto& s = q.symbol(k, u0, st);
        return std::make_pair(s.size, s.dark);
    };
    // Reference: a beacon that only ever sees the first anchor and status.
    gen::QrBeacon ref(fmt, 60);
    gen::QrBeacon q(fmt, 60);
    // Every frame of two cycles, the anchor wobbling by up to +/-3 ms and
    // the status flipping every 7 frames, as on the Mac.
    int wrong = 0, changes = 0, off_slot = 0;
    std::pair<int, std::vector<bool>> last;
    const std::int64_t P = fmt.frames_per_cycle, half = std::llround(0.5 * fmt.fps());
    for (std::int64_t k = 30; k < 30 + 2 * P; ++k) {
        const std::int64_t wobble = ((k * 7919) % 13 - 6) * 500'000;
        const auto got = sym(q, k, kUtc0 + wobble, (k / 7) % 2 ? other : kSynced);
        const std::int64_t r = k - (60 - half);
        // Within the first event (slots 0 and 1, frames 30-149), the held T
        // is the one taken at frame 30 (wobble at k=30).
        if (k < 150) {
            const auto want = sym(ref, k, kUtc0 + ((30 * 7919) % 13 - 6) * 500'000, kSynced);
            if (got != want) ++wrong;
        }
        if (k > 30 && got != last) {
            ++changes;
            if (r % (P / 4) != 0) ++off_slot;
        }
        last = got;
    }
    expect(wrong == 0, "slots 0 and 1 carry the T and status taken when the event's first slot began");
    expect(changes == 7 && off_slot == 0, std::to_string(changes) + " changes over 2 cycles, " + std::to_string(off_slot) +
                                              " off a slot boundary (want 7 and 0)");
    // A jump past kRelatchNs (the output fell far behind) is taken at once.
    gen::QrBeacon j(fmt, 60);
    const auto before = sym(j, 100, kUtc0, kSynced);
    const auto after = sym(j, 101, kUtc0 + 600'000'000, kSynced);
    gen::QrBeacon fresh(fmt, 60);
    expect(before != after && after == sym(fresh, 101, kUtc0 + 600'000'000, kSynced), "a 600 ms jump redraws at once");
    // The next event takes the new anchor.
    gen::QrBeacon n(fmt, 60);
    sym(n, 100, kUtc0, kSynced);
    const auto next = sym(n, 30 + P, kUtc0 + 2'000'000, kSynced);
    gen::QrBeacon fresh2(fmt, 60);
    expect(next == sym(fresh2, 30 + P, kUtc0 + 2'000'000, kSynced), "the next event takes the moved anchor");
}

int main() {
    test_clock();
    test_monitor();
    test_schedule();
    test_hold();
    test_switch();
    test_loopback("1080p59.94");
    test_loopback("720p59.94");
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
