#pragma once
// mayag touch sheet -- a question or a small form, up from the bottom edge
//
//   touch_sheet(c, "add", m.sheet, {.title = "Add a computer"}, std::move(content), std::move(actions), Close{})
//
// It comes up where the thumb is, stands above the keyboard, and goes the way
// it came: pulled down, flung, or by a tap beside it. Its state is a SwipeState
// (px below where it stands): put it at kSheetAway and go(0) to open; the
// program drops it from the view when it has settled away.
//
// Interaction: Scrolled on node_id(id) -> sheet_drag(). `close` is sent by a
// tap on what is dimmed.

#include "controls.hpp"
#include "../../app/handlers.hpp"
#include "../../core/swipe_state.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace mayag::dsl {

inline constexpr float kSheetAway = 640.0f, kSheetWide = 560.0f;   ///< where it is gone; on a wide screen it is no wider
inline constexpr float kSheetSpare = 40.0f;   ///< of it under the screen's edge, for the bounce it comes with

/// A finger's Scrolled over a sheet. True: it was thrown away.
inline bool sheet_drag(SwipeState& s, const Scrolled& e) noexcept {
    if (e.momentum) return false;
    if (e.ended) return s.held && s.release(e.velocity.y, kSheetAway * 0.5f) && (s.target = kSheetAway, true);
    if (e.delta.y != 0.0f) s.drag(e.delta.y, 0.0f, kSheetAway);
    return false;
}

struct TouchSheet {
    std::string title, body;
    std::optional<Icon> icon{};
    std::optional<Color<Srgb>> tone{};
};

template <ControlContext C, class M>
[[nodiscard]] inline Node touch_sheet(const C& c, std::string_view id, const SwipeState& s, const TouchSheet& o, std::vector<Node> content,
                                      std::vector<Node> actions, M close) {
    const Theme& t = c.theme;
    const SafeArea safe = safe_of(c);
    const float here = 1.0f - num::saturate(s.at / kSheetAway);
    std::vector<Node> in;
    in.push_back((h(box() | size(36, 4) | radius(2) | bg(t.text_disabled.fade(0.6f))) | center | width(pct(100)) | height(20)).build());
    std::vector<Node> head;
    if (o.icon) {
        const Color<Srgb> tone = o.tone.value_or(t.accent);
        head.push_back((h(Node(icon(c, *o.icon, 22.0f, tone))) | center | size(44, 44) | radius(t.radius_medium) | bg(tone.fade(0.16f))).build());
    }
    head.push_back((text_owned(o.title) | type(Tier::title) | semibold | fg(t.text_primary) | grow() | wrap_text).build());
    in.push_back((h(std::move(head)) | align(Align::center) | gap(t.spaced(14)) | width(pct(100))).build());
    if (!o.body.empty()) in.push_back((text_owned(o.body) | type(Tier::body) | fg(t.text_secondary) | wrap_text | width(pct(100))).build());
    for (Node& n : content) in.push_back(std::move(n));
    if (!actions.empty()) {
        for (Node& n : actions) n.style().layout.grow = 1.0f;   // (shares alike: a thumb finds either half)
        in.push_back((h(std::move(actions)) | gap(t.spaced(10)) | width(pct(100)) | pad(4.0f, 0.0f, 0.0f, 0.0f)).build());
    }
    Node card = (v(std::move(in)) | gap(t.spaced(16)) | width(std::min(c.size.x, kSheetWide)) | pad(4.0f, 24.0f, safe.bottom() + 20.0f + kSheetSpare, 24.0f)
                 | radius(touch::rounded(t, 28.0f), touch::rounded(t, 28.0f), 0.0f, 0.0f) | bg(t.surface) | border(touch::line_of(t).width, touch::line_of(t).color) | role(a11y::Role::dialog) | label(o.title) | id_of(id)).build();
    // (laid out past the edge, not moved there: a finger is taken where a thing is laid out)
    card.style().layout.margin.bottom = -kSheetSpare;
    return (z(box() | width(pct(100)) | height(pct(100)) | bg(colors::black.fade(0.62f * here)) | on_click(std::move(close)),
              v(spacer(), std::move(card)) | align(Align::center) | width(pct(100)) | height(pct(100)) | translate(0.0f, s.at))
            | width(pct(100)) | height(pct(100)) | focus_scope).build();
}

}  // namespace mayag::dsl
