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

constexpr std::int64_t kUtc0 = 1797310000000000000ll;   // 2026-12-15T04:46:40Z

std::int64_t frame_ns(std::int64_t k) { return static_cast<std::int64_t>(std::llround(k * 1e9 * 1001 / 60000)); }

void test_schedule() {
    std::printf("Schedule (59.94, first event at frame 60)\n");
    const auto fmt = gen::find_format("1080p59.94");
    const auto b = gen::qr_box(1920, 1080);
    expect(b.x0 == 10 && b.y0 == 268 && b.size == 224 && b.module == 6, "1080p box: (10, 268), 224 px, 6 px per module");
    const auto b7 = gen::qr_box(1280, 720);
    expect(b7.module == 4 && std::abs(b7.size - 150) <= 2, "720p box: 4 px per module, " + std::to_string(b7.size) + " px");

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

}  // namespace

int main() {
    test_schedule();
    test_loopback("1080p59.94");
    test_loopback("720p59.94");
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
