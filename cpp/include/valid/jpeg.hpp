// Minimal baseline JPEG encoder for the web UI's live preview (spec 9.2).
//
// Grayscale, or 4:2:0 Y'CbCr colour; standard Annex K tables, AAN DCT,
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

// Encodes full-range (JFIF) 8-bit Y'CbCr 4:2:0: y is width x height, cb
// and cr are ceil(width/2) x ceil(height/2) with row stride c_stride.
// About 1.3x the cost of encode_gray at the same size.
std::string encode_ycc420(const std::uint8_t* y, int width, int height, std::ptrdiff_t y_stride, const std::uint8_t* cb,
                          const std::uint8_t* cr, std::ptrdiff_t c_stride, int quality = 70);

// Converts BT.709 Y'CbCr (HD video) to the BT.601 matrix that JFIF
// decoders assume, in place: y is width x height, cb/cr are 4:2:0
// (ceil(width/2) x ceil(height/2), packed). Luma gains the small chroma
// term the matrices differ by (nearest chroma sample).
void bt709_to_jfif(std::uint8_t* y, int width, int height, std::uint8_t* cb, std::uint8_t* cr);

// Area-average resize to exactly ow x oh (box filter; upsampling repeats
// pixels). Packed output (stride ow).
std::vector<std::uint8_t> resize_area(const std::uint8_t* data, int width, int height, std::ptrdiff_t stride, int ow,
                                      int oh);

// The size downscale() produces.
void preview_size(int width, int height, int max_width, int& ow, int& oh);

// Area-average downscale to at most max_width (aspect kept, height even).
// Returns the source unchanged in size if it is already narrower.
std::vector<std::uint8_t> downscale(const std::uint8_t* data, int width, int height, std::ptrdiff_t stride,
                                   int max_width, int& out_width, int& out_height);

}  // namespace valid::jpeg
