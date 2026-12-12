// Multi-hour analyzer soak at accelerated speed: cached per-frame features + generated audio.
//   probe8 <hours> <stress 0|1> <noise_dbfs|none>
#include "valid/gen/generator.hpp"
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"
#include "valid/video.hpp"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <random>
#include <string>
#include <vector>
#include <optional>
using namespace valid;
static long rss_kb() { std::ifstream f("/proc/self/status"); std::string k; long v; while (f >> k) { if (k == "VmRSS:") { f >> v; return v; } } return -1; }
int main(int argc, char** argv) {
    const double hours = atof(argv[1]); const bool stress = atoi(argv[2]);
    const double noise = std::string(argv[3]) == "none" ? -999 : atof(argv[3]);
    std::string prof = std::string(getenv("PROFILES")) + "/valid8_720p5994.json";
    gen::GeneratorConfig gc; gc.format = gen::find_format("720p59.94");
    gen::Generator g(gc);
    const int S = g.frames_per_sequence();
    video::ClockGeometry geom; video::PolarBand band;
    std::vector<double> flash(S); std::vector<std::vector<float>> polar(S, std::vector<float>(video::kAngularBins));
    {
        gen::LoopbackOptions o; o.realtime = false; gen::LoopbackSource src(gc, o);
        live::Config cfg; cfg.format = src.format(); cfg.profile = profile::load(prof);
        live::Analyzer an(cfg);
        std::optional<video::FeatureExtractor> fx;
        for (int n = 0; n < 600 + S;) {
            auto u = src.next();
            if (u.kind != source::Unit::Kind::Frame) continue;
            if (n < 600) an.push_frame(u.frame, u.t_s);
            if (n == 599) { auto s = an.snapshot(); geom = *s.geometry; band = *s.band; fx.emplace(geom, band); }
            if (n >= 600) { const int ph = g.ring_phase_of(n); flash[ph] = fx->extract(u.frame, polar[ph]); }
            ++n;
        }
    }
    std::fprintf(stderr, "cached %d frames\n", S);
    // 3) soak
    live::Config cfg; cfg.format.width = 1280; cfg.format.height = 720; cfg.format.fps_num = 60000; cfg.format.fps_den = 1001;
    cfg.format.sample_rate = 48000; cfg.format.audio_channels = 16; cfg.format.progressive = true; cfg.profile = profile::load(prof);
    live::Analyzer an(cfg);
    an.set_clock(geom, band);
    const double fps = 60000.0 / 1001.0;
    const long long frames = (long long)(hours * 3600 * fps);
    std::vector<int32_t> s32; std::vector<double> au;
    std::mt19937_64 rng(3); std::normal_distribution<double> nd(0, noise > -200 ? std::pow(10, noise / 20) : 0);
    long long meas = 0, events = 0, disc_events = 0; double worst_pass = 0;
    double hmin = 1e9, hmax = -1e9; size_t maxbuf = 0;
    auto wall0 = std::chrono::steady_clock::now();
    double next_report = 0;
    std::vector<double> head_log;
    for (long long k = 0; k < frames; ++k) {
        const double t = k / fps;
        const int ph = g.ring_phase_of(k);
        // stress: a discontinuity every 37 min; channels 3-4 muted 20 s every 11 min; ch 9 impulsive clicks for 60 s every 23 min
        if (stress && k > 0 && k % (long long)(37 * 60 * fps) == 0) an.discontinuity("probe discontinuity", t);
        an.push_features(flash[ph], polar[ph], t);
        const long long s0 = g.samples_before_frame(k), s1 = g.samples_before_frame(k + 1);
        s32.resize(size_t(s1 - s0) * 16); au.resize(s32.size());
        g.audio_s32(s0, s1 - s0, s32.data());
        const double tm = std::fmod(t, 660.0), ti = std::fmod(t, 1380.0);
        for (size_t i = 0; i < au.size(); ++i) {
            double v = s32[i] / 2147483648.0;
            const int ch = int(i % 16);
            if (stress && (ch == 2 || ch == 3) && tm > 600) v = 0;
            if (stress && ch == 8 && ti > 1300) v = ((s0 + i / 16) % 4800 == 0) ? 0.5 : 0.0;
            if (noise > -200) v += nd(rng);
            au[i] = v;
        }
        auto p0 = std::chrono::steady_clock::now();
        an.push_audio(au, 16, double(s0) / 48000.0);
        double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - p0).count();
        worst_pass = std::max(worst_pass, dt);
        for (auto& e : an.take_events()) { ++events; if (e.text.rfind("discontinuity", 0) == 0) ++disc_events; }
        for (auto& m : an.take_measurements()) { ++meas; if (m.status == analysis::Status::Locked && m.channel != 9 && m.channel != 3 && m.channel != 4) { hmin = std::min(hmin, m.headline_ms); hmax = std::max(hmax, m.headline_ms); } }
        for (int c = 1; c <= 16; ++c) maxbuf = std::max(maxbuf, an.buffered_samples(c));
        if (t >= next_report) {
            auto s = an.snapshot();
            int locked = 0; for (auto& c : s.channels) locked += c.status == analysis::Status::Locked;
            std::printf("stream_h %.2f wall_s %.0f rss_mb %.0f meas %lld events %lld disc %lld locked %d head[min,max] %+.4f %+.4f worst_push_ms %.1f maxbuf_s %.1f ch1 %s %+.4f\n",
                        t / 3600, std::chrono::duration<double>(std::chrono::steady_clock::now() - wall0).count(), rss_kb() / 1024.0,
                        meas, events, disc_events, locked, hmin, hmax, worst_pass * 1e3, maxbuf / 48000.0,
                        analysis::status_name(s.channels[0].status), s.channels[0].headline_ms.value_or(NAN));
            std::fflush(stdout);
            hmin = 1e9; hmax = -1e9; worst_pass = 0; maxbuf = 0;
            next_report += hours > 4 ? 1800 : hours < 0.5 ? 60 : 600;
        }
    }
}
