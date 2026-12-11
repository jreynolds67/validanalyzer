// Static pattern bases under the clock (spec 15.2, 15.6 "pattern base").
#pragma once

#include <string>

#include "valid/gen/frame.hpp"

namespace valid::gen {

enum class Background {
    // SMPTE RP 198 SDI checkfield ("pathological"). Upper half of the
    // active picture: equalizer test, Cb = Cr = 0x300, Y = 0x198. Lower
    // half: PLL test, Cb = Cr = 0x200, Y = 0x110. These words, once
    // scrambled, produce the long run lengths / low transition density that
    // stress SDI receiver equalizers and clock recovery. Only meaningful
    // when the exact codes reach the link: lossless files (FFV1, v210) and
    // DeckLink output preserve them; ProRes does not.
    Pathological,
    // 75% colour bars, BT.709 (white, yellow, cyan, green, magenta, red,
    // blue, black). Not SMPTE RP 219 -- a simple stand-in.
    Bars75,
    Black,
    Grey,
};

Background parse_background(const std::string& name);
const char* background_name(Background b);

// Code values for the RP 198 halves, exposed for tests.
struct CheckfieldWords {
    static constexpr uint16_t eq_y = 0x198, eq_c = 0x300;
    static constexpr uint16_t pll_y = 0x110, pll_c = 0x200;
};

Frame render_background(Background b, int width, int height);

}  // namespace valid::gen
