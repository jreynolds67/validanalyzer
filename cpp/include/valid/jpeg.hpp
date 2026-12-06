// Minimal baseline JPEG encoder for the web UI's live preview (spec 9.2).
//
// Grayscale only (the analyzer works on luma), standard Annex K tables,
// no dependencies. Not on the measurement path: the web server thread
// encodes a downscaled copy of the latest frame.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace valid::jpeg {

// Encodes an 8-bit grayscale image. quality 1..100 (IJG scaling).
std::string encode_gray(const std::uint8_t* data, int width, int height, std::ptrdiff_t stride,
                        int quality = 70);

// Area-average downscale to at most max_width (aspect kept, height even).
// Returns the source unchanged in size if it is already narrower.
std::vector<std::uint8_t> downscale(const std::uint8_t* data, int width, int height, std::ptrdiff_t stride,
                                   int max_width, int& out_width, int& out_height);

}  // namespace valid::jpeg
