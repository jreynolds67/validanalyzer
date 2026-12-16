// `valid generate`: render the VALID generator signal to a file (spec 15).
//
//   valid generate [options] OUTPUT
//
// File output stands in for the DeckLink output stream until hardware is
// available; `valid analyze OUTPUT` measures the result.
#include "valid/gen/cli.hpp"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>

#include "valid/gen/file_output.hpp"
#include "valid/gen/generator.hpp"

namespace valid::gen {

namespace {

void usage() {
    std::printf(
        "usage: valid generate [options] OUTPUT\n"
        "\n"
        "Render the VALID 16-channel tone sequence and clock/flash pattern to a\n"
        "media file (10-bit 4:2:2 video, 16 x 24-bit PCM audio).\n"
        "\n"
        "Signal:\n"
        "  --format NAME          output format (default 1080p59.94); one of:\n"
        "                        ");
    for (const auto& f : supported_formats()) std::printf(" %s", f.name.c_str());
    std::printf(
        "\n"
        "  --background NAME      pathological (SMPTE RP 198 checkfield, default),\n"
        "                         bars, grey, black (black defeats the decoder's\n"
        "                         flash normalization; for viewing only)\n"
        "  --level-dbfs DB        tone peak level, -30..-12 (default -20)\n"
        "  --offset-ms MS         global A/V offset, +/-6000 (VALID reads +/-2000, BLITS +/-6000); positive = audio late\n"
        "  --channel-offset CH=MS additional offset for one channel (repeatable)\n"
        "  --mute CH              disable a channel (repeatable)\n"
        "  --dither               TPDF dither at the 24-bit LSB\n"
        "  --tones PRESET         valid (default), blits: channels 1-6 carry the\n"
        "                         BLITS 5.1 ident (L R C LFE Ls Rs; see --blits-variant),\n"
        "                         7-16 stay VALID; or blits2: BLITS1 on 1-6 and BLITS2\n"
        "                         (last section 1.5 kHz) on 7-12. Experimental; BLITS\n"
        "                         is line-up, not lip-sync, so it reads as NO SIGNAL here\n"
        "  --channel-tone CH=ROLE tone for one channel: valid, L, R, C, LFE, Ls, Rs,\n"
        "                         or L2 .. Rs2 for BLITS2\n"
        "  --blits-variant NAME   hitomi (default): the 12 s BLITS the MatchBox clock\n"
        "                         ring maps, locked to three cycles; ebu: EBU Tech\n"
        "                         3304 as published, 13.4 s\n"
        "  --no-edge-markers      no white dashed line round the picture edge\n"
        "  --circle MODE          blits (default): the ring paints the 12 s BLITS map;\n"
        "                         glits: the ring paints the 4 s GLITS gaps; blank:\n"
        "                         plain comet; bounce: a small bouncing ball (no\n"
        "                         ring, so no video timing); off: no circle\n"
        "  --no-blits-ring        same as --circle blank\n"
        "  --tail-deg DEG         length of the hand's fading tail (default 105)\n"
        "  --no-crosshair         omit the epoch crosshair (the clock then has no flash)\n"
        "\n"
        "Text:\n"
        "  --font PATH            TTF/OTF font for ident text. With no --text,\n"
        "                         draws default idents (title, format, UNCAL\n"
        "                         SOURCE, OFFSETS ACTIVE when offsets are set)\n"
        "  --text SPEC            ident line \"x,y,size,#RRGGBB,TEXT\" (repeatable);\n"
        "                         x, y = top-left as fractions of width/height,\n"
        "                         size = line height as a fraction of height\n"
        "  --no-default-idents    with --font and no --text, draw no text\n"
        "\n"
        "File:\n"
        "  --cycles N             sequence cycles to write (default 3)\n"
        "  --lead-in-frames N     frames before the first epoch (default 60)\n"
        "  --codec NAME           ffv1 (lossless, default), v210 (uncompressed),\n"
        "                         prores (lossy: checkfield codes not preserved)\n"
        "  --ffmpeg PATH          ffmpeg binary (default: ffmpeg on PATH)\n"
        "  --quiet                no progress output\n");
}

double num(const char* opt, const char* v) {
    char* end = nullptr;
    const double d = std::strtod(v, &end);
    if (!end || *end) throw std::invalid_argument(std::string(opt) + ": not a number: " + v);
    return d;
}

int channel(const char* opt, const std::string& v) {
    const int ch = int(num(opt, v.c_str()));
    if (ch < 1 || ch > kChannels)
        throw std::invalid_argument(std::string(opt) + ": channel must be 1-16");
    return ch;
}

}  // namespace

int cli_main(int argc, char** argv) {
#ifdef SIGPIPE
    std::signal(SIGPIPE, SIG_IGN);  // report a dead ffmpeg as an error instead
#endif
    GeneratorConfig cfg;
    cfg.format = find_format("1080p59.94");  // the appliance's default output
    FileOutputOptions out;
    int cycles = 3;

    try {
        for (int i = 0; i < argc; ++i) {
            const std::string a = argv[i];
            auto next = [&]() -> const char* {
                if (i + 1 >= argc) throw std::invalid_argument(a + " needs a value");
                return argv[++i];
            };
            if (a == "-h" || a == "--help") { usage(); return 0; }
            else if (a == "--format") cfg.format = find_format(next());
            else if (a == "--background") cfg.background = parse_background(next());
            else if (a == "--level-dbfs") {
                cfg.audio.tone_dbfs = num("--level-dbfs", next());
                if (!(cfg.audio.tone_dbfs >= kMinToneDbfs && cfg.audio.tone_dbfs <= kMaxToneDbfs))
                    throw std::invalid_argument("--level-dbfs must be -30..-12");
            } else if (a == "--offset-ms") cfg.audio.global_offset_ms = num("--offset-ms", next());
            else if (a == "--channel-offset") {
                const std::string v = next();
                const auto eq = v.find('=');
                if (eq == std::string::npos)
                    throw std::invalid_argument("--channel-offset expects CH=MS");
                cfg.audio.channel_offset_ms[channel(a.c_str(), v.substr(0, eq)) - 1] =
                    num(a.c_str(), v.substr(eq + 1).c_str());
            } else if (a == "--mute") cfg.audio.enabled[channel(a.c_str(), next()) - 1] = false;
            else if (a == "--dither") cfg.audio.dither = true;
            else if (a == "--tones") cfg.audio.tone = tone_preset(next());
            else if (a == "--blits-variant") cfg.audio.blits = parse_blits_variant(next());
            else if (a == "--no-blits-ring") cfg.clock.circle = CircleMode::Blank;
            else if (a == "--circle") cfg.clock.circle = parse_circle_mode(next());
            else if (a == "--channel-tone") {
                const std::string v = next();
                const auto eq = v.find('=');
                if (eq == std::string::npos)
                    throw std::invalid_argument("--channel-tone expects CH=ROLE");
                cfg.audio.tone[channel(a.c_str(), v.substr(0, eq)) - 1] =
                    parse_tone_role(v.substr(eq + 1));
            }
            else if (a == "--font") cfg.font_path = next();
            else if (a == "--tail-deg") {
                cfg.clock.tail_deg = num(a.c_str(), next());
                if (cfg.clock.tail_deg <= 0 || cfg.clock.tail_deg >= 330)
                    throw std::invalid_argument("--tail-deg must be in (0, 330)");
            } else if (a == "--no-crosshair") cfg.clock.crosshair = false;
            else if (a == "--text") cfg.text.push_back(parse_text_line(next()));
            else if (a == "--no-default-idents") cfg.default_idents = false;
            else if (a == "--no-edge-markers" || a == "--no-edge-dashes") cfg.edge_markers = false;
            else if (a == "--cycles") cycles = int(num(a.c_str(), next()));
            else if (a == "--lead-in-frames") cfg.lead_in_frames = int(num(a.c_str(), next()));
            else if (a == "--codec") out.codec = parse_codec(next());
            else if (a == "--ffmpeg") out.ffmpeg = next();
            else if (a == "--quiet") out.progress = false;
            else if (!a.empty() && a[0] == '-') throw std::invalid_argument("unknown option " + a);
            else if (out.path.empty()) out.path = a;
            else throw std::invalid_argument("more than one OUTPUT given");
        }
        if (out.path.empty()) { usage(); return 2; }
        if (cycles < 1) throw std::invalid_argument("--cycles must be >= 1");
        auto within = [](double v) { return v >= -6000.0 && v <= 6000.0; };
        if (!within(cfg.audio.global_offset_ms))
            throw std::invalid_argument("--offset-ms must be within +/-6000");
        for (double v : cfg.audio.channel_offset_ms)
            if (!within(v + cfg.audio.global_offset_ms))
                throw std::invalid_argument("total channel offset must be within +/-6000");

        Generator gen(cfg);
        for (const auto& w : gen.warnings()) std::fprintf(stderr, "warning: %s\n", w.c_str());

        const auto& f = gen.format();
        // Lead-in, the cycles, and a half-second tail so the last flash is whole.
        out.frames = cfg.lead_in_frames + int64_t(cycles) * f.frames_per_cycle +
                     int64_t(f.fps() / 2);

        std::printf("Writing %s\n", out.path.c_str());
        std::printf("  %s, %dx%d @ %d/%d, %lld frames, %d frames/cycle (%.3f s)\n",
                    f.name.c_str(), f.width, f.height, f.fps_num, f.fps_den,
                    (long long)out.frames, f.frames_per_cycle, f.cycle_period_s());
        std::printf("  background %s, tones %.1f dBFS, %lld samples/cycle\n",
                    background_name(cfg.background), cfg.audio.tone_dbfs,
                    (long long)f.samples_per_cycle(cfg.audio.sample_rate));
        std::printf("  first epoch at frame %d (%.6f s)\n", cfg.lead_in_frames,
                    cfg.lead_in_frames / f.fps());
        std::printf("  A/V offset %+.4f ms (positive = audio late)%s\n",
                    cfg.audio.global_offset_ms,
                    gen.offsets_active() ? "  [OFFSETS ACTIVE]" : "");
        for (int ch = 0; ch < kChannels; ++ch)
            if (is_blits(cfg.audio.tone[ch]))
                std::printf("  ch%d BLITS %s (%s)\n", ch + 1, tone_role_name(cfg.audio.tone[ch]),
                            cfg.audio.blits == BlitsVariant::Hitomi12
                                ? "Hitomi 12 s, three cycles"
                                : "EBU Tech 3304, 13.4 s loop");
        if (!cfg.font_path.empty())
            std::printf("  font %s (%s)\n", cfg.font_path.c_str(), gen.font_family().c_str());

        write_file(gen, out);
        std::printf("Done.\n");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "valid generate: %s\n", e.what());
        return 1;
    }
}

}  // namespace valid::gen
