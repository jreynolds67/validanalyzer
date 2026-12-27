// Live loop robustness: inputs the clean loopback never produces.
//
// One 720p59.94 loopback run, its audio edited before the reader sees it:
//   ch 1-4   silent (unused low groups). They must not starve the other
//            channels of their first f0 estimate (they did: 5-16 never
//            locked until end of stream).
//   ch 13    switched to ch 9's tone (1005 Hz) at 20 s with no silence,
//            like a router take: must re-acquire and lock on the new tone.
//   ch 15    a click train (impulsive, no tone segment): must not grow the
//            channel's audio buffer without bound.
//   ch 16    a -80 dBFS noise floor: must read NO_TONE, not "not VALID".
// Then a second run whose picture loses its clock (see lost_picture), and
// runs where channels drop out or change tone and must come back
// (dropout_recovery, tone_switch), and pictures with noise from the start
// (noisy_picture), and audio too noisy to read (noisy_audio).
// Everything is judged before flush(), as a live service never flushes.
//
//   test_live_robust <docs/profiles dir>
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <string>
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

// The picture loses its clock (frames keep coming, black) while the audio
// stays a perfect VALID tone. Readings must stop at once, not continue from
// epochs extrapolated over the black frames; the channel must read
// NO_VIDEO_EVENT, never a stale LOCKED, and never "not VALID".
static void lost_picture(const std::string& dir) {
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    gen::LoopbackOptions o;
    o.realtime = false;
    gen::LoopbackSource src(g, o);
    live::Config cfg;
    cfg.format = src.format();
    cfg.profile = profile::load(dir + "/valid8_720p5994.json");
    live::Analyzer an(cfg);
    const double cut = 40.0, end = 75.0;
    std::vector<std::uint8_t> black(static_cast<std::size_t>(cfg.format.width) * cfg.format.height, 16);
    bool locked_before = false, stale_locked = false, mismatch = false, no_video = false;
    int late_measurements = 0;
    for (long long n = 0;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) {
            if (u.t_s >= cut) {
                video::Frame f{black.data(), cfg.format.width, cfg.format.height, cfg.format.width};
                an.push_frame(f, u.t_s);
            } else {
                an.push_frame(u.frame, u.t_s);
            }
            if (u.t_s >= end) break;
            if (++n % 30 == 0) {
                const auto st = an.snapshot().channels[0].status;
                if (u.t_s < cut) locked_before = locked_before || st == analysis::Status::Locked;
                // One cycle to notice (the last cycle before the cut pairs).
                if (u.t_s > cut + 6.0) stale_locked = stale_locked || st == analysis::Status::Locked;
                if (u.t_s > cut + 6.0) no_video = no_video || st == analysis::Status::NoVideoEvent;
                mismatch = mismatch || st == analysis::Status::FamilyMismatch;
            }
        } else if (u.kind == source::Unit::Kind::Audio) {
            an.push_audio(u.audio, u.channels, u.t_s);
        }
        for (const auto& m : an.take_measurements())
            if (m.audio_epoch_s > cut + 0.5) ++late_measurements;
        an.take_events();
    }
    std::printf("lost picture: locked before %d, measurements after the cut %d, stale LOCKED %d, NO_VIDEO_EVENT %d, "
                "FAMILY_MISMATCH %d\n", locked_before, late_measurements, stale_locked, no_video, mismatch);
    CHECK(locked_before);
    CHECK(late_measurements == 0);
    CHECK(!stale_locked);
    CHECK(no_video);
    CHECK(!mismatch);
}

// Channels muted and then restored (a cable, a router take with a short
// silence): each must re-lock at its own tone. The first f0 estimate after
// a silence used to span it and read 0.4-61 Hz, leaving the channel at
// FAMILY_MISMATCH until restart.
static void dropout_recovery(const std::string& dir) {
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    gen::LoopbackOptions o;
    o.realtime = false;
    gen::LoopbackSource src(g, o);
    live::Config cfg;
    cfg.format = src.format();
    cfg.profile = profile::load(dir + "/valid8_720p5994.json");
    live::Analyzer an(cfg);
    struct Mute { int ch; double from, to; };
    const Mute mutes[] = {{3, 40, 45}, {5, 40, 60}, {9, 40, 100}};
    const double end = 135;
    std::vector<double> buf;
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) {
            an.push_frame(u.frame, u.t_s);
            if (u.t_s >= end) break;
        } else if (u.kind == source::Unit::Kind::Audio) {
            buf.assign(u.audio.begin(), u.audio.end());
            for (const auto& m : mutes)
                if (u.t_s >= m.from && u.t_s < m.to)
                    for (std::size_t i = static_cast<std::size_t>(m.ch - 1); i < buf.size(); i += static_cast<std::size_t>(u.channels)) buf[i] = 0;
            an.push_audio(buf, u.channels, u.t_s);
        }
        an.take_measurements();
        an.take_events();
    }
    const auto s = an.snapshot();
    const double ref = s.channels[7].headline_ms.value_or(NAN);  // ch 8, never muted
    for (const auto& m : mutes) {
        const auto& c = s.channels[static_cast<std::size_t>(m.ch - 1)];
        const auto& pair = s.channels[static_cast<std::size_t>(m.ch)];  // the other leg, never muted
        std::printf("dropout ch%d (%.0f s): %s f0 %.3f (pair %.3f) reading %+.4f (ch8 %+.4f)\n", m.ch, m.to - m.from,
                    analysis::status_name(c.status), c.f0_hz.value_or(NAN), pair.f0_hz.value_or(NAN),
                    c.headline_ms.value_or(NAN), ref);
        CHECK(c.status == analysis::Status::Locked);
        CHECK(c.f0_hz && pair.f0_hz && std::abs(*c.f0_hz - *pair.f0_hz) < 0.05);
        CHECK(c.headline_ms && std::abs(*c.headline_ms - ref) < 0.01);
    }
}

// Channels 1-6 switched VALID -> BLITS -> VALID with no silence of their
// own, as a generator or router would. Every channel must lock again at its
// VALID tone and read what the untouched channels read (one locked at a
// stale 1065 Hz and read 0.13 ms off while showing LOCKED). A BLITS loop
// must not log "tone lost" on every pause.
static void tone_switch(const std::string& dir) {
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    g.audio.global_offset_ms = 12.5;
    gen::LoopbackOptions o;
    o.realtime = false;
    gen::LoopbackSource src(g, o);
    live::Config cfg;
    cfg.format = src.format();
    cfg.profile = profile::load(dir + "/valid8_720p5994.json");
    live::Analyzer an(cfg);
    bool to_blits = false, to_valid = false, mismatch_seen = false;
    int lost = 0;
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) {
            an.push_frame(u.frame, u.t_s);
            if (!to_blits && u.t_s > 30) { src.set_tones(gen::tone_preset("blits")); to_blits = true; }
            if (u.t_s > 85 && !to_valid)
                mismatch_seen = an.snapshot().channels[0].family == "BLITS";  // read as BLITS (timed on its sequence), not VALID
            if (!to_valid && u.t_s > 87.3) { src.set_tones(gen::tone_preset("valid")); to_valid = true; }
            if (u.t_s > 150) break;
        } else if (u.kind == source::Unit::Kind::Audio) {
            an.push_audio(u.audio, u.channels, u.t_s);
        }
        an.take_measurements();
        for (const auto& e : an.take_events()) lost += e.text.find("tone lost") != std::string::npos;
    }
    const auto s = an.snapshot();
    const double ref = s.channels[7].headline_ms.value_or(NAN);
    std::printf("tone switch: BLITS read as BLITS %d; 'tone lost' events %d; ch8 %+.4f\n", mismatch_seen, lost, ref);
    CHECK(mismatch_seen);
    CHECK(lost <= 12);  // once per VALID channel per switch, not per BLITS pause
    for (int i = 0; i < 6; ++i) {
        const auto& c = s.channels[static_cast<std::size_t>(i)];
        const auto& pair = s.channels[static_cast<std::size_t>(i ^ 1)];
        std::printf("  ch%d %s f0 %.3f reading %+.4f\n", i + 1, analysis::status_name(c.status), c.f0_hz.value_or(NAN),
                    c.headline_ms.value_or(NAN));
        CHECK(c.status == analysis::Status::Locked);
        CHECK(c.f0_hz && pair.f0_hz && std::abs(*c.f0_hz - *pair.f0_hz) < 0.05);
        CHECK(c.headline_ms && std::abs(*c.headline_ms - ref) < 0.01);
    }
}

// Voice idents on the generator (generator-style): 24 s of tone, then a
// 12 s block where every channel's tone stops for silence and speech. The
// reader must never time the speech or the tone stopping as a VALID gap
// (it read -737 ms on right legs and +753 ms from dips between words), must
// not show LOCKED during the block, and must resume within a couple of
// cycles of the tone coming back (it re-acquired from scratch, ~12 s).
static void voice_idents(const std::string& dir) {
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    g.audio.global_offset_ms = 12.5;
    g.audio.voice.enabled = true;
    g.audio.voice.tone_units = 2;
    gen::LoopbackOptions o;
    o.realtime = false;
    gen::LoopbackSource src(g, o);
    live::Config cfg;
    cfg.format = src.format();
    cfg.profile = profile::load(dir + "/valid8_720p5994.json");
    live::Analyzer an(cfg);
    // Lead-in 1 s: tone 1-25 s, idents 25-37 s, tone 37-61 s, idents 61-73 s.
    int bad = 0, n = 0, locked_in_block = 0, resumed = 0;
    bool all_locked_1 = false, all_locked_2 = false, checked_1 = false, checked_2 = false;
    std::vector<int> checked_block(2, 0);
    auto all_locked = [&] {
        for (const auto& c : an.snapshot().channels)
            if (c.status != analysis::Status::Locked) return false;
        return true;
    };
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) {
            an.push_frame(u.frame, u.t_s);
            if (!checked_1 && u.t_s > 24.5) { all_locked_1 = all_locked(); checked_1 = true; }
            for (int b = 0; b < 2; ++b) {
                const double mid = (b ? 67.0 : 31.0);
                if (!checked_block[b] && u.t_s > mid) {
                    checked_block[b] = 1;
                    for (const auto& c : an.snapshot().channels) locked_in_block += c.status == analysis::Status::Locked;
                }
            }
            if (!checked_2 && u.t_s > 46.0) { all_locked_2 = all_locked(); checked_2 = true; }
            if (u.t_s > 47.0) break;
        } else if (u.kind == source::Unit::Kind::Audio) {
            an.push_audio(u.audio, u.channels, u.t_s);
        }
        for (const auto& m : an.take_measurements()) {
            ++n;
            if (std::abs(m.delta_ms - 12.5) > 0.2) {
                ++bad;
                std::printf("  bad reading ch%d at %.2f s: %+.3f ms\n", m.channel, m.audio_epoch_s, m.delta_ms);
            }
        }
        for (const auto& e : an.take_events()) resumed += e.text.find("tone back") != std::string::npos;
    }
    std::printf("voice idents: %d readings, %d bad; all locked before block %d, 9 s after it %d; "
                "locked during block %d; resumed %d\n", n, bad, all_locked_1, all_locked_2, locked_in_block, resumed);
    CHECK(n > 50);
    CHECK(bad == 0);
    CHECK(all_locked_1);
    CHECK(all_locked_2);
    CHECK(locked_in_block == 0);
    CHECK(resumed >= 8);
}

// One stream stops while the other continues, and stream time restarting
// lower after a discontinuity (a card's streams restarted). The reader's
// clock used to advance with audio only, so lost audio kept every channel
// LOCKED at its last value for good, and time going backwards stopped all
// analysis until the old timeline came round again.
static void stream_stops(const std::string& dir) {
    auto config = [&](gen::LoopbackSource& src) {
        live::Config cfg;
        cfg.format = src.format();
        cfg.profile = profile::load(dir + "/valid8_720p5994.json");
        return cfg;
    };
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    gen::LoopbackOptions o;
    o.realtime = false;
    for (const char* which : {"audio", "video"}) {
        gen::LoopbackSource src(g, o);
        live::Analyzer an(config(src));
        const double cut = 35, end = 45;
        for (;;) {
            const auto u = src.next();
            if (u.kind == source::Unit::Kind::Frame) {
                if (u.t_s >= end) break;
                if (u.t_s < cut || which[0] == 'a') an.push_frame(u.frame, u.t_s);
            } else if (u.kind == source::Unit::Kind::Audio) {
                if (u.t_s < cut || which[0] == 'v') an.push_audio(u.audio, u.channels, u.t_s);
            }
            an.take_measurements();
            an.take_events();
        }
        const auto s = an.snapshot();
        int locked = 0;
        for (const auto& c : s.channels) locked += c.status == analysis::Status::Locked;
        const auto want = which[0] == 'a' ? analysis::Status::NoTone : analysis::Status::NoVideoEvent;
        std::printf("%s stopped for 10 s: %d channels LOCKED, ch1 %s\n", which, locked, analysis::status_name(s.channels[0].status));
        CHECK(locked == 0);
        CHECK(s.channels[0].status == want);
    }
    {
        gen::LoopbackSource a(g, o);
        live::Analyzer an(config(a));
        long long meas = 0;
        for (int pass = 0; pass < 2; ++pass) {
            gen::LoopbackSource src(g, o);
            const double base = pass ? 0.0 : 1000.0;
            if (pass) an.discontinuity("streams restarted", base);
            meas = 0;
            for (;;) {
                const auto u = src.next();
                if (u.kind == source::Unit::Kind::Frame) {
                    if (u.t_s >= 40) break;
                    an.push_frame(u.frame, u.t_s + base);
                } else if (u.kind == source::Unit::Kind::Audio) {
                    an.push_audio(u.audio, u.channels, u.t_s + base);
                }
                meas += static_cast<long long>(an.take_measurements().size());
                an.take_events();
            }
        }
        const auto st = an.snapshot().channels[0].status;
        std::printf("time restarted at 0 after 1040 s: %lld measurements, ch1 %s\n", meas, analysis::status_name(st));
        CHECK(meas > 16 * 4);
        CHECK(st == analysis::Status::Locked);
    }
}

// Gaussian picture noise from the first frame (a noisy camera chain or an
// analogue hop). Lock-on used to fail at sigma 1 code value: the noise
// floor exceeded 10% of the motion peak and filled the frame. Each run must
// locate the clock at the profile's place and read what the clean run reads.
static void noisy_picture(const std::string& dir) {
    double clean = NAN;
    for (const double sigma : {0.0, 1.0, 4.0}) {
        gen::GeneratorConfig g;
        g.format = gen::find_format("720p59.94");
        gen::LoopbackOptions o;
        o.realtime = false;
        gen::LoopbackSource src(g, o);
        live::Config cfg;
        cfg.format = src.format();
        cfg.profile = profile::load(dir + "/valid8_720p5994.json");
        live::Analyzer an(cfg);
        const int w = cfg.format.width, h = cfg.format.height;
        std::vector<std::uint8_t> pic(static_cast<std::size_t>(w) * h);
        std::uint64_t rng = 0x9e3779b97f4a7c15ull;
        auto uniform = [&] {
            rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
            return (static_cast<double>(rng >> 11) + 0.5) / 9007199254740992.0;
        };
        std::vector<double> sum;
        for (;;) {
            const auto u = src.next();
            if (u.kind == source::Unit::Kind::End) break;
            if (u.kind == source::Unit::Kind::Frame) {
                for (int y = 0; y < h; ++y)
                    for (int x = 0; x < w; x += 2) {
                        // Box-Muller: two normals per draw.
                        const double r = sigma * std::sqrt(-2.0 * std::log(uniform())), a = 6.283185307179586 * uniform();
                        const double n0 = r * std::cos(a), n1 = r * std::sin(a);
                        for (int k = 0; k < 2 && x + k < w; ++k) {
                            const double v = u.frame.data[static_cast<std::size_t>(y) * u.frame.stride + x + k] + (k ? n1 : n0);
                            pic[static_cast<std::size_t>(y) * w + x + k] =
                                static_cast<std::uint8_t>(std::lround(std::clamp(v, 0.0, 255.0)));
                        }
                    }
                video::Frame f{pic.data(), w, h, w};
                an.push_frame(f, u.t_s);
                if (u.t_s >= 45.0) break;
            } else if (u.kind == source::Unit::Kind::Audio) {
                an.push_audio(u.audio, u.channels, u.t_s);
            }
            for (const auto& m : an.take_measurements())
                if (m.channel == 1 && m.status == analysis::Status::Locked && m.audio_epoch_s > 25.0) sum.push_back(m.delta_ms);
            an.take_events();
        }
        const auto snap = an.snapshot();
        double mean = NAN;
        if (!sum.empty()) {
            mean = 0;
            for (double v : sum) mean += v / static_cast<double>(sum.size());
        }
        if (sigma == 0.0) clean = mean;
        std::printf("picture noise sigma %.0f: %s, ch1 %s, %zu readings, mean %+.4f ms (clean %+.4f)\n", sigma,
                    live::state_name(snap.state), analysis::status_name(snap.channels[0].status), sum.size(), mean, clean);
        CHECK(snap.channels[0].status == analysis::Status::Locked);
        CHECK(sum.size() >= 3);
        CHECK(std::abs(mean - clean) < 0.25);
    }
}

// Part of one picture is damaged while the clock is searched for. That part
// moves more than the clock then, is taken for it and turned down; leaving out
// a square round the circle fitted to it used to take the top of the ring
// along, and the clock was found 8 px too low (as on the card, 1080i).
static void damaged_picture(const std::string& dir) {
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    gen::LoopbackOptions o;
    o.realtime = false;
    double x0 = 0, y0 = 0, r0 = 0;
    struct Part { const char* name; double x0, y0, x1, y1; };   // of the picture
    for (const Part& p : {Part{"nothing", 0, 0, 0, 0}, Part{"half a title line", 0.536, 0.134, 0.876, 0.213},
                          Part{"the top 12 %", 0, 0, 1, 0.12}, Part{"the top 24 %", 0, 0, 1, 0.24}}) {
        gen::LoopbackSource src(g, o);
        live::Config cfg;
        cfg.format = src.format();
        cfg.profile = profile::load(dir + "/valid8_720p5994.json");
        live::Analyzer an(cfg);
        const int w = cfg.format.width, h = cfg.format.height;
        std::vector<std::uint8_t> pic;
        double x = 0, y = 0, r = 0;
        int n = 0, failed = 0;
        while (r == 0 && n < 600) {
            const auto u = src.next();
            if (u.kind == source::Unit::Kind::End) break;
            if (u.kind != source::Unit::Kind::Frame) continue;
            video::Frame f = u.frame;
            if (++n == 100 && p.x1 > 0) {
                pic.resize(static_cast<std::size_t>(w) * h);
                for (int row = 0; row < h; ++row) {
                    std::uint8_t* out = pic.data() + static_cast<std::size_t>(row) * w;
                    std::copy_n(f.data + static_cast<std::size_t>(row) * f.stride, w, out);
                    if (row >= p.y0 * h && row < p.y1 * h) std::fill(out + int(p.x0 * w), out + int(p.x1 * w), std::uint8_t{16});
                }
                f = video::Frame{pic.data(), w, h, w};
            }
            an.push_frame(f, u.t_s);
            for (const auto& e : an.take_events()) {
                failed += e.text.find("clock not found") != std::string::npos;
                std::sscanf(e.text.c_str(), "clock located at (%lf, %lf), radius %lf", &x, &y, &r);
            }
        }
        std::printf("%s of one picture damaged: clock at (%.1f, %.1f), radius %.1f, %d failed search(es)\n", p.name, x, y, r, failed);
        if (p.x1 == 0) x0 = x, y0 = y, r0 = r;
        CHECK(r > 0 && failed == 0);
        CHECK(std::hypot(x - x0, y - y0) < 0.5 && std::abs(r - r0) < 0.5);
    }
}

// Rows of a picture that come from two pictures earlier, as an ST 2110 card
// hands them over now and then: in the flash they are too bright or too dark,
// and the flash read up to 1.5 ms late for it, LOCKED, for four turns.
static void old_rows(const std::string& dir) {
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    gen::LoopbackOptions o;
    o.realtime = false;
    double clean = 0;
    // The share of the rows round the centre, and in how many pictures: every
    // third is two or three of each flash, every seventh one or two.
    struct Damage { int percent, every; };
    for (const auto [percent, every] : {Damage{0, 1}, Damage{2, 3}, Damage{5, 3}, Damage{10, 7}, Damage{20, 7}}) {
        gen::LoopbackSource src(g, o);
        live::Config cfg;
        cfg.format = src.format();
        cfg.profile = profile::load(dir + "/valid8_720p5994.json");
        live::Analyzer an(cfg);
        const int w = cfg.format.width, h = cfg.format.height;
        std::deque<std::vector<std::uint8_t>> before;
        double worst = 0, lo = 1e9, hi = -1e9;
        int n = 0, read = 0;
        while (n < 60 * 40) {
            const auto u = src.next();
            if (u.kind == source::Unit::Kind::End) break;
            if (u.kind == source::Unit::Kind::Audio) {
                an.push_audio(u.audio, u.channels, u.t_s);
            } else if (u.kind == source::Unit::Kind::Frame) {
                std::vector<std::uint8_t> pic(static_cast<std::size_t>(w) * h);
                for (int row = 0; row < h; ++row)
                    std::copy_n(u.frame.data + static_cast<std::size_t>(row) * u.frame.stride, w, pic.data() + static_cast<std::size_t>(row) * w);
                before.push_back(pic);
                if (before.size() > 3) before.pop_front();
                if (++n % every == 0 && n > 600)
                    for (int row = h / 2 - 50; row < h / 2 + 50; ++row)
                        if ((row * 37 + n * 11) % 100 < percent)
                            std::copy_n(before.front().data() + static_cast<std::size_t>(row) * w, w, pic.data() + static_cast<std::size_t>(row) * w);
                an.push_frame(video::Frame{pic.data(), w, h, w}, u.t_s);
            }
            for (const auto& m : an.take_measurements())
                if (m.status == analysis::Status::Locked && m.channel == 1) lo = std::min(lo, m.delta_ms), hi = std::max(hi, m.delta_ms), ++read;
        }
        if (!percent) clean = lo;
        worst = std::max(std::abs(lo - clean), std::abs(hi - clean));
        std::printf("%2d %% of the rows from two pictures earlier, every %d pictures: %d readings, %.3f to %.3f ms, worst %.3f ms off\n", percent, every, read, lo, hi, worst);
        CHECK(read >= 4 && worst < 0.03);
    }
}

// Audio buried in noise (SNR about 0 dB): the gaps cannot be found. The
// channel must say it is too noisy (LOW_SNR), not that the tone is not
// VALID (it read FAMILY_MISMATCH).
static void noisy_audio(const std::string& dir) {
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    gen::LoopbackOptions o;
    o.realtime = false;
    gen::LoopbackSource src(g, o);
    live::Config cfg;
    cfg.format = src.format();
    cfg.profile = profile::load(dir + "/valid8_720p5994.json");
    live::Analyzer an(cfg);
    std::uint64_t rng = 0x2545f4914f6cdd1dull;
    auto uniform = [&] {
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        return (static_cast<double>(rng >> 11) + 0.5) / 9007199254740992.0;
    };
    std::vector<double> buf;
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) {
            an.push_frame(u.frame, u.t_s);
            if (u.t_s >= 30.0) break;
        } else if (u.kind == source::Unit::Kind::Audio) {
            buf.assign(u.audio.begin(), u.audio.end());
            for (auto& v : buf) v += 0.0708 * std::sqrt(-2.0 * std::log(uniform())) * std::cos(6.283185307179586 * uniform());
            an.push_audio(buf, u.channels, u.t_s);
        }
        an.take_measurements();
        an.take_events();
    }
    const auto st = an.snapshot().channels[0].status;
    std::printf("tone at 0 dB SNR: ch1 %s\n", analysis::status_name(st));
    CHECK(st == analysis::Status::LowSnr);
}

// Silent low channels, a tone change without silence, clicks and a noise
// floor, all in one run of 16 channels.
static void odd_channels(const std::string& dir) {
    gen::GeneratorConfig g;
    g.format = gen::find_format("720p59.94");
    gen::LoopbackOptions o;
    o.realtime = false;
    gen::LoopbackSource src(g, o);

    live::Config cfg;
    cfg.format = src.format();
    cfg.profile = profile::load(dir + "/valid8_720p5994.json");
    live::Analyzer an(cfg);

    const long long frames = 60 + 14 * 240;
    const double swap_s = 20.0;
    std::vector<double> buf;
    std::uint32_t rng = 12345;
    bool tone_changed = false;
    std::size_t max_buffered = 0;
    long long n = 0;
    for (;;) {
        const auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) {
            an.push_frame(u.frame, u.t_s);
            if (++n >= frames) break;
        } else if (u.kind == source::Unit::Kind::Audio) {
            const int nc = u.channels;
            buf.assign(u.audio.begin(), u.audio.end());
            const std::size_t len = buf.size() / static_cast<std::size_t>(nc);
            const auto first = static_cast<long long>(std::llround(u.t_s * 48000.0));
            for (std::size_t i = 0; i < len; ++i) {
                double* s = buf.data() + i * nc;
                for (int c = 0; c < 4; ++c) s[c] = 0.0;
                if (u.t_s + static_cast<double>(i) / 48000.0 >= swap_s) s[12] = s[8];
                s[14] = (first + static_cast<long long>(i)) % 1200 == 0 ? 0.5 : 0.0;
                rng = rng * 1664525u + 1013904223u;
                s[15] = 1e-4 * (static_cast<double>(rng >> 8) / 8388608.0 - 1.0);
            }
            an.push_audio(buf, nc, u.t_s);
            for (int c = 1; c <= 16; ++c) max_buffered = std::max(max_buffered, an.buffered_samples(c));
        } else if (u.kind == source::Unit::Kind::Discontinuity) {
            an.discontinuity(u.text, u.t_s);
        }
        for (const auto& e : an.take_events())
            if (e.text.rfind("ch13: tone changed", 0) == 0) tone_changed = true;
        an.take_measurements();
    }

    const auto s = an.snapshot();
    for (const auto& c : s.channels)
        std::printf("ch%-2d %-16s f0 %9.3f  median %+8.4f ms  n %lld  buffered %.1f s\n", c.channel,
                    analysis::status_name(c.status), c.f0_hz.value_or(NAN), c.headline_ms.value_or(NAN), c.n_total,
                    an.buffered_samples(c.channel) / 48000.0);
    auto status = [&](int ch) { return std::string(analysis::status_name(s.channels[static_cast<std::size_t>(ch - 1)].status)); };
    for (int ch = 1; ch <= 4; ++ch) CHECK(status(ch) == "NO_TONE");
    for (int ch : {5, 6, 7, 8, 9, 10, 11, 12, 14}) CHECK(status(ch) == "LOCKED");
    CHECK(tone_changed);
    CHECK(status(13) == "LOCKED");
    CHECK(std::abs(s.channels[12].f0_hz.value_or(0) - 1005.245) < 1.0);
    CHECK(status(15) != "LOCKED");
    CHECK(status(16) == "NO_TONE");
    // audio_history_s (12 s) + the trim step and search overlap.
    std::printf("largest channel buffer %.1f s\n", max_buffered / 48000.0);
    CHECK(max_buffered <= static_cast<std::size_t>(14.5 * 48000));
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: test_live_robust <profiles dir> [case]\n");
        return 2;
    }
    const std::string dir = argv[1];
    const std::string only = argc > 2 ? argv[2] : "";
    struct Case { const char* name; void (*run)(const std::string&); };
    // Each is its own ctest test (CMakeLists.txt), so they can run side by side.
    const Case cases[] = {
        {"odd_channels", odd_channels},   {"lost_picture", lost_picture},   {"dropout_recovery", dropout_recovery},
        {"tone_switch", tone_switch},     {"voice_idents", voice_idents},   {"stream_stops", stream_stops},
        {"noisy_picture", noisy_picture}, {"noisy_audio", noisy_audio},
        {"damaged_picture", damaged_picture}, {"old_rows", old_rows},
    };
    int ran = 0;
    for (const auto& c : cases)
        if (only.empty() || only == c.name) c.run(dir), ++ran;
    if (!ran) {
        std::fprintf(stderr, "no case named %s\n", only.c_str());
        return 2;
    }
    if (failures) std::printf("%d failure(s)\n", failures);
    else std::printf("live robustness: all checks passed\n");
    return failures ? 1 : 0;
}
