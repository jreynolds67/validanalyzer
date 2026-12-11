// Ident text from an operator-supplied TTF/OTF font (spec 3.7, 15.6),
// rendered with the vendored stb_truetype.
//
// Idents are static and never timing elements; the decoder ignores
// everything outside the clock. They are kept clear of the clock and its
// flash reference annulus anyway (see overlaps_clock).
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "valid/gen/frame.hpp"

namespace valid::gen {

struct TextLine {
    std::string text;      // UTF-8
    double x = 0.05;       // left edge, fraction of picture width
    double y = 0.08;       // top of the line box, fraction of picture height
    double size = 0.045;   // line height (font pixel size), fraction of height
    double r = 1, g = 1, b = 1;  // R'G'B' in [0, 1]
};

// Parse "x,y,size,#RRGGBB,TEXT". The text is everything after the fourth
// comma, so it may itself contain commas.
TextLine parse_text_line(const std::string& spec);

class TextRenderer {
public:
    // Throws std::runtime_error if the font cannot be loaded.
    explicit TextRenderer(const std::string& font_path);
    ~TextRenderer();
    TextRenderer(const TextRenderer&) = delete;
    TextRenderer& operator=(const TextRenderer&) = delete;

    // Render one line as an overlay positioned on a width x height frame.
    Overlay render(const TextLine& line, int width, int height) const;

    std::string family() const;

    static bool available();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// True if the overlay's box intersects the disc of radius `r` about
// (cx, cy) -- used to warn when an ident would sit in the clock's flash
// reference annulus.
bool overlaps_disc(const Overlay& ov, double cx, double cy, double r);

}  // namespace valid::gen
