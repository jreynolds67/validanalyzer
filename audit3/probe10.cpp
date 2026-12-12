// A channel muted for M seconds: does it re-lock when the tone returns?
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
using namespace valid;
int main(int argc, char** argv) {
    std::string prof = std::string(getenv("PROFILES")) + "/valid8_720p5994.json";
    for (int a = 1; a < argc; ++a) {
        const double M = atof(argv[a]), T0 = 40;
        gen::GeneratorConfig gc; gc.format = gen::find_format("720p59.94");
        gen::LoopbackOptions o; o.realtime = false; gen::LoopbackSource src(gc, o);
        live::Config cfg; cfg.format = src.format(); cfg.profile = profile::load(prof);
        live::Analyzer an(cfg);
        std::vector<double> buf;
        for (;;) {
            auto u = src.next();
            if (u.kind == source::Unit::Kind::Frame) { an.push_frame(u.frame, u.t_s); if (u.t_s > T0 + M + 90) break; }
            else if (u.kind == source::Unit::Kind::Audio) {
                buf.assign(u.audio.begin(), u.audio.end());
                if (u.t_s >= T0 && u.t_s < T0 + M) for (size_t i = 2; i < buf.size(); i += 16) buf[i] = 0;
                an.push_audio(buf, u.channels, u.t_s);
            }
            for (auto& e : an.take_events()) if (e.text.rfind("ch3:", 0) == 0) std::printf("  M=%g %.2f %s\n", M, e.t_s, e.text.c_str());
            an.take_measurements();
        }
        auto s = an.snapshot(); auto& c = s.channels[2];
        std::printf("MUTE %gs: ch3 %s f0 %.3f headline %.4f (ch1 %s)\n", M, analysis::status_name(c.status), c.f0_hz.value_or(NAN), c.headline_ms.value_or(NAN), analysis::status_name(s.channels[0].status));
    }
}
