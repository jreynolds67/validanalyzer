// Time going backwards after a discontinuity (e.g. a card's streams restarted).
#include "valid/gen/loopback.hpp"
#include "valid/live.hpp"
#include "valid/profile.hpp"
#include <cstdio>
#include <cstdlib>
#include <string>
using namespace valid;
int main(int argc, char** argv) {
    double T1 = atof(argv[1]), T2 = atof(argv[2]);
    std::string prof = std::string(getenv("PROFILES")) + "/valid8_720p5994.json";
    gen::GeneratorConfig gc; gc.format = gen::find_format("720p59.94");
    live::Config cfg; live::Analyzer* an = nullptr;
    for (int pass = 0; pass < 2; ++pass) {
        gen::LoopbackOptions o; o.realtime = false;
        gen::LoopbackSource src(gc, o);
        if (!an) { cfg.format = src.format(); cfg.profile = profile::load(prof); an = new live::Analyzer(cfg); }
        double T = pass ? T2 : T1;
        if (pass) an->discontinuity("streams restarted", T);
        long long n = 0, meas = 0;
        for (;;) {
            auto u = src.next();
            if (u.kind == source::Unit::Kind::Frame) { an->push_frame(u.frame, u.t_s + T); if (++n > 60 + 8 * 240) break; }
            else if (u.kind == source::Unit::Kind::Audio) an->push_audio(u.audio, u.channels, u.t_s + T);
            an->take_events();
            meas += an->take_measurements().size();
        }
        auto s = an->snapshot();
        std::printf("pass %d T=%g measurements %lld ch1 status %s headline %.4f stream_time %.3f\n", pass, T, meas,
                    analysis::status_name(s.channels[0].status), s.channels[0].headline_ms.value_or(-999), s.stream_time_s);
    }
}
