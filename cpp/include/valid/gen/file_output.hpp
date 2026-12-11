// File output engine: renders N frames of the generator into a media file
// via ffmpeg. Stand-in for the DeckLink scheduled-playback engine (spec
// 15.3) until hardware arrives; it consumes the generator through the same
// stream-index interface that engine will.
#pragma once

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
    bool progress = true;
};

// Throws std::runtime_error on failure (ffmpeg missing, write error...).
void write_file(Generator& gen, const FileOutputOptions& opt);

}  // namespace valid::gen
