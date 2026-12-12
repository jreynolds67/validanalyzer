// Step response: offset changed mid-run on the wire (no discontinuity). Spec 11.3: recovers < 25 s.
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
using namespace valid;
int main(int argc, char** argv) {
    std::string prof = std::string(getenv("PROFILES")) + "/valid8_720p5994.json";
    for (int a = 1; a < argc; ++a) {
        double step = atof(argv[a]);
        gen::GeneratorConfig gc; gc.format = gen::find_format("720p59.94");
        gen::LoopbackOptions o; o.realtime = false;
        gen::LoopbackSource src(gc, o);
        live::Config cfg; cfg.format = src.format(); cfg.profile = profile::load(prof);
        live::Analyzer an(cfg);
        long long n = 0; const long long change = 60 + 7 * 240, end = change + 12 * 240;
        double t_change = -1, t_settled = -1, t_first = -1; bool changed = false;
        std::array<double, 16> z{};
        for (;;) {
            auto u = src.next();
            if (u.kind == source::Unit::Kind::Frame) {
                an.push_frame(u.frame, u.t_s);
                if (++n == change) { src.set_offsets(step, z); }
                if (n >= end) break;
            } else if (u.kind == source::Unit::Kind::Audio) an.push_audio(u.audio, u.channels, u.t_s);
            for (auto& e : an.take_events()) if (e.text.find("ch1:") != std::string::npos || e.text.find("discontinuity") != std::string::npos) std::printf("   event %.3f %s\n", e.t_s, e.text.c_str());
            for (auto& m : an.take_measurements()) {
                if (m.channel != 1) continue;
                double truth = std::abs(m.delta_ms - step + 0.096) < std::abs(m.delta_ms + 0.096) ? step : 0.0;
                if (!changed && truth == step && step != 0) { changed = true; t_change = m.audio_epoch_s; }
                std::printf("  step %+g a=%.3f cyc %+9.4f head %+9.4f %s\n", step, m.audio_epoch_s, m.delta_ms, m.headline_ms, analysis::status_name(m.status));
                if (changed && t_settled < 0 && std::abs(m.headline_ms + 0.096 - step) < 0.1 && m.status == analysis::Status::Locked) t_settled = m.audio_epoch_s;
            }
        }
        std::printf("STEP %+g: first stepped cycle at %.3f, headline LOCKED within 0.1 ms at %.3f (%.1f s later)\n", step, t_change, t_settled, t_settled - t_change);
    }
}
