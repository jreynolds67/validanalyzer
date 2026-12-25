#include "valid/gen/file_output.hpp"
#include "valid/subprocess.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>


namespace valid::gen {

Codec parse_codec(const std::string& n) {
    if (n == "ffv1") return Codec::Ffv1;
    if (n == "v210") return Codec::V210;
    if (n == "prores") return Codec::ProRes;
    throw std::invalid_argument("unknown codec '" + n + "' (ffv1, v210, prores)");
}

namespace {

std::string quote(const std::string& s) {
#ifdef _WIN32
    std::string q = "\"";
    for (char c : s) { if (c == '"') q += "\\\""; else q += c; }
    return q + "\"";
#else
    std::string q = "'";
    for (char c : s) { if (c == '\'') q += "'\\''"; else q += c; }
    return q + "'";
#endif
}

}  // namespace

void write_file(Generator& gen, const FileOutputOptions& opt) {
    namespace fs = std::filesystem;
    const auto& f = gen.format();
    const int64_t n_samples = gen.samples_before_frame(opt.frames);

    // Audio first, to a temp file beside the output: 16 ch x 4 B x 48 kHz
    // is about 3 MB/s.
    const fs::path audio_path = fs::path(opt.path).string() + ".audio.tmp";
    struct Cleanup {
        fs::path p;
        ~Cleanup() { std::error_code ec; fs::remove(p, ec); }
    } cleanup{audio_path};
    {
        std::FILE* a = std::fopen(audio_path.string().c_str(), "wb");
        if (!a) throw std::runtime_error("cannot write " + audio_path.string());
        constexpr int64_t block = 48000;
        std::vector<int32_t> buf(size_t(block) * kChannels);
        for (int64_t s = 0; s < n_samples; s += block) {
            const int64_t n = std::min(block, n_samples - s);
            gen.audio_s32(s, n, buf.data());
            // s32le: the in-memory layout on every supported (little-endian) host.
            if (std::fwrite(buf.data(), sizeof(int32_t) * kChannels, size_t(n), a) != size_t(n)) {
                std::fclose(a);
                throw std::runtime_error("write failed: " + audio_path.string());
            }
        }
        std::fclose(a);
    }

    // BT.709 narrow range, said of the input too: ffmpeg 8 otherwise takes
    // it for something else, converts it, and leaves the file untagged.
    const std::string bt709 = " -color_range tv -colorspace bt709 -color_primaries bt709 -color_trc bt709";
    std::string cmd = quote(opt.ffmpeg) + " -v error -y" + bt709 +
        " -f rawvideo -pix_fmt yuv422p10le -s " + std::to_string(f.width) + "x" + std::to_string(f.height) +
        " -r " + std::to_string(f.fps_num) + "/" + std::to_string(f.fps_den) + " -i -" +
        " -f s32le -ar " + std::to_string(gen.config().audio.sample_rate) +
        " -ac " + std::to_string(kChannels) + " -i " + quote(audio_path.string()) +
        " -map 0:v:0 -map 1:a:0" + bt709;
    // Upper field first, on the frames and in the file.
    if (f.interlaced) cmd += " -vf setfield=tff -field_order tt -flags +ildct";
    switch (opt.codec) {
        case Codec::Ffv1: cmd += " -c:v ffv1 -level 3 -pix_fmt yuv422p10le"; break;
        case Codec::V210: cmd += " -c:v v210"; break;
        case Codec::ProRes: cmd += " -c:v prores_ks -profile:v 3 -pix_fmt yuv422p10le"; break;
    }
    cmd += " -c:a pcm_s24le " + quote(opt.path);

    std::FILE* p = proc::open(cmd, true);
    if (!p) throw std::runtime_error("cannot run ffmpeg (is it on PATH?)");

    std::vector<uint8_t> bytes;
    bool ok = true;
    bool stopped = false;
    for (int64_t k = 0; k < opt.frames && ok; ++k) {
        if (opt.stop && opt.stop->load()) { stopped = true; break; }
        bytes.clear();
        gen.video_frame(k).append_planar_le(bytes);
        ok = std::fwrite(bytes.data(), 1, bytes.size(), p) == bytes.size();
        if (opt.progress && (k % 60 == 59 || k + 1 == opt.frames))
            std::fprintf(stderr, "\r  frame %lld / %lld", (long long)(k + 1), (long long)opt.frames);
        if (opt.on_progress) opt.on_progress(k + 1, opt.frames);
    }
    if (opt.progress) std::fprintf(stderr, "\n");
    const int rc = proc::close(p);
    if (stopped) throw std::runtime_error("render stopped: " + opt.path);
    if (!ok || rc != 0) throw std::runtime_error("ffmpeg failed writing " + opt.path);
}

void render_file(const GeneratorConfig& cfg, FileOutputOptions opt, int cycles,
                 std::vector<std::string>* warnings) {
    Generator gen(cfg);
    if (warnings) *warnings = gen.warnings();
    const auto& f = gen.format();
    // With voice idents, at least one whole loop (tone and idents).
    if (gen.voice_loop_samples())
        cycles = std::max<int>(cycles, int(gen.voice_loop_samples() / f.samples_per_cycle(cfg.audio.sample_rate)));
    if (opt.frames <= 0)
        opt.frames = cfg.lead_in_frames + int64_t(cycles) * f.frames_per_cycle + int64_t(f.fps() / 2);
    write_file(gen, opt);
}

}  // namespace valid::gen
