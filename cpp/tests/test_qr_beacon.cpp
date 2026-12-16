// The generator's QR beacon (gen/qr_beacon.hpp).
//
//   - the box sits where Valid with QR.png puts it, and the code is always
//     version 4 so the box never changes size
//   - the 4-slot schedule around each event, the times carried (T = UTC of
//     the event frame) and the counter, as on the MatchBox recording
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
#include <vector>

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

constexpr std::int64_t kUtc0 = 1797310000000000000ll;   // 2026-12-15T04:46:40Z

std::int64_t frame_ns(std::int64_t k) { return static_cast<std::int64_t>(std::llround(k * 1e9 * 1001 / 60000)); }

void test_schedule() {
    std::printf("Schedule (59.94, first event at frame 60)\n");
    const auto fmt = gen::find_format("1080p59.94");
    const auto b = gen::qr_box(1920, 1080);
    expect(b.x0 == 10 && b.y0 == 268 && b.size == 224 && b.module == 6, "1080p box: (10, 268), 224 px, 6 px per module");
    const auto b7 = gen::qr_box(1280, 720);
    expect(b.outline == 7 && b.quiet == 1, "1080p border as on the MatchBox: 7 px black, one module of white inside");
    expect(b7.module == 4 && std::abs(b7.size - 150) <= 2 && b7.outline == 5 && b7.quiet == 1,
           "720p box: 4 px per module, 5 px border, " + std::to_string(b7.size) + " px");
    {
        // Drawn on a grey picture: grey | 7 px black | 6 px white | code.
        const auto f1080 = gen::find_format("1080p59.94");
        gen::QrBeacon qb(f1080, 60, {0x02, 1, 2, 3, 4, 5});
        std::vector<std::uint8_t> luma(1920 * 1080, 114);
        qb.draw_luma8(luma.data(), 1920, qb.symbol(90, kUtc0, true));
        auto px = [&](int x, int y) { return luma[static_cast<std::size_t>(y) * 1920 + x]; };
        bool ok = true;
        const int mid = 268 + 112;
        for (int i = 0; i < 7; ++i)   // the border on all four sides
            ok = ok && px(10 + i, mid) == 0 && px(10 + 223 - i, mid) == 0 && px(10 + 112, 268 + i) == 0 &&
                 px(10 + 112, 268 + 223 - i) == 0;
        for (int i = 7; i < 13; ++i)  // one module of white inside it
            ok = ok && px(10 + i, mid) == 255 && px(10 + 223 - i, mid) == 255 && px(10 + 112, 268 + i) == 255 &&
                 px(10 + 112, 268 + 223 - i) == 255;
        ok = ok && px(9, mid) == 114 && px(10 + 224, mid) == 114 && px(10 + 112, 267) == 114 && px(10 + 112, 268 + 224) == 114;
        ok = ok && px(23, 287) == 0 && px(23 + 41, 287) == 0;   // top-left finder: 7 modules from x 23
        expect(ok, "drawn: 7 px black border, 6 px white, finder at (23, 281), nothing outside the 224 px");
        qr::Finder fd;
        const auto got = fd.find(luma.data(), 1920, 1080, 1920);
        expect(got.size() == 1, "our reader reads the bordered code (" + std::to_string(got.size()) + " found)");
    }

    const std::array<std::uint8_t, 6> id{0x02, 1, 2, 3, 4, 5};
    gen::QrBeacon q(fmt, 60, id);
    const auto T0 = kUtc0 + frame_ns(60), T1 = kUtc0 + frame_ns(300);
    expect(q.event_utc(0, kUtc0) == T0 && q.event_utc(1, kUtc0) == T1, "T is the UTC of the event frame");

    auto time_in = [&](std::int64_t k, std::uint8_t type) -> std::int64_t {
        const auto m = q.message(k, kUtc0, true);
        const auto* f = m.find(type);
        return f ? static_cast<std::int64_t>(qr::time_of(*f)->ns) : -1;
    };
    expect(types(q.message(30, kUtc0, true)) == std::vector<int>{5, 7} && time_in(30, 7) == T0 &&
               types(q.message(89, kUtc0, true)) == std::vector<int>{5, 7},
           "0.5 s before the event to 0.5 s after: 05, 07 = T");
    expect(types(q.message(90, kUtc0, true)) == std::vector<int>{5, 2, 11} && time_in(90, 2) == T0 &&
               q.message(149, kUtc0, true).find(qr::field::kCounter)->data[0] == 0,
           "then 05, 02 = T, counter 0");
    expect(types(q.message(150, kUtc0, true)) == std::vector<int>{3, 4, 9, 10} &&
               types(q.message(269, kUtc0, true)) == std::vector<int>{3, 4, 9, 10},
           "then two seconds of 03, 04, 09, 0a");
    expect(time_in(270, 7) == T1 && q.message(330, kUtc0, true).find(qr::field::kCounter)->data[0] == 1,
           "next cycle: 07 = T1, counter 1");
    expect(types(q.message(0, kUtc0, true)) == std::vector<int>{3, 4, 9, 10} &&
               q.message(90 - 240, kUtc0, true).find(qr::field::kTime) &&
               time_in(90 - 240, 2) == kUtc0 + frame_ns(60 - 240),
           "before the first event: the previous cycle's slots");
    const auto m = q.message(150, kUtc0, true);
    const auto d = qr::device_of(*m.find(qr::field::kDevice));
    expect(m.magic == "MB" && d && d->model == "MatchBox" && m.device_id == id, "MB, MatchBox, our device ID");
    const auto st = qr::time_of(*q.message(90, kUtc0, false).find(qr::field::kTime))->status;
    expect(st == std::array<std::uint8_t, 2>{0x00, 0x80} &&
               qr::time_of(*q.message(90, kUtc0, true).find(qr::field::kTime))->status == std::array<std::uint8_t, 2>{0x00, 0x01},
           "status 00 01 synced, 00 80 not");
    for (std::int64_t k : {0, 90, 150})
        expect(q.symbol(k, kUtc0, true).version == 4, "slot at frame " + std::to_string(k) + " is version 4");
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
    o.utc_synced = [] { return true; };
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

// The reader's QR monitor on the loopback: one MatchBox source, described,
// its event times one cycle apart; then Glass codes (the notes' vectors)
// drawn into a picture, including the tilt warning and an unsynced time.
void test_monitor() {
    std::printf("QR monitor\n");
    gen::GeneratorConfig cfg;
    cfg.format = gen::find_format("720p59.94");
    gen::LoopbackOptions o;
    o.realtime = false;
    o.max_frames = 60 + 3 * 240;
    o.utc_now = [] { return kUtc0; };
    o.utc_synced = [] { return true; };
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
    expect(srcs.size() == 1 && !srcs[0]->is_glass() && srcs[0]->device && srcs[0]->device->model == "MatchBox",
           "one MatchBox source");
    bool steps = !srcs.empty() && srcs[0]->events.size() >= 3;
    for (size_t i = 1; steps && i < srcs[0]->events.size(); ++i)
        steps = srcs[0]->events[i] - srcs[0]->events[i - 1] == 4004000000ll;
    expect(steps, "event times one cycle apart (" + std::to_string(srcs.empty() ? 0 : srcs[0]->events.size()) + ")");
    expect(!srcs.empty() && srcs[0]->events.front() == kUtc0 + frame_ns(60), "the first event is frame 60's UTC");
    std::string evs;
    for (const auto& e : events) evs += e + "; ";
    expect(!events.empty() && events[0].find("MatchBox 1.13.2") != std::string::npos &&
               events[0].find("in picture") != std::string::npos,
           "first event is in picture: " + evs);
    int in_picture = 0;
    for (const auto& e : events) in_picture += e.find("in picture") != std::string::npos;
    expect(in_picture == 1, "one in-picture event: " + evs);
    const auto js = mon.json(t_end);
    expect(js.find("\"kind\":\"MATCHBOX\"") != std::string::npos && js.find("\"network\":\"wired\"") != std::string::npos,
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
        std::snprintf(b, sizeof b, "timing n %d/%d video %.3f audio %.3f content %.3f (events %zu)", due.n, due.of,
                      due.video_ms.value_or(-1), due.audio_ms.value_or(-1), due.content_ms.value_or(-1), s.events.size());
        const int want = static_cast<int>(std::min<std::size_t>(s.events.size(), 5)) - (s.events.size() <= 5 ? 1 : 0);
        expect(due.n == want && due.of == 5 && due.video_ms && std::fabs(*due.video_ms - 3.0) < 0.01 && due.audio_ms &&
                   std::fabs(*due.audio_ms - 5.0) < 0.01 && due.content_ms && std::fabs(*due.content_ms - 2.0) < 0.01,
               b);
        expect(early.n == due.n, "paired events count before they are due");
        mon.epoch(last + 4'004'000'000 + 9'000'000, std::nullopt);  // the next cycle's picture, T not yet read
        expect(mon.timing(s, last + 10'000'000'000).n == due.n, "an epoch with no T is not paired with an old T");
        const auto js2 = mon.json(t_end, last + 10'000'000'000);
        expect(js2.find("\"latency_ms\":3") != std::string::npos, "json: latency " + js2);
    }

    // Glass: a synced timestamp code, a device code, an NTP-off code and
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
    expect(gs.size() == 1 && gs[0]->is_glass() && gs[0]->device && gs[0]->device->model == "iPhone17,1", "one Glass iPhone17,1");
    expect(!gs.empty() && gs[0]->events.size() == 1 && gs[0]->events[0] == 1797120398491801407ll,
           "only the synced time is kept (the 7f 80 one is not)");
    expect(!gs.empty() && !gs[0]->time_usable() && gs[0]->tilt_seen_s == t, "now unsynced, and tilted");
    std::string all;
    for (const auto& e : gev) all += e + "; ";
    expect(all.find("Glass iPhone17,1 (iOS 27.2.1, Glass 1.2.16)") != std::string::npos && all.find("tilted") != std::string::npos &&
               all.find("not synced") != std::string::npos,
           all);
}

}  // namespace

int main() {
    test_monitor();
    test_schedule();
    test_loopback("1080p59.94");
    test_loopback("720p59.94");
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
