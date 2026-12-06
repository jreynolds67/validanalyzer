// valid_replay: run a recording through the live measurement loop.
//
//   valid_replay <media-file> <profile.json> [--audio <file>] [--allow-mismatch] [--log]
//
// --audio takes the audio from another file (e.g. a recording whose own audio
// was downmixed); both must start at the same instant.
//
// Decodes with ffmpeg (on PATH) exactly as filemode does: full-range 8-bit
// luma on the coded raster (clean-aperture crop undone), audio as f64.
// Frames are timestamped k/fps and audio blocks by sample index, as the
// capture layer will timestamp them from the card. Bench tool: a file has
// no hardware clock, so readings carry the file's own A/V alignment.
//
// Prints the analyzer's events, every per-cycle measurement (--log), and the
// final snapshot per channel.

#include "valid/live.hpp"
#include "valid/profile.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#define popen _popen
#define pclose _pclose
#endif

using namespace valid;

namespace {

std::string run(const std::string& cmd) {
    std::string out;
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) return out;
    char buf[512];
    while (std::fgets(buf, sizeof buf, p)) out += buf;
    pclose(p);
    return out;
}

std::string quote(const std::string& s) {
    std::string q = "'";
    for (char c : s) { if (c == '\'') q += "'\\''"; else q += c; }
    return q + "'";
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: valid_replay <media-file> <profile.json> [--audio <file>] [--allow-mismatch] [--log]\n");
        return 2;
    }
    const std::string media = argv[1], prof = argv[2];
    std::string audio_src = media;
    bool allow = false, log = false;
    for (int i = 3; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--audio") && i + 1 < argc) audio_src = argv[++i];
        else if (!std::strcmp(argv[i], "--allow-mismatch")) allow = true;
        else if (!std::strcmp(argv[i], "--log")) log = true;
    }

    // Probe: coded raster, rate, scan, audio layout (key=value lines).
    auto probe = [&](const char* sel, const char* entries) {
        return run(std::string("ffprobe -v error -select_streams ") + sel + " -show_entries stream=" + entries +
                   " -of default=nw=1 " + quote(sel[0] == 'a' ? audio_src : media));
    };
    auto value = [](const std::string& text, const std::string& key) {
        const auto at = text.find(key + "=");
        if (at == std::string::npos) return std::string();
        const auto from = at + key.size() + 1;
        return text.substr(from, text.find('\n', from) - from);
    };
    // Audio may be one multichannel track or several (e.g. 16 mono tracks);
    // tracks are concatenated in order into one channel list, as a 2110-30
    // flow delivers them.
    int n_tracks = 0, total_channels = 0;
    {
        const std::string t = run("ffprobe -v error -select_streams a -show_entries stream=channels -of csv=p=0 " +
                                  quote(audio_src));
        std::size_t pos = 0;
        while (pos < t.size()) {
            const auto eol = t.find('\n', pos);
            const std::string line = t.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
            int c = 0;
            if (std::sscanf(line.c_str(), "%d", &c) == 1 && c > 0) { ++n_tracks; total_channels += c; }
            if (eol == std::string::npos) break;
            pos = eol + 1;
        }
    }
    const std::string v = probe("v:0", "width,height,r_frame_rate,field_order");
    const std::string a = probe("a:0", "sample_rate,channels");
    profile::InputFormat fmt;
    const std::string field = value(v, "field_order");
    if (std::sscanf(value(v, "width").c_str(), "%d", &fmt.width) != 1 ||
        std::sscanf(value(v, "height").c_str(), "%d", &fmt.height) != 1 ||
        std::sscanf(value(v, "r_frame_rate").c_str(), "%d/%d", &fmt.fps_num, &fmt.fps_den) != 2 ||
        std::sscanf(value(a, "sample_rate").c_str(), "%d", &fmt.sample_rate) != 1 ||
        n_tracks == 0) {
        std::fprintf(stderr, "ffprobe could not read %s\n", media.c_str());
        return 1;
    }
    fmt.audio_channels = total_channels;
    fmt.progressive = field.empty() || field == "progressive" || field == "unknown";

    live::Config cfg;
    cfg.profile = profile::load(prof);
    cfg.format = fmt;
    cfg.allow_profile_mismatch = allow;
    std::printf("input   %s\nprofile %s\n", fmt.describe().c_str(), cfg.profile.name.c_str());
    if (audio_src != media) std::printf("audio   from %s\n", audio_src.c_str());
    if (n_tracks > 1) std::printf("audio   %d tracks merged in order into %d channels\n", n_tracks, total_channels);
    const auto chk = profile::check(cfg.profile, fmt);
    for (const auto& p : chk.problems) std::printf("  MISMATCH %s\n", p.c_str());
    for (const auto& w : chk.warnings) std::printf("  warning  %s\n", w.c_str());
    if (!chk.ok && !allow) { std::printf("refused (use --allow-mismatch for bench work)\n"); return 3; }

    // Audio first, whole file (a recording is small); then stream video.
    const int ch = fmt.audio_channels;
    std::vector<double> audio;
    {
        std::string map = " -map 0:a:0";
        if (n_tracks > 1) {
            std::string g;
            for (int i = 0; i < n_tracks; ++i) g += "[0:a:" + std::to_string(i) + "]";
            map = " -filter_complex " + quote(g + "amerge=inputs=" + std::to_string(n_tracks) + "[a]") + " -map '[a]'";
        }
        FILE* p = popen(("ffmpeg -v error -i " + quote(audio_src) + map + " -f f64le -acodec pcm_f64le -").c_str(), "r");
        if (!p) return 1;
        double buf[4096];
        std::size_t n;
        while ((n = std::fread(buf, sizeof(double), 4096, p)) > 0) audio.insert(audio.end(), buf, buf + n);
        pclose(p);
    }
    const std::size_t n_samples = audio.size() / static_cast<std::size_t>(ch);

    live::Analyzer an(cfg);
    const std::string vf = "scale=in_range=tv:out_range=pc,pad=" + std::to_string(fmt.width) + ":" +
                           std::to_string(fmt.height) + ":(ow-iw)/2:(oh-ih)/2";
    FILE* vp = popen(("ffmpeg -v error -i " + quote(media) + " -map 0:v:0 -vf " + quote(vf) +
                      " -pix_fmt gray -f rawvideo -").c_str(), "r");
    if (!vp) return 1;
    const double fps = fmt.fps();
    const std::size_t fsz = static_cast<std::size_t>(fmt.width) * fmt.height;
    std::vector<std::uint8_t> frame(fsz);
    std::vector<live::Measurement> all;
    int k = 0;
    auto drain = [&] {
        for (const auto& e : an.take_events()) std::printf("  %8.3f s  %s\n", e.t_s, e.text.c_str());
        for (const auto& m : an.take_measurements()) {
            if (log)
                std::printf("  ch%-2d a %.6f v %.6f  delta %+8.4f ms  median %+8.4f ms  %s\n", m.channel,
                            m.audio_epoch_s, m.video_epoch_s, m.delta_ms, m.headline_ms, analysis::status_name(m.status));
            all.push_back(m);
        }
    };
    for (; std::fread(frame.data(), 1, fsz, vp) == fsz; ++k) {
        an.push_frame({frame.data(), fmt.width, fmt.height, fmt.width}, k / fps);
        const auto s0 = static_cast<std::size_t>(std::floor(k * fmt.sample_rate / fps));
        const auto s1 = std::min(n_samples, static_cast<std::size_t>(std::floor((k + 1) * fmt.sample_rate / fps)));
        if (s1 > s0)
            an.push_audio(std::span<const double>(audio.data() + s0 * ch, (s1 - s0) * ch), ch,
                          static_cast<double>(s0) / fmt.sample_rate);
        drain();
    }
    pclose(vp);
    an.flush();
    drain();

    const auto s = an.snapshot();
    std::printf("\n%d frames, %zu audio samples/ch; state %s%s\n", k, n_samples, live::state_name(s.state),
                s.profile_overridden ? " (PROFILE OVERRIDDEN)" : "");
    if (s.geometry)
        std::printf("clock (%.2f, %.2f) r %.2f px = (%.5f, %.5f) r %.5f H", s.geometry->center_x, s.geometry->center_y,
                    s.geometry->ring_radius, (s.geometry->center_x + 0.5) / fmt.width,
                    (s.geometry->center_y + 0.5) / fmt.height, s.geometry->ring_radius / fmt.height);
    if (s.band) std::printf("; band %.0f-%.0f px", s.band->lo, s.band->hi);
    std::printf("; event angle %.4f (%s); hand rms %.3f deg; %lld discontinuities\n", s.event_angle_deg.value_or(NAN),
                s.event_angle_source.c_str(), s.hand_fit_rms_deg.value_or(NAN), s.discontinuities);
    std::printf("%-4s %-6s %9s %10s %10s %10s %8s %4s  %s\n", "ch", "leg", "f0 Hz", "median ms", "min ms", "max ms",
                "std ms", "n", "status");
    for (const auto& c : s.channels)
        std::printf("%-4d %-6s %9.3f %+10.4f %+10.4f %+10.4f %8.4f %4lld  %s\n", c.channel, audio::leg_name(c.leg),
                    c.f0_hz.value_or(NAN), c.headline_ms.value_or(NAN), c.min_ms.value_or(NAN), c.max_ms.value_or(NAN),
                    c.std_ms.value_or(NAN), c.n_total, analysis::status_name(c.status));
    return 0;
}
