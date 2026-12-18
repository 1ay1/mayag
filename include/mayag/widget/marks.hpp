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

/// The landscape logo: "hand" in the same 6 x 8 pixel font, accent -> info
/// from the first letter to the last, on whatever it sits on. `px` is its
/// height; it is 27/8 of that wide. res/wordmark.svg (tools/logo.py) is the same.
template <ControlContext C>
[[nodiscard]] inline Node hand_wordmark(const C& c, float px) {
    static constexpr const char* rows[4][8] = {
        {"XX....", "XX....", "XX....", "XXXXXX", "XX..XX", "XX..XX", "XX..XX", "XX..XX"},   // h
        {"......", "......", "......", "XXXXXX", "....XX", ".XXXXX", "XX..XX", "XXXXXX"},   // a
        {"......", "......", "......", "XXXXXX", "XX..XX", "XX..XX", "XX..XX", "XX..XX"},   // n
        {"....XX", "....XX", "....XX", "XXXXXX", "XX..XX", "XX..XX", "XX..XX", "XXXXXX"},   // d
    };
    const Theme& t = c.theme;
    const float q = px / 8.0f, total = 27.0f;
    const auto c1 = t.accent, c2 = mix(t.accent, t.info, 0.55f);
    const auto at = [&](float x) { return mix(c1, c2, std::clamp(x / total, 0.0f, 1.0f)); };
    std::vector<Node> parts;
    for (int g = 0; g < 4; ++g) {
        bool used[8][6] = {};
        for (int y = 0; y < 8; ++y) {
            for (int x = 0; x < 6;) {   // a run of lit pixels is one box; equal runs below it join it, so no seams
                if (rows[g][y][x] != 'X' || used[y][x]) { ++x; continue; }
                int e = x, y2 = y + 1;
                while (e < 6 && rows[g][y][e] == 'X') ++e;
                const auto same = [&](int yy) {
                    for (int i = std::max(x - 1, 0); i <= std::min(e, 5); ++i) if ((rows[g][yy][i] == 'X') != (i >= x && i < e)) return false;
                    return true;
                };
                while (y2 < 8 && same(y2)) ++y2;
                for (int yy = y; yy < y2; ++yy) for (int i = x; i < e; ++i) used[yy][i] = true;
                const float X = static_cast<float>(g * 7 + x), W = static_cast<float>(e - x);
                const float over = y2 < 8 ? 0.5f : 0.0f;   // under the next row: abutting boxes at fractional pixels leave a hairline
                parts.push_back((box() | size(W * q, static_cast<float>(y2 - y) * q + over) | absolute(X * q, static_cast<float>(y) * q)
                                 | linear_gradient(at(X), at(X + W), {0.0f, 0.0f}, {1.0f, 0.0f})).build());
                x = e;
            }
        }
    }
    return (z(std::move(parts)) | size(total * q, px)).build();
}

}  // namespace mayag::dsl
