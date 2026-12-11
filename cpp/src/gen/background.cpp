#include "valid/gen/background.hpp"

#include <cmath>
#include <stdexcept>

namespace valid::gen {

Background parse_background(const std::string& n) {
    if (n == "pathological" || n == "checkfield") return Background::Pathological;
    if (n == "bars") return Background::Bars75;
    if (n == "black") return Background::Black;
    if (n == "grey" || n == "gray") return Background::Grey;
    throw std::invalid_argument("unknown background '" + n +
                                "' (pathological, bars, black, grey)");
}

const char* background_name(Background b) {
    switch (b) {
        case Background::Pathological: return "pathological";
        case Background::Bars75: return "bars";
        case Background::Black: return "black";
        case Background::Grey: return "grey";
    }
    return "?";
}

Frame render_background(Background b, int w, int h) {
    Frame f(w, h);
    auto fill_row = [&](int yy, uint16_t Y, uint16_t Cb, uint16_t Cr, int x0, int x1) {
        for (int x = x0; x < x1; ++x) f.Y(x, yy) = Y;
        for (int cx = x0 / 2; cx < x1 / 2; ++cx) {
            f.Cb(cx, yy) = Cb;
            f.Cr(cx, yy) = Cr;
        }
    };
    switch (b) {
        case Background::Pathological:
            for (int yy = 0; yy < h; ++yy) {
                if (yy < h / 2)
                    fill_row(yy, CheckfieldWords::eq_y, CheckfieldWords::eq_c,
                             CheckfieldWords::eq_c, 0, w);
                else
                    fill_row(yy, CheckfieldWords::pll_y, CheckfieldWords::pll_c,
                             CheckfieldWords::pll_c, 0, w);
            }
            break;
        case Background::Bars75: {
            static const double rgb[8][3] = {
                {1, 1, 1}, {1, 1, 0}, {0, 1, 1}, {0, 1, 0},
                {1, 0, 1}, {1, 0, 0}, {0, 0, 1}, {0, 0, 0}};
            for (int i = 0; i < 8; ++i) {
                const auto c = rgb_to_ycbcr709(0.75 * rgb[i][0], 0.75 * rgb[i][1],
                                               0.75 * rgb[i][2]);
                // Bar edges on even pixels so each chroma pair is one colour.
                const int x0 = (i * w / 8) & ~1, x1 = ((i + 1) * w / 8) & ~1;
                for (int yy = 0; yy < h; ++yy)
                    fill_row(yy, uint16_t(std::lround(c.y)), uint16_t(std::lround(c.cb)),
                             uint16_t(std::lround(c.cr)), x0, i == 7 ? w : x1);
            }
            break;
        }
        case Background::Black:
            break;  // Frame() initializes to 64/512/512
        case Background::Grey:
            for (int yy = 0; yy < h; ++yy) fill_row(yy, 502, 512, 512, 0, w);
            break;
    }
    return f;
}

}  // namespace valid::gen
