#include "valid/gen/text.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include <fstream>
#include <iterator>

// stb_truetype (public domain / MIT, vendored in cpp/third_party): the
// appliance stays dependency-free and still renders any TrueType font.
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wsign-compare"
#elif defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace valid::gen {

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

struct TextRenderer::Impl {
    std::vector<unsigned char> data;
    stbtt_fontinfo info{};
};

bool TextRenderer::available() { return true; }

TextRenderer::TextRenderer(const std::string& path) : impl_(std::make_unique<Impl>()) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open font '" + path + "'");
    impl_->data.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    // An empty file has nothing for the font reader to look at.
    if (impl_->data.empty()) throw std::runtime_error("font '" + path + "' is empty");
    const int offset = stbtt_GetFontOffsetForIndex(impl_->data.data(), 0);
    if (offset < 0 || !stbtt_InitFont(&impl_->info, impl_->data.data(), offset))
        throw std::runtime_error("cannot load font '" + path + "' (TTF/OTF with TrueType outlines expected)");
}

TextRenderer::~TextRenderer() = default;

std::string TextRenderer::family() const {
    // Name table: family (1) and subfamily (2), Microsoft Unicode or Mac Roman.
    auto name = [this](int id) -> std::string {
        int len = 0;
        const char* p = stbtt_GetFontNameString(&impl_->info, &len, STBTT_PLATFORM_ID_MICROSOFT,
                                                STBTT_MS_EID_UNICODE_BMP, STBTT_MS_LANG_ENGLISH, id);
        if (p) {  // UTF-16BE; keep the ASCII range
            std::string out;
            for (int i = 0; i + 1 < len; i += 2)
                if (p[i] == 0 && p[i + 1] > 0) out += p[i + 1];
            return out;
        }
        p = stbtt_GetFontNameString(&impl_->info, &len, STBTT_PLATFORM_ID_MAC, STBTT_MAC_EID_ROMAN,
                                    STBTT_MAC_LANG_ENGLISH, id);
        return p ? std::string(p, size_t(len)) : std::string();
    };
    std::string f = name(1);
    const std::string st = name(2);
    if (!st.empty()) f += " " + st;
    return f.empty() ? "?" : f;
}

Overlay TextRenderer::render(const TextLine& line, int width, int height) const {
    const stbtt_fontinfo* font = &impl_->info;
    const int px = std::max(4, int(std::lround(line.size * height)));
    // Pixel size = ascender-to-descender height, which the line box below
    // assumes.
    const float scale = stbtt_ScaleForPixelHeight(font, float(px));
    int asc = 0, desc = 0, gap = 0;
    stbtt_GetFontVMetrics(font, &asc, &desc, &gap);
    const double ascender = asc * scale, descender = -desc * scale;

    const auto cps = utf8_decode(line.text);
    struct Glyph { int x, y, w, h; std::vector<uint8_t> bits; };
    std::vector<Glyph> glyphs;
    double pen = 0.0;
    int prev = 0;
    for (char32_t cp : cps) {
        const int gi = stbtt_FindGlyphIndex(font, int(cp));
        if (prev) pen += stbtt_GetGlyphKernAdvance(font, prev, gi) * scale;
        int adv = 0, lsb = 0;
        stbtt_GetGlyphHMetrics(font, gi, &adv, &lsb);
        // Render at the glyph's sub-pixel pen position so spacing is exact.
        const float shift = float(pen - std::floor(pen));
        int x0, y0, x1, y1;
        stbtt_GetGlyphBitmapBoxSubpixel(font, gi, scale, scale, shift, 0.f, &x0, &y0, &x1, &y1);
        Glyph g{int(std::floor(pen)) + x0, int(std::lround(ascender)) + y0, x1 - x0, y1 - y0, {}};
        if (g.w > 0 && g.h > 0) {
            g.bits.resize(size_t(g.w) * g.h);
            stbtt_MakeGlyphBitmapSubpixel(font, g.bits.data(), g.w, g.h, g.w, scale, scale, shift, 0.f, gi);
            glyphs.push_back(std::move(g));
        }
        pen += adv * scale;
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
                if (a > ov.alpha[i]) ov.alpha[i] = a;  // glyphs may overlap
                ov.y[i] = float(c.y);
                ov.cb[i] = float(c.cb);
                ov.cr[i] = float(c.cr);
            }
    return ov;
}

}  // namespace valid::gen
