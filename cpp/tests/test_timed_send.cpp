// TimedSender against a fake card: a frame clock on the host clock, a sound
// buffer that plays out at 48 kHz, and a record of which picture and which
// samples left in every frame.
//   - pictures go out in order, one a frame, at the chosen moment;
//   - picture k leaves with sample S(k), at the start and after a restart;
//   - a slot missed drops its picture, and the rest stay in place;
//   - a feeder that falls behind loses pictures, not the place;
//   - sound running out, or a long stall, starts both again together;
//   - every picture handed over comes back exactly once;
//   - stop() while waiting returns, a refused card reports an error.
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

constexpr int kNum = 60000, kDen = 1001, kCh = 2;
const double kPeriod = 1e6 * kDen / kNum;
std::int64_t S(std::int64_t k) { return k * 48000 * kDen / kNum; }

struct FakeCard final : TimedSender::Port {
    const Host::time_point t0 = Host::now();
    struct Shown {
        std::int64_t slot, k;      // slot: frame of the card's clock it was sent in
        double at_ms;              // into that frame
        std::int64_t sample;       // sample playing when it was sent (first one: about to start)
        int opened;
    };
    std::mutex m;
    std::vector<Shown> shown;
    // Sound: the stream starts with the first write and plays in real time.
    std::int64_t first_sample = -1, next_sample = -1, written = 0;
    bool broken_order = false;
    double play_from_us = 0;
    int opened = 0;
    std::atomic<int> stall_ms{0};      // the next send takes this long
    std::atomic<bool> refuse{false}, no_clock{false};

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
        c.now_us = now_us();
        c.boundary_us = std::floor(c.now_us / kPeriod) * kPeriod;
        return true;
    }
    void sleep_ms(int ms) override { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
    bool send(void* f) override {
        {
            std::lock_guard<std::mutex> lk(m);
            const double t = now_us();
            const std::int64_t slot = std::int64_t(std::floor(t / kPeriod));
            const std::int64_t played = std::llround((t - play_from_us) * 0.048);
            shown.push_back({slot, std::int64_t(reinterpret_cast<std::intptr_t>(f)) - 1, (t - slot * kPeriod) / 1000,
                             first_sample + played, opened});
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1 + stall_ms.exchange(0)));
        return !refuse;
    }
    std::uint32_t audio_buffered() override { std::lock_guard<std::mutex> lk(m); return std::uint32_t(left()); }
    std::uint32_t write_audio(const std::int32_t* s, std::uint32_t n) override {
        std::lock_guard<std::mutex> lk(m);
        for (std::uint32_t i = 0; i < n; ++i) {
            if (next_sample >= 0 && s[i * kCh] != next_sample) broken_order = true;
            if (next_sample < 0) { first_sample = s[i * kCh]; play_from_us = now_us(); }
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
        return true;
    }
};

// Feeds as GeneratorOutput does: `ahead` pictures handed over and not back.
struct Rig {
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

    explicit Rig(int ahead = 30)
        : snd(card, kNum, kDen, kCh, 12.65, [this](std::int64_t k, void* f, TimedSender::Result r) {
              CHECK(std::int64_t(reinterpret_cast<std::intptr_t>(f)) == k + 1);
              std::lock_guard<std::mutex> lk(m);
              back.insert(k);
              ++(r == TimedSender::Result::Sent ? sent : r == TimedSender::Result::Dropped ? dropped : flushed);
              ++done;
          }) {
        for (int i = 0; i < ahead; ++i) feed();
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
        for (std::int64_t s = S(k); s < S(k + 1); ++s) a.insert(a.end(), {std::int32_t(s), std::int32_t(-s)});
        snd.push_audio(a.data(), long(a.size() / kCh), S(k));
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
// the pictures. The fake plays sound from its first write, so the sample
// playing as picture k is sent is S(k), give or take the host's jitter.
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
        worst = std::max(worst, std::abs(double(v[i].sample - S(v[i].k))) / 48.0);
    }
    std::vector<double> at;
    for (const auto& s : v) at.push_back(s.at_ms);
    std::sort(at.begin(), at.end());
    std::printf("  %-22s %4zu pictures, %ld out of place, sound within %.2f ms, sent %.2f ms into the frame (middle)\n",
                what, v.size(), off, worst, at.empty() ? 0.0 : at[at.size() / 2]);
    CHECK(!v.empty() && off == 0);
    CHECK(at.empty() || std::abs(at[at.size() / 2] - 12.65) < 1.0);
    // Sends the host woke too late for are not made (kLateMs).
    CHECK(worst < 5.0);
}

void check_all_back(Rig& r) {
    r.end();
    CHECK(std::int64_t(r.back.size()) == r.fed);
    std::int64_t want = 0;
    for (auto k : r.back) CHECK(k == want++);
    CHECK(r.sent == r.snd.stats().sent);
}

void test_plain() {
    // A busy host (CI) can hold the sender past what the sound buffer lasts,
    // which is a restart: one run of four must go through without.
    for (int i = 0; i < 4; ++i) {
        Rig r;
        run_ms(1500);
        const auto t = r.snd.stream_time_s();
        if (r.snd.stats().restarts > 0 || !t) {
            CHECK(i < 3);
            continue;
        }
        {
            // Stream time: picture k starts leaving at the second frame
            // boundary after it was sent.
            std::lock_guard<std::mutex> lk(r.card.m);
            const auto& s = r.card.shown.back();
            const double left_us = double(s.slot + 2) * kPeriod;
            const double want = double(s.k) * kDen / kNum + (r.card.now_us() - left_us) / 1e6;
            std::printf("  stream time %.4f s, from the last picture %.4f s\n", *t, want);
            CHECK(std::abs(*t - want) < 0.015);   // measured moments apart on a busy host
        }
        check_place(r, "plain run");
        CHECK(r.snd.stats().timed && r.snd.stats().at_ms == 12.65);
        check_all_back(r);
        CHECK(!r.snd.stream_time_s());
        break;
    }
}

void test_missed_slot() {
    Rig r;
    run_ms(400);
    r.card.stall_ms = 30;          // one or two slots gone; the sound lasts
    run_ms(500);
    const auto st = r.snd.stats();
    CHECK(st.missed_slots >= 1 && st.restarts == 0 && st.slow_copies >= 1 && st.worst_copy_ms > 25);
    check_place(r, "a send held 30 ms");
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

void test_long_stall() {
    for (int ahead : {30, TimedSender::kMinPreroll}) {   // the fewest it must work with too
        Rig r(ahead);
        run_ms(300);
        r.card.stall_ms = 250;
        run_ms(900);
        const auto st = r.snd.stats();
        CHECK(st.restarts >= 1);
        {
            std::lock_guard<std::mutex> lk(r.card.m);
            CHECK(r.card.shown.back().opened >= 1);
            // Started again on a picture that begins exactly on a sample.
            for (std::size_t i = 1; i < r.card.shown.size(); ++i)
                if (r.card.shown[i].opened != r.card.shown[i - 1].opened)
                    CHECK(r.card.shown[i].k * 48000 * kDen % kNum == 0 && r.card.shown[i].k > r.card.shown[i - 1].k);
        }
        check_place(r, ahead == 30 ? "a send held 250 ms" : "the same, 8 ahead");
        check_all_back(r);
    }
}

void test_stop_and_failure() {
    {   // stop with nothing to send
        FakeCard card;
        TimedSender s(card, kNum, kDen, kCh, 12.65, nullptr);
        s.start();
        run_ms(50);
        const auto t0 = Host::now();
        s.stop();
        CHECK(Host::now() - t0 < std::chrono::seconds(1));
    }
    {   // a gap in the sound is a bug above, not silence
        FakeCard card;
        TimedSender s(card, kNum, kDen, kCh, 12.65, nullptr);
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
    CHECK(decklink::timed_send_ms("1080p59.94").has_value());
    CHECK(!decklink::timed_send_ms("720p59.94") && !decklink::timed_send_ms("1080p50"));
}

}  // namespace

int main() {
    test_plain();
    test_missed_slot();
    test_starved();
    test_long_stall();
    test_stop_and_failure();
    if (failures) { std::printf("%d check(s) failed\n", failures); return 1; }
    std::printf("all timed sending tests passed\n");
    return 0;
}
