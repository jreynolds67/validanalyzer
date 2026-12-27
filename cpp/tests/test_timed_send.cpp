// TimedSender against a fake card: a frame clock on the host clock, a sound
// buffer that plays out at 48 kHz, and a record of which picture and which
// samples left in every frame.
//   - pictures go out in order, one a frame, at the chosen moment;
//   - picture k leaves with sample S(k), at the start and after a restart,
//     whether it leaves at the first or the second frame boundary;
//   - a slot missed drops its picture, and the rest stay in place;
//   - a feeder that falls behind loses pictures, not the place;
//   - sound running out, or a long stall, starts both again together;
//   - a step of the card's clock, either way, does the same; a tiny one is
//     only counted;
//   - every picture handed over comes back exactly once;
//   - stop() while waiting returns, a refused card reports an error.
#include "valid/decklink/card.hpp"
#include "valid/decklink/timed_send.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <timeapi.h>
#endif

using namespace valid;
using decklink::TimedSender;
using Host = std::chrono::steady_clock;

static int failures = 0;
#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); ++failures; } \
    } while (0)

namespace {

constexpr int kCh = 2;
struct Fmt {
    int num = 60000, den = 1001;
    decklink::SendTiming timing{12.65, 2};
    double period_us() const { return 1e6 * den / num; }
    int copy_ms = 1;             // how long the card takes for a picture
    std::int64_t S(std::int64_t k) const { return k * 48000 * den / num; }
};
const Fmt k1080p59, k25{25, 1, {3.0, 1, 2.0}}, k23{24000, 1001, {3.0, 1, 2.0}}, k29{30000, 1001, {3.0, 1, 2.0}},
    k720p59{60000, 1001, {3.0, 1, 2.0}};

struct FakeCard final : TimedSender::Port {
    explicit FakeCard(Fmt f = {}) : fmt(f), kPeriod(f.period_us()) {}
    const Fmt fmt;
    const double kPeriod;
    const Host::time_point t0 = Host::now();
    struct Shown {
        std::int64_t slot, k;      // slot: frame of the card's clock it was sent in
        double at_ms;              // into that frame
        double sample;             // sample leaving as it starts to leave
        int opened;
    };
    std::mutex m;
    std::vector<Shown> shown;
    // Sound: the buffer drains in real time from the first write, whose
    // first sample leaves at the second frame boundary after it.
    std::int64_t first_sample = -1, next_sample = -1, written = 0;
    bool broken_order = false;
    double play_from_us = 0;
    double sound_leaves_us = 0;        // host time the first sample leaves
    int opened = 0;
    std::atomic<int> stall_ms{0};      // the next send takes this long
    std::atomic<bool> refuse{false}, no_clock{false};

    std::atomic<double> stepped_us{0};   // the frame clock is set anew; the sound plays on
    // Nor does it run while the output is closed and for a moment after it was
    // opened (docs/FINDINGS.md 6.24).
    double opening_ms = 0;               // how long that is
    std::atomic<double> stands_until_us{0};
    void stand(double ms) {
        const double t = now_us();
        stepped_us = stepped_us - 1000 * ms;
        stands_until_us = t + 1000 * ms;
    }
    double card_us() const { return std::max(now_us(), stands_until_us.load()) + stepped_us; }
    double now_us() const { return std::chrono::duration<double, std::micro>(Host::now() - t0).count() + 5e6; }
    std::int64_t left() const {        // holds m
        if (written == 0) return 0;
        return std::max<std::int64_t>(0, written - std::int64_t((now_us() - play_from_us) * 0.048));
    }
#if defined(_WIN32)
    void thread_started() override { timeBeginPeriod(1); }   // as the real card's
    void thread_ending() override { timeEndPeriod(1); }
#endif
    bool clock(TimedSender::Clock& c) override {
        if (no_clock) return false;
        c.now_us = card_us();
        c.boundary_us = std::floor(c.now_us / kPeriod) * kPeriod;
        return true;
    }
    void sleep_ms(int ms) override { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
    bool send(void* f) override {
        {
            std::lock_guard<std::mutex> lk(m);
            const double t = card_us();
            const std::int64_t slot = std::int64_t(std::floor(t / kPeriod));
            const double leaves_us = double(slot + fmt.timing.leaves) * kPeriod - stepped_us;
            const double played = (leaves_us - sound_leaves_us) * 0.048;
            shown.push_back({slot, std::int64_t(reinterpret_cast<std::intptr_t>(f)) - 1, (t - slot * kPeriod) / 1000,
                             double(first_sample) + played, opened});
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(fmt.copy_ms + stall_ms.exchange(0)));
        return !refuse;
    }
    std::uint32_t audio_buffered() override { std::lock_guard<std::mutex> lk(m); return std::uint32_t(left()); }
    std::uint32_t write_audio(const std::int32_t* s, std::uint32_t n) override {
        std::lock_guard<std::mutex> lk(m);
        for (std::uint32_t i = 0; i < n; ++i) {
            if (next_sample >= 0 && s[i * kCh] != next_sample) broken_order = true;
            if (next_sample < 0) {
                first_sample = s[i * kCh];
                play_from_us = now_us();
                sound_leaves_us = (std::floor((play_from_us + stepped_us) / kPeriod) + 2) * kPeriod - stepped_us;
            }
            next_sample = s[i * kCh] + 1;
        }
        written += n;
        return n;
    }
    bool reopen() override {
        std::lock_guard<std::mutex> lk(m);
        first_sample = next_sample = -1;
        written = 0;
        ++opened;
        if (opening_ms > 0) stand(opening_ms);
        return true;
    }
};

// Feeds as GeneratorOutput does: `ahead` pictures handed over and not back.
struct Rig {
    const Fmt fmt;
    FakeCard card;
    std::mutex m;
    std::multiset<std::int64_t> back;
    long long sent = 0, dropped = 0, flushed = 0;
    std::atomic<long long> done{0};
    std::atomic<bool> pause{false}, quit{false};
    std::atomic<std::int64_t> fed{0};
    std::string error;
    TimedSender snd;
    std::thread feeder;

    explicit Rig(int ahead = 30, Fmt f = {}, double opening_ms = 0)
        : fmt(f), card(f), snd(card, f.num, f.den, kCh, f.timing, [this](std::int64_t k, void* f, TimedSender::Result r) {
              CHECK(std::int64_t(reinterpret_cast<std::intptr_t>(f)) == k + 1);
              std::lock_guard<std::mutex> lk(m);
              back.insert(k);
              ++(r == TimedSender::Result::Sent ? sent : r == TimedSender::Result::Dropped ? dropped : flushed);
              ++done;
          }) {
        for (int i = 0; i < ahead; ++i) feed();
        card.opening_ms = opening_ms;
        if (opening_ms > 0) card.stand(opening_ms);
        snd.start();
        feeder = std::thread([this, ahead] {
            try {
                while (!quit) {
                    if (pause || fed - done >= ahead) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); continue; }
                    feed();
                }
            } catch (const std::exception& e) { std::lock_guard<std::mutex> lk(m); error = e.what(); }
        });
    }
    void feed() {
        const std::int64_t k = fed;
        std::vector<std::int32_t> a;
        for (std::int64_t s = fmt.S(k); s < fmt.S(k + 1); ++s) a.insert(a.end(), {std::int32_t(s), std::int32_t(-s)});
        snd.push_audio(a.data(), long(a.size() / kCh), fmt.S(k));
        snd.push_frame(reinterpret_cast<void*>(std::intptr_t(k + 1)), k);
        ++fed;
    }
    void end() {
        quit = true;
        if (feeder.joinable()) feeder.join();
        snd.stop();
    }
    ~Rig() { end(); }
};

void run_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// Between restarts, pictures sit on the card's frame clock and the sound on
// the pictures: sample S(k) leaves as picture k starts to.
void check_place(Rig& r, const char* what) {
    std::lock_guard<std::mutex> lk(r.card.m);
    const auto& v = r.card.shown;
    CHECK(!r.card.broken_order);
    double worst = 0;
    long off = 0;
    for (std::size_t i = 0; i < v.size(); ++i) {
        std::size_t j = i;
        while (j > 0 && v[j - 1].opened == v[i].opened) --j;   // first of this opening
        if (v[i].slot - v[j].slot != v[i].k - v[j].k) ++off;
        worst = std::max(worst, std::abs(v[i].sample - double(r.fmt.S(v[i].k))) / 48.0);
    }
    std::vector<double> at;
    for (const auto& s : v) at.push_back(s.at_ms);
    std::sort(at.begin(), at.end());
    std::printf("  %-22s %4zu pictures, %ld out of place, sound within %.2f ms, sent %.2f ms into the frame (middle)\n",
                what, v.size(), off, worst, at.empty() ? 0.0 : at[at.size() / 2]);
    CHECK(!v.empty() && off == 0);
    CHECK(at.empty() || std::abs(at[at.size() / 2] - r.fmt.timing.at_ms) < 1.0);
    CHECK(worst < 0.05);           // a slot out would be 16 ms or more
}

void check_all_back(Rig& r) {
    r.end();
    CHECK(std::int64_t(r.back.size()) == r.fed);
    std::int64_t want = 0;
    for (auto k : r.back) CHECK(k == want++);
    CHECK(r.sent == r.snd.stats().sent);
}

void test_plain(const Fmt& f, const char* what) {
    // A busy host (CI) can hold the sender past what the sound buffer lasts,
    // which is a restart: one run of four must go through without.
    for (int i = 0; i < 4; ++i) {
        Rig r(30, f);
        run_ms(1500);
        const auto t = r.snd.stream_time_s();
        if (r.snd.stats().restarts > 0 || !t) {
            CHECK(i < 3);
            continue;
        }
        {
            // Stream time: when picture k starts leaving.
            std::lock_guard<std::mutex> lk(r.card.m);
            const auto& s = r.card.shown.back();
            const double left_us = double(s.slot + f.timing.leaves) * f.period_us();
            const double want = double(s.k) * f.den / f.num + (r.card.now_us() - left_us) / 1e6;
            std::printf("  stream time %.4f s, from the last picture %.4f s\n", *t, want);
            CHECK(std::abs(*t - want) < 0.015);   // measured moments apart on a busy host
        }
        check_place(r, what);
        CHECK(r.snd.stats().timed && r.snd.stats().at_ms == f.timing.at_ms);
        // This card takes a picture in a millisecond: too fast where it must
        // not leave at the first boundary.
        CHECK(r.snd.stats().early_start == (f.timing.leaves == 2));
        {
            // The frame boundary of the first picture, whose sound may have
            // been started a frame before.
            std::lock_guard<std::mutex> lk(r.card.m);
            const auto& s = r.card.shown.front();
            CHECK(std::abs(r.snd.stats().start_us - double(s.slot - s.k) * f.period_us()) < 1.0);
        }
        check_all_back(r);
        CHECK(!r.snd.stream_time_s());
        break;
    }
}

// A first picture that the card takes too fast can leave a frame early, where
// it must not leave at the first boundary (1080p59.94).
void test_early_start() {
    const auto early = [](Fmt f, int copy_ms, double at_least_ms, double at_most_ms) {
        f.copy_ms = copy_ms;
        for (int i = 0; i < 6; ++i) {       // a busy host sends late or copies slowly: again
            Rig r(30, f);
            run_ms(300);
            const auto st = r.snd.stats();
            const double took = st.first_copy_ms + st.worst_late_ms;
            if (st.first_copy_ms > 0 && took >= at_least_ms && took <= at_most_ms) return st.early_start ? 1 : 0;
        }
        return -1;
    };
    CHECK(early(k1080p59, 1, 0, 2.8) == 1);
    CHECK(early(k1080p59, 4, 3.2, 100) == 0);
}

void test_missed_slot(const Fmt& f) {
    Rig r(30, f);
    run_ms(400);
    r.card.stall_ms = int(1.8 * f.period_us() / 1000);   // one or two slots gone; the sound lasts
    run_ms(500);
    const auto st = r.snd.stats();
    CHECK(st.missed_slots >= 1 && st.restarts == 0 && st.slow_copies >= 1 && st.worst_copy_ms > 25);
    check_place(r, "a send held 1.8 frames");
    check_all_back(r);
    CHECK(r.dropped >= st.missed_slots);
}

void test_starved() {
    // On a busy host (CI) the sender may wake after the sound has run out as
    // well, a restart with no empty slot counted: one run of four must show both.
    for (int i = 0; i < 4; ++i) {
        Rig r(12);
        run_ms(300);
        r.pause = true;            // 12 pictures = 200 ms in hand, the sound 67 ms less
        run_ms(350);
        r.pause = false;
        run_ms(700);
        const auto st = r.snd.stats();
        check_place(r, "feeder held 350 ms");
        check_all_back(r);
        if (st.starved >= 1 && st.restarts >= 1) {
            CHECK(!st.restart_reason.empty());
            break;
        }
        std::printf("  empty slots %lld, restarts %lld\n", (long long)st.starved, (long long)st.restarts);
        CHECK(i < 3);
    }
}

void test_long_stall(const Fmt& f) {
    for (int ahead : {30, TimedSender::kMinPreroll}) {   // the fewest it must work with too
        Rig r(ahead, f);
        run_ms(300);
        r.card.stall_ms = int(15 * f.period_us() / 1000);
        run_ms(int(55 * f.period_us() / 1000));
        const auto st = r.snd.stats();
        CHECK(st.restarts >= 1);
        {
            std::lock_guard<std::mutex> lk(r.card.m);
            CHECK(r.card.shown.back().opened >= 1);
            // Started again on a picture that begins exactly on a sample.
            for (std::size_t i = 1; i < r.card.shown.size(); ++i)
                if (r.card.shown[i].opened != r.card.shown[i - 1].opened)
                    CHECK(r.card.shown[i].k * 48000 * f.den % f.num == 0 && r.card.shown[i].k > r.card.shown[i - 1].k);
        }
        check_place(r, ahead == 30 ? "a send held 15 frames" : "the same, 8 ahead");
        check_all_back(r);
    }
}

void test_clock_watch() {
    decklink::ClockWatch w;
    CHECK(w.read(1000, 1010, 500005) == 0);                  // the first
    CHECK(w.read(17000, 17010, 516005) == 0);
    CHECK(std::abs(w.read(34000, 34010, 482955) + 50050) < 100);    // back 50.05 ms
    CHECK(w.read(50000, 50010, 498955) == 0);                // and on from there
    CHECK(std::abs(w.read(67000, 67010, 532305) - 16350) < 100);    // forward
    CHECK(w.read(84000, 134000, 549400) == 0);               // put aside while reading: can't say
    CHECK(std::abs(w.read(135000, 135010, 600705) - 400) < 100);    // but the next one sees it
    CHECK(w.read(136000, 136010, 601605) == 0);              // 0.1 ms: noise
    // 10 ppm of drift, seldom looked at.
    decklink::ClockWatch d;
    for (double t = 0; t < 3.6e9; t += 5e6) CHECK(d.read(t, t + 10, t * (1 - 1e-5)) == 0);
}

// The card's clock is stepped by so many pictures. The pictures follow it and
// the sound does not: only starting both again puts them together.
void test_clock_step(const Fmt& f, const char* name) {
    for (const double n : {-53.0, -4.0, -3.0, -2.0, -1.0, 1.0, 2.0, 3.0, 5.0, -0.1, 0.1}) {
        Rig r(30, f);
        run_ms(400);
        r.card.stepped_us = n * f.period_us();
        run_ms(900 + int(4 * f.period_us() / 1000));
        const auto st = r.snd.stats();
        r.end();
        std::lock_guard<std::mutex> lk(r.card.m);
        const auto& s = r.card.shown.back();
        const double apart_ms = (s.sample - double(f.S(s.k))) / 48.0;
        std::printf("  %s, clock stepped %+.1f pictures: %lld restart(s), then %.2f ms apart\n", name, n, (long long)st.restarts, apart_ms);
        CHECK(st.restarts >= 1 && s.opened >= 1);
        CHECK(st.clock_steps == 1 && std::abs(st.clock_step_ms - n * f.period_us() / 1000) < 0.5);
        CHECK(std::abs(apart_ms) < 0.05);
        CHECK(!r.card.broken_order);
    }
}

void test_small_clock_step() {
    // Too little to act on, until it adds up. A busy host (CI) can bring a
    // restart of its own: one run of four must go through without.
    for (int i = 0; i < 4; ++i) {
        Rig r;
        run_ms(300);
        r.card.stepped_us = 350;
        run_ms(300);
        const auto one = r.snd.stats();
        if (one.restarts > 0) { CHECK(i < 3); continue; }
        CHECK(one.clock_steps == 1 && std::abs(one.clock_step_ms - 0.35) < 0.1);
        r.card.stepped_us = 700;
        run_ms(400);
        const auto two = r.snd.stats();
        CHECK(two.clock_steps == 2 && two.restarts >= 1);
        check_all_back(r);
        break;
    }
}

// The card's clock stands while its output is opened: no step of the clock,
// neither at the launch nor when picture and sound are started again. One
// right after such a start is.
void test_opening(const Fmt& f, const char* name) {
    for (int i = 0; i < 4; ++i) {   // a busy host (CI): see test_plain
        Rig r(30, f, 250);
        const auto sending = [&](int opened) {
            for (int ms = 0; ms < 3000; ++ms) {
                run_ms(1);
                std::lock_guard<std::mutex> lk(r.card.m);
                if (!r.card.shown.empty() && r.card.shown.back().opened >= opened) return true;
            }
            return false;
        };
        CHECK(sending(0));
        const auto launched = r.snd.stats();
        if (launched.restarts > 0) { CHECK(i < 3); continue; }
        CHECK(launched.clock_steps == 0 && launched.clock_step_ms == 0);
        r.card.stepped_us = r.card.stepped_us - f.period_us();   // in the first pictures
        CHECK(sending(1));
        run_ms(400);
        const auto again = r.snd.stats();
        r.end();
        if (again.restarts > 1) { CHECK(i < 3); continue; }
        std::printf("  %s, clock stands while opened: %lld step(s) at the launch, %lld after one of %+.2f ms\n", name,
                    (long long)launched.clock_steps, (long long)again.clock_steps, again.clock_step_ms);
        CHECK(again.restarts == 1 && again.clock_steps == 1);
        CHECK(std::abs(again.clock_step_ms + f.period_us() / 1000) < 0.5);
        std::lock_guard<std::mutex> lk(r.card.m);
        const auto& s = r.card.shown.back();
        CHECK(s.opened == 1 && std::abs(s.sample - double(f.S(s.k))) / 48.0 < 0.05);
        CHECK(!r.card.broken_order);
        break;
    }
}

void test_stop_and_failure() {
    {   // stop with nothing to send
        FakeCard card;
        TimedSender s(card, 60000, 1001, kCh, {12.65, 2}, nullptr);
        s.start();
        run_ms(50);
        const auto t0 = Host::now();
        s.stop();
        CHECK(Host::now() - t0 < std::chrono::seconds(1));
    }
    {   // a gap in the sound is a bug above, not silence
        FakeCard card;
        TimedSender s(card, 60000, 1001, kCh, {12.65, 2}, nullptr);
        std::vector<std::int32_t> a(1600);
        s.push_audio(a.data(), 800, 0);
        bool threw = false;
        try { s.push_audio(a.data(), 800, 801); } catch (const std::exception&) { threw = true; }
        CHECK(threw);
    }
    {   // the card refuses every picture: reported to the feeder
        Rig r;
        r.card.refuse = true;
        // 120 refused in a row take 2 s, and longer on a busy host, which
        // makes no send at all in a slot it woke too late for.
        for (int i = 0; i < 1200; ++i) {
            run_ms(50);
            std::lock_guard<std::mutex> lk(r.m);
            if (!r.error.empty()) break;
        }
        std::printf("  refused: \"%s\"\n", r.error.c_str());
        CHECK(r.error.find("refused") != std::string::npos);
        check_all_back(r);
    }
    // Every format the card is offered in has its moment.
    for (const auto& m : decklink::modes()) {
        const auto t = decklink::send_timing(m.name);
        CHECK(t && (t->leaves == 1 || t->leaves == 2) && t->at_ms > 0 &&
              t->at_ms + t->late_ms < (t->leaves == 1 ? 500.0 : 1000.0) * m.fps_den / m.fps_num);
    }
    CHECK(!decklink::send_timing("2160p50"));
}

}  // namespace

int main() {
    test_plain(k1080p59, "1080p59.94");
    test_plain(k720p59, "720p59.94");
    test_plain(k25, "1080p25");
    test_plain(k29, "1080p29.97");
    test_plain(k23, "1080p23.98");
    test_early_start();
    test_missed_slot(k1080p59);
    test_missed_slot(k25);
    test_starved();
    test_long_stall(k1080p59);
    test_long_stall(k25);
    test_clock_watch();
    test_clock_step(k1080p59, "1080p59.94");
    test_clock_step(k720p59, "720p59.94");
    test_clock_step(k25, "1080p25");
    test_small_clock_step();
    test_opening(k1080p59, "1080p59.94");
    test_opening(k25, "1080p25");
    test_stop_and_failure();
    if (failures) { std::printf("%d check(s) failed\n", failures); return 1; }
    std::printf("all timed sending tests passed\n");
    return 0;
}
