// DeckLink binding tests, without hardware (spec 5.2, 15.3, 15.4).
//
// The generator plays out of MockCard through GeneratorOutput; the mock
// wires its playout to its capture; DeckLinkSource hands the reader frames
// and audio stamped with the card's stream clock. That is the whole
// DeckLink path except the SDK calls themselves (sdk_card.cpp).
//
//  1. v210 packing round-trips and its luma matches the loopback's.
//  2. The pre-rendered playout program is byte-identical to packing every
//     generator frame in full.
//  3. Generator -> mock card -> reader reads the same offsets as the in-app
//     loopback, to 0.001 ms: the card path adds nothing.
//  4. A card A/V skew (what K_in absorbs) reads back exactly.
//  5. The card's handover time stays out of a frame's arrival time.
//  6. Cable pull and reader overflow arrive as discontinuities.
//
//   test_decklink <docs/profiles dir>
#include "valid/qr.hpp"
#include "valid/decklink/capture.hpp"
#include "valid/ingest.hpp"
#include "valid/decklink/mock.hpp"
#include "valid/decklink/playout.hpp"
#include "valid/decklink/v210.hpp"
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"
#include "valid/route_file.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace valid;

static int failures = 0;
#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            ++failures;                                                              \
        }                                                                            \
    } while (0)

static gen::GeneratorConfig config(double global_ms, int ch = 0, double ch_ms = 0) {
    gen::GeneratorConfig c;
    c.format = gen::find_format("720p59.94");
    c.audio.global_offset_ms = global_ms;
    if (ch) c.audio.channel_offset_ms[size_t(ch - 1)] = ch_ms;
    return c;
}

struct Run {
    std::vector<double> headline;
    std::vector<std::string> status;
    long long discontinuities = 0, frames = 0;
    std::vector<std::string> notes;
    bool monotonic = true;
};

// Feed `frames` frames from `src` into a fresh analyzer.
static Run run(source::Source& src, const std::string& profile_path, long long frames) {
    live::Config cfg;
    cfg.format = src.format();
    cfg.profile = profile::load(profile_path);
    live::Analyzer an(cfg);
    Run r;
    double last_v = -1e300, last_a = -1e300;
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) { r.notes.push_back("end: " + u.text); break; }
        if (u.kind == source::Unit::Kind::Frame) {
            if (u.t_s <= last_v) r.monotonic = false;
            last_v = u.t_s;
            an.push_frame(u.frame, u.t_s);
            if (++r.frames >= frames) break;
        } else if (u.kind == source::Unit::Kind::Audio) {
            if (u.t_s <= last_a) r.monotonic = false;
            last_a = u.t_s;
            an.push_audio(u.audio, u.channels, u.t_s);
        } else if (u.kind == source::Unit::Kind::Discontinuity) {
            r.notes.push_back(u.text);
            an.discontinuity(u.text, u.t_s);
        }
        an.take_events();
        an.take_measurements();
    }
    an.flush();
    const auto s = an.snapshot();
    r.discontinuities = s.discontinuities;
    for (const auto& c : s.channels) {
        r.headline.push_back(c.headline_ms.value_or(NAN));
        r.status.push_back(analysis::status_name(c.status));
    }
    return r;
}

static void test_v210() {
    std::mt19937 rng(7);
    for (int w : {1280, 1920, 718}) {
        const int h = 4;
        gen::Frame f(w, h);
        for (auto& v : f.y) v = uint16_t(4 + rng() % 1016);
        for (auto& v : f.cb) v = uint16_t(4 + rng() % 1016);
        for (auto& v : f.cr) v = uint16_t(4 + rng() % 1016);
        const long rb = decklink::v210_row_bytes(w);
        std::vector<uint8_t> buf(size_t(rb) * h);
        decklink::pack_rows(f, 0, h, buf.data(), rb);
        const gen::Frame g = decklink::unpack(buf.data(), rb, w, h);
        CHECK(g.y == f.y && g.cb == f.cb && g.cr == f.cr);
        std::vector<uint8_t> luma(size_t(w) * h);
        decklink::unpack_luma8(buf.data(), rb, w, h, luma.data());
        bool ok = true;
        for (size_t i = 0; i < luma.size(); ++i) {
            const long want = std::clamp<long>(std::lround((double(f.y[i]) - 64.0) * 255.0 / 876.0), 0, 255);
            ok = ok && luma[i] == want;
        }
        CHECK(ok);
    }
    CHECK(decklink::v210_row_bytes(1920) == 5120 && decklink::v210_row_bytes(1280) == 3456);
}

static void test_program(const std::string& fmt, int step) {
    gen::GeneratorConfig cfg = config(0);
    cfg.format = gen::find_format(fmt);
    auto p = decklink::GeneratorOutput::build(cfg);
    gen::Generator g(cfg);
    const int W = cfg.format.width, H = cfg.format.height;
    const long rb = decklink::v210_row_bytes(W);
    std::vector<uint8_t> want(size_t(rb) * H), got;
    int bad = 0;
    for (int k = 0; k < cfg.format.frames_per_cycle + cfg.lead_in_frames; k += step) {
        decklink::pack_rows(g.video_frame(k), 0, H, want.data(), rb);
        decklink::GeneratorOutput::frame_bytes(*p, k, got);
        if (got != want) ++bad;
    }
    if (bad) std::printf("  %s: %d frame(s) differ from a full pack\n", fmt.c_str(), bad);
    CHECK(bad == 0);
}

// A change while on air, built from the program before it, plays the same
// frames as one built from nothing, with the clock's pictures kept (an
// offset) or drawn again (another clock; another picture under it).
static void test_live_build() {
    const gen::GeneratorConfig cfg = config(0);
    const auto before = decklink::GeneratorOutput::build(cfg);
    gen::GeneratorConfig offset = cfg, clock = cfg, edges = cfg;
    offset.audio.channel_offset_ms[2] = 4.0;
    clock.clock.circle = gen::CircleMode::Blank;
    edges.edge_markers = !cfg.edge_markers;   // the epoch's line reaches the edges
    for (const auto* c : {&offset, &clock, &edges}) {
        const auto fresh = decklink::GeneratorOutput::build(*c), changed = decklink::GeneratorOutput::build(*c, before);
        CHECK(decklink::GeneratorOutput::share_pictures(*before, *changed) == (c == &offset));
        int differ = 0;
        std::vector<uint8_t> a, b;
        for (int k = 0; k < 3 * cfg.format.frames_per_cycle; k += k % 240 > 50 && k % 240 < 70 ? 1 : 11) {
            decklink::GeneratorOutput::frame_bytes(*fresh, k, a);
            decklink::GeneratorOutput::frame_bytes(*changed, k, b);
            if (a != b) ++differ;
        }
        CHECK(differ == 0);
    }
}

// Generator config -> mock card (lockstep) -> DeckLinkSource -> reader.
static Run card_run(const gen::GeneratorConfig& cfg, const std::string& prof, long long frames, long skew = 0,
                    int late_audio_every = 0) {
    decklink::MockOptions mo;
    mo.realtime = false;
    mo.audio_skew_samples = skew;
    mo.late_audio_every = late_audio_every;
    auto card = std::make_shared<decklink::MockCard>(mo);

    decklink::CaptureOptions co;
    co.card = card;
    co.mode = cfg.format.name;
    co.block_when_full = true;
    decklink::DeckLinkSource src(co);
    CHECK(std::string(src.source_class()) == "mock");

    decklink::PlayoutOptions po;
    po.card = card;
    po.preroll_frames = 8;
    decklink::GeneratorOutput out(cfg, po);
    Run r = run(src, prof, frames);
    const auto st = out.stats();
    CHECK(st.late == 0 && st.dropped == 0 && st.error.empty());
    const auto cs = src.stats();
    CHECK(cs.dropped_overflow == 0 && cs.dropped_card == 0 && cs.audio_gaps == 0);
    return r;
}

// The QR beacon reaches the wire: the card's frames, unpacked from v210,
// carry MB codes whose times step by one cycle.
static void test_qr_out() {
    decklink::MockOptions mo;
    mo.realtime = false;
    auto card = std::make_shared<decklink::MockCard>(mo);
    decklink::CaptureOptions co;
    co.card = card;
    co.mode = "720p59.94";
    co.block_when_full = true;
    decklink::DeckLinkSource src(co);
    decklink::PlayoutOptions po;
    po.card = card;
    po.preroll_frames = 8;
    po.utc_now = [] { return std::int64_t{1797310000000000000}; };
    po.utc_quality = [] { return utc::Quality{utc::Quality::Kind::Ntp, 1e-3}; };
    decklink::GeneratorOutput out(config(0.0), po);
    qr::Finder finder;
    int frames = 0, read = 0;
    std::vector<std::uint64_t> times;
    while (frames < 60 + 3 * 240) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind != source::Unit::Kind::Frame) continue;
        ++frames;
        for (const auto& f : finder.find(u.frame.data, u.frame.width, u.frame.height, static_cast<int>(u.frame.stride)))
            if (const auto m = qr::parse(f.payload); m && m->magic == "MB") {
                ++read;
                if (const auto* t = m->find(qr::field::kTime))
                    if (times.empty() || times.back() != qr::time_of(*t)->ns) times.push_back(qr::time_of(*t)->ns);
            }
    }
    bool steps = times.size() >= 3;
    for (size_t i = 1; i < times.size(); ++i) steps = steps && times[i] - times[i - 1] == 4004000000ull;
    std::printf("  QR out: %d of %d frames read, %zu event times, steps of 4.004 s: %d\n", read, frames, times.size(), steps);
    CHECK(read == frames && steps);
}

// ST 2110: with output RTP timestamps the beacon's T comes from PTP (here
// the mock's PTP runs 5 s ahead of the system clock), and the codes say
// PTP (status xx 01).
static void test_qr_ptp() {
    const std::int64_t t0 = utc::system_ns();   // before the card's clock starts
    decklink::MockOptions mo;
    mo.realtime = false;
    mo.st2110 = true;
    mo.st2110_clock_offset_ns = 5'000'000'000;
    mo.output_latency_ns = 3'000'000;
    auto card = std::make_shared<decklink::MockCard>(mo);
    decklink::CaptureOptions co;
    co.card = card;
    co.mode = "720p59.94";
    co.block_when_full = true;
    decklink::DeckLinkSource src(co);
    decklink::PlayoutOptions po;
    po.card = card;
    po.preroll_frames = 8;
    po.utc_quality = [] { return utc::Quality{utc::Quality::Kind::Ntp, 1e-3}; };
    decklink::GeneratorOutput out(config(0.0), po);
    qr::Finder finder;
    int frames = 0;
    std::vector<qr::Time> times;
    while (frames < 60 + 4 * 240) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind != source::Unit::Kind::Frame) continue;
        ++frames;
        for (const auto& f : finder.find(u.frame.data, u.frame.width, u.frame.height, static_cast<int>(u.frame.stride)))
            if (const auto m = qr::parse(f.payload); m && m->magic == "MB")
                if (const auto* t = m->find(qr::field::kTime))
                    if (times.empty() || times.back().ns != qr::time_of(*t)->ns) times.push_back(*qr::time_of(*t));
    }
    const auto st = out.stats();
    // The last code's T is on PTP: 5 s ahead of the system clock. The card
    // clock started between t0 and now, and the event is at most the run's
    // frames into it (lockstep runs faster than real time).
    const double run_s = static_cast<double>(utc::system_ns() - t0) / 1e9 + frames / 59.94 + 1.0;
    const bool ptp = !times.empty() && times.back().status[1] == 0x01;
    const double ahead_s = times.empty() ? 0 : (static_cast<double>(times.back().ns) - static_cast<double>(t0)) / 1e9;
    std::printf("  QR on PTP: %zu event times, last status %02x %02x, T - start %.3f s, stats ptp %d\n", times.size(),
                times.empty() ? 0 : times.back().status[0], times.empty() ? 0 : times.back().status[1], ahead_s, st.qr_time_ptp);
    CHECK(ptp && st.qr_time_ptp && ahead_s > 5.0 && ahead_s < 5.0 + run_s);
    bool steps = times.size() >= 3;
    for (size_t i = 1; i < times.size(); ++i)
        if (times[i].status[1] == 0x01 && times[i - 1].status[1] == 0x01) steps = steps && times[i].ns - times[i - 1].ns == 4004000000ull;
    CHECK(steps);
}

// A second mock input (mock_tap): the same wire, 2 frames late, its sound
// by the same time plus 0.5 ms. Frame k of the tap is frame k-2 of input 1,
// sample for sample.
static void test_tap() {
    decklink::MockOptions mo;
    mo.realtime = false;
    auto card = std::make_shared<decklink::MockCard>(mo);
    decklink::CaptureOptions co;
    co.card = card;
    co.mode = "720p59.94";
    co.block_when_full = true;
    decklink::DeckLinkSource a(co);
    co.card = decklink::mock_tap(card, 2, 0.5);
    decklink::DeckLinkSource b(co);
    CHECK(std::string(b.source_class()) == "mock" && co.card->info().name.find("delayed 2 frames") != std::string::npos);
    decklink::PlayoutOptions po;
    po.card = card;
    po.preroll_frames = 8;
    decklink::GeneratorOutput out(config(0.0), po);
    // Read both in step (the card waits on whichever is full), filed by
    // stream time: frames by card tick, sound by sample (a source sends no
    // frames until there is signal, so arrival order is not tick order).
    std::map<long, std::vector<std::uint8_t>> fa, fb;
    std::vector<double> aa, ab;
    std::size_t a0 = 0, b0 = 0;  // first sample each delivered
    int ch = 0;
    auto next_frame = [&](decklink::DeckLinkSource& s, std::map<long, std::vector<std::uint8_t>>& frames, std::vector<double>& audio,
                          std::size_t& first) {
        for (;;) {
            const auto u = s.next();
            if (u.kind == source::Unit::Kind::End) return false;
            if (u.kind == source::Unit::Kind::Audio) {
                ch = u.channels;
                const auto n0 = std::size_t(std::llround(u.t_s * 48000.0));
                const std::size_t n = u.audio.size() / std::size_t(u.channels);
                if (audio.empty()) first = n0;
                if (audio.size() < n0 + n) audio.resize(n0 + n, 0.0);
                for (std::size_t i = 0; i < n; ++i) audio[n0 + i] = u.audio[i * std::size_t(u.channels)];
            }
            if (u.kind == source::Unit::Kind::Frame) {
                std::vector<std::uint8_t> y(std::size_t(u.frame.width) * u.frame.height);
                for (int r = 0; r < u.frame.height; ++r)
                    std::copy_n(u.frame.data + std::size_t(r) * u.frame.stride, u.frame.width, y.data() + std::size_t(r) * u.frame.width);
                frames[std::lround(u.t_s * 60000.0 / 1001.0)] = std::move(y);
                return true;
            }
        }
    };
    for (int k = 0; k < 400; ++k)
        if (!next_frame(a, fa, aa, a0) || !next_frame(b, fb, ab, b0)) break;
    // The tap may start a few card periods (5 ticks) after input 1: tap
    // frame k = input frame k - j with j = 2 - 5m, its sound then 4004m
    // samples the other way.
    int j = 99;
    const long probe = fb.empty() ? 0 : fb.rbegin()->first - 100;
    for (int t = -30; t <= 30 && j == 99; ++t)
        if (fb.count(probe) && fa.count(probe - t) && fb[probe] == fa[probe - t]) j = t;
    CHECK(j != 99 && (2 - j) % 5 == 0);
    const long m = (2 - j) / 5;
    int same = 0, compared = 0;
    for (const auto& [k, y] : fb)
        if (k > fb.begin()->first + 10 && fa.count(k - j)) {
            ++compared;
            same += y == fa[k - j];
        }
    // Sound: 2 frames (1601.6 -> 1602 samples) + 24 samples, over the span
    // both delivered (each starts when its signal has settled).
    const long d = 1602 + 24 - 4004 * m;
    int s_same = 0, s_cmp = 0;
    const auto from = std::size_t(std::max({96000L, long(b0), long(a0) + d}));
    for (std::size_t n = from; n < ab.size() && long(n) - d >= 0 && std::size_t(long(n) - d) < aa.size(); ++n, ++s_cmp)
        s_same += ab[n] == aa[std::size_t(long(n) - d)];
    std::printf("  mock tap: %d/%d frames = input frame k%+d, %d/%d samples from %zu = input sample n%+ld (%d ch), first samples %zu and %zu\n",
                same, compared, -j, s_same, s_cmp, from, -d, ch, a0, b0);
    CHECK(compared > 200 && same == compared);
    CHECK(s_cmp > 40000 && s_same == s_cmp);
    bool threw = false;
    try { decklink::mock_tap(card, -1); } catch (const decklink::CardError&) { threw = true; }
    CHECK(threw);
}

// UTC for the QR tests: the system time at construction, then the steady clock
// the mock card runs on. A host whose system clock is being slewed (a macOS CI
// runner gained about 0.6 ms a second) would otherwise add its own drift.
struct SteadyUtc {
    std::int64_t base = utc::system_ns();
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    std::int64_t elapsed_ns() const {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    }
    double host_drift_ms() const { return static_cast<double>(utc::system_ns() - base - elapsed_ns()) / 1e6; }
};

// Without PTP the QR's frame-0 UTC follows the card's completions (audit
// 4, F2): a card clock 500 ppm off UTC moves it by 500 ppm of the time
// since following began (13 s in), where the old start-time anchor never
// moved. Run 20 s: about 3.5 ms, give or take the host's wake-up jitter
// (a loaded macOS CI runner read +7.0 ms), so the bounds are loose; the
// old code moved 0.
static void test_qr_follows_card_clock(bool stream_clock) {
    decklink::MockOptions mo;
    mo.realtime = true;
    mo.stream_clock = stream_clock;
    auto card = std::make_shared<decklink::MockCard>(mo);
    decklink::PlayoutOptions po;
    po.card = card;
    po.preroll_frames = 8;
    // UTC runs 500 ppm faster than the card's (steady) clock.
    const SteadyUtc host;
    po.utc_now = [host] { return host.base + static_cast<std::int64_t>(static_cast<double>(host.elapsed_ns()) * 1.0005); };
    po.utc_quality = [] { return utc::Quality{utc::Quality::Kind::Ntp, 1e-3}; };
    decklink::GeneratorOutput out(config(0.0), po);
    std::this_thread::sleep_for(std::chrono::seconds(5));   // past the pre-roll's own anchor
    const std::int64_t start = out.stats().qr_utc_frame0_ns;
    std::this_thread::sleep_for(std::chrono::seconds(15));
    const auto st = out.stats();
    const double moved_ms = static_cast<double>(st.qr_utc_frame0_ns - start) / 1e6;
    std::printf("  QR frame 0 followed the card clock (stream clock %d): moved %+.3f ms in 20 s (host clock drift %+.3f ms)\n", stream_clock, moved_ms,
                host.host_drift_ms());
    // With the stream clock: 500 ppm over the 15 s, known to a check a second.
    if (stream_clock) CHECK(start != 0 && moved_ms > 6.5 && moved_ms < 8.5);
    else CHECK(start != 0 && moved_ms > 1.0 && moved_ms < 12.0);
}

// The codes' T goes by the clock as it is, not as it was up to 0.2 ms ago
// (FINDINGS 6.24): at 100 ppm it moves by 0.1 ms at each check, once a second.
static void test_qr_time_is_not_held() {
    decklink::MockOptions mo;
    mo.realtime = true;
    mo.stream_clock = true;
    decklink::PlayoutOptions po;
    po.card = std::make_shared<decklink::MockCard>(mo);
    po.preroll_frames = 8;
    const SteadyUtc host;
    po.utc_now = [host] { return host.base + static_cast<std::int64_t>(static_cast<double>(host.elapsed_ns()) * 1.0001); };
    decklink::GeneratorOutput out(config(0.0), po);
    std::this_thread::sleep_for(std::chrono::seconds(2));
    std::int64_t was = out.stats().qr_utc_frame0_ns;
    std::vector<double> steps;
    for (int i = 0; i < 160; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const std::int64_t now = out.stats().qr_utc_frame0_ns;
        if (now != was) steps.push_back(static_cast<double>(now - was) / 1e6);
        was = now;
    }
    std::sort(steps.begin(), steps.end());
    const double median = steps.empty() ? 0 : steps[steps.size() / 2];
    std::printf("  QR frame 0 at 100 ppm: %zu steps in 8 s, median %.3f ms\n", steps.size(), median);
    CHECK(steps.size() >= 6 && median > 0.05 && median < 0.15);
}

// The card starts playback at its next frame slot, not at the start call
// (1-17 ms later on the DeckLink IP HD Optical): the codes' T must count
// from when frame 0 really left.
static void test_qr_start_time() {
    for (int i = 0; i < 4; ++i) {
        decklink::MockOptions mo;
        mo.realtime = true;
        const SteadyUtc host;
        auto card = std::make_shared<decklink::MockCard>(mo);
        decklink::CaptureOptions co;
        co.card = card;
        co.mode = "1080p59.94";
        decklink::DeckLinkSource src(co);   // the card's clock runs before the output starts
        std::this_thread::sleep_for(std::chrono::milliseconds(205 + 23 * i));
        decklink::PlayoutOptions po;
        po.card = card;
        po.preroll_frames = 8;
        po.utc_now = [host] { return host.base + host.elapsed_ns(); };
        gen::GeneratorConfig c = config(0.0);
        c.format = gen::find_format(co.mode);
        const std::int64_t before = utc::system_ns();
        decklink::GeneratorOutput out(c, po);
        std::this_thread::sleep_for(std::chrono::milliseconds(2500));
        const double err_ms = static_cast<double>(out.stats().qr_utc_frame0_ns - card->out_frame0_utc_ns()) / 1e6;
        std::printf("  QR frame 0 against when it left: %+.3f ms (it left %.1f ms after the output was opened, host clock drift %+.3f ms)\n",
                    err_ms, static_cast<double>(card->out_frame0_utc_ns() - before) / 1e6, host.host_drift_ms());
        CHECK(std::abs(err_ms) < 0.5);
    }
}

// The time from the end of a frame to the card's callback is not Latency:
// the card's stamp of each frame takes it off.
static void test_handover() {
    constexpr std::int64_t kFrame = 16'683'333, kHost = 1'800'000'000'000'000'000;
    CHECK(decklink::first_line_ns(kHost, 2'000'000, kFrame) == kHost - 2'000'000 - kFrame);
    CHECK(decklink::first_line_ns(kHost, 0, kFrame) == kHost - kFrame);
    CHECK(decklink::first_line_ns(kHost, 16'000'000, kFrame) == kHost - 16'000'000 - kFrame);
    CHECK(decklink::first_line_ns(kHost, 26'000'000, kFrame) == 0);
    // An ST 2110 card holds a picture one frame more before it stamps it.
    CHECK(decklink::first_line_ns(kHost, 2'000'000, kFrame, decklink::kHeldFramesIp) == kHost - 2'000'000 - 2 * kFrame);
    CHECK(decklink::first_line_ns(kHost, 26'000'000, kFrame, decklink::kHeldFramesIp) == 0);
    CHECK(decklink::first_line_ns(kHost, -1'000, kFrame) == 0);

    // When frame 0's first line came in, from the raw frames of an input.
    // Less the host clock's own drift: a CI Mac's is slewed by 1 ms in 2 s.
    static const SteadyUtc steady;
    struct Tap final : decklink::CaptureHandler {
        utc::Timeline host;
        double first_s = -1;
        int stamped = 0, unstamped = 0;
        void on_frame(const decklink::CapturedFrame& f) override {
            const std::int64_t now = utc::system_ns();
            const auto drift = std::int64_t(steady.host_drift_ms() * 1e6);
            if (f.no_signal) return;
            const double t = double(f.time) / double(f.timescale);
            if (first_s < 0) first_s = t;
            ++(f.host_ns ? stamped : unstamped);
            host.observe(t, (f.host_ns ? f.host_ns : now - kFrame) - drift);   // as DeckLinkSource does
        }
        void on_format_change(const decklink::Mode*, const std::string&) override {}
    };
    decklink::MockOptions mo;
    mo.realtime = true;
    auto card = std::make_shared<decklink::MockCard>(mo);
    const auto mode = decklink::find_mode("720p59.94");
    const decklink::MockHandover how[] = {{2'000'000, true}, {3'800'000, true}, {3'800'000, false}};
    Tap taps[3];
    std::vector<std::unique_ptr<decklink::Input>> in;
    for (int i = 0; i < 3; ++i) {
        in.push_back(decklink::mock_tap(card, 1, 0, how[i])->open_input());
        in.back()->start(mode, 16, taps[i]);
    }
    decklink::PlayoutOptions po;
    po.card = card;
    po.preroll_frames = 8;
    double err_ms[3];
    {
        decklink::GeneratorOutput out(config(0.0), po);
        std::this_thread::sleep_for(std::chrono::milliseconds(2500));
        const std::int64_t left = card->out_frame0_utc_ns();
        for (auto& i : in) i->stop();
        for (int i = 0; i < 3; ++i)
            err_ms[i] = double(taps[i].host.to_utc(taps[i].first_s).value_or(0) - left) / 1e6;
    }
    std::printf("  handover: frame 0 timed %+.3f ms (2.0 ms), %+.3f ms (3.8 ms), %+.3f ms (3.8 ms, no stamp); %d of %d frames unstamped\n",
                err_ms[0], err_ms[1], err_ms[2], taps[0].unstamped + taps[1].unstamped,
                taps[0].stamped + taps[1].stamped + taps[0].unstamped + taps[1].unstamped);
    CHECK(std::abs(err_ms[0]) < 0.5 && std::abs(err_ms[1]) < 0.5);
    CHECK(taps[2].stamped == 0 && err_ms[2] > 3.3 && err_ms[2] < 6.0);
    CHECK(taps[0].stamped > 0 && taps[1].stamped > 0);
}

// Opening an input takes a card a while, which the mock alone does not model.
struct SlowOpenCard final : decklink::Card {
    std::shared_ptr<decklink::Card> card;
    explicit SlowOpenCard(std::shared_ptr<decklink::Card> c) : card(std::move(c)) {}
    struct In final : decklink::Input {
        std::unique_ptr<decklink::Input> in;
        void start(const decklink::Mode& m, int ch, decklink::CaptureHandler& h) override {
            // The source's time goes on in steps of 5 frames (83 ms). At 100 ms
            // a mock clock 20 ms behind on a busy machine lost no step at all.
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            in->start(m, ch, h);
        }
        void stop() override { in->stop(); }
    };
    decklink::DeviceInfo info() const override { return card->info(); }
    std::unique_ptr<decklink::Input> open_input() override {
        auto i = std::make_unique<In>();
        i->in = card->open_input();
        return i;
    }
    std::unique_ptr<decklink::Output> open_output() override { return card->open_output(); }
};

// An input that was closed and opened again: the source's time stood still
// meanwhile, so frames after it are put on UTC from their own arrivals only.
static void test_reopen_utc() {
    decklink::MockOptions mo;
    mo.realtime = true;
    auto card = std::make_shared<decklink::MockCard>(mo);
    decklink::PlayoutOptions po;
    po.card = card;
    po.preroll_frames = 8;
    decklink::GeneratorOutput out(config(0.0), po);
    decklink::CaptureOptions co;
    co.card = std::make_shared<SlowOpenCard>(card);
    co.mode = "720p59.94";
    decklink::DeckLinkSource src(co);
    ingest::Ingest in(src, std::size_t(64) << 20);
    utc::Timeline reset, kept;   // as the service keeps it, and as it did
    int n = 0, after = 0;
    double early = 1e9, early_kept = 1e9;
    for (const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(8);
         after < 120 && std::chrono::steady_clock::now() < end;) {
        ingest::OwnedUnit u;
        if (!in.pop_for(0.2, u)) continue;
        if (u.kind == source::Unit::Kind::Discontinuity) {
            if (u.text == "no input signal" && n >= 60) card->pull_cable(false);
            if (u.clock_restarted) {
                reset.reset();
                after = 1;
            }
        }
        if (u.kind != source::Unit::Kind::Frame) continue;
        if (++n == 60) card->pull_cable(true);
        reset.observe(u.t_s, u.arrived_ns);
        kept.observe(u.t_s, u.arrived_ns);
        if (after == 0) continue;
        ++after;
        // The least of all frames: a slow machine delivers single ones late.
        early = std::min(early, double(u.arrived_ns - reset.to_utc(u.t_s).value_or(0)) / 1e6);
        early_kept = std::min(early_kept, double(u.arrived_ns - kept.to_utc(u.t_s).value_or(0)) / 1e6);
    }
    std::printf("  reopened input: frames timed %.1f ms early (%.1f ms without the reset)\n", early, early_kept);
    CHECK(after == 120 && early < 1.0 && early_kept > 15.0);
}

// A card whose output does not take pictures for a while.
struct RefusingCard final : decklink::Card {
    std::shared_ptr<decklink::Card> card;
    std::atomic<int> refuse{0};
    std::atomic<int> opened{0};
    explicit RefusingCard(std::shared_ptr<decklink::Card> c) : card(std::move(c)) {}
    struct Out final : decklink::Output {
        RefusingCard& c;
        std::unique_ptr<decklink::Output> o;
        explicit Out(RefusingCard& r) : c(r), o(r.card->open_output()) { ++c.opened; }
        void enable(const decklink::Mode& m, int ch) override { o->enable(m, ch); }
        void schedule_frame(const std::uint8_t* v, long rb, std::int64_t k) override {
            if (c.refuse > 0) { --c.refuse; throw decklink::CardError("ScheduleVideoFrame refused"); }
            o->schedule_frame(v, rb, k);
        }
        void schedule_audio(const std::int32_t* s, long n, std::int64_t at) override { o->schedule_audio(s, n, at); }
        void start(std::int64_t k) override { o->start(k); }
        void stop() override { o->stop(); }
        std::uint32_t buffered_frames() override { return o->buffered_frames(); }
        std::optional<double> stream_time_s() override { return o->stream_time_s(); }
        void on_completion(decklink::CompletionFn f) override { o->on_completion(std::move(f)); }
    };
    decklink::DeviceInfo info() const override { return card->info(); }
    std::unique_ptr<decklink::Input> open_input() override { return card->open_input(); }
    std::unique_ptr<decklink::Output> open_output() override { return std::make_unique<Out>(*this); }
    st2110::CardReport ip_report() override { return card->ip_report(); }
};

// The card refuses pictures: a few are left out and the output goes on; many
// in a row, and it is started again with the settings it had, until it runs.
static void refused_pictures() {
    decklink::MockOptions mo;
    mo.realtime = true;
    auto card = std::make_shared<RefusingCard>(std::make_shared<decklink::MockCard>(mo));
    decklink::PlayoutOptions po;
    po.card = card;
    po.preroll_frames = 8;
    auto out = std::make_unique<decklink::GeneratorOutput>(config(0), po);
    const auto wait = [&](auto pred, double s) {
        for (double t = 0; t < s; t += 0.02) {
            if (pred(out->stats())) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return false;
    };
    using Stats = decklink::GeneratorOutput::Stats;
    const auto plays_on = [&] {
        const long long n = out->stats().displayed;
        return wait([&](const Stats& s) { return s.displayed > n + 60; }, 10);
    };
    CHECK(plays_on());
    card->refuse = 3;
    CHECK(plays_on());
    auto s = out->stats();
    CHECK(s.refused == 3 && s.reopens == 0 && s.error.empty() && card->opened == 1);

    out->set_offsets(12, {});
    CHECK(wait([&](const Stats&) { return out->settings().audio.global_offset_ms == 12; }, 20));
    card->refuse = 11;   // ten stop it, and the first new start fails too
    CHECK(wait([](const Stats& x) { return !x.error.empty(); }, 5));
    CHECK(wait([](const Stats& x) { return x.reopens == 1; }, 15));
    CHECK(plays_on());
    s = out->stats();
    std::printf("  refused pictures: %lld left out, output opened %d times, \"%s\"\n", s.refused, card->opened.load(), s.reopen_reason.c_str());
    CHECK(s.error.empty() && !s.reopen_reason.empty() && card->opened == 3 && out->settings().audio.global_offset_ms == 12);

    // Ends at once while it is waiting to try again.
    card->refuse = 1 << 30;
    CHECK(wait([](const Stats& x) { return !x.error.empty(); }, 5));
    const auto t0 = std::chrono::steady_clock::now();
    out.reset();
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
}

// A restart of Windows leaves an ST 2110 card with nothing connected to its
// input and its output's stream off (docs/FINDINGS.md 6.23). VALID switches
// the output on, and connects the input to what it had before.
static void windows_restart() {
    const auto dir = std::filesystem::temp_directory_path() / "valid_test_routes";
    std::filesystem::remove_all(dir);
    const std::string path = (dir / "input_routes.json").string();
    using decklink::Routes;
    {
        RouteFile f(path);
        CHECK(f.last("a") == Routes{});
        f.note("a", {"v=0\r\nvideo \"1\"\r\n", "audio 1"});
        f.note("b", {"", "audio 2"});
        f.note("a", {"", "audio 3"});   // only its sound was routed anew
        const RouteFile again(path);
        CHECK((again.last("a") == Routes{"v=0\r\nvideo \"1\"\r\n", "audio 3"}) && (again.last("b") == Routes{"", "audio 2"}));
        std::filesystem::remove(path);
        f.note("a", again.last("a"));
        CHECK(!std::filesystem::exists(path));   // no change, not written
        std::ofstream(path) << "{ damaged";
        CHECK(RouteFile(path).last("a") == Routes{});
        std::filesystem::remove(path);
    }

    // One start of VALID: the frames of `s` seconds, and what came of it.
    struct Start { int frames = 0; Routes again; std::vector<std::string> said; bool refused = false, on = false; };
    const auto start = [&](bool restart, bool keep, int refuse_in, int refuse_out, double s) {
        decklink::MockOptions mo;
        mo.realtime = true;
        auto card = std::make_shared<decklink::MockCard>(mo);
        card->set_ip(decklink::MockIp{});
        if (restart) card->windows_restart(refuse_in, refuse_out);
        decklink::PlayoutOptions po;
        po.card = card;
        po.preroll_frames = 8;
        decklink::GeneratorOutput out(config(0), po);
        Start r;
        r.refused = out.stats().stream_off;
        std::atomic<bool> stop{false};
        decklink::CaptureOptions co;
        co.card = card;
        co.mode = "720p59.94";
        co.stop = &stop;
        auto file = std::make_shared<RouteFile>(path);
        if (keep) {
            co.last_routes = [file](const std::string& i) { return file->last(i); };
            co.note_routes = [file](const std::string& i, const Routes& now) { file->note(i, now); };
        }
        decklink::DeckLinkSource src(co);
        std::thread reader([&] {
            for (;;) {
                const auto u = src.next();
                if (u.kind == source::Unit::Kind::End) return;
                if (u.kind == source::Unit::Kind::Frame) ++r.frames;
                if (u.kind == source::Unit::Kind::Discontinuity) r.said.push_back(u.text);
            }
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(std::llround(s * 1e3)));
        src.ip_report();
        stop = true;
        reader.join();
        r.on = !out.stats().stream_off;
        r.again = card->connected_again();
        return r;
    };
    const auto said = [](const Start& r, const std::string& what) {
        return std::count_if(r.said.begin(), r.said.end(), [&](const std::string& t) { return t.find(what) != std::string::npos; });
    };
    // Connected as it is: left alone, and kept.
    const auto first = start(false, true, 0, 0, 2);
    const Routes had = RouteFile(path).last("mock");
    CHECK(first.frames > 30 && first.on && first.again == Routes{} && !had.video.empty() && !had.audio.empty());
    CHECK(said(first, "connected again") == 0);
    // After the restart: the same streams, at the first try.
    const auto back = start(true, true, 0, 0, 2);
    std::printf("  after a restart of the PC: %d frames, before it %d\n", back.frames, first.frames);
    CHECK(back.frames > 30 && back.on && !back.refused && back.again == had && said(back, "picture and sound it had before are connected again") == 1);
    // Nothing known of before: nothing is connected, and nothing forgotten.
    const auto unknown = start(true, false, 0, 0, 1);
    CHECK(unknown.frames == 0 && unknown.on && unknown.again == Routes{} && RouteFile(path).last("mock") == had);
    // The card refuses both at first: it is said once, and tried again.
    const auto late = start(true, true, 2, 1, 13);
    CHECK(late.refused && late.on && late.again == had && late.frames > 30);
    CHECK(said(late, "refused the stream it had before") == 1 && said(late, "had refused") == 1);
    std::filesystem::remove_all(dir);
}

// Against a real clock: a card that runs in real time. Alone on the machine
// (CMakeLists.txt), since a starved playout is late, as it would be on the card.
static void real_time_cases() {
    refused_pictures();
    windows_restart();
    test_qr_follows_card_clock(false);
    test_qr_follows_card_clock(true);
    test_qr_time_is_not_held();
    test_qr_start_time();
    test_handover();
    test_reopen_utc();

    // 5c. Shutdown with no input signal and no stop flag (an error exit):
    // the capture thread is blocked in next() and must be woken, or the
    // service hangs instead of exiting.
    {
        decklink::MockOptions mo;
        mo.realtime = true;
        auto card = std::make_shared<decklink::MockCard>(mo);
        decklink::CaptureOptions co;
        co.card = card;
        co.mode = "720p59.94";
        decklink::DeckLinkSource src(co);
        const auto t0 = std::chrono::steady_clock::now();
        {
            ingest::Ingest capture(src, 1u << 20);
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::printf("  shutdown without signal: %.2f s\n", s);
        CHECK(s < 2.0);
        CHECK(src.next().kind == source::Unit::Kind::End);
    }

    // 5b. Reader behind a realtime card: frames dropped, never blocking the
    // card, and announced as a discontinuity.
    {
        decklink::MockOptions mo;
        mo.realtime = true;
        auto card = std::make_shared<decklink::MockCard>(mo);
        decklink::CaptureOptions co;
        co.card = card;
        co.mode = "720p59.94";
        co.queue_frames = 2;
        decklink::DeckLinkSource src(co);
        decklink::PlayoutOptions po;
        po.card = card;
        po.preroll_frames = 8;
        decklink::GeneratorOutput out(config(0), po);
        // The input opened without signal, so it is reopened first.
        while (src.next().kind != source::Unit::Kind::Frame) {}
        std::this_thread::sleep_for(std::chrono::milliseconds(400));  // ~24 frames, queue holds 2
        bool overflow = false;
        for (int i = 0; i < 200 && !overflow; ++i) {
            const auto u = src.next();
            if (u.kind == source::Unit::Kind::Discontinuity && u.text.find("overflow") != std::string::npos) overflow = true;
        }
        CHECK(overflow);
        // On the present at once: what follows had not been waiting, and
        // reading at the card's pace loses no more.
        const auto waiting = src.next();
        CHECK(waiting.kind == source::Unit::Kind::Frame && utc::system_ns() - waiting.host_ns < 100'000'000);
        const long long lost = src.stats().dropped_overflow;
        bool again = false;
        for (int i = 0; i < 120; ++i) again = src.next().kind == source::Unit::Kind::Discontinuity || again;
        std::printf("  reader behind: %lld frames dropped, then %lld\n", lost, src.stats().dropped_overflow - lost);
        CHECK(!again && src.stats().dropped_overflow == lost);
        CHECK(src.stats().dropped_overflow > 0);
        CHECK(out.stats().late == 0);
    }
}

// As fast as the machine goes: these may share it.
static void stepped_cases(const std::string& prof) {
    const long long frames = 60 + 7 * 240;

    test_v210();
    test_program("720p59.94", 1);
    test_program("1080p59.94", 7);
    test_live_build();
    test_qr_out();
    test_qr_ptp();
    test_tap();

    CHECK(decklink::find_mode("1080p59.94").fps_num == 60000);
    CHECK(decklink::list_devices().back().id == "mock");

    // 3. Same readings as the in-app loopback.
    gen::LoopbackOptions lo;
    lo.realtime = false;
    gen::LoopbackSource la(config(-7.3), lo);
    const Run ref_a = run(la, prof, frames);
    const Run ca = card_run(config(-7.3), prof, frames);
    const Run cb = card_run(config(12.5, 5, 20.0), prof, frames);
    CHECK(ca.monotonic && cb.monotonic);
    for (size_t i = 0; i < 16 && i < ca.headline.size() && i < cb.headline.size() && i < ref_a.headline.size(); ++i) {
        const double want = (i == 4) ? 39.8 : 19.8;
        const double d = cb.headline[i] - ca.headline[i];
        std::printf("  ch %2zu  loopback %+8.4f  card A %+8.4f  card B %+8.4f  delta %+8.4f (want %+5.1f)  %s/%s\n",
                    i + 1, ref_a.headline[i], ca.headline[i], cb.headline[i], d, want, ca.status[i].c_str(),
                    cb.status[i].c_str());
        CHECK(std::abs(ca.headline[i] - ref_a.headline[i]) < 0.001);
        CHECK(std::abs(d - want) < 0.1);
        CHECK(ca.status[i] == "LOCKED" && cb.status[i] == "LOCKED");
    }

    // 4. Card A/V skew: 48 samples late = +1.000 ms on every channel.
    const Run sk = card_run(config(-7.3), prof, frames, 48);
    for (size_t i = 0; i < sk.headline.size() && i < ca.headline.size(); ++i) {
        const double d = sk.headline[i] - ca.headline[i];
        if (std::abs(d - 1.0) >= 0.01) std::printf("  skew ch %2zu: delta %+8.4f (want +1.0000)\n", i + 1, d);
        CHECK(std::abs(d - 1.0) < 0.01);
    }

    // 4b. Frames that come without an audio packet, their samples with the
    // next frame's: no discontinuity, same readings (each one used to raise
    // a false "audio packet time not contiguous" and reset every channel).
    {
        const Run la = card_run(config(-7.3), prof, frames, 0, 97);
        int audio_notes = 0;
        for (const auto& n : la.notes)
            if (n.find("audio") != std::string::npos) {
                std::printf("  late audio: unexpected \"%s\"\n", n.c_str());
                ++audio_notes;
            }
        CHECK(audio_notes == 0);
        for (size_t i = 0; i < la.headline.size() && i < ca.headline.size(); ++i) {
            // Audio now reaches the reader a frame later on some cycles, so
            // analysis passes see slightly different windows: same reading
            // to well within the per-cycle scatter, not bit-identical.
            if (std::abs(la.headline[i] - ca.headline[i]) >= 0.001)
                std::printf("  late audio ch %2zu: %+8.4f vs %+8.4f\n", i + 1, la.headline[i], ca.headline[i]);
            CHECK(std::abs(la.headline[i] - ca.headline[i]) < 0.01);
            CHECK(la.status[i] == "LOCKED");
        }
    }

    // 5a. Cable pull: no signal, then restored, each a discontinuity.
    {
        decklink::MockOptions mo;
        mo.realtime = false;
        auto card = std::make_shared<decklink::MockCard>(mo);
        decklink::CaptureOptions co;
        co.card = card;
        co.mode = "720p59.94";
        co.block_when_full = true;
        decklink::DeckLinkSource src(co);
        decklink::PlayoutOptions po;
        po.card = card;
        po.preroll_frames = 8;
        decklink::GeneratorOutput out(config(0), po);
        std::vector<std::string> notes;
        long long n = 0;
        double last_t = -1;
        bool forward = true;  // times carry on across the reopen
        while (n < 200) {
            const auto u = src.next();
            if (u.kind == source::Unit::Kind::Frame) {
                forward = forward && u.t_s > last_t;
                last_t = u.t_s;
            }
            if (u.kind == source::Unit::Kind::Frame && ++n == 50) card->pull_cable(true);
            if (u.kind == source::Unit::Kind::Discontinuity) {
                notes.push_back(u.text);
                if (u.text == "no input signal" && n >= 50) card->pull_cable(false);
            }
            if (u.kind == source::Unit::Kind::End) break;
        }
        int lost = 0, restored = 0;
        for (const auto& s : notes) {
            lost += s == "no input signal";
            restored += s == "input signal restored";
        }
        CHECK(lost >= 1 && restored >= 1 && n == 200);
        // The input is reopened once per loss, after "restored" and before
        // any further frame.
        CHECK(src.stats().reopens == restored);
        CHECK(!notes.empty() && notes.back() == "input reopened after the signal came back");
        CHECK(forward);
    }

    // 5d. Reopened once after the start: before any frame, once, times
    // forward, and not again while the signal stays.
    {
        decklink::MockOptions mo;
        mo.realtime = false;
        auto card = std::make_shared<decklink::MockCard>(mo);
        decklink::PlayoutOptions po;
        po.card = card;
        po.preroll_frames = 8;
        decklink::GeneratorOutput out(config(0), po);
        decklink::CaptureOptions co;
        co.card = card;
        co.mode = "720p59.94";
        co.block_when_full = true;
        co.reopen_after_start_frames = 40;
        decklink::DeckLinkSource src(co);
        long long n = 0, before = 0;
        int told = 0;
        double last_t = -1;
        bool forward = true;
        while (n < 200) {
            const auto u = src.next();
            if (u.kind == source::Unit::Kind::End) break;
            if (u.kind == source::Unit::Kind::Discontinuity && u.text == "input reopened once after the start") ++told;
            if (u.kind != source::Unit::Kind::Frame) continue;
            if (!told) ++before;
            forward = forward && u.t_s > last_t;
            last_t = u.t_s;
            ++n;
        }
        std::printf("  reopened after the start: %d time(s), first frame at %.2f s or later\n", told, 40 / 59.94);
        CHECK(n == 200 && told == 1 && before == 0 && forward);
        CHECK(src.stats().reopens == 1);
    }

    // 5e. An input in doubt (distrust()) is reopened once, two seconds
    // after the last call; nothing is delivered meanwhile, times carry on.
    {
        decklink::MockOptions mo;
        mo.realtime = false;
        auto card = std::make_shared<decklink::MockCard>(mo);
        decklink::PlayoutOptions po;
        po.card = card;
        po.preroll_frames = 8;
        decklink::GeneratorOutput out(config(0), po);
        decklink::CaptureOptions co;
        co.card = card;
        co.mode = "720p59.94";
        co.block_when_full = true;
        decklink::DeckLinkSource src(co);
        std::vector<std::string> notes;
        long long n = 0;
        double last_t = -1, gap = 0;
        bool forward = true;
        while (n < 200) {
            const auto u = src.next();
            if (u.kind == source::Unit::Kind::End) break;
            if (u.kind == source::Unit::Kind::Discontinuity && n >= 50) notes.push_back(u.text);
            if (u.kind != source::Unit::Kind::Frame) continue;
            forward = forward && u.t_s > last_t;
            if (n > 0) gap = std::max(gap, u.t_s - last_t);
            last_t = u.t_s;
            if (++n == 50) {
                src.distrust("held up");
                src.distrust("held up again");
            }
        }
        std::printf("  input in doubt: %zu notes, longest gap %.2f s\n", notes.size(), gap);
        CHECK(n == 200 && forward && src.stats().reopens == 1);
        CHECK(notes.size() == 2 && notes.front() == "held up" &&
              notes.back() == "input reopened to put its sound back in place");
        CHECK(gap > 1.9 && gap < 7.0);
    }

    // Refusals are explicit (spec 5.2b, 15.5).
    {
        decklink::MockOptions mo;
        mo.max_audio_channels = 8;
        auto card = std::make_shared<decklink::MockCard>(mo);
        decklink::CaptureOptions co;
        co.card = card;
        co.mode = "720p59.94";
        bool refused = false;
        try {
            decklink::DeckLinkSource src(co);
        } catch (const source::SourceError& e) {
            refused = std::string(e.what()).find("16 are required") != std::string::npos;
        }
        CHECK(refused);
    }
}

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: test_decklink <profiles dir> [stepped|realtime]\n"); return 2; }
    const std::string part = argc > 2 ? argv[2] : "";
    if (!part.empty() && part != "stepped" && part != "realtime") {
        std::fprintf(stderr, "no part named %s\n", part.c_str());
        return 2;
    }
    if (part != "realtime") stepped_cases(std::string(argv[1]) + "/valid8_720p5994.json");
    if (part != "stepped") real_time_cases();

    if (failures) { std::printf("%d check(s) failed\n", failures); return 1; }
    std::printf("all decklink tests passed\n");
    return 0;
}
