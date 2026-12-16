// File output engine: renders N frames of the generator into a media file
// via ffmpeg. Stand-in for the DeckLink scheduled-playback engine (spec
// 15.3) until hardware arrives; it consumes the generator through the same
// stream-index interface that engine will.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

#include "valid/gen/generator.hpp"

namespace valid::gen {

enum class Codec {
    Ffv1,    // lossless 10-bit 4:2:2; keeps RP 198 codes exact (default)
    V210,    // uncompressed 10-bit 4:2:2, the DeckLink wire format; large
    ProRes,  // ProRes 422 HQ; lossy, so checkfield codes are NOT preserved
};

Codec parse_codec(const std::string& name);

struct FileOutputOptions {
    std::string path;
    Codec codec = Codec::Ffv1;
    int64_t frames = 0;           // total frames to write
    std::string ffmpeg = "ffmpeg";
    bool progress = true;         // print progress to stderr
    // Set to abandon the render; write_file then throws and the partial
    // output should be deleted by the caller.
    const std::atomic<bool>* stop = nullptr;
    // Called after each frame with (frames done, total frames).
    std::function<void(int64_t, int64_t)> on_progress;
};

// Throws std::runtime_error on failure (ffmpeg missing, write error,
// stopped).
void write_file(Generator& gen, const FileOutputOptions& opt);

// Build a generator from `cfg` and render it. `opt.frames` of 0 means
// lead-in + `cycles` cycles (at least one whole voice-ident loop when
// they are on) + half a second. Safe to run on a worker
// thread; generator warnings go to `warnings` if given.
void render_file(const GeneratorConfig& cfg, FileOutputOptions opt, int cycles = 3,
                 std::vector<std::string>* warnings = nullptr);

}  // namespace valid::gen
