// Split the loopback bias into audio and video parts, and test time going backwards.
#include "valid/gen/loopback.hpp"
#include "valid/gen/generator.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
using namespace valid;
int main(int argc, char** argv) {
    std::string fmt = argv[1];
    std::string prof = std::string(getenv("PROFILES")) + (fmt == "720p59.94" ? "/valid8_720p5994.json" : "/valid8_1080p5994.json");
    gen::GeneratorConfig gc; gc.format = gen::find_format(fmt);
    gen::Generator g(gc);
    const double fps = gc.format.fps_num / double(gc.format.fps_den);
    const double ea = g.epoch_sample() / 48000.0, ev = gc.lead_in_frames / fps;
    const double per = gc.format.samples_per_cycle(48000) / 48000.0;
    std::printf("truth audio epoch %.6f video epoch %.6f period %.6f\n", ea, ev, per);
    gen::LoopbackOptions o; o.realtime = false;
    gen::LoopbackSource src(gc, o);
    live::Config cfg; cfg.format = src.format(); cfg.profile = profile::load(prof);
    live::Analyzer an(cfg);
    long long n = 0;
    for (;;) {
        auto u = src.next();
        if (u.kind == source::Unit::Kind::Frame) { an.push_frame(u.frame, u.t_s); if (++n > 60 + 8 * 240 * (fps > 59 ? 1 : 1)) break; }
        else if (u.kind == source::Unit::Kind::Audio) an.push_audio(u.audio, u.channels, u.t_s);
        an.take_events();
        for (auto& m : an.take_measurements()) if (m.channel <= 2) {
            double ka = std::round((m.audio_epoch_s - ea) / per), kv = std::round((m.video_epoch_s - ev) / per);
            std::printf("ch%d audio_err_ms %+.4f video_err_ms %+.4f delta %+.4f\n", m.channel,
                        (m.audio_epoch_s - ea - ka * per) * 1e3, (m.video_epoch_s - ev - kv * per) * 1e3, m.delta_ms);
        }
    }
    auto s = an.snapshot();
    std::printf("event_angle %.4f src %s hand_rms %.4f\n", s.event_angle_deg.value_or(NAN), s.event_angle_source.c_str(), s.hand_fit_rms_deg.value_or(NAN));
}
