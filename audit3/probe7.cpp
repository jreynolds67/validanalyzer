// Audio stops while video keeps coming (and the reverse): what does the snapshot show?
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"
#include <cstdio>
#include <cstdlib>
#include <string>
using namespace valid;
int main(int argc, char** argv) {
    std::string prof = std::string(getenv("PROFILES")) + "/valid8_720p5994.json";
    for (int which = 0; which < 2; ++which) {
        gen::GeneratorConfig gc; gc.format = gen::find_format("720p59.94");
        gen::LoopbackOptions o; o.realtime = false;
        gen::LoopbackSource src(gc, o);
        live::Config cfg; cfg.format = src.format(); cfg.profile = profile::load(prof);
        live::Analyzer an(cfg);
        long long n = 0; const long long cut = 60 + 8 * 240;
        for (;;) {
            auto u = src.next();
            if (u.kind == source::Unit::Kind::Frame) {
                if (which == 0 || n < cut) an.push_frame(u.frame, u.t_s);
                ++n;
                if (n == cut || n == cut + 60 * 30 || n == cut + 60 * 120) {
                    auto s = an.snapshot();
                    std::printf("%s stopped; %+.0f s after: stream_time %.1f ch1 %s headline %.4f\n", which ? "video" : "audio",
                                (n - cut) / 59.94, s.stream_time_s, analysis::status_name(s.channels[0].status), s.channels[0].headline_ms.value_or(-999));
                }
                if (n > cut + 60 * 120) break;
            } else if (u.kind == source::Unit::Kind::Audio) { if (which == 1 || n < cut) an.push_audio(u.audio, u.channels, u.t_s); }
            an.take_events(); an.take_measurements();
        }
    }
}
