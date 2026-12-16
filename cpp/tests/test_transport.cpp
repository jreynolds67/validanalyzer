// Transport timing against the PTP frame grid (valid/transport.hpp).
//
//  1. Grid arithmetic: a source on the grid reads 0 at every supported
//     rate, across the 32-bit RTP wrap, for PTP times decades apart.
//  2. Offsets read back within one 90 kHz tick (11.1 us), both signs.
//  3. Unwrapping tolerates a host clock hours off.
//  4. Rasters and the lines + pixels conversion.
//  5. Timer states: NoPtp, Waiting, Unlocked, Measuring, reset.
//  6. End to end: generator -> mock ST 2110 card -> DeckLinkSource reads the
//     mock's offset from the grid; a mock without PTP and the in-app
//     loopback report NO_PTP with the reason; a source moving against the
//     grid and stamps stopping are followed.
//
//   test_transport
#include "valid/decklink/capture.hpp"
#include "valid/decklink/mock.hpp"
#include "valid/decklink/playout.hpp"
#include "valid/gen/loopback.hpp"
#include "valid/transport.hpp"

#include <cmath>
#include <cstdio>
#include <random>
#include <string>

using namespace valid;
namespace tp = valid::transport;

static int failures = 0;
#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            ++failures;                                                              \
        }                                                                            \
    } while (0)

struct Rate {
    const char* name;
    int w, h, num, den;
};
static const Rate kRates[] = {
    {"1080p59.94", 1920, 1080, 60000, 1001}, {"1080p50", 1920, 1080, 50, 1},
    {"1080p29.97", 1920, 1080, 30000, 1001}, {"1080p25", 1920, 1080, 25, 1},
    {"1080p23.98", 1920, 1080, 24000, 1001}, {"1080p24", 1920, 1080, 24, 1},
    {"720p59.94", 1280, 720, 60000, 1001},   {"720p50", 1280, 720, 50, 1},
};

static double tick_us() { return 1e6 / double(tp::kRtpRate); }

static void test_grid() {
    std::mt19937_64 rng(7);
    for (const auto& r : kRates) {
        // TAI 2000..2090, plus the frames either side of each 32-bit wrap.
        int bad = 0;
        for (int i = 0; i < 2000; ++i) {
            const double tai = 946684800.0 + double(rng() % 2840000000ULL);
            const std::int64_t n = tp::grid_frame_at(tai, r.num, r.den) + std::int64_t(rng() % 1000);
            const auto rtp = tp::rtp_at(n, 0, r.num, r.den);
            const double approx = double(n) * r.den / r.num;
            const auto full = tp::unwrap(rtp, approx);
            if (full != tp::grid_ticks(n, r.num, r.den) || tp::offset_ticks(full, r.num, r.den) != 0) ++bad;
        }
        // A wrap: the first grid frame at or after k * 2^32 ticks.
        for (std::int64_t k = 300; k < 310; ++k) {
            const std::int64_t wrap = k * tp::kRtpWrap;
            std::int64_t n = std::int64_t(double(wrap) / tp::kRtpRate * r.num / r.den) - 3;
            for (int j = 0; j < 8; ++j, ++n) {
                const auto full = tp::unwrap(tp::rtp_at(n, 0, r.num, r.den), double(n) * r.den / r.num + 1.0);
                if (full != tp::grid_ticks(n, r.num, r.den) || tp::offset_ticks(full, r.num, r.den) != 0) ++bad;
            }
        }
        std::printf("  grid %s: %d bad\n", r.name, bad);
        CHECK(bad == 0);
    }
}

static void test_offsets() {
    std::mt19937_64 rng(11);
    for (const auto& r : kRates) {
        const double frame_us = 1e6 * r.den / r.num;
        double worst = 0;
        for (int i = 0; i < 2000; ++i) {
            const std::int64_t n = tp::grid_frame_at(1.8e9 + double(rng() % 100000000), r.num, r.den);
            // Within ±(half a frame - 2 ticks), so the nearest grid point is n.
            const double lim = frame_us / 2 - 2 * tick_us();
            const double off_us = (double(rng() % 2000001) / 1000000.0 - 1) * lim;
            const auto rtp = tp::rtp_at(n, std::llround(off_us * 1000), r.num, r.den);
            const auto got = tp::offset_ticks(tp::unwrap(rtp, double(n) * r.den / r.num), r.num, r.den);
            worst = std::max(worst, std::fabs(double(got) * tick_us() - off_us));
        }
        std::printf("  offsets %s: worst error %.2f us\n", r.name, worst);
        CHECK(worst <= tick_us() + 1e-6);
    }
}

static void test_unwrap() {
    std::mt19937_64 rng(3);
    int bad = 0;
    for (int i = 0; i < 10000; ++i) {
        const std::int64_t full = std::int64_t(1.7e9 * tp::kRtpRate) + std::int64_t(rng() % (1ULL << 40));
        const double truth = double(full) / tp::kRtpRate;
        const double err_s = (double(rng() % 2000001) / 1000000.0 - 1) * 6 * 3600;  // ±6 h
        if (tp::unwrap(std::uint32_t(full & 0xffffffff), truth + err_s) != full) ++bad;
    }
    CHECK(bad == 0);
}

static void test_raster_and_lines() {
    const auto r1 = tp::raster_for(1920, 1080, 60000, 1001);
    CHECK(r1 && r1->total_lines == 1125 && r1->samples_per_line == 2200);
    const auto r2 = tp::raster_for(1920, 1080, 50, 1);
    CHECK(r2 && r2->samples_per_line == 2640);
    const auto r3 = tp::raster_for(1920, 1080, 24000, 1001);
    CHECK(r3 && r3->samples_per_line == 2750);
    const auto r4 = tp::raster_for(1280, 720, 50, 1);
    CHECK(r4 && r4->total_lines == 750 && r4->samples_per_line == 1980);
    CHECK(!tp::raster_for(720, 576, 25, 1));

    // 1080p50: one line is 20000/1125 us, one sample line/2640. +9 ticks =
    // 100 us = 5 lines (88.89 us) + 11.11 us = 1650 samples.
    for (int sign : {1, -1}) {
        tp::Timer t(1920, 1080, 50, 1, 20);
        const std::int64_t n = tp::grid_frame_at(1.8e9, 50, 1);
        for (int i = 0; i < 20; ++i) {
            const auto ticks = tp::grid_ticks(n + i, 50, 1) + sign * 9;
            t.on_frame(std::uint32_t(ticks & 0xffffffff), double(n + i) / 50);
        }
        const auto rd = t.reading();
        CHECK(rd.state == tp::State::Measuring);
        CHECK(std::fabs(rd.offset_us - sign * 100.0) < 1e-6);
        CHECK(rd.lines == sign * 5 && rd.pixels == sign * 1650);
        std::printf("  1080p50 %+d ticks: %+.1f us = %lld lines %lld px\n", sign * 9, rd.offset_us, rd.lines, rd.pixels);
    }
}

static void test_timer_states() {
    tp::Timer t(1920, 1080, 60000, 1001, 30);
    CHECK(t.reading().state == tp::State::NoPtp);
    t.on_unstamped_frame();
    CHECK(t.reading().state == tp::State::NoPtp && t.reading().why.find("no RTP") != std::string::npos);
    const std::int64_t n = tp::grid_frame_at(1.8e9, 60000, 1001);
    auto feed = [&](int k, std::int64_t from) {
        for (int i = 0; i < k; ++i) {
            const auto g = tp::grid_ticks(from + i, 60000, 1001) + 3;
            t.on_frame(std::uint32_t(g & 0xffffffff), double(from + i) * 1001 / 60000);
        }
    };
    feed(5, n);
    CHECK(t.reading().state == tp::State::Waiting);
    feed(10, n + 5);
    auto rd = t.reading();
    CHECK(rd.state == tp::State::Measuring && std::fabs(rd.offset_us - 3 * tick_us()) < 1e-6);
    CHECK(!rd.ptp_locked);  // card did not say
    t.set_ptp(false, 1200);
    rd = t.reading();
    CHECK(rd.state == tp::State::Unlocked && rd.margin_ns && *rd.margin_ns == 1200);
    t.set_ptp(true, 40);
    CHECK(t.reading().state == tp::State::Waiting);  // the window restarted at the loss
    feed(20, n + 15);
    CHECK(t.reading().state == tp::State::Measuring && t.reading().ptp_locked == true);
    t.reset();
    CHECK(t.reading().state == tp::State::Waiting);
    feed(12, n + 40);
    for (int i = 0; i < 30; ++i) t.on_unstamped_frame();
    CHECK(t.reading().state == tp::State::NoPtp && t.reading().why.find("stopped") != std::string::npos);
}

// Generator -> mock card -> DeckLinkSource; returns the reading after
// `frames` frames.
static tp::Reading card_reading(bool ptp, double offset_us, int frames) {
    decklink::MockOptions mo;
    mo.realtime = false;
    mo.ptp = ptp;
    mo.ptp_offset_ns = std::llround(offset_us * 1000);
    auto card = std::make_shared<decklink::MockCard>(mo);
    decklink::CaptureOptions co;
    co.card = card;
    co.mode = "720p59.94";
    co.block_when_full = true;
    decklink::DeckLinkSource src(co);
    decklink::PlayoutOptions po;
    po.card = card;
    po.preroll_frames = 8;
    gen::GeneratorConfig gc;
    gc.format = gen::find_format("720p59.94");
    decklink::GeneratorOutput out(gc, po);
    int n = 0;
    while (n < frames) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) ++n;
    }
    return src.transport();
}

static void test_end_to_end() {
    for (double off : {0.0, 250.0, -3000.0, 7000.0}) {
        const auto rd = card_reading(true, off, 120);
        std::printf("  mock card %+.0f us: %s %+.1f us (%lld lines %lld px), spread %.1f us, %d frames\n", off,
                    tp::state_name(rd.state), rd.offset_us, rd.lines, rd.pixels, rd.max_us - rd.min_us, rd.frames);
        CHECK(rd.state == tp::State::Measuring);
        CHECK(std::fabs(rd.offset_us - off) <= tick_us() + 1e-6);
        CHECK(rd.max_us - rd.min_us <= tick_us() + 1e-6);
    }
    {
        const auto rd = card_reading(false, 0, 60);
        CHECK(rd.state == tp::State::NoPtp && rd.why.find("no RTP") != std::string::npos);
    }
    // The source moves against the grid, then stamps stop.
    {
        decklink::MockOptions mo;
        mo.realtime = false;
        mo.ptp = true;
        mo.ptp_offset_ns = 500000;
        auto card = std::make_shared<decklink::MockCard>(mo);
        decklink::CaptureOptions co;
        co.card = card;
        co.mode = "720p59.94";
        co.block_when_full = true;
        decklink::DeckLinkSource src(co);
        decklink::PlayoutOptions po;
        po.card = card;
        po.preroll_frames = 8;
        gen::GeneratorConfig gc;
        gc.format = gen::find_format("720p59.94");
        decklink::GeneratorOutput out(gc, po);
        auto frames = [&](int k) {
            for (int n = 0; n < k;) {
                const auto u = src.next();
                if (u.kind == source::Unit::Kind::End) return;
                if (u.kind == source::Unit::Kind::Frame) ++n;
            }
        };
        frames(60);
        CHECK(src.transport().state == tp::State::Measuring);
        card->set_ptp(true, -500000);
        frames(90);
        CHECK(std::fabs(src.transport().offset_us + 500) <= tick_us() + 1e-6);
        card->set_ptp(false, 0);
        frames(60);
        const auto rd = src.transport();
        std::printf("  stamps stopped: %s (%s)\n", tp::state_name(rd.state), rd.why.c_str());
        CHECK(rd.state == tp::State::NoPtp && rd.why.find("stopped") != std::string::npos);
    }
    // The in-app loopback has no PTP clock and says so.
    {
        gen::LoopbackOptions lo;
        lo.realtime = false;
        lo.max_frames = 2;
        gen::GeneratorConfig gc;
        gc.format = gen::find_format("720p59.94");
        gen::LoopbackSource lb(gc, lo);
        const auto rd = lb.transport();
        CHECK(rd.state == tp::State::NoPtp && rd.why.find("loopback") != std::string::npos);
    }
}

int main() {
    test_grid();
    test_offsets();
    test_unwrap();
    test_raster_and_lines();
    test_timer_states();
    test_end_to_end();
    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("transport: all passed\n");
    return 0;
}
