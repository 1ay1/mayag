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
};

inline void paint(DrawList& dl, const Rect& r, const void* user) {
    const Paint& p = *static_cast<const Paint*>(user);
    const auto at = [&](int i) { return Vec2{r.origin.x + p.u[i] * r.size.x, r.origin.y + p.v[i] * r.size.y}; };
    dl.quad(at(0), at(1), at(2), at(3), p.col);
}

}  // namespace quad_detail

/// The quad a-b-c-d (logical px, in its parent's coordinates), filled with
/// `col`. Any simple 4-gon, either winding; a degenerate one draws nothing.
[[nodiscard]] inline Node quad_node(Vec2 a, Vec2 b, Vec2 c, Vec2 d, Color<Srgb> col) {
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
    Style s;
    s.layout.position = Positioning::absolute;
    s.layout.offset = lo;
    s.layout.width = px(w);
    s.layout.height = px(h);
    s.layout.shrink = 0.0f;
    return Node::make_canvas(&quad_detail::paint, std::shared_ptr<const void>(std::move(p)), s);
}

}  // namespace mayag::dsl
