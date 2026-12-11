// Audit 3 probe: generator ground truth -> live::Analyzer.
// probe sweep <fmt> <cycles> <T0> <noise_dbfs|none> <offset_ms>...   (global offsets)
// probe chan  <fmt> <cycles> <T0> <noise> <ch_offset_ms>...          (per-channel offsets ch k = k*step)
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>
#include <map>
#include <deque>
#include <cstring>
#include <algorithm>
using namespace valid;

struct ChStat { std::vector<double> cyc; double head = NAN; std::string st; std::optional<double> coh; std::optional<bool> inv; };

static std::vector<ChStat> run(const gen::GeneratorConfig& gc, const std::string& prof, int cycles, double T0, double noise_db,
                               long long* disc, std::vector<double>* cyc_all_times = nullptr) {
    gen::LoopbackOptions o; o.realtime = false;
    gen::LoopbackSource src(gc, o);
    live::Config cfg; cfg.format = src.format(); cfg.profile = profile::load(prof);
    live::Analyzer an(cfg);
    const double fps = src.format().fps();
    const long long frames = 60 + (long long)std::llround(cycles * 4.004 * fps);
    std::mt19937_64 rng(7);
    std::normal_distribution<double> nd(0.0, noise_db > -200 ? std::pow(10.0, noise_db / 20.0) : 0.0);
    std::vector<double> buf;
    const double again = getenv("AGAIN_DB") ? std::pow(10.0, atof(getenv("AGAIN_DB"))/20.0) : 1.0;
    const double gamma = getenv("GAMMA") ? atof(getenv("GAMMA")) : 1.0, contrast = getenv("CONTRAST") ? atof(getenv("CONTRAST")) : 1.0,
                 lift = getenv("LIFT") ? atof(getenv("LIFT")) : 0.0, vnoise = getenv("VNOISE") ? atof(getenv("VNOISE")) : 0.0;
    const int vdelay = getenv("VDELAY") ? atoi(getenv("VDELAY")) : 0;
    const bool lut_on = gamma != 1.0 || contrast != 1.0 || lift != 0.0;
    double lut[256];
    for (int i = 0; i < 256; ++i) { double x = i / 255.0; x = std::pow(x, gamma); x = 0.5 + (x - 0.5) * contrast; x = lift + (1 - lift) * x; lut[i] = 255.0 * x; }
    std::normal_distribution<double> vn(0.0, vnoise > 0 ? vnoise : 1.0);
    std::vector<uint8_t> proc; video::Frame pf; std::deque<std::vector<uint8_t>> hist;
    std::vector<ChStat> st(16);
    long long n = 0;
    for (;;) {
        auto u = src.next();
        if (u.kind == source::Unit::Kind::End) break;
        if (u.kind == source::Unit::Kind::Frame) {
            const video::Frame* fp = &u.frame;
            if (lut_on || vnoise > 0) {
                proc.resize(size_t(u.frame.width) * u.frame.height);
                for (int y = 0; y < u.frame.height; ++y) for (int x = 0; x < u.frame.width; ++x) {
                    double v = lut[u.frame.data[size_t(y) * u.frame.stride + x]];
                    if (vnoise > 0) v += vn(rng);
                    proc[size_t(y) * u.frame.width + x] = (uint8_t)std::clamp(std::lround(v), 0L, 255L);
                }
                pf = u.frame; pf.data = proc.data(); pf.stride = u.frame.width; pf.cb = pf.cr = nullptr; fp = &pf;
            }
            if (vdelay > 0) {  // video late by vdelay frames: frame k shown at t_{k+d}
                hist.push_back(std::vector<uint8_t>());
                auto& h = hist.back(); h.resize(size_t(fp->width) * fp->height);
                for (int y = 0; y < fp->height; ++y) std::memcpy(h.data() + size_t(y) * fp->width, fp->data + size_t(y) * fp->stride, fp->width);
                if ((int)hist.size() > vdelay) {
                    video::Frame df = *fp; df.data = hist.front().data(); df.stride = fp->width; df.cb = df.cr = nullptr;
                    an.push_frame(df, u.t_s + T0);
                    hist.pop_front();
                }
            } else an.push_frame(*fp, u.t_s + T0);
            if (++n >= frames) break; }
        else if (u.kind == source::Unit::Kind::Audio) {
            if (noise_db > -200 || again != 1.0) { buf.assign(u.audio.begin(), u.audio.end()); for (auto& v : buf) v = v * again + nd(rng);
                an.push_audio(buf, u.channels, u.t_s + T0); }
            else an.push_audio(u.audio, u.channels, u.t_s + T0);
        }
        an.take_events();
        for (auto& m : an.take_measurements())
            if (m.status == analysis::Status::Locked) st[m.channel - 1].cyc.push_back(m.delta_ms);
    }
    an.flush();
    for (auto& m : an.take_measurements()) if (m.status == analysis::Status::Locked) st[m.channel - 1].cyc.push_back(m.delta_ms);
    auto s = an.snapshot();
    for (auto& c : s.channels) { auto& x = st[c.channel - 1]; x.head = c.headline_ms.value_or(NAN); x.st = analysis::status_name(c.status);
        x.coh = c.coherence_samples; x.inv = c.inverted; }
    if (disc) *disc = s.discontinuities;
    return st;
}

int main(int argc, char** argv) {
    if (argc < 7) return 2;
    std::string mode = argv[1], fmt = argv[2];
    int cycles = atoi(argv[3]); double T0 = atof(argv[4]);
    double noise = std::string(argv[5]) == "none" ? -999 : atof(argv[5]);
    std::string prof = std::string(getenv("PROFILES")) + (fmt == "720p59.94" ? "/valid8_720p5994.json" : "/valid8_1080p5994.json");
    for (int a = 6; a < argc; ++a) {
        double off = atof(argv[a]);
        gen::GeneratorConfig gc; gc.format = gen::find_format(fmt);
        if (getenv("TONE")) gc.audio.tone_dbfs = atof(getenv("TONE"));
        if (getenv("DITHER")) gc.audio.dither = true;
        std::array<double,16> want{};
        if (mode == "sweep") { gc.audio.global_offset_ms = off; want.fill(off); }
        else { for (int k = 0; k < 16; ++k) { gc.audio.channel_offset_ms[k] = k * off; want[k] = k * off; } }
        if (getenv("INVERT")) for (int k = 0; k < 16; k += 3) gc.audio.invert[k] = true;
        long long disc = 0;
        auto st = run(gc, prof, cycles, T0, noise, &disc);
        for (int k = 0; k < 16; ++k) {
            auto& c = st[k];
            double mean = 0, sd = 0, mx = 0; for (double d : c.cyc) mean += d; if (!c.cyc.empty()) mean /= c.cyc.size();
            for (double d : c.cyc) { sd += (d-mean)*(d-mean); mx = std::max(mx, std::abs(d - want[k])); }
            sd = c.cyc.size() > 1 ? std::sqrt(sd/(c.cyc.size()-1)) : NAN;
            std::printf("%s %s T0=%g noise=%g off=%g ch=%d want=%.4f n=%zu cyc_mean_err=%+.4f cyc_sd=%.4f cyc_maxabs_err=%.4f head_err=%+.4f st=%s coh=%s inv=%s disc=%lld\n",
                mode.c_str(), fmt.c_str(), T0, noise, off, k+1, want[k], c.cyc.size(), mean - want[k], sd, mx, c.head - want[k], c.st.c_str(),
                c.coh ? std::to_string(*c.coh).c_str() : "-", c.inv ? (*c.inv ? "Y" : "N") : "-", disc);
        }
        std::fflush(stdout);
    }
}
