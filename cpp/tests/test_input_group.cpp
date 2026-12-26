// Two inputs of a card that also sends (InputGroup): when one input's
// signal comes back, both are held and reopened together, all stopped before
// any starts; an input without a signal is neither touched nor waited for.
// Each one's sound stream is switched off and on with it, if it carried
// sound, and no sound is delivered until the old, displaced one has ended.
// The card is a script here: frames from one thread, as fast as they are read.
#include "valid/decklink/capture.hpp"
#include "valid/decklink/v210.hpp"

#include <algorithm>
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

constexpr std::int32_t kRight = 1 << 20, kWrong = 1 << 24;   // the sound's sample values

struct Wire {
    std::mutex m;
    CaptureHandler* handler = nullptr;   // open inputs only
    std::int64_t k = 0;
    std::atomic<bool> signal{true};
    std::atomic<bool> sound{true};
    std::atomic<bool> displaced{false};  // as the card leaves it after a short break
    std::atomic<bool> joined{false};     // by the other input joining its stream: only a switch while the input runs cures it
    std::atomic<int> refuse{0};          // times the card will not switch the sound stream on
    std::atomic<bool> off{false};        // so it is off
    std::atomic<bool> switched{false};   // the sound stream, before this start or while it runs
    std::atomic<bool> runs{false};
};

struct Script {
    Wire wire[2];
    std::mutex log_m;
    std::string log;                     // "a": input 1 stops, "A": it starts, "1": its sound is switched; "b", "B", "2"
    std::atomic<bool> quit{false};
    void note(char c) { std::lock_guard lk(log_m); log += c; }
    std::string take() { std::lock_guard lk(log_m); return std::exchange(log, {}); }
    void feed() {
        const auto& mode = find_mode("720p50");
        const long row = v210_row_bytes(mode.width);
        std::vector<std::uint8_t> pic(std::size_t(row) * mode.height, 0);
        std::vector<std::int32_t> sound(960 * 16);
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
                f.no_signal = !w.signal;
                if (w.switched && w.k >= 105) w.displaced = w.switched = false;   // 2.1 s later
                std::fill(sound.begin(), sound.end(), !w.sound || w.off ? 0 : w.displaced ? kWrong : kRight);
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
        s_.wire[i_].runs = true;
        s_.wire[i_].k = 0;
    }
    void stop() override {
        std::lock_guard lk(s_.wire[i_].m);
        if (s_.wire[i_].handler) s_.note(char('a' + i_));
        s_.wire[i_].handler = nullptr;
        s_.wire[i_].runs = false;
    }
    bool can_restart_sound() const override { return true; }
    bool restart_sound() override {
        s_.note(char('1' + i_));
        // Not under the wire's m: the feeder holds it while it waits for the reader, who may be here.
        if (s_.wire[i_].runs) s_.wire[i_].joined = false;
        s_.wire[i_].switched = !s_.wire[i_].joined;
        s_.wire[i_].off = s_.wire[i_].refuse > 0;
        if (!s_.wire[i_].off) return true;
        --s_.wire[i_].refuse;
        throw CardError("refused");
    }
    bool streams_off() const override { return s_.wire[i_].off; }
    bool switch_on() override {
        s_.note('!');
        if (s_.wire[i_].refuse > 0) { --s_.wire[i_].refuse; return false; }
        s_.wire[i_].off = false;
        return true;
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
    std::atomic<long long> frames{0}, right{0}, wrong{0};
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
        o.rest_s = 2;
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
                if (u.kind == source::Unit::Kind::Audio && !u.audio.empty() && u.audio[0] != 0)
                    ++(u.audio[0] * 2147483648.0 > double(kRight) * 2 ? wrong : right);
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

        // The start: both opened, then reopened together.
        CHECK(more(a) && more(b));
        CHECK(s.take() == "ABab12AB");
        a.take();
        b.take();

        // Input 2 loses its signal: input 1 carries on.
        s.wire[1].signal = false;
        CHECK(more(a, 200));
        CHECK(s.take().empty() && a.take().empty());

        // It comes back: both reopened, input 1 told why. Its sound is switched
        // once more when it runs, that of input 2 is not.
        s.wire[1].signal = true;
        CHECK(more(b));
        CHECK(more(a, 300));
        const std::string log = s.take();
        std::printf("  input 2 came back: %s\n", log.c_str());
        CHECK(log == "ab12AB1");
        const auto na = a.take(), nb = b.take();
        CHECK(na.size() >= 2 && na[1] == "input reopened to put its sound back in place");
        CHECK(has(nb, "input signal restored") && has(nb, "input reopened after the signal came back"));

        // Input 1 comes back while input 2 has none: input 2 is left alone.
        s.wire[1].signal = false;
        CHECK(more(a));
        s.wire[0].signal = false;
        CHECK(wait([&] { return a.src.stats().no_signal_frames > 0; }));
        s.wire[0].signal = true;
        CHECK(more(a));
        CHECK(s.take() == "a1A");
        s.wire[1].signal = true;
        CHECK(more(b) && more(a, 300));
        CHECK(s.take() == "ab12AB1");

        // Both in doubt at once: one joint reopen, not one each.
        a.src.distrust("x");
        b.src.distrust("x");
        CHECK(wait([&] { return a.src.stats().reopens == 5 && b.src.stats().reopens == 4; }));
        CHECK(more(a) && more(b));
        CHECK(s.take() == "ab12AB");

        // Displaced sound: gone after a reopen, and none of it delivered in
        // the two seconds it still goes on. Pictures are.
        CHECK(more(a, 300) && more(b, 300));   // past the wait after the reopen before
        a.take();
        CHECK(a.wrong == 0 && b.wrong == 0 && a.right > 0 && b.right > 0);
        s.wire[0].displaced = true;
        CHECK(wait([&] { return a.wrong > 0; }));   // nothing told the source
        a.src.distrust("x");
        CHECK(wait([&] { return a.src.stats().reopens == 6; }));
        const long long wrong = a.wrong, frames = a.frames, right = a.right;
        CHECK(wait([&] { return a.frames >= frames + 100; }) && a.right == right);
        CHECK(wait([&] { return a.right >= right + 100; }));
        CHECK(a.wrong == wrong);
        CHECK(has(a.take(), "the input's sound counts again, its stream was switched off and on"));

        // Input 2 joins the stream of input 1, which displaces the sound there:
        // the switch during the reopen does not help, the one after it does.
        s.wire[1].signal = false;
        CHECK(more(a));
        s.wire[0].joined = s.wire[0].displaced = true;
        s.wire[1].signal = true;
        CHECK(wait([&] { return a.src.stats().reopens == 7; }));
        const long long wrong2 = a.wrong, right2 = a.right;
        CHECK(wait([&] { return a.right >= right2 + 100; }) && a.wrong == wrong2 && !s.wire[0].joined);
        CHECK(a.forward && b.forward);
    }

    // The launch: resetting() from the start until the sound counts again,
    // and once more when asked for; not for any other reopen.
    s.take();
    {
        Reader a(s, 0, nullptr);
        CHECK(a.src.resetting());
        CHECK(more(a) && a.src.resetting());   // pictures, but no sound yet
        CHECK(wait([&] { return a.right > 0; }) && !a.src.resetting());
        a.src.distrust("x");
        CHECK(!a.src.resetting());
        CHECK(wait([&] { return a.src.stats().reopens == 2; }) && more(a, 300));
        a.src.distrust("launch", true);
        CHECK(a.src.resetting());
        const long long right = a.right;
        CHECK(wait([&] { return a.src.stats().reopens == 3 && a.right > right; }));
        CHECK(wait([&] { return !a.src.resetting(); }));
        CHECK(a.src.stats().sound_restarts == 3 && a.wrong == 0);
    }

    // The card refuses to switch the sound stream on: tried until it does.
    s.take();
    {
        s.wire[0].refuse = 2;
        Reader a(s, 0, nullptr);
        CHECK(more(a, 300) && a.right == 0);
        CHECK(wait([&] { return a.right > 0; }));
        const auto n = a.take();
        for (const auto& x : n) std::printf("  refused: %s\n", x.c_str());
        CHECK(has(n, "switching the input's sound stream off and on failed: refused") &&
              has(n, "the card switched the input's stream on again, which it had refused"));
        CHECK(s.take() == "Aa1A!!" && a.wrong == 0 && a.forward);
    }

    // Input 2 comes and goes. A few takes in a row are normal; from the fifth
    // on it is closed for a while, and input 1 has peace. Opened again it is
    // used if the signal holds.
    s.take();
    {
        auto group = std::make_shared<InputGroup>();
        Reader a(s, 0, group), b(s, 1, group);
        CHECK(more(a) && more(b));
        auto blink = [&] {
            const long long lost = b.src.stats().no_signal_frames;
            s.wire[1].signal = false;
            CHECK(wait([&] { return b.src.stats().no_signal_frames > lost; }));
            s.wire[1].signal = true;
        };
        for (int i = 0; i < 4; ++i) {
            blink();
            CHECK(more(b) && more(a));
        }
        const char* closed = "this input's signal keeps coming and going: the input is closed for 2 s, so that the other one can be read";
        CHECK(!has(b.take(), closed));
        blink();
        CHECK(wait([&] { return has(b.take(), closed); }));
        CHECK(b.src.closed_for_s() > 0.0 && b.src.closed_for_s() <= 2.0 && !a.src.closed_for_s());
        const long long frames = b.frames;
        CHECK(more(a, 200) && b.frames == frames);
        const auto reopens = a.src.stats().reopens;
        CHECK(more(a, 200) && a.src.stats().reopens == reopens);
        CHECK(more(b));   // opened again, and both in place
        CHECK(!b.src.closed_for_s());
        CHECK(has(b.take(), "this input is opened again, to see if its signal holds"));
        CHECK(more(a) && a.src.stats().reopens == reopens + 1);
        blink();          // no better: closed for twice as long, at once
        CHECK(wait([&] { return has(b.take(), "this input's signal keeps coming and going: the input is closed for 4 s, so that the other one can be read"); }));
        CHECK(more(b) && more(a, 200) && a.forward && b.forward);
        std::printf("  input 2 unstable: input 1 reopened %lld times\n", a.src.stats().reopens);
    }

    // An input without sound: its stream may be off for a reason, and stays so.
    s.take();
    s.wire[0].sound = false;
    {
        Reader a(s, 0, nullptr);
        CHECK(more(a));
        CHECK(s.take() == "AaA" && a.src.stats().sound_restarts == 0);
        s.wire[0].sound = true;
    }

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
        CHECK(s.take() == "b2B" && !has(a.take(), "input reopened to put its sound back in place"));
    }
    s.quit = true;
    feeder.join();
    std::printf(failures ? "%d failure(s)\n" : "input group: all passed\n", failures);
    return failures ? 1 : 0;
}
