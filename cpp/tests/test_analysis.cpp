// Acceptance test: C++ video decoder and full analysis against the frozen
// Python reference (vectors from python_deprecated/tests/export_vectors.py, spec 5.2c).
//
//   test_analysis <vectors-dir>
//
// Stage A, from the first 240 raw frames: clock acquisition (geometry,
// polar band) and per-frame features (polar samples, flash metric).
// Stage B, from Python's per-frame features for the whole source plus the
// audio: flash vertices, cycle period, event angle, hand fit, video epochs
// and every channel's offset. Splitting it this way checks every stage
// without storing gigabytes of video.
//
// Pass: geometry within 1e-6 px, band identical, polar identical, flash
// metric within 1e-5 relative (the reference sums pixels in float32),
// video epochs within 1 us, every channel offset within 0.001 ms with the
// same status and event count. Exits 77 if vectors are absent.

#include "valid/analysis.hpp"
#include "valid/video.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace valid;

namespace {

struct Expected {
    int width = 0, height = 0, fps_num = 0, fps_den = 1, n_frames = 0, acq_frames = 0, bins = 0;
    std::optional<double> profile_angle;
    int left_lead = 0;
    double cx = 0, cy = 0, r = 0, band_lo = 0, band_hi = 0;
    std::vector<double> flash_vertices, video_epochs;
    std::optional<double> period;
    double event_angle = 0;
    std::string event_angle_source;
    double hand_rate = 0, hand_rms = 0;
    struct Ch { std::optional<double> offset; std::string status; int n_events = 0; };
    std::map<int, Ch> channels;
};

std::vector<double> rest_doubles(std::istringstream& ls) {
    std::vector<double> v;
    double d;
    while (ls >> d) v.push_back(d);
    return v;
}

bool load_expected(const fs::path& file, Expected& e) {
    std::ifstream in(file);
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        std::istringstream ls(line);
        std::string tag, a, b;
        ls >> tag;
        if (tag == "video") ls >> e.width >> e.height >> e.fps_num >> e.fps_den >> e.n_frames >> e.acq_frames >> e.bins;
        else if (tag == "profile") { ls >> a >> e.left_lead; if (a != "none") e.profile_angle = std::stod(a); }
        else if (tag == "geometry") ls >> e.cx >> e.cy >> e.r;
        else if (tag == "band") ls >> e.band_lo >> e.band_hi;
        else if (tag == "flash_vertices") e.flash_vertices = rest_doubles(ls);
        else if (tag == "period") { ls >> a; if (a != "none") e.period = std::stod(a); }
        else if (tag == "event_angle") ls >> e.event_angle >> e.event_angle_source;
        else if (tag == "hand") ls >> e.hand_rate >> e.hand_rms;
        else if (tag == "video_epochs") e.video_epochs = rest_doubles(ls);
        else if (tag == "offset") {
            int ch;
            Expected::Ch c;
            ls >> ch >> a >> c.status >> c.n_events;
            if (a != "none") c.offset = std::stod(a);
            e.channels[ch] = c;
        }
    }
    return e.width > 0;
}

template <class T>
std::vector<T> load_binary(const fs::path& file, std::size_t count) {
    std::vector<T> v(count);
    std::ifstream in(file, std::ios::binary);
    in.read(reinterpret_cast<char*>(v.data()), static_cast<std::streamsize>(count * sizeof(T)));
    if (static_cast<std::size_t>(in.gcount()) != count * sizeof(T)) v.clear();
    return v;
}

// Reads n_channels/n from expected.txt's "case" line.
bool load_audio_shape(const fs::path& dir, int& fs_out, int& channels, std::size_t& n) {
    std::ifstream in(dir / "expected.txt");
    std::string tag, name;
    int lead;
    in >> tag >> name >> fs_out >> channels >> n >> lead;
    return tag == "case";
}

const char* mark(bool ok) { return ok ? "ok" : "FAIL"; }

bool run_case(const fs::path& dir) {
    Expected e;
    if (!load_expected(dir / "analysis.txt", e)) return false;
    std::cout << "\n=== " << dir.filename().string() << " (" << e.width << "x" << e.height << ", "
              << e.n_frames << " frames) ===\n";
    bool ok = true;
    const double fps = static_cast<double>(e.fps_num) / e.fps_den;

    // ---- Stage A: acquisition and features from raw frames ----
    const std::size_t frame_bytes = static_cast<std::size_t>(e.width) * e.height;
    const auto raw = load_binary<std::uint8_t>(dir / "frames_acq.u8", frame_bytes * e.acq_frames);
    const auto py_polar = load_binary<float>(dir / "polar.f32", static_cast<std::size_t>(e.n_frames) * e.bins);
    const auto py_flash = load_binary<double>(dir / "flash.f64", static_cast<std::size_t>(e.n_frames));
    if (raw.empty() || py_polar.empty() || py_flash.empty()) {
        std::cout << "  missing frames_acq.u8 / polar.f32 / flash.f64\n";
        return false;
    }
    std::vector<video::Frame> frames(e.acq_frames);
    for (int i = 0; i < e.acq_frames; ++i)
        frames[i] = {raw.data() + i * frame_bytes, e.width, e.height, e.width};

    const auto activity = video::motion_activity(frames);
    const auto geom = video::locate_clock(activity, e.width, e.height);
    const double dgeom = std::max({std::abs(geom.center_x - e.cx), std::abs(geom.center_y - e.cy),
                                   std::abs(geom.ring_radius - e.r)});
    const bool geom_ok = dgeom <= 1e-6;
    std::printf("  A geometry  cx %.6f cy %.6f r %.6f   max diff %.2e px  %s\n",
                geom.center_x, geom.center_y, geom.ring_radius, dgeom, mark(geom_ok));

    const auto band = video::measure_polar_band(
        std::span<const video::Frame>(frames).first(std::min<std::size_t>(frames.size(), video::kBandFrames)), geom);
    const bool band_ok = band.lo == e.band_lo && band.hi == e.band_hi;
    std::printf("  A band      %.0f-%.0f (reference %.0f-%.0f)  %s\n", band.lo, band.hi, e.band_lo, e.band_hi, mark(band_ok));

    // Features with the reference's own geometry and band, so a geometry
    // difference cannot hide or masquerade as a feature difference.
    const video::FeatureExtractor fx({e.cx, e.cy, e.r, e.width, e.height}, {e.band_lo, e.band_hi});
    std::vector<float> row(video::kAngularBins);
    double dpolar = 0, dflash = 0;
    for (int i = 0; i < e.acq_frames; ++i) {
        const double fl = fx.extract(frames[i], row);
        for (int b = 0; b < e.bins; ++b)
            dpolar = std::max(dpolar, static_cast<double>(std::abs(row[b] - py_polar[static_cast<std::size_t>(i) * e.bins + b])));
        dflash = std::max(dflash, std::abs(fl - py_flash[i]) / std::abs(py_flash[i]));
    }
    const bool feat_ok = dpolar == 0.0 && dflash <= 1e-5;
    std::printf("  A features  %d frames: polar max diff %.3g, flash max rel diff %.2e  %s\n",
                e.acq_frames, dpolar, dflash, mark(feat_ok));
    ok = ok && geom_ok && band_ok && feat_ok;

    // ---- Stage B: timing from the reference's features + audio ----
    int afs = 0, nch = 0;
    std::size_t n = 0;
    if (!load_audio_shape(dir, afs, nch, n)) return false;
    const auto audio = load_binary<double>(dir / "audio.f64", n * nch);
    analysis::Features feats;
    feats.sample_rate = afs;
    feats.fps = fps;
    for (int c = 0; c < nch; ++c) feats.samples.emplace_back(audio.begin() + c * n, audio.begin() + (c + 1) * n);
    feats.polar.data = py_polar;
    feats.polar.frames = static_cast<std::size_t>(e.n_frames);
    feats.polar.bins = e.bins;
    feats.flash_metric = py_flash;

    // Line model: the port is checked against the reference's own model.
    analysis::Profile prof{e.profile_angle, e.left_lead, video::HandModel::Line};
    const auto res = analysis::analyze(feats, prof);

    double dv = 0;
    bool fl_ok = res.flashes.size() == e.flash_vertices.size();
    for (std::size_t i = 0; fl_ok && i < res.flashes.size(); ++i) dv = std::max(dv, std::abs(res.flashes[i].vertex_frame - e.flash_vertices[i]));
    fl_ok = fl_ok && dv <= 1e-9;
    std::printf("  B flashes   %zu vertices, max diff %.2e frames  %s\n", res.flashes.size(), dv, mark(fl_ok));

    const bool per_ok = res.cycle_period_s.has_value() == e.period.has_value() &&
                        (!e.period || std::abs(*res.cycle_period_s - *e.period) <= 1e-12);
    std::printf("  B period    %.12f s  %s\n", res.cycle_period_s.value_or(NAN), mark(per_ok));

    const double dang = std::abs(res.event_angle_deg.value_or(NAN) - e.event_angle);
    const bool ang_ok = dang <= 1e-9;
    std::printf("  B event     %.9f deg (%s), diff %.2e  %s\n", res.event_angle_deg.value_or(NAN),
                res.event_angle_source.c_str(), dang, mark(ang_ok));

    const bool hand_ok = std::abs(res.hand_rate_deg_per_frame - e.hand_rate) <= 1e-12 &&
                         std::abs(res.hand_fit_rms_deg - e.hand_rms) <= 1e-9;
    std::printf("  B hand fit  rate %.13f deg/frame, rms %.6f deg  %s\n", res.hand_rate_deg_per_frame,
                res.hand_fit_rms_deg, mark(hand_ok));

    double dve = 0;
    bool ve_ok = res.video_epochs_s.size() == e.video_epochs.size();
    for (std::size_t i = 0; ve_ok && i < e.video_epochs.size(); ++i) dve = std::max(dve, std::abs(res.video_epochs_s[i] - e.video_epochs[i]));
    ve_ok = ve_ok && dve <= 1e-6;
    std::printf("  B v-epochs  %zu, max diff %.4f us  %s\n", res.video_epochs_s.size(), dve * 1e6, mark(ve_ok));
    ok = ok && fl_ok && per_ok && ang_ok && hand_ok && ve_ok;

    double doff = 0;
    bool ch_ok = res.channels.size() == e.channels.size();
    for (const auto& c : res.channels) {
        const auto it = e.channels.find(c.channel);
        if (it == e.channels.end()) { ch_ok = false; continue; }
        const auto& x = it->second;
        bool this_ok = x.status == analysis::status_name(c.status) &&
                       static_cast<int>(c.deltas_ms.size()) == x.n_events &&
                       c.offset_ms.has_value() == x.offset.has_value();
        if (this_ok && c.offset_ms) {
            const double d = std::abs(*c.offset_ms - *x.offset);
            doff = std::max(doff, d);
            this_ok = d <= 1e-3;
        }
        if (!this_ok)
            std::printf("    ch%-2d got %s %s n=%zu, expected %s %s n=%d\n", c.channel,
                        c.offset_ms ? std::to_string(*c.offset_ms).c_str() : "none", analysis::status_name(c.status),
                        c.deltas_ms.size(), x.offset ? std::to_string(*x.offset).c_str() : "none",
                        x.status.c_str(), x.n_events);
        ch_ok = ch_ok && this_ok;
    }
    std::printf("  B offsets   %zu channels, max diff %.6f us  %s\n", res.channels.size(), doff * 1000.0, mark(ch_ok));
    std::printf("  readings ms:");
    for (const auto& c : res.channels) std::printf(" %+.4f", c.offset_ms.value_or(NAN));
    std::printf("\n");
    ok = ok && ch_ok;
    std::printf("  -> %s\n", ok ? "PASS" : "FAIL");
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    const fs::path root = argc > 1 ? fs::path(argv[1]) : fs::path("build/vectors");
    std::vector<fs::path> cases;
    if (fs::is_directory(root))
        for (const auto& entry : fs::directory_iterator(root))
            if (entry.is_directory() && fs::exists(entry.path() / "analysis.txt")) cases.push_back(entry.path());
    if (cases.empty()) {
        std::cout << "no analysis vectors under " << root.string()
                  << " -- run: .venv/bin/python python_deprecated/tests/export_vectors.py\n";
        return 77;
    }
    std::sort(cases.begin(), cases.end());
    bool ok = true;
    for (const auto& c : cases) ok = run_case(c) && ok;
    std::cout << "\n" << (ok ? "ALL CASES PASS" : "FAILURES") << "\n";
    return ok ? 0 : 1;
}
