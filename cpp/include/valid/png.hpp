// Minimal PNG writer for the web UI's generator text preview: 8-bit
// grayscale, uncompressed (stored deflate blocks), no dependencies. The
// images are small (one text line's box) and go to a local browser, so
// compression is not worth the code. Lossless, which is the point: the
// preview shows the generator's own glyph coverage pixel for pixel.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace valid::png {

std::string encode_gray(const std::uint8_t* data, int width, int height, std::ptrdiff_t stride);

std::string base64(const std::string& bytes);

}  // namespace valid::png
