// Live loop replay: stream the exported vectors through live::Analyzer as a
// capture would deliver them, and compare with the batch reference.
//
//   test_live_replay <vectors-dir>
//
// Per frame k (t = k/fps) the analyzer receives that frame's features
// (Python's polar row and flash metric, so video acquisition is bypassed
// with set_clock) and the audio samples belonging to that frame period, in
// the DeckLink-like 800/801-sample cadence, each block timestamped by its
// first sample. Every live measurement must correspond to a batch
// (audio epoch, video epoch) pair; the per-cycle deltas may differ only by
// the hand fit's sliding window (live) versus the whole recording (batch).
//
// The live fit uses the eccentric hand model, the batch reference the line
// model over the whole recording; their epochs agree because the eccentric
// phase does not depend on the window and the reference calibrated and
// measured over the same window.
//
// Frames mode drives the loop from raw pixels instead (the product path:
// clock acquisition, band measurement, per-frame feature extraction):
//
//   ffmpeg ... -pix_fmt gray -f rawvideo - |
//       test_live_replay --frames <case-dir> <W> <H> <profile.json>
//
// The picture may be scaled (e.g. the 720p reference upscaled to 1080p);
// every per-cycle delta measured after acquisition must match the batch
// reference's for the same cycle.
//
// Also checked: a dropped frame resets measurement state (spec 5.4 rule 5)
// and a mismatching profile produces no readings.

#include "valid/live.hpp"
#include "valid/profile.hpp"

#include <cstdint>
#include <cstring>
#include <iostream>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace valid;

namespace {

constexpr double kDeltaTolMs = 0.05;  // live vs batch, per cycle

struct Vectors {
    std::string name;
    int width = 0, height = 0, fps_num = 0, fps_den = 1, n_frames = 0, bins = 0;
    int fs = 0, channels = 0, lead = 0;
    std::size_t n = 0;
    std::optional<double> angle;            // the reference's line-model angle
    std::optional<double> eccentric_angle;  // recalibrated, as a profile would be
    video::ClockGeometry geom;
    video::PolarBand band;
    std::optional<double> period;
    std::vector<double> video_epochs;
    std::map<int, std::vector<double>> audio_epochs;   // batch, per channel
    std::vector<float> polar;
    std::vector<double> flash, audio;                  // audio planar [ch][n]
};

template <class T>
std::vector<T> load_bin(const fs::path& p, std::size_t count) {
    std::vector<T> v(count);
    std::ifstream in(p, std::ios::binary);
    in.read(reinterpret_cast<char*>(v.data()), static_cast<std::streamsize>(count * sizeof(T)));
    if (static_cast<std::size_t>(in.gcount()) != count * sizeof(T)) v.clear();
    return v;
}

bool load(const fs::path& dir, Vectors& v) {
    v.name = dir.filename().string();
    std::ifstream a(dir / "analysis.txt"), e(dir / "expected.txt");
    if (!a || !e) return false;
    std::string line;
    while (std::getline(a, line)) {
        std::istringstream ls(line);
        std::string tag, s;
        ls >> tag;
        if (tag == "video") { int acq; ls >> v.width >> v.height >> v.fps_num >> v.fps_den >> v.n_frames >> acq >> v.bins; }
        else if (tag == "profile") { ls >> s >> v.lead; if (s != "none") v.angle = std::stod(s); }
        else if (tag == "geometry") ls >> v.geom.center_x >> v.geom.center_y >> v.geom.ring_radius;
        else if (tag == "band") ls >> v.band.lo >> v.band.hi;
        else if (tag == "period") { ls >> s; if (s != "none") v.period = std::stod(s); }
        else if (tag == "video_epochs") { double d; while (ls >> d) v.video_epochs.push_back(d); }
    }
    int ch = 0;
    while (std::getline(e, line)) {
        std::istringstream ls(line);
        std::string tag;
        ls >> tag;
        if (tag == "case") { std::string nm; ls >> nm >> v.fs >> v.channels >> v.n; }
        else if (tag == "channel") ls >> ch;
        else if (tag == "epoch") { double d; ls >> d; v.audio_epochs[ch].push_back(d); }
    }
    v.geom.width = v.width;
    v.geom.height = v.height;
    v.polar = load_bin<float>(dir / "polar.f32", static_cast<std::size_t>(v.n_frames) * v.bins);
    v.flash = load_bin<double>(dir / "flash.f64", static_cast<std::size_t>(v.n_frames));
    v.audio = load_bin<double>(dir / "audio.f64", v.n * v.channels);
    if (v.polar.empty() || v.flash.empty() || v.audio.empty()) return false;
    // Where the reference used a profile angle, build the eccentric-model
    // profile angle from the whole recording, as profile calibration does.
    if (v.angle) {
        const double fps = static_cast<double>(v.fps_num) / v.fps_den;
        video::Polar pol;
        pol.data = v.polar;
        pol.frames = static_cast<std::size_t>(v.n_frames);
        pol.bins = v.bins;
        std::vector<double> ft;
        for (const auto& f : video::detect_flashes(v.flash)) ft.push_back(f.vertex_frame / fps);
        v.eccentric_angle = video::calibrate_event_angle(pol, fps, ft, v.period);
    }
    return true;
}

live::Config config_for(const Vectors& v) {
    live::Config cfg;
    auto& p = cfg.profile;
    p.name = v.name;
    p.verified = true;
    p.cycle_period_s = 4.004;
    p.sample_rate = v.fs;
    p.channels = v.channels;
    p.left_gate_lead_samples = v.lead;
    p.raster_width = v.width;
    p.raster_height = v.height;
    p.fps = static_cast<double>(v.fps_num) / v.fps_den;
    p.event_hand_angle_deg = v.eccentric_angle;
    auto& f = cfg.format;
    f.width = v.width; f.height = v.height; f.fps_num = v.fps_num; f.fps_den = v.fps_den;
    f.sample_rate = v.fs; f.audio_channels = v.channels;
    return cfg;
}

struct Run {
    std::vector<live::Measurement> meas;
    std::vector<live::Event> events;
    live::Snapshot snap;
};

// drop_frame: index of a frame to omit (simulates a capture drop), or -1.
Run replay(const Vectors& v, live::Config cfg, int drop_frame = -1) {
    live::Analyzer an(std::move(cfg));
    an.set_clock(v.geom, v.band);
    const double fps = static_cast<double>(v.fps_num) / v.fps_den;
    std::vector<double> block;
    Run r;
    for (int k = 0; k < v.n_frames; ++k) {
        const double t = k / fps;
        if (k != drop_frame)
            an.push_features(v.flash[k], std::span<const float>(v.polar.data() + static_cast<std::size_t>(k) * v.bins, v.bins), t);
        // This frame period's audio: samples [floor(k*fs/fps), floor((k+1)*fs/fps)).
        const auto s0 = static_cast<std::size_t>(std::floor(k * v.fs / fps));
        const auto s1 = std::min(v.n, static_cast<std::size_t>(std::floor((k + 1) * v.fs / fps)));
        if (s1 <= s0) continue;
        block.assign((s1 - s0) * v.channels, 0.0);
        for (std::size_t i = s0; i < s1; ++i)
            for (int c = 0; c < v.channels; ++c) block[(i - s0) * v.channels + c] = v.audio[c * v.n + i];
        an.push_audio(block, v.channels, static_cast<double>(s0) / v.fs);
        auto m = an.take_measurements();
        r.meas.insert(r.meas.end(), m.begin(), m.end());
    }
    an.flush();
    auto m = an.take_measurements();
    r.meas.insert(r.meas.end(), m.begin(), m.end());
    r.events = an.take_events();
    r.snap = an.snapshot();
    return r;
}

bool run_case(const fs::path& dir) {
    Vectors v;
    if (!load(dir, v)) { std::printf("  %s: cannot load vectors\n", dir.filename().string().c_str()); return false; }
    std::printf("\n=== %s ===\n", v.name.c_str());
    bool ok = true;

    // Batch pairs, by the reference's own rule.
    const double half = v.period.value_or(4.004) / 2.0;
    struct Pair { double a, delta; };
    std::map<int, std::vector<Pair>> batch;
    for (const auto& [ch, eps] : v.audio_epochs)
        for (double a : eps) {
            double best = v.video_epochs.front();
            for (double e : v.video_epochs) if (std::abs(a - e) < std::abs(a - best)) best = e;
            if (std::abs(a - best) <= half) batch[ch].push_back({a, (a - best) * 1000.0});
        }

    const Run r = replay(v, config_for(v));

    // Channels are analysed in parallel; one thread must give the same
    // measurements and events, bit for bit and in the same order.
    {
        auto one = config_for(v);
        one.analysis_threads = 1;
        const Run s = replay(v, one);
        bool same = s.meas.size() == r.meas.size() && s.events.size() == r.events.size();
        for (std::size_t i = 0; same && i < r.meas.size(); ++i)
            same = s.meas[i].channel == r.meas[i].channel && s.meas[i].delta_ms == r.meas[i].delta_ms &&
                   s.meas[i].headline_ms == r.meas[i].headline_ms && s.meas[i].audio_epoch_s == r.meas[i].audio_epoch_s;
        for (std::size_t i = 0; same && i < r.events.size(); ++i)
            same = s.events[i].text == r.events[i].text && s.events[i].t_s == r.events[i].t_s;
        std::printf("  parallel channel analysis == one thread (%zu measurements, %zu events): %s\n", r.meas.size(),
                    r.events.size(), same ? "identical" : "DIFFERENT");
        ok = ok && same;
    }
    std::printf("  %-3s %-6s %7s %9s %13s %13s\n", "ch", "leg", "matched", "unmatched", "max |d delta|", "headline ms");
    double worst = 0;
    std::size_t total_batch = 0, total_matched = 0, total_unmatched = 0;
    for (const auto& cv : r.snap.channels) {
        const auto& b = batch[cv.channel];
        int matched = 0, unmatched = 0;
        double dmax = 0;
        for (const auto& m : r.meas) {
            if (m.channel != cv.channel) continue;
            const auto it = std::find_if(b.begin(), b.end(), [&](const Pair& p) { return std::abs(p.a - m.audio_epoch_s) < 1e-3; });
            if (it == b.end()) { ++unmatched; continue; }
            ++matched;
            dmax = std::max(dmax, std::abs(m.delta_ms - it->delta));
        }
        worst = std::max(worst, dmax);
        total_batch += b.size();
        total_matched += static_cast<std::size_t>(matched);
        total_unmatched += static_cast<std::size_t>(unmatched);
        std::printf("  %-3d %-6s %4d/%-2zu %9d %10.4f us %+13.4f  %s\n", cv.channel, audio::leg_name(cv.leg), matched,
                    b.size(), unmatched, dmax * 1000.0, cv.headline_ms.value_or(NAN),
                    analysis::status_name(cv.status));
    }
    const bool pairs_ok = total_unmatched == 0 && total_matched == total_batch;
    const bool delta_ok = worst <= kDeltaTolMs;
    std::printf("  every batch cycle measured live, none extra: %s (%zu/%zu)\n", pairs_ok ? "ok" : "FAIL", total_matched, total_batch);
    std::printf("  per-cycle delta, live vs batch: max %.4f ms (limit %.2f)  %s\n", worst, kDeltaTolMs, delta_ok ? "ok" : "FAIL");
    std::printf("  period %.9f s, hand rms %.3f deg, %lld discontinuities\n", r.snap.cycle_period_s.value_or(NAN),
                r.snap.hand_fit_rms_deg.value_or(NAN), r.snap.discontinuities);
    ok = ok && pairs_ok && delta_ok && r.snap.discontinuities == 0;

    // A dropped frame mid-stream must reset and never blend across it.
    const int drop = v.n_frames / 2;
    const double t_drop = drop * static_cast<double>(v.fps_den) / v.fps_num;
    const Run d = replay(v, config_for(v), drop);
    bool straddle = false;
    for (const auto& m : d.meas)
        if (std::min(m.audio_epoch_s, m.video_epoch_s) < t_drop && std::max(m.audio_epoch_s, m.video_epoch_s) > t_drop) straddle = true;
    std::size_t after = 0;
    for (const auto& m : d.meas) if (m.audio_epoch_s > t_drop) ++after;
    const bool drop_ok = d.snap.discontinuities == 1 && !straddle;
    std::printf("  dropped frame at %.2f s: %lld reset, no pair straddles it, %zu measurements after  %s\n",
                t_drop, d.snap.discontinuities, after, drop_ok ? "ok" : "FAIL");
    ok = ok && drop_ok;

    // Acquisition from raw frames (the push_frame path): the exported
    // acquisition frames, fed twice at continuous timestamps (240 to locate
    // the clock, then the first 120 again to measure the band, which is the
    // reference's own band input), must reproduce the reference geometry.
    const fs::path acq = dir / "frames_acq.u8";
    if (fs::exists(acq)) {
        const std::size_t fsz = static_cast<std::size_t>(v.width) * v.height;
        const auto frames = load_bin<std::uint8_t>(acq, fsz * video::kAcquireFrames);
        live::Analyzer fa(config_for(v));
        const double fps = static_cast<double>(v.fps_num) / v.fps_den;
        int k = 0;
        for (int pass = 0; pass < 2; ++pass)
            for (int i = 0; i < (pass ? video::kBandFrames : video::kAcquireFrames); ++i, ++k)
                fa.push_frame({frames.data() + fsz * i, v.width, v.height, v.width}, k / fps);
        const auto s = fa.snapshot();
        bool acq_ok = s.state == live::State::Running && s.geometry;
        double dg = NAN;
        if (acq_ok) {
            dg = std::max({std::abs(s.geometry->center_x - v.geom.center_x), std::abs(s.geometry->center_y - v.geom.center_y),
                           std::abs(s.geometry->ring_radius - v.geom.ring_radius)});
            acq_ok = dg <= 1e-6 && s.band && s.band->lo == v.band.lo && s.band->hi == v.band.hi;
        }
        std::printf("  acquisition from frames: %s, geometry diff %.2e px, band %.0f-%.0f px  %s\n", live::state_name(s.state),
                    dg, s.band ? s.band->lo : NAN, s.band ? s.band->hi : NAN, acq_ok ? "ok" : "FAIL");
        ok = ok && acq_ok;
    }

    // A profile for another raster must refuse.
    auto bad = config_for(v);
    bad.format.width = 1920;
    bad.format.height = 1080;
    live::Analyzer an(bad);
    const auto s = an.snapshot();
    const bool refuse_ok = s.state == live::State::ProfileMismatch && !s.profile_problems.empty();
    std::printf("  1080p input with a 720p profile: %s (%s)  %s\n", live::state_name(s.state),
                s.profile_problems.empty() ? "-" : s.profile_problems.front().c_str(), refuse_ok ? "ok" : "FAIL");
    ok = ok && refuse_ok;

    std::printf("  -> %s\n", ok ? "PASS" : "FAIL");
    return ok;
}

std::map<int, std::vector<std::pair<double, double>>> batch_pairs(const Vectors& v) {
    const double half = v.period.value_or(4.004) / 2.0;
    std::map<int, std::vector<std::pair<double, double>>> batch;
    for (const auto& [ch, eps] : v.audio_epochs)
        for (double a : eps) {
            double best = v.video_epochs.front();
            for (double e : v.video_epochs) if (std::abs(a - e) < std::abs(a - best)) best = e;
            if (std::abs(a - best) <= half) batch[ch].push_back({a, (a - best) * 1000.0});
        }
    return batch;
}

int run_frames(const fs::path& dir, int width, int height, const fs::path& profile_path) {
    Vectors v;
    if (!load(dir, v)) { std::printf("cannot load vectors from %s\n", dir.string().c_str()); return 77; }
    live::Config cfg;
    cfg.profile = profile::load(profile_path.string());
    cfg.format.width = width;
    cfg.format.height = height;
    cfg.format.fps_num = v.fps_num;
    cfg.format.fps_den = v.fps_den;
    cfg.format.sample_rate = v.fs;
    cfg.format.audio_channels = v.channels;
    std::printf("=== %s as %s, profile %s ===\n", v.name.c_str(), cfg.format.describe().c_str(),
                profile_path.filename().string().c_str());
    live::Analyzer an(cfg);
    for (const auto& w : profile::check(cfg.profile, cfg.format).warnings) std::printf("  warning: %s\n", w.c_str());

    const double fps = static_cast<double>(v.fps_num) / v.fps_den;
    const std::size_t fsz = static_cast<std::size_t>(width) * height;
    std::vector<std::uint8_t> frame(fsz);
    std::vector<double> block;
    std::vector<live::Measurement> meas;
    int k = 0;
    for (; std::cin.read(reinterpret_cast<char*>(frame.data()), static_cast<std::streamsize>(fsz)); ++k) {
        an.push_frame({frame.data(), width, height, width}, k / fps);
        const auto s0 = static_cast<std::size_t>(std::floor(k * v.fs / fps));
        const auto s1 = std::min(v.n, static_cast<std::size_t>(std::floor((k + 1) * v.fs / fps)));
        if (s1 > s0) {
            block.assign((s1 - s0) * v.channels, 0.0);
            for (std::size_t i = s0; i < s1; ++i)
                for (int c = 0; c < v.channels; ++c) block[(i - s0) * v.channels + c] = v.audio[c * v.n + i];
            an.push_audio(block, v.channels, static_cast<double>(s0) / v.fs);
        }
        auto m = an.take_measurements();
        meas.insert(meas.end(), m.begin(), m.end());
    }
    an.flush();
    auto m = an.take_measurements();
    meas.insert(meas.end(), m.begin(), m.end());
    for (const auto& e : an.take_events()) std::printf("  %7.3f s  %s\n", e.t_s, e.text.c_str());
    const auto snap = an.snapshot();
    std::printf("  %d frames; state %s", k, live::state_name(snap.state));
    if (snap.geometry)
        std::printf("; clock (%.3f, %.3f) r %.3f px = (%.5f, %.5f) r %.5f of the picture", snap.geometry->center_x,
                    snap.geometry->center_y, snap.geometry->ring_radius, (snap.geometry->center_x + 0.5) / width,
                    (snap.geometry->center_y + 0.5) / height, snap.geometry->ring_radius / height);
    if (snap.band) std::printf("; band %.0f-%.0f px", snap.band->lo, snap.band->hi);
    std::printf("; hand rms %.3f deg\n", snap.hand_fit_rms_deg.value_or(NAN));

    const auto batch = batch_pairs(v);
    std::size_t matched = 0, unmatched = 0;
    double worst = 0, sum = 0;
    for (const auto& x : meas) {
        const auto& b = batch.at(x.channel);
        const auto it = std::find_if(b.begin(), b.end(), [&](const auto& p) { return std::abs(p.first - x.audio_epoch_s) < 1e-3; });
        if (it == b.end()) { ++unmatched; continue; }
        ++matched;
        worst = std::max(worst, std::abs(x.delta_ms - it->second));
        sum += x.delta_ms - it->second;
    }
    std::printf("  %-3s %-6s %13s\n", "ch", "leg", "headline ms");
    for (const auto& c : snap.channels)
        std::printf("  %-3d %-6s %+13.4f  %s\n", c.channel, audio::leg_name(c.leg), c.headline_ms.value_or(NAN),
                    analysis::status_name(c.status));
    const bool ok = matched > 0 && unmatched == 0 && worst <= kDeltaTolMs && snap.discontinuities == 0;
    std::printf("  %zu cycles measured (%zu not in the batch reference); per-cycle delta vs batch: mean %+.4f ms, "
                "max |diff| %.4f ms (limit %.2f)\n  -> %s\n",
                matched, unmatched, matched ? sum / matched : NAN, worst, kDeltaTolMs, ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--frames") == 0) {
        if (argc != 6) { std::printf("usage: test_live_replay --frames <case-dir> <W> <H> <profile.json>\n"); return 2; }
        return run_frames(argv[2], std::atoi(argv[3]), std::atoi(argv[4]), argv[5]);
    }
    const fs::path root = argc > 1 ? fs::path(argv[1]) : fs::path("build/vectors");
    std::vector<fs::path> cases;
    if (fs::is_directory(root))
        for (const auto& e : fs::directory_iterator(root))
            if (e.is_directory() && fs::exists(e.path() / "analysis.txt")) cases.push_back(e.path());
    if (cases.empty()) { std::printf("no vectors under %s\n", root.string().c_str()); return 77; }
    std::sort(cases.begin(), cases.end());
    bool ok = true;
    for (const auto& c : cases) ok = run_case(c) && ok;
    std::printf("\n%s\n", ok ? "ALL CASES PASS" : "FAILURES");
    return ok ? 0 : 1;
}
