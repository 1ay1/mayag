#pragma once
// mayag touch motion -- how one screen becomes another
//
//   touch_push(under, page, m.page.at, screen)             a page comes in from the side
//   touch_grow(under, whole, m.grown.at, {.from = card})   a card becomes the screen, and goes back into it
//
// Both take how far along it is, 0..1, from a Presence (swipe_state.hpp): the
// same number a spring moves and the system's back gesture holds, so a finger
// takes either in the middle of its way and it goes on from there.
//
// What is under moves too, and darkens: two sheets of paper, not a slide show.

#include "controls.hpp"

#include <algorithm>
#include <utility>
#include <vector>

namespace mayag::dsl {

/// `page` over `under`, `t` of the way there. (A page whose rows come after it, one after the other: TouchPage::there.)
[[nodiscard]] inline Node touch_push(Node under, Node page, float t, Vec2 screen) {
    const float x = (1.0f - t) * screen.x, in = num::saturate(t);
    std::vector<Node> all;
    all.push_back((v(node(std::move(under))) | width(pct(100)) | height(pct(100)) | translate(-0.24f * screen.x * in, 0.0f) | moves).build());
    all.push_back((box() | width(pct(100)) | height(pct(100)) | bg(colors::black.fade(0.42f * in))).build());
    if (x > 0.0f) {   // (its edge's shadow; none once it is home)
        constexpr float kDeep = 28.0f;
        all.push_back((box() | size(kDeep, screen.y) | absolute(x - kDeep, 0.0f) | linear_gradient(colors::black.fade(0.0f), colors::black.fade(0.34f), {0.0f, 0.0f}, {1.0f, 0.0f})).build());
    }
    all.push_back((v(node(std::move(page))) | width(pct(100)) | height(pct(100)) | translate(x, 0.0f) | moves).build());
    return (z(std::move(all)) | width(pct(100)) | height(pct(100)) | clip).build();
}

struct TouchGrow {
    Rect  from{};            ///< the card, where it lies
    Vec2  screen{};
    float corner = 0.0f;     ///< the card's
    float head = 0.0f;       ///< px of `whole` above what the card shows of it: they come in as it opens
    float inset = 0.0f;      ///< px from the card's edge to what it shows, on the left and on top
};

/// 1/this of the way is where the card and the one it came out of change places: nearer than that their words lie on each other.
inline constexpr float kTouchLands = 28.0f;

/// A card that becomes the screen: its frame opens to the edges, and what is in
/// it, as wide as the frame at every moment, is `whole` from the start. The card
/// is a picture of the same thing, so there is nothing to fade but its rim.
///
/// It opens sideways a little before it opens downward, and is lifted off what
/// is under it while it is on its way: a thing with some weight, not a zoom.
[[nodiscard]] inline Node touch_grow(Node under, Node whole, float t, const TouchGrow& o) {
    const float in = num::saturate(t), first = t + 0.32f * in * (1.0f - in);
    const auto mix_ = [](float a, float b, float k) { return a + (b - a) * k; };
    const Rect r{{mix_(o.from.origin.x, 0.0f, first), mix_(o.from.origin.y, 0.0f, t)}, {std::max(mix_(o.from.size.x, o.screen.x, first), 1.0f), std::max(mix_(o.from.size.y, o.screen.y, t), 1.0f)}};
    const float s = r.size.x / std::max(o.screen.x, 1.0f), round = o.corner * (1.0f - in * in);
    // (a clip is square: the ground `whole` lies on is this one's own, which has corners)
    Fill ground{};
    if (whole.style().fill.visible()) ground = std::exchange(whole.style().fill, Fill{});
    else if (!whole.children().empty()) ground = std::exchange(whole.children().front().style().fill, Fill{});   // (what lies over it, a light along the edge, is beside it)
    // (a transform is about the middle: this keeps the top left corner where the card has it, `head` above it)
    const Vec2 to{(s - 1.0f) * o.screen.x * 0.5f + o.inset * (1.0f - in), (s - 1.0f) * o.screen.y * 0.5f - (o.head * s - o.inset) * (1.0f - in)};
    const float back = 1.0f - 0.09f * in, lifted = 4.0f * in * (1.0f - in);
    std::vector<Node> all;
    all.push_back((v(node(std::move(under))) | width(pct(100)) | height(pct(100)) | transform(Affine::scaling({back, back})) | moves).build());
    all.push_back((box() | width(pct(100)) | height(pct(100)) | bg(colors::black.fade(0.5f * in))).build());
    all.push_back((z(v(node(std::move(whole))) | width(o.screen.x) | height(o.screen.y) | absolute(0.0f, 0.0f) | transform(Affine::translation(to) * Affine::scaling({s, s})) | moves)
                   | size(r.size.x, r.size.y) | absolute(r.origin.x, r.origin.y) | radius(round) | clip | shadow(36.0f * lifted, colors::black.fade(0.5f * lifted), {0.0f, 12.0f * lifted}) | opacity(num::saturate(t * kTouchLands))).build());
    all.back().style().fill = ground;
    return (z(std::move(all)) | width(pct(100)) | height(pct(100)) | clip).build();
}

}  // namespace mayag::dsl
