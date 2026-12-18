#pragma once
// mayag::widget marks — app marks drawn from shapes, crisp at any size
//
//   hand_mark(c, 48, {.cursor = true})   hand's h in pixels and a cursor, on a dark tile
//
// The glyph is coloured from the theme (accent -> info, corner to corner), so
// the mark sits in whatever scheme the app wears; the tile stays a
// terminal's dark paper. hand's res/hand.svg (tools/logo.py) is the same.

#include "control.hpp"

#include <vector>

namespace mayag::dsl {

struct HandMarkProps {
    bool  cursor = true;     ///< the cursor lit (blink it by toggling)
    float roundness = 1.0f;  ///< the tile's corner, as a multiple of the default
};

template <ControlContext C>
[[nodiscard]] inline Node hand_mark(const C& c, float px, const HandMarkProps& p = {}) {
    const Theme& t = c.theme;
    const float k = px / 52.0f;
    const auto c1 = t.accent, c2 = mix(t.accent, t.info, 0.55f);
    std::vector<Node> parts;
    parts.push_back((box() | size(px, px) | radius(12.0f * k * p.roundness) | bg(rgb<0x151A21>)
                     | border(0.7f * k, colors::white.fade(0.1f))).build());
    // the font's 6 x 8 pixel h and a 4-pixel underscore, a 3.4-unit pixel,
    // 11 x 8 pixels centred; each run of pixels one box, its colour where it
    // sits on the tile's diagonal
    constexpr float q = 3.4f, ox = (52.0f - 11.0f * q) * 0.5f, oy = (52.0f - 8.0f * q) * 0.5f;
    const auto at = [&](float x, float y) { return mix(c1, c2, std::clamp((x + y - 20.0f) / 64.0f, 0.0f, 1.0f)); };
    const auto run = [&](int x, int y, int w, int h, bool lit) {
        const float X = ox + static_cast<float>(x) * q, Y = oy + static_cast<float>(y) * q;
        const float W = static_cast<float>(w) * q, H = static_cast<float>(h) * q;
        const auto a = at(X, Y), b = at(X + W, Y + H);
        auto n = box() | size(W * k, H * k) | absolute(X * k, Y * k);
        if (!lit) parts.push_back((n | bg(b.fade(0.25f))).build());
        else parts.push_back((n | linear_gradient(a, b, {0.0f, 0.0f}, {1.0f, 1.0f})
                              | shadow(4.0f * k, mix(a, b, 0.5f).fade(0.45f), {0.0f, 0.0f})).build());
    };
    run(0, 0, 2, 8, true);   // the h's stem
    run(2, 3, 4, 1, true);   // its shoulder
    run(4, 4, 2, 4, true);   // its leg
    run(7, 7, 4, 1, p.cursor);   // the cursor
    return (z(std::move(parts)) | size(px, px)).build();
}

}  // namespace mayag::dsl
