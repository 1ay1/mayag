#pragma once
// mayag touch grips and find bar -- a selection's two ends, and looking for words
//
//   touch_grip(c, "sel", part, at)      part 0 the start, 1 the end: hangs from `at`, the foot of the edge it moves
//   touch_find(c, "find", m.find, {.at = 3, .of = 17}) | ...
//
// A finger hides what it points at, so a grip hangs below the text and is
// dragged by its tail: GripDrag keeps the distance between the two. Each leans
// away from the text it holds, so the two of a short word stay apart.
//
// Interaction: Scrolled on part_id(id, part) -> GripDrag::to(). The find bar:
// Clicked on part_id(id, part_dec) for the one before, part_inc for the next,
// part_done to close; its field is node_id(id).

#include "controls.hpp"
#include "studio.hpp"

#include <string>
#include <vector>

namespace mayag::dsl {

inline constexpr float kGrip = 48.0f;   ///< a grip's target, a square
/// Where along its top the edge is that it moves.
[[nodiscard]] constexpr float grip_edge(std::size_t part) noexcept { return part == 0 ? 36.0f : 12.0f; }

/// A finger on a grip: what it points at.
struct GripDrag {
    Vec2 off{};
    /// `e` is the drag's first event, `at` where the grip hung then.
    void begin(const Scrolled& e, std::size_t part, Vec2 at) noexcept { const Vec2 began{at.x - grip_edge(part) + e.local.x, at.y + e.local.y}; off = at - began; }
    [[nodiscard]] Vec2 to(const Scrolled& e) const noexcept { return e.at + off; }
};

template <ControlContext C>
[[nodiscard]] inline Node touch_grip(const C& c, std::string_view id, std::size_t part, Vec2 at, std::string_view says) {
    const Theme& t = c.theme;
    constexpr float ball = 22.0f, r = ball * 0.5f;
    const float x = grip_edge(part);
    return (h((box() | size(ball, ball) | (part == 0 ? radius(r, 0.0f, r, r) : radius(0.0f, r, r, r)) | bg(t.accent)).build())
            | size(kGrip, kGrip) | pad(1.0f, 0.0f, 0.0f, part == 0 ? x - ball : x) | absolute(at.x - x, at.y) | role(a11y::Role::slider) | label(says) | id_of(id, part)).build();
}

struct TouchFind {
    std::size_t at = 0, of = 0;   ///< the match shown, of how many
    std::string placeholder = "Find";
};

template <ControlContext C>
[[nodiscard]] inline Node touch_find(const C& c, std::string_view id, const TextEditState& words, const TouchFind& o) {
    const Theme& t = c.theme;
    const bool some = o.of > 0;
    const auto press = [&](std::size_t part, Icon i, std::string_view says, bool can) {
        return (h(Node(icon(c, i, 20.0f, can ? t.text_primary : t.text_disabled))) | center | size(44, touch::kTarget) | shrink(0.0f) | radius(t.radius_small)
                | when(state::pressed, bg(t.overlay)) | transition() | role(a11y::Role::button) | label(says) | id_of(id, part)).build();
    };
    std::string count = words.text.empty() ? "" : some ? std::to_string(o.at) + "/" + std::to_string(o.of) : "None";
    return (h(v(touch_field(c, id, words, {.placeholder = o.placeholder, .active = true})) | width(0.0f) | grow(),
              text_owned(std::move(count)) | type(Tier::small) | fg(some || words.text.empty() ? t.text_secondary : t.danger) | shrink(0.0f),
              press(part_dec, Icon::chevron_up, "The one before", some), press(part_inc, Icon::chevron_down, "The next", some), press(part_done, Icon::close, "Close", true))
            | align(Align::center) | gap(t.spaced(4)) | pad(8.0f) | width(pct(100)) | radius(t.radius_large) | bg(t.surface) | border(touch::line_of(t).width, touch::line_of(t).color)).build();
}

}  // namespace mayag::dsl
