#include "generator/file_output.h"

#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <vector>

extern char** environ;

namespace va::gen {

Codec parse_codec(const std::string& n) {
    if (n == "ffv1") return Codec::Ffv1;
    if (n == "v210") return Codec::V210;
    if (n == "prores") return Codec::ProRes;
    throw std::invalid_argument("unknown codec '" + n + "' (ffv1, v210, prores)");
}

namespace {

void write_all(int fd, const uint8_t* p, size_t n) {
    while (n) {
        const ssize_t w = ::write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error(std::string("pipe write failed: ") + std::strerror(errno));
        }
        p += w;
        n -= size_t(w);
    }
}

}  // namespace

void write_file(Generator& gen, const FileOutputOptions& opt) {
    const auto& f = gen.format();
    const int64_t n_samples = gen.samples_before_frame(opt.frames);

    // Audio first, to a temp file: 16 ch x 4 B x 48 kHz is ~3 MB/s.
    char tmpl[] = "/tmp/valid-gen-audio-XXXXXX";
    const int afd = ::mkstemp(tmpl);
    if (afd < 0) throw std::runtime_error("cannot create temp audio file");
    const std::string audio_path = tmpl;
    struct Cleanup {
        std::string p;
        ~Cleanup() { ::unlink(p.c_str()); }
    } cleanup{audio_path};
    {
        constexpr int64_t block = 48000;
        std::vector<int32_t> buf(size_t(block) * kChannels);
        for (int64_t s = 0; s < n_samples; s += block) {
            const int64_t n = std::min(block, n_samples - s);
            gen.audio_s32(s, n, buf.data());
            write_all(afd, reinterpret_cast<const uint8_t*>(buf.data()),
                      size_t(n) * kChannels * sizeof(int32_t));
        }
        ::close(afd);
    }

    std::vector<std::string> args = {
        opt.ffmpeg, "-v", "error", "-y",
        "-f", "rawvideo", "-pix_fmt", "yuv422p10le",
        "-s", std::to_string(f.width) + "x" + std::to_string(f.height),
        "-r", std::to_string(f.fps_num) + "/" + std::to_string(f.fps_den),
        "-i", "pipe:0",
        "-f", "s32le", "-ar", std::to_string(gen.config().audio.sample_rate),
        "-ac", std::to_string(kChannels), "-i", audio_path,
        "-map", "0:v:0", "-map", "1:a:0",
        // Tag as BT.709 narrow range so decoders apply the right matrix.
        "-color_range", "tv", "-colorspace", "bt709",
        "-color_primaries", "bt709", "-color_trc", "bt709",
    };
    switch (opt.codec) {
        case Codec::Ffv1:
            args.insert(args.end(), {"-c:v", "ffv1", "-level", "3", "-pix_fmt", "yuv422p10le"});
            break;
        case Codec::V210:
            args.insert(args.end(), {"-c:v", "v210"});
            break;
        case Codec::ProRes:
            args.insert(args.end(), {"-c:v", "prores_ks", "-profile:v", "3",
                                     "-pix_fmt", "yuv422p10le"});
            break;
    }
    args.insert(args.end(), {"-c:a", "pcm_s24le", opt.path});

    std::vector<char*> argv;
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    int pipefd[2];
    if (::pipe(pipefd) != 0) throw std::runtime_error("pipe() failed");
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, pipefd[0], 0);
    posix_spawn_file_actions_addclose(&fa, pipefd[1]);
    pid_t pid;
    const int rc = posix_spawnp(&pid, opt.ffmpeg.c_str(), &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    ::close(pipefd[0]);
    if (rc != 0) {
        ::close(pipefd[1]);
        throw std::runtime_error("cannot run " + opt.ffmpeg + ": " + std::strerror(rc));
    }

    std::vector<uint8_t> bytes;
    try {
        for (int64_t k = 0; k < opt.frames; ++k) {
            bytes.clear();
            gen.video_frame(k).append_planar_le(bytes);
            write_all(pipefd[1], bytes.data(), bytes.size());
            if (opt.progress && (k % 60 == 59 || k + 1 == opt.frames))
                std::fprintf(stderr, "\r  frame %lld / %lld", (long long)(k + 1),
                             (long long)opt.frames);
        }
    } catch (...) {
        ::close(pipefd[1]);
        int st;
        ::waitpid(pid, &st, 0);
        throw;
    }
    if (opt.progress) std::fprintf(stderr, "\n");
    ::close(pipefd[1]);

    int status = 0;
    ::waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        throw std::runtime_error("ffmpeg failed writing " + opt.path);
}

}  // namespace va::gen
