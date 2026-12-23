#pragma once
// mayag::widget quad -- a filled quadrilateral as a node
//
// One antialiased 4-gon (DrawList::quad, the kernel's exact SDF), laid out
// absolutely over its bounding box. Its corners travel as fractions of that
// box, so DPI scaling and any ancestor transform map it exactly like every
// other node. What a cursor trail is drawn with: one shape, not a stack of
// ghost boxes.

#include "control.hpp"
#include "../render/draw_list.hpp"

#include <algorithm>
#include <memory>

namespace mayag::dsl {

namespace quad_detail {

struct Paint {
    float u[4], v[4];   ///< corners, as fractions of the node's frame
    Color<Srgb> col;
    Color<Srgb> col2;   ///< the ramp's far end, when `ramp`
    float gu[2]{}, gv[2]{};   ///< the ramp's ends, as fractions of the frame
    bool ramp = false;
};

inline void paint(DrawList& dl, const Rect& r, const void* user) {
    const Paint& p = *static_cast<const Paint*>(user);
    const auto at = [&](int i) { return Vec2{r.origin.x + p.u[i] * r.size.x, r.origin.y + p.v[i] * r.size.y}; };
    if (!p.ramp) { dl.quad(at(0), at(1), at(2), at(3), p.col); return; }
    const auto g = [&](int i) { return Vec2{r.origin.x + p.gu[i] * r.size.x, r.origin.y + p.gv[i] * r.size.y}; };
    dl.quad(at(0), at(1), at(2), at(3), p.col, p.col2, g(0), g(1));
}

}  // namespace quad_detail

/// The quad a-b-c-d (logical px, in its parent's coordinates), filled with a
/// linear ramp from `col` at `from` to `col2` at `to` (Oklch; one colour at
/// two alphas fades it). Any simple 4-gon, either winding; a degenerate one
/// draws nothing. `from == to`: flat `col`.
[[nodiscard]] inline Node quad_node(Vec2 a, Vec2 b, Vec2 c, Vec2 d, Color<Srgb> col, Color<Srgb> col2, Vec2 from, Vec2 to) {
    const Vec2 lo = mayag::min(mayag::min(a, b), mayag::min(c, d));
    const Vec2 hi = mayag::max(mayag::max(a, b), mayag::max(c, d));
    const float w = std::max(hi.x - lo.x, 1e-3f), h = std::max(hi.y - lo.y, 1e-3f);
    auto p = std::make_shared<quad_detail::Paint>();
    const Vec2 pts[4] = {a, b, c, d};
    for (int i = 0; i < 4; ++i) {
        p->u[i] = (pts[i].x - lo.x) / w;
        p->v[i] = (pts[i].y - lo.y) / h;
    }
    p->col = col;
    p->col2 = col2;
    p->ramp = from.x != to.x || from.y != to.y;
    const Vec2 ends[2] = {from, to};
    for (int i = 0; i < 2; ++i) {
        p->gu[i] = (ends[i].x - lo.x) / w;
        p->gv[i] = (ends[i].y - lo.y) / h;
    }
    Style s;
    s.layout.position = Positioning::absolute;
    s.layout.offset = lo;
    s.layout.width = px(w);
    s.layout.height = px(h);
    s.layout.shrink = 0.0f;
    return Node::make_canvas(&quad_detail::paint, std::shared_ptr<const void>(std::move(p)), s);
}

/// The quad a-b-c-d filled with `col`.
[[nodiscard]] inline Node quad_node(Vec2 a, Vec2 b, Vec2 c, Vec2 d, Color<Srgb> col) {
    return quad_node(a, b, c, d, col, col, a, a);
}

}  // namespace mayag::dsl
