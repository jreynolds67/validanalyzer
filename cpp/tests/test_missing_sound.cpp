// Sound a capture card left out for a picture or two (docs/FINDINGS.md 6.13):
// silence takes its place, the reading goes on, and nothing is timed on it.
//
//   test_missing_sound <profiles dir>
#include "valid/decklink/capture.hpp"
#include "valid/decklink/mock.hpp"
#include "valid/decklink/playout.hpp"
#include "valid/gen/loopback.hpp"
#include "valid/ingest.hpp"
#include "valid/live.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace valid;

static int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

// Pieces of 801 and 1602 samples taken out all over the signal, by VALID and
// BLITS channels at offsets that put the pieces everywhere against their
// edges: every reading there is equals the one with the sound whole.
static void anywhere(const std::string& profile) {
    gen::GeneratorConfig c;
    c.format = gen::find_format("720p59.94");
    c.audio.tone = gen::tone_preset("blits");
    for (std::size_t i = 0; i < gen::kChannels; ++i) c.audio.channel_offset_ms[i] = 13.0 * double(i) - 90.0;
    gen::LoopbackOptions lo;
    lo.realtime = false;
    gen::LoopbackSource src(c, lo);
    live::Config cfg;
    cfg.format = src.format();
    cfg.profile = profile::load(profile);

    struct Reading { std::string family; double epoch, delta; };
    struct Reader {
        std::unique_ptr<live::Analyzer> an;
        std::mt19937 rng;
        double next_hole = 0;
        long left = 0, holes = 0;
        std::map<int, std::vector<Reading>> got;
        std::map<int, bool> locked;
        int lost_lock = 0;
    };
    std::vector<Reader> readers(3);   // the first one gets the sound whole
    for (std::size_t i = 0; i < readers.size(); ++i) {
        readers[i].an = std::make_unique<live::Analyzer>(cfg);
        readers[i].rng.seed(unsigned(i));
        readers[i].next_hole = 30;
    }
    std::vector<double> sound;
    for (double t = 0; t < 120;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        t = u.t_s;
        for (auto& r : readers) {
            if (u.kind == source::Unit::Kind::Frame) r.an->push_frame(u.frame, u.t_s);
            if (u.kind == source::Unit::Kind::Audio) {
                sound.assign(u.audio.begin(), u.audio.end());
                const long n = long(sound.size()) / u.channels;
                if (&r != &readers.front() && u.t_s >= r.next_hole) {
                    r.left = r.holes++ % 2 ? 1602 : 801;
                    r.next_hole += std::uniform_real_distribution<double>(6.0, 14.0)(r.rng);
                }
                if (r.left > 0) {
                    const long gone = std::min(r.left, n);
                    std::fill(sound.begin(), sound.begin() + gone * u.channels, 0.0);
                    r.an->sound_missing(u.t_s, u.t_s + double(gone) / 48000);
                    r.left -= gone;
                }
                r.an->push_audio(sound, u.channels, u.t_s);
            }
            for (const auto& m : r.an->take_measurements()) r.got[m.channel].push_back({m.family, m.audio_epoch_s, m.delta_ms});
            if (u.kind != source::Unit::Kind::Frame) continue;
            for (const auto& ch : r.an->snapshot().channels) {
                const bool now = ch.status == analysis::Status::Locked;
                if (r.locked[ch.channel] && !now) {
                    ++r.lost_lock;
                    std::printf("    ch%d %s at %.1f s\n", ch.channel, analysis::status_name(ch.status), u.t_s);
                }
                r.locked[ch.channel] = now;
            }
        }
    }
    const auto& whole = readers.front().got;
    for (std::size_t i = 1; i < readers.size(); ++i) {
        const auto& r = readers[i];
        int same = 0, skipped = 0, extra = 0;
        double worst = 0;
        for (const auto& [channel, all] : whole) {
            const auto it = r.got.find(channel);
            std::vector<Reading> left = it == r.got.end() ? std::vector<Reading>{} : it->second;
            for (const auto& w : all) {
                const auto at = std::find_if(left.begin(), left.end(), [&](const Reading& x) { return std::abs(x.epoch - w.epoch) < 0.5; });
                if (at == left.end()) { ++skipped; continue; }
                ++same;
                if (std::abs(at->delta - w.delta) > 0.02)
                    std::printf("    ch%d %s at %.3f s: %+.3f ms, with the sound whole %+.3f\n", channel, w.family.c_str(), w.epoch, at->delta, w.delta);
                worst = std::max(worst, std::abs(at->delta - w.delta));
                left.erase(at);
            }
            extra += int(left.size());
        }
        std::printf("  %ld pieces of sound missing: %d readings, %d skipped, %d extra, at most %.4f ms off; lock lost %d time(s), %lld discontinuities\n",
                    r.holes, same, skipped, extra, worst, r.lost_lock, r.an->snapshot().discontinuities);
        CHECK(r.holes >= 7 && same > 8 * skipped && extra == 0);
        CHECK(worst < 0.02);
        CHECK(r.lost_lock == 0 && r.an->snapshot().discontinuities == 0);
    }
}

// What the capture makes of it: one or two pictures are filled, three are a
// break, and so is a fourth time within the minute.
static void capture() {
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
    gen::GeneratorConfig c;
    c.format = gen::find_format("720p59.94");
    decklink::GeneratorOutput out(c, po);
    const std::map<long long, int> lose{{100, 1}, {200, 2}, {300, 3}, {400, 1}, {500, 1}};
    std::vector<std::size_t> missing;
    std::vector<std::string> notes;
    double next = -1;
    bool contiguous = true, silent = true;
    for (long long n = 0; n < 600;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) {
            if (const auto it = lose.find(++n); it != lose.end()) card->lose_sound(it->second);
        } else if (u.kind == source::Unit::Kind::Audio) {
            contiguous = contiguous && (next < 0 || std::abs(u.t_s - next) < 1e-6);
            next = u.t_s + double(u.audio.size()) / u.channels / 48000;
            if (!u.missing) continue;
            missing.push_back(u.missing);
            const auto end = u.audio.begin() + std::ptrdiff_t(u.missing * std::size_t(u.channels));
            silent = silent && std::all_of(u.audio.begin(), end, [](double x) { return x == 0; }) &&
                     std::any_of(end, u.audio.end(), [](double x) { return x != 0; });
        } else if (n > 50) {
            notes.push_back(u.text);
            next = -1;
        }
    }
    for (const auto m : missing) std::printf("  filled %zu samples\n", m);
    for (const auto& s : notes) std::printf("  %s\n", s.c_str());
    CHECK(contiguous && silent);
    // A picture has 800 or 801 samples, two have 1601 or 1602: 800.8 on average.
    const auto pictures = [](std::size_t m, int n) { return std::abs(double(m) - 800.8 * n) < 1; };
    CHECK(missing.size() == 3 && pictures(missing[0], 1) && pictures(missing[1], 2) && pictures(missing[2], 1));
    CHECK(notes.size() == 2 && std::all_of(notes.begin(), notes.end(), [](const std::string& s) { return s.starts_with("audio packet time not contiguous"); }));
    CHECK(src.stats().sound_filled == 3 && src.stats().audio_gaps == 2);
}

// A source that says it caught up: what waits in the queue is not delivered,
// except the word of breaks before it.
static void queue() {
    struct Script final : source::Source {
        std::vector<source::Unit> units;
        std::vector<std::uint8_t> pic = std::vector<std::uint8_t>(64 * 36);
        std::size_t at = 0;
        std::atomic<bool> go{false};
        profile::InputFormat format() const override { return {}; }
        std::string describe() const override { return "script"; }
        const char* source_class() const override { return "decklink"; }
        source::Unit next() override {
            if (at == units.size()) return {};
            return units[at++];
        }
        void frame(double t) {
            source::Unit u;
            u.kind = source::Unit::Kind::Frame;
            u.t_s = t;
            u.frame = {pic.data(), 64, 36, 64};
            units.push_back(u);
        }
        void broke(const char* why, double t, bool caught_up) {
            source::Unit u;
            u.kind = source::Unit::Kind::Discontinuity;
            u.t_s = t;
            u.text = why;
            u.caught_up = caught_up;
            units.push_back(u);
        }
    } src;
    for (int i = 0; i < 20; ++i) src.frame(i);
    src.broke("a break", 20, false);
    for (int i = 20; i < 40; ++i) src.frame(i);
    src.broke("caught up", 90, true);
    for (int i = 90; i < 95; ++i) src.frame(i);
    // Room for 10 pictures: the thread waits at the 11th until some are read.
    ingest::Ingest q(src, 10 * 64 * 36);
    std::vector<std::string> notes;
    std::vector<double> times;
    for (;;) {
        const auto u = q.pop();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Discontinuity) notes.push_back(u.text);
        else times.push_back(u.t_s);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(notes == (std::vector<std::string>{"a break", "caught up"}));
    CHECK(times.size() >= 5 && times.size() <= 40 && times.back() == 94);   // about ten were waiting
    CHECK(std::is_sorted(times.begin(), times.end()));
    CHECK(std::count_if(times.begin(), times.end(), [](double t) { return t >= 90; }) == 5);
    std::printf("  %zu of 45 pictures delivered\n", times.size());
}

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: test_missing_sound <profiles dir>\n"); return 2; }
    queue();
    capture();
    anywhere(std::string(argv[1]) + "/valid8_720p5994.json");
    if (failures) std::printf("%d failure(s)\n", failures);
    else std::printf("OK\n");
    return failures ? 1 : 0;
}
