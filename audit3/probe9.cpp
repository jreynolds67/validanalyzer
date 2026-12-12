// Video noise: where does acquisition fail?
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <algorithm>
using namespace valid;
int main(int argc, char** argv) {
    double sigma = atof(argv[1]); int cycles = atoi(argv[2]);
    std::string prof = std::string(getenv("PROFILES")) + "/valid8_720p5994.json";
    gen::GeneratorConfig gc; gc.format = gen::find_format("720p59.94");
    gen::LoopbackOptions o; o.realtime = false; gen::LoopbackSource src(gc, o);
    live::Config cfg; cfg.format = src.format(); cfg.profile = profile::load(prof);
    live::Analyzer an(cfg);
    std::mt19937 rng(1); std::normal_distribution<float> nd(0, sigma);
    std::vector<uint8_t> buf;
    long long n = 0;
    for (;;) {
        auto u = src.next();
        if (u.kind == source::Unit::Kind::Frame) {
            buf.assign(u.frame.data, u.frame.data + size_t(u.frame.width) * u.frame.height);
            if (n >= 600) for (auto& v : buf) v = (uint8_t)std::clamp(int(std::lround(v + nd(rng))), 0, 255);
            video::Frame f = u.frame; f.data = buf.data(); f.stride = f.width; f.cb = f.cr = nullptr;
            an.push_frame(f, u.t_s); if (++n > 60 + cycles * 240) break;
        } else if (u.kind == source::Unit::Kind::Audio) an.push_audio(u.audio, u.channels, u.t_s);
        for (auto& e : an.take_events()) if (e.text.rfind("ch", 0) != 0) std::printf("%.2f %s\n", e.t_s, e.text.c_str());
        an.take_measurements();
    }
    auto s = an.snapshot();
    std::printf("sigma %g: state %s method %s rms %.3f ch1 %s %.4f\n", sigma, live::state_name(s.state), s.video_method.c_str(), s.hand_fit_rms_deg.value_or(NAN), analysis::status_name(s.channels[0].status), s.channels[0].headline_ms.value_or(NAN));
}
