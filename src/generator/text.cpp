#include "generator/text.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

#ifdef VA_HAVE_FREETYPE
#include <ft2build.h>
#include FT_FREETYPE_H
#endif

namespace va::gen {

TextLine parse_text_line(const std::string& spec) {
    std::vector<std::string> parts;
    size_t pos = 0;
    for (int i = 0; i < 4; ++i) {
        const size_t c = spec.find(',', pos);
        if (c == std::string::npos)
            throw std::invalid_argument("--text expects x,y,size,#RRGGBB,TEXT: " + spec);
        parts.push_back(spec.substr(pos, c - pos));
        pos = c + 1;
    }
    TextLine t;
    t.x = std::stod(parts[0]);
    t.y = std::stod(parts[1]);
    t.size = std::stod(parts[2]);
    std::string col = parts[3];
    if (!col.empty() && col[0] == '#') col = col.substr(1);
    if (col.size() != 6) throw std::invalid_argument("colour must be #RRGGBB: " + parts[3]);
    const unsigned long rgb = std::stoul(col, nullptr, 16);
    t.r = ((rgb >> 16) & 0xFF) / 255.0;
    t.g = ((rgb >> 8) & 0xFF) / 255.0;
    t.b = (rgb & 0xFF) / 255.0;
    t.text = spec.substr(pos);
    return t;
}

bool overlaps_disc(const Overlay& ov, double cx, double cy, double r) {
    const double nx = std::clamp(cx, double(ov.x0), double(ov.x0 + ov.width));
    const double ny = std::clamp(cy, double(ov.y0), double(ov.y0 + ov.height));
    return std::hypot(nx - cx, ny - cy) < r;
}

namespace {
// Minimal UTF-8 decoder; invalid bytes become U+FFFD.
std::vector<char32_t> utf8_decode(const std::string& s) {
    std::vector<char32_t> out;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = s[i];
        int n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (n == 0 || i + n > s.size()) { out.push_back(0xFFFD); ++i; continue; }
        char32_t cp = n == 1 ? c : c & (0x7F >> n);
        for (int k = 1; k < n; ++k) cp = (cp << 6) | (s[i + k] & 0x3F);
        out.push_back(cp);
        i += n;
    }
    return out;
}
}  // namespace

#ifdef VA_HAVE_FREETYPE

struct TextRenderer::Impl {
    FT_Library lib = nullptr;
    FT_Face face = nullptr;
};

bool TextRenderer::available() { return true; }

TextRenderer::TextRenderer(const std::string& path) : impl_(std::make_unique<Impl>()) {
    if (FT_Init_FreeType(&impl_->lib))
        throw std::runtime_error("FreeType initialization failed");
    if (FT_New_Face(impl_->lib, path.c_str(), 0, &impl_->face)) {
        FT_Done_FreeType(impl_->lib);
        impl_->lib = nullptr;
        throw std::runtime_error("cannot load font '" + path + "' (TTF/OTF expected)");
    }
}

TextRenderer::~TextRenderer() {
    if (impl_) {
        if (impl_->face) FT_Done_Face(impl_->face);
        if (impl_->lib) FT_Done_FreeType(impl_->lib);
    }
}

std::string TextRenderer::family() const {
    std::string f = impl_->face->family_name ? impl_->face->family_name : "?";
    if (impl_->face->style_name) f += std::string(" ") + impl_->face->style_name;
    return f;
}

Overlay TextRenderer::render(const TextLine& line, int width, int height) const {
    FT_Face face = impl_->face;
    const int px = std::max(4, int(std::lround(line.size * height)));
    FT_Set_Pixel_Sizes(face, 0, FT_UInt(px));

    const auto cps = utf8_decode(line.text);
    const double ascender = face->size->metrics.ascender / 64.0;
    const double descender = -face->size->metrics.descender / 64.0;

    // Pass 1: layout extent.
    struct Glyph { int x, y, w, h; std::vector<uint8_t> bits; };
    std::vector<Glyph> glyphs;
    double pen = 0.0;
    FT_UInt prev = 0;
    const bool kern = FT_HAS_KERNING(face);
    for (char32_t cp : cps) {
        const FT_UInt gi = FT_Get_Char_Index(face, FT_ULong(cp));
        if (kern && prev && gi) {
            FT_Vector d;
            FT_Get_Kerning(face, prev, gi, FT_KERNING_DEFAULT, &d);
            pen += d.x / 64.0;
        }
        if (FT_Load_Glyph(face, gi, FT_LOAD_RENDER)) { prev = gi; continue; }
        const FT_GlyphSlot g = face->glyph;
        Glyph out{int(std::lround(pen)) + g->bitmap_left,
                  int(std::lround(ascender)) - g->bitmap_top,
                  int(g->bitmap.width), int(g->bitmap.rows), {}};
        out.bits.resize(size_t(out.w) * out.h);
        for (int r = 0; r < out.h; ++r)
            for (int c = 0; c < out.w; ++c)
                out.bits[size_t(r) * out.w + c] = g->bitmap.buffer[r * g->bitmap.pitch + c];
        glyphs.push_back(std::move(out));
        pen += g->advance.x / 64.0;
        prev = gi;
    }

    const int box_w = int(std::ceil(pen)) + 4;
    const int box_h = int(std::ceil(ascender + descender)) + 2;
    const int ox = int(std::lround(line.x * width)) & ~1;
    const int oy = int(std::lround(line.y * height));
    Overlay ov(ox, oy, box_w + (box_w & 1), box_h);

    const YCbCr10 c = rgb_to_ycbcr709(line.r, line.g, line.b);
    for (const auto& g : glyphs)
        for (int r = 0; r < g.h; ++r)
            for (int col = 0; col < g.w; ++col) {
                const int x = g.x + col, y = g.y + r;
                if (x < 0 || y < 0 || x >= ov.width || y >= ov.height) continue;
                const size_t i = ov.at(x, y);
                const float a = g.bits[size_t(r) * g.w + col] / 255.f;
                // Glyphs may overlap (kerning); keep the max coverage.
                if (a > ov.alpha[i]) ov.alpha[i] = a;
                ov.y[i] = float(c.y);
                ov.cb[i] = float(c.cb);
                ov.cr[i] = float(c.cr);
            }
    return ov;
}

#else  // !VA_HAVE_FREETYPE

struct TextRenderer::Impl {};
bool TextRenderer::available() { return false; }
TextRenderer::TextRenderer(const std::string&) {
    throw std::runtime_error("built without FreeType; text rendering unavailable");
}
TextRenderer::~TextRenderer() = default;
std::string TextRenderer::family() const { return {}; }
Overlay TextRenderer::render(const TextLine&, int, int) const { return {}; }

#endif

}  // namespace va::gen
