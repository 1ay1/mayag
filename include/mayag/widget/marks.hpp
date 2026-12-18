#pragma once
// mayag::widget marks — app marks drawn from shapes, crisp at any size
//
//   hand_mark(c, 48, {.lit = true})   hand's h, its right leg the back of an AND gate
//
// Coloured from the theme (accent -> info gradient), so a mark sits in
// whatever scheme the app wears.

#include "control.hpp"

#include <vector>

namespace mayag::dsl {

struct HandMarkProps {
    bool  lit = true;        ///< the gate's output on (blink it by toggling)
    float roundness = 1.0f;  ///< the tile's corner, as a multiple of the default
};

template <ControlContext C>
[[nodiscard]] inline Node hand_mark(const C& c, float px, const HandMarkProps& p = {}) {
    const Theme& t = c.theme;
    const float k = px / 52.0f;
    const auto c1 = t.accent, c2 = mix(t.accent, t.info, 0.55f);
    const auto skin = mix(colors::white, c1, 0.04f);   // opaque: overlaps leave no seams
    std::vector<Node> parts;
    parts.push_back((box() | size(px, px) | radius(12.0f * k * p.roundness)
                     | linear_gradient(mix(c1, colors::white, 0.08f), c2, {0.0f, 0.0f}, {1.0f, 1.0f})).build());
    parts.push_back((box() | size(px, px * 0.5f) | radius(12.0f * k * p.roundness, 12.0f * k * p.roundness, 0.0f, 0.0f)
                     | linear_gradient(colors::white.fade(0.16f), colors::white.fade(0.0f))).build());   // a sheen
    // res/hand.svg's strokes (5.5 wide, centred on these lines), as boxes:
    // stem x 9.5 y 8..44; shoulder a half circle r 7 from (9.5, 26) to
    // (23.5, 26), then the leg down to 44; the gate's back is that leg, its
    // body 5 straight then a half circle r 9 (y 26..44); output 37.5..42.5.
    constexpr float w = 5.5f, hw = w * 0.5f;
    parts.push_back((box() | size(w * k, (36.0f + w) * k) | radius(hw * k) | bg(skin)
                     | absolute((9.5f - hw) * k, (8.0f - hw) * k)).build());   // stem
    {   // shoulder and leg: an outlined arch, its bottom edge clipped off
        const float ow = 14.0f + w, top = 26.0f - 7.0f - hw, oh = 44.0f - top;
        auto arch = (box() | size(ow * k, (oh + w * 2.0f) * k) | border(w * k, skin)
                     | radius((7.0f + hw) * k, (7.0f + hw) * k, 0.0f, 0.0f)).build();
        parts.push_back((z(std::move(arch)) | size(ow * k, oh * k) | clip | absolute((9.5f - hw) * k, top * k)).build());
    }
    parts.push_back((box() | size((14.0f + w) * k, (18.0f + w) * k) | border(w * k, skin)
                     | radius(0.0f, (9.0f + hw) * k, (9.0f + hw) * k, hw * k)
                     | absolute((23.5f - hw) * k, (26.0f - hw) * k)).build());   // the gate
    parts.push_back((box() | size((5.0f + hw) * k, w * k) | radius(0.0f, hw * k, hw * k, 0.0f)
                     | bg(p.lit ? skin : skin.fade(0.35f)) | absolute(37.5f * k, (35.0f - hw) * k)).build());   // its output
    return (z(std::move(parts)) | size(px, px)).build();
}

}  // namespace mayag::dsl
