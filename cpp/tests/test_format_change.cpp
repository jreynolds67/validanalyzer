// A source that changes its format while VALID runs.
//
//   test_format_change <docs/profiles dir> card
//     The card reports the new format: the input is opened in it, then all
//     inputs once together; one the card refuses or does not know is left
//     alone. The card is a script here.
//   test_format_change <docs/profiles dir> service [two]
//     The whole service on one input (or beside a second one): 1080p59.94,
//     then 720p59.94 with the card's word for it, each read with its own
//     profile; then 1080p59.94 without it, which arrives cropped: the page is
//     told, nothing is timed, and it ends when the picture fits again.
#include "valid/decklink/capture.hpp"
#include "valid/decklink/v210.hpp"
#include "valid/gen/loopback.hpp"
#include "valid/json.hpp"
#include "valid/raster_check.hpp"
#include "valid/service.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <streambuf>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace valid;
using namespace valid::decklink;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

namespace {

// ---- the picture check alone ----

// A flash every 240 pictures: a line `row` high across columns [0, wide).
std::string judge(int w, int h, double row, int wide, bool other_edge_moves = false) {
    raster::Check c;
    std::vector<std::uint8_t> luma(std::size_t(w) * h);
    for (int k = 0; k < 900; ++k) {
        std::fill(luma.begin(), luma.end(), std::uint8_t(60));
        const int phase = k % 240;
        if (row > 0 && phase >= 100 && phase < 108)
            for (int y = int(row) - 3; y <= int(row) + 3; ++y)
                std::fill_n(luma.begin() + std::ptrdiff_t(y) * w, wide, std::uint8_t(60 - 10 * (4 - std::abs(phase - 104))));
        if (other_edge_moves)   // old pictures of several buffers, in turn
            for (int y = 0; y < h; ++y) luma[std::size_t(y) * w + std::size_t(w - 4)] = std::uint8_t(60 + 20 * (k % 3));
        c.push({luma.data(), w, h, w}, k * 1001 / 60000.0);
    }
    return c.other();
}

void picture_check() {
    CHECK(judge(1920, 1080, 540, 1920).empty());
    CHECK(judge(1920, 1080, 0, 1920).empty());         // no flash: not judged
    CHECK(judge(1920, 1080, 700, 1920).empty());       // a line, but of no format
    CHECK(judge(1920, 1080, 360, 1920).empty());       // 720p ends at column 1280
    CHECK(judge(1920, 1080, 360, 1280) == "720p");
    CHECK(judge(1920, 1080, 360, 1280, true) == "720p");
    CHECK(judge(1920, 1080, 270, 1920) == "1080i");
    CHECK(judge(1280, 720, 360, 1280).empty());
    CHECK(judge(1280, 720, 540, 1280) == "1080p");
    CHECK(judge(1280, 720, 270, 1280) == "1080i");
}

// ---- the card's inputs ----

struct Script {
    struct Wire {
        std::mutex m;
        CaptureHandler* handler = nullptr;
        Mode open, source;               // what the input is opened as; what is sent
        bool told = false;
        std::int64_t k = 0;
    } wire[2];
    std::string refuses;                 // a mode the card will not open
    std::mutex log_m;
    std::string log;                     // "a": input 1 stops, "A": it starts; "b", "B"
    std::atomic<bool> quit{false};
    void note(char c) { std::lock_guard lk(log_m); log += c; }
    std::string take() { std::lock_guard lk(log_m); return std::exchange(log, {}); }
    void send(int i, const Mode& m) {
        std::lock_guard lk(wire[i].m);
        wire[i].source = m;
        wire[i].told = false;
    }
    void feed() {
        std::vector<std::uint8_t> pic(std::size_t(v210_row_bytes(1920)) * 1080, 0);
        std::vector<std::int32_t> sound(2002 * 16, 1 << 20);
        while (!quit) {
            for (auto& w : wire) {
                std::lock_guard lk(w.m);
                if (!w.handler) continue;
                const bool fits = w.open.name == w.source.name;
                if (!fits && !w.told) {
                    w.told = true;
                    w.handler->on_format_change(match_mode(w.source.width, w.source.height, w.source.fps_num, w.source.fps_den, w.source.progressive),
                                                w.source.name);
                }
                const auto sample = [&](std::int64_t k) { return k * 48000 * w.open.fps_den / w.open.fps_num; };
                CapturedFrame f;
                f.v210 = pic.data();
                f.row_bytes = v210_row_bytes(w.open.width);
                f.width = w.open.width;
                f.height = w.open.height;
                f.time = w.k * w.open.fps_den;
                f.duration = w.open.fps_den;
                f.timescale = w.open.fps_num;
                f.no_signal = !fits;
                f.audio = sound.data();
                f.audio_channels = 16;
                f.audio_time = sample(w.k);
                f.audio_frames = long(sample(w.k + 1) - sample(w.k));
                ++w.k;
                w.handler->on_frame(f);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
};

class ScriptInput final : public Input {
public:
    ScriptInput(Script& s, int i) : s_(s), i_(i) {}
    void start(const Mode& m, int, CaptureHandler& h) override {
        s_.note(char('A' + i_));
        if (m.name == s_.refuses) throw CardError("refused");
        std::lock_guard lk(s_.wire[i_].m);
        auto& w = s_.wire[i_];
        w.handler = &h;
        w.open = m;
        w.told = false;
        w.k = 0;
    }
    void stop() override {
        std::lock_guard lk(s_.wire[i_].m);
        if (s_.wire[i_].handler) s_.note(char('a' + i_));
        s_.wire[i_].handler = nullptr;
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

struct Reader {
    std::atomic<bool> stop{false};
    DeckLinkSource src;
    std::mutex m;
    std::vector<std::string> notes;
    std::string format, wrong;    // the last one announced; a picture that is not in it
    std::atomic<long long> frames{0};
    std::atomic<bool> forward{true};
    std::thread t;
    static CaptureOptions options(Script& s, int i, std::shared_ptr<InputGroup> g, const std::atomic<bool>* stop) {
        CaptureOptions o;
        o.card = std::make_shared<ScriptCard>(s, i);
        o.mode = "1080p59.94";
        o.group = std::move(g);
        o.stop = stop;
        return o;
    }
    Reader(Script& s, int i, std::shared_ptr<InputGroup> g) : src(options(s, i, std::move(g), &stop)) {
        format = src.format().describe();
        t = std::thread([this] {
            double last = -1;
            int height = 1080;
            for (;;) {
                const auto u = src.next();
                if (u.kind == source::Unit::Kind::End) return;
                std::lock_guard lk(m);
                if (u.kind == source::Unit::Kind::Discontinuity) {
                    notes.push_back(u.text);
                    if (u.format) {
                        format = u.format->describe();
                        height = u.format->height;
                        if (src.format().describe() != format) wrong = "format() is not the unit's";
                    }
                }
                if (u.kind != source::Unit::Kind::Frame) continue;
                if (u.frame.height != height) wrong = "a picture of " + std::to_string(u.frame.height) + " lines";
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
    std::string now() { std::lock_guard lk(m); return format; }
    std::vector<std::string> take() { std::lock_guard lk(m); return std::exchange(notes, {}); }
};

bool wait(const std::function<bool()>& f, double s = 20) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(s);
    while (!f()) {
        if (std::chrono::steady_clock::now() > end) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}
bool more(Reader& r, int n = 60) {
    const long long from = r.frames;
    return wait([&] { return r.frames >= from + n; });
}
bool has(const std::vector<std::string>& v, const std::string& part) {
    return std::any_of(v.begin(), v.end(), [&](const auto& x) { return x.find(part) != std::string::npos; });
}

void card_inputs() {
    Script s;
    const Mode p1080 = find_mode("1080p59.94"), p720 = find_mode("720p59.94"), i1080 = find_mode("1080i59.94");
    s.send(0, p1080);
    s.send(1, p1080);
    std::thread feeder([&] { s.feed(); });
    {
        auto group = std::make_shared<InputGroup>();
        Reader a(s, 0, group), b(s, 1, group);
        CHECK(more(a) && more(b));
        s.take();
        a.take();
        b.take();

        // Input 2's source changes: it follows, and both are reopened once.
        for (const Mode* to : {&p720, &i1080, &p1080}) {
            s.send(1, *to);
            CHECK(wait([&] { return b.src.format().height == to->height && b.src.format().progressive == to->progressive; }));
            CHECK(more(b) && more(a));
            const std::string log = s.take();
            std::printf("  input 2 to %s: %s, %s\n", to->name.c_str(), log.c_str(), b.now().c_str());
            CHECK(log == "bBabAB");
            CHECK(b.now() == b.src.format().describe());
            CHECK(has(b.take(), "input format is now " + to->name));
            CHECK(a.src.format().height == 1080 && a.src.format().progressive);
            a.take();
        }

        // A format the card table has not: said, and nothing is touched.
        Mode uhd = p1080;
        uhd.name = "2160p59.94";
        uhd.width = 3840;
        uhd.height = 2160;
        s.send(1, uhd);
        CHECK(wait([&] { return has(b.take(), "which this input cannot take"); }));
        CHECK(more(a, 200));
        CHECK(s.take().empty());
        s.send(1, p1080);
        CHECK(more(b));
        CHECK(more(a));
        s.take();
    }
    {
        // One the card refuses: back to the old format, tried once.
        auto group = std::make_shared<InputGroup>();
        s.send(0, p1080);
        s.refuses = "720p59.94";
        Reader a(s, 0, group);
        CHECK(more(a));
        s.take();
        s.send(0, p720);
        std::vector<std::string> notes;
        CHECK(wait([&] { for (auto& n : a.take()) notes.push_back(n); return has(notes, "the card refused 720p59.94") && has(notes, "it stays at 1080p59.94"); }));
        std::this_thread::sleep_for(std::chrono::seconds(1));
        CHECK(s.take() == "aAA");
        s.send(0, p1080);
        CHECK(more(a));
        CHECK(a.src.format().height == 1080 && a.wrong.empty() && a.forward);
    }
    s.quit = true;
    feeder.join();
}

// ---- the service ----

// A card's input on one generator after another, as an ST 2110 card gives it.
class Changing final : public source::Source {
public:
    struct Part {
        const char* sent;
        bool told;          // the card was told: the input follows
        int cycles;         // at least
        std::function<bool()> done = {};   // goes on by whole cycles until then, to kMaxCycles
    };
    static constexpr int kMaxCycles = 60;
    explicit Changing(std::vector<Part> parts) : parts_(std::move(parts)) { fmt_ = open(parts_.front()); }
    profile::InputFormat format() const override { return fmt_; }
    std::string describe() const override { return "changing card"; }
    const char* source_class() const override { return "mock"; }
    source::Unit next() override {
        for (;;) {
            source::Unit u = interrupted() || over() ? source::Unit{} : gen_->next();
            if (u.kind == source::Unit::Kind::End) {
                if (interrupted() || ++at_ == parts_.size()) return {};
                base_ = end_ + 1.001;
                const auto sent = open(parts_[at_]);
                if (!parts_[at_].told) continue;
                fmt_ = sent;
                u = {};
                u.kind = source::Unit::Kind::Discontinuity;
                u.t_s = base_;
                u.text = "input format is now " + fmt_.describe();
                u.clock_restarted = true;
                u.format = fmt_;
                return u;
            }
            u.t_s += base_;
            end_ = std::max(end_, u.t_s);
            frames_ += u.kind == source::Unit::Kind::Frame;
            if (u.kind == source::Unit::Kind::Frame && (u.frame.width != fmt_.width || u.frame.height != fmt_.height)) {
                // Line by line into the frame there is; the rest stays.
                frame_.resize(std::size_t(fmt_.width) * fmt_.height, 90);
                for (int y = 0; y < std::min(fmt_.height, u.frame.height); ++y)
                    std::copy_n(u.frame.data + y * u.frame.stride, std::min(fmt_.width, u.frame.width),
                                frame_.begin() + std::ptrdiff_t(y) * fmt_.width);
                u.frame = {frame_.data(), fmt_.width, fmt_.height, fmt_.width};
            }
            return u;
        }
    }

private:
    bool over() const {
        const auto& p = parts_[at_];
        const long long n = frames_ - 60;
        return p.done && n >= 240LL * p.cycles && n % 240 == 0 && p.done();
    }
    profile::InputFormat open(const Part& p) {
        gen::GeneratorConfig g;
        g.format = gen::find_format(p.sent);
        g.audio.global_offset_ms = 7.0;
        gen::LoopbackOptions o;
        o.realtime = false;
        o.max_frames = 60 + 240LL * (p.done ? kMaxCycles : p.cycles);
        frames_ = 0;
        gen_ = std::make_unique<gen::LoopbackSource>(g, o);
        return gen_->format();
    }
    std::vector<Part> parts_;
    std::size_t at_ = 0;
    std::unique_ptr<gen::LoopbackSource> gen_;
    profile::InputFormat fmt_;
    std::vector<std::uint8_t> frame_;
    double base_ = 0, end_ = 0;
    long long frames_ = 0;
};

// The service's lines, and how many LOCKED readings input 1 has by format.
class Lines final : public std::streambuf {
public:
    std::string text() const { return all_; }          // once the service has ended
    int locked(const std::string& format) {
        std::lock_guard lk(m_);
        return locked_[format];
    }

private:
    int overflow(int c) override {
        all_ += char(c);
        if (c != '\n') { line_ += char(c); return c; }
        const auto l = json::parse(line_);
        line_.clear();
        if (l.string("type") == "measurement" && l.string("status") == "LOCKED" && l.number("input").value_or(1) == 1) {
            std::lock_guard lk(m_);
            ++locked_[l.string("format").value_or("")];
        }
        return c;
    }
    std::mutex m_;
    std::string all_, line_;
    std::map<std::string, int> locked_;
};

void whole_service(const std::string& profiles, bool two) {
    // Read faster than real time, while the tones are searched for in the
    // background: on a busy machine that alone can take most of a part, so a
    // part goes on until every channel has been LOCKED for two cycles.
    Lines lines;
    const auto read = [&](const char* format) { return [&lines, format] { return lines.locked(format) >= 32; }; };
    Changing src({{"1080p59.94", true, 9, read("1920x1080p59.94")}, {"720p59.94", true, 8, read("1280x720p59.94")}, {"1080p59.94", false, 5}, {"720p59.94", false, 5}});
    Changing other({{"720p59.94", true, 4}});
    service::Config cfg;
    cfg.profile_dir = profiles;
    cfg.status_interval_s = 0.5;
    std::atomic<bool> stop{false};
    std::ostream out(&lines);
    std::vector<source::Source*> in{&src};
    if (two) in.push_back(&other);
    const auto sum = service::run(cfg, in, {&out}, stop);
    CHECK(sum.exit_code == 0);

    std::map<std::string, int> locked;                    // by format
    double off_by = 0, cropped_from = -1, cropped_to = -1;
    int mismatched = 0, locked_while_cropped = 0;
    std::istringstream is(lines.text());
    for (std::string text; std::getline(is, text);) {
        const auto l = json::parse(text);
        const auto type = l.string("type").value_or(""), what = l.string("text").value_or("");
        if (const auto* n = l.find("input"); type == "measurement" && n && n->is_number() && n->as_number() != 1) continue;
        const double t = l.number("stream_t").value_or(0);
        if (type == "event" && what.find("the picture is 1080p, but the card takes it for 720p59.94") != std::string::npos) cropped_from = t;
        if (type == "event" && what.find("the picture fits the input's format") != std::string::npos) cropped_to = t;
        if (type == "measurement" && l.string("status") == "LOCKED") {
            ++locked[l.string("format").value_or("")];
            off_by = std::max(off_by, std::abs(l.number("raw_ms").value_or(1e9) - 7.0));
            if (cropped_from > 0 && cropped_to < 0) ++locked_while_cropped;
        }
        if (type == "status" && l.string("state") == "FORMAT_MISMATCH") {
            ++mismatched;
            CHECK(l.string("picture_format") == "1080p");
            for (const auto& c : l.find("channels")->as_array()) CHECK(c.string("status") != "LOCKED");
        }
    }
    for (const auto& [f, n] : locked) std::printf("  %s: %d LOCKED readings\n", f.c_str(), n);
    std::printf("  furthest from 7 ms: %.3f ms; cropped from %.1f to %.1f s, %d status lines\n", off_by, cropped_from, cropped_to, mismatched);
    CHECK(locked.size() == 2);
    for (const auto& [f, n] : locked) CHECK(n >= 16);
    CHECK(off_by < 0.05);
    CHECK(cropped_from > 0 && cropped_to > cropped_from + 8 && mismatched > 10);
    CHECK(locked_while_cropped == 0);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    const std::string part = argv[2];
    if (part == "card") {
        picture_check();
        card_inputs();
    } else {
        whole_service(argv[1], argc > 3);
    }
    std::printf(failures ? "%d FAILED\n" : "ok\n", failures);
    return failures ? 1 : 0;
}
