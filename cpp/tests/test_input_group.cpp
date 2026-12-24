// Two inputs of a card that also sends (InputGroup): when one input's
// signal comes back, both are held and reopened together, all stopped before
// any starts; an input without a signal is neither touched nor waited for.
// The card is a script here: frames from one thread, as fast as they are read.
#include "valid/decklink/capture.hpp"
#include "valid/decklink/v210.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace valid;
using namespace valid::decklink;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

namespace {

struct Wire {
    std::mutex m;
    CaptureHandler* handler = nullptr;   // open inputs only
    std::int64_t k = 0;
    std::atomic<bool> signal{true};
    int dark = 0;                        // frames without a signal still to come (m)
};

struct Script {
    Wire wire[2];
    std::mutex log_m;
    std::string log;                     // "a": input 1 stops, "1": its streams go off and on, "A": it starts; "b", "2", "B"
    std::atomic<bool> quit{false};
    std::atomic<bool> dark_after_reconnect{false};
    void note(char c) { std::lock_guard lk(log_m); log += c; }
    std::string take() { std::lock_guard lk(log_m); return std::exchange(log, {}); }
    void feed() {
        const auto& mode = find_mode("720p50");
        const long row = v210_row_bytes(mode.width);
        std::vector<std::uint8_t> pic(std::size_t(row) * mode.height, 0);
        std::vector<std::int32_t> sound(960 * 16, 0);
        for (int round = 0; !quit; ++round) {
            for (auto& w : wire) {
                std::lock_guard lk(w.m);
                if (!w.handler) continue;
                CapturedFrame f;
                f.v210 = pic.data();
                f.row_bytes = row;
                f.width = mode.width;
                f.height = mode.height;
                f.time = w.k * mode.fps_den;
                f.duration = mode.fps_den;
                f.timescale = mode.fps_num;
                f.no_signal = !w.signal || w.dark > 0;
                if (w.dark > 0) --w.dark;
                f.audio = sound.data();
                f.audio_frames = 960;
                f.audio_channels = 16;
                f.audio_time = w.k * 960;
                ++w.k;
                w.handler->on_frame(f);
            }
            if (round % 8 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
};

class ScriptInput final : public Input {
public:
    ScriptInput(Script& s, int i) : s_(s), i_(i) {}
    void start(const Mode&, int, CaptureHandler& h) override {
        s_.note(char('A' + i_));
        std::lock_guard lk(s_.wire[i_].m);
        s_.wire[i_].handler = &h;
        s_.wire[i_].k = 0;
    }
    void stop() override {
        std::lock_guard lk(s_.wire[i_].m);
        if (s_.wire[i_].handler) s_.note(char('a' + i_));
        s_.wire[i_].handler = nullptr;
    }
    void reconnect() override {
        s_.note(char('1' + i_));
        std::lock_guard lk(s_.wire[i_].m);
        if (s_.dark_after_reconnect) s_.wire[i_].dark = 5;
    }

private:
    Script& s_;
    int i_;
};

class ScriptCard final : public Card {
public:
    ScriptCard(Script& s, int i) : s_(s), i_(i) {}
    DeviceInfo info() const override {
        DeviceInfo d;
        d.id = std::to_string(i_);
        d.model = d.name = "script";
        d.can_capture = true;
        d.max_audio_channels = 16;
        return d;
    }
    std::unique_ptr<Input> open_input() override { return std::make_unique<ScriptInput>(s_, i_); }
    std::unique_ptr<Output> open_output() override { throw CardError("no output"); }

private:
    Script& s_;
    int i_;
};

// Reads a source on a thread of its own, as ingest does.
struct Reader {
    DeckLinkSource src;
    std::mutex m;
    std::vector<std::string> notes;
    std::atomic<long long> frames{0};
    std::atomic<bool> forward{true};
    std::atomic<bool> stop{false};
    std::thread t;

    static CaptureOptions options(Script& s, int i, std::shared_ptr<InputGroup> g, const std::atomic<bool>* stop) {
        CaptureOptions o;
        o.card = std::make_shared<ScriptCard>(s, i);
        o.mode = "720p50";
        o.reopen_after_start_frames = 40;
        o.queue_frames = 16;
        o.block_when_full = true;   // the script keeps pace with a slow reader
        o.group = std::move(g);
        o.stop = stop;
        return o;
    }
    Reader(Script& s, int i, std::shared_ptr<InputGroup> g) : src(options(s, i, std::move(g), &stop)) {
        t = std::thread([this] {
            double last = -1;
            while (!stop) {
                const auto u = src.next();
                if (u.kind == source::Unit::Kind::End) return;
                if (u.kind == source::Unit::Kind::Discontinuity) {
                    std::lock_guard lk(m);
                    notes.push_back(u.text);
                }
                if (u.kind != source::Unit::Kind::Frame) continue;
                if (u.t_s <= last) forward = false;
                last = u.t_s;
                ++frames;
            }
        });
    }
    ~Reader() {
        stop = true;
        t.join();
    }
    std::vector<std::string> take() { std::lock_guard lk(m); return std::exchange(notes, {}); }
};

template <class F>
bool wait(F f, double s = 20) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(s);
    while (!f()) {
        if (std::chrono::steady_clock::now() > end) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}
bool more(Reader& r, int n = 100) {
    const long long from = r.frames;
    return wait([&] { return r.frames >= from + n; });
}
bool has(const std::vector<std::string>& v, const std::string& s) {
    for (const auto& x : v) if (x == s) return true;
    return false;
}

}  // namespace

int main() {
    Script s;
    std::thread feeder([&] { s.feed(); });
    {
        auto group = std::make_shared<InputGroup>();
        Reader a(s, 0, group), b(s, 1, group);

        // The start: both opened, then their streams reconnected and both
        // reopened together.
        CHECK(more(a) && more(b));
        CHECK(s.take() == "ABab12AB");
        a.take();
        b.take();

        // Input 2 loses its signal: input 1 carries on.
        s.wire[1].signal = false;
        CHECK(more(a, 200));
        CHECK(s.take().empty() && a.take().empty());

        // It comes back: both reopened, input 1 told why.
        s.wire[1].signal = true;
        CHECK(more(b));
        CHECK(more(a));
        const std::string log = s.take();
        std::printf("  input 2 came back: %s\n", log.c_str());
        CHECK(log == "abAB");
        const auto na = a.take(), nb = b.take();
        CHECK(na.size() == 2 && na.back() == "input reopened to put its sound back in place");
        CHECK(has(nb, "input signal restored") && has(nb, "input reopened after the signal came back"));

        // Input 1 comes back while input 2 has none: input 2 is left alone.
        s.wire[1].signal = false;
        CHECK(more(a));
        s.wire[0].signal = false;
        CHECK(wait([&] { return a.src.stats().no_signal_frames > 0; }));
        s.wire[0].signal = true;
        CHECK(more(a));
        CHECK(s.take() == "aA");
        s.wire[1].signal = true;
        CHECK(more(b) && more(a));
        CHECK(s.take() == "abAB");

        // Both in doubt at once: one joint reopen, not one each.
        a.src.distrust("x");
        b.src.distrust("x");
        CHECK(wait([&] { return a.src.stats().reopens == 5 && b.src.stats().reopens == 4; }));
        CHECK(more(a) && more(b));
        CHECK(s.take() == "abAB");
        CHECK(a.forward && b.forward);
    }

    // The reconnected streams take a moment to come back: reopened once
    // more then, without reconnecting again. The same for a later one.
    s.take();
    s.dark_after_reconnect = true;
    {
        auto group = std::make_shared<InputGroup>();
        Reader a(s, 0, group), b(s, 1, group);
        CHECK(more(a) && more(b));
        CHECK(s.take() == "ABab12ABabAB");
        a.src.distrust("launch", true);
        b.src.distrust("launch", true);
        CHECK(wait([&] { return a.src.stats().reopens == 4 && b.src.stats().reopens == 4; }));
        CHECK(more(a) && more(b));
        CHECK(s.take() == "ab12ABabAB");
        CHECK(a.forward && b.forward);
    }
    s.dark_after_reconnect = false;

    // Without a shared group each input is on its own.
    s.take();
    {
        Reader a(s, 0, nullptr), b(s, 1, nullptr);
        CHECK(more(a) && more(b));
        a.take();
        s.take();
        s.wire[1].signal = false;
        CHECK(more(a));
        s.wire[1].signal = true;
        CHECK(more(b) && more(a));
        CHECK(s.take() == "bB" && a.take().empty());
    }
    s.quit = true;
    feeder.join();
    std::printf(failures ? "%d failure(s)\n" : "input group: all passed\n", failures);
    return failures ? 1 : 0;
}
