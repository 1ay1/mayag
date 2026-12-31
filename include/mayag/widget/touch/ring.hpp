#pragma once
// mayag touch ring -- a hold, a slide, let go: one of a few things, by direction
//
//   on(MouseDown, click_count 2 on the pad)  m.ring.begin(at)
//   on(MouseMove)                            m.ring.move(at)
//   on(MouseUp)                              m.ring.pick(n), then m.ring.end()
//   view                                     if (m.ring.seen()) layers.push_back(touch_ring(c, "ring", m.ring, items))
//
// The ring opens above the thumb, not under it, so nothing of it is covered;
// what counts is only which way the thumb went from where it was put down. So
// it works in a corner, where half of a ring would be off the glass, and once a
// direction is known the hold and the flick are one move, made without looking.
//
// touch_ring_map() is the same ring lying still, its places to be tapped: for
// a page where they are chosen.

#include "controls.hpp"

#include <cmath>
#include <numbers>
#include <string>
#include <vector>

namespace mayag::dsl {

struct RingItem {
    std::string cap;             ///< what stands on it
    std::string says;            ///< its name, told in the middle
    std::optional<Icon> icon{};  ///< instead of the cap
};

struct RingState {
    static constexpr float kReach = 24.0f;   ///< px the finger goes before it means anything
    bool  open = false;
    Vec2  from{}, finger{};
    float shown = 0.0f;                      ///< 0..1: on its way in, or out

    friend constexpr bool operator==(const RingState&, const RingState&) = default;

    constexpr void begin(Vec2 at) noexcept { open = true; from = finger = at; }
    constexpr void move(Vec2 at) noexcept { if (open) finger = at; }
    constexpr void end() noexcept { open = false; }
    [[nodiscard]] constexpr bool seen() const noexcept { return open || shown > 0.0f; }
    [[nodiscard]] constexpr bool moving() const noexcept { return open ? shown < 1.0f : shown > 0.0f; }
    void step(float dt) noexcept {
        const float to = open ? 1.0f : 0.0f;
        shown += (to - shown) * (1.0f - std::exp(-dt * 22.0f));
        if (std::abs(to - shown) < 0.01f) shown = to;
    }
    /// Which of `n` the finger is toward, the first at the top and on
    /// clockwise. -1: still in the middle, where letting go does nothing.
    [[nodiscard]] int pick(std::size_t n) const noexcept {
        const Vec2 d = finger - from;
        if (n == 0 || std::hypot(d.x, d.y) < kReach) return -1;
        constexpr float turn = 2.0f * std::numbers::pi_v<float>;
        const float each = turn / static_cast<float>(n);
        const float a = std::atan2(d.x, -d.y);
        return static_cast<int>(std::lround((a < 0.0f ? a + turn : a) / each)) % static_cast<int>(n);
    }
};

struct TouchRing {
    float radius = 112.0f;   ///< to its rim
};

namespace ring_detail {

inline constexpr float kCap = 52.0f;

/// The disc and what is on it, `2 * radius` square. `each(i)` finishes a place.
template <ControlContext C, class Each>
[[nodiscard]] inline Node disc(const C& c, const std::vector<RingItem>& items, int at, float radius_, Vec2 knob, std::string middle, bool live, Each&& each) {
    const Theme& t = c.theme;
    const float d = radius_ * 2.0f, orbit = radius_ - kCap * 0.5f - 8.0f;
    std::vector<Node> on;
    on.push_back((box() | size(d, d) | radius(radius_) | bg(t.surface) | border(touch::edge_of(t).width, touch::edge_of(t).color)
                  | shadow(48.0f, colors::black.fade(0.45f), {0.0f, 12.0f})).build());
    for (std::size_t i = 0; i < items.size(); ++i) {
        const float a = 2.0f * std::numbers::pi_v<float> * static_cast<float>(i) / static_cast<float>(items.size());
        const bool hot = static_cast<int>(i) == at;
        const Color<Srgb> ink = hot ? t.on_accent : t.text_primary;
        const RingItem& r = items[i];
        Node face = r.icon ? Node(icon(c, *r.icon, 20.0f, ink))
                           : (text_owned(r.cap) | type(Tier::small) | semibold | fg(ink) | ellipsis | max_size(kCap - 8.0f, kCap)).build();
        on.push_back(each(i, h(std::move(face)) | center | size(kCap, kCap) | radius(kCap * 0.5f) | bg(hot ? t.accent : t.surface_raised)
                                 | absolute(radius_ + std::sin(a) * orbit - kCap * 0.5f, radius_ - std::cos(a) * orbit - kCap * 0.5f)
                                 | scale(hot && live ? 1.16f : 1.0f) | moves | transition()));
    }
    const float hub = std::max((orbit - kCap * 0.5f - 6.0f) * 2.0f, 40.0f);
    if (live && at < 0)   // the thumb's own place, told where it can be seen, until it means something
        on.push_back((box() | size(12, 12) | radius(6) | bg(t.accent) | absolute(radius_ - 6.0f + knob.x, radius_ - 6.0f + knob.y)).build());
    if (!middle.empty())
        on.push_back((h(text_owned(std::move(middle)) | type(Tier::small) | semibold | fg(t.text_primary) | text_align(TextAlign::center) | wrap_text | width(pct(100)))
                      | center | size(hub, hub) | absolute(radius_ - hub * 0.5f, radius_ - hub * 0.5f)).build());
    return (z(std::move(on)) | size(d, d)).build();
}

}  // namespace ring_detail

/// The ring over everything, as the finger that holds it has it.
template <ControlContext C>
[[nodiscard]] inline Node touch_ring(const C& c, std::string_view id, const RingState& s, const std::vector<RingItem>& items, TouchRing o = {}) {
    const SafeArea safe = safe_of(c);
    const float r = o.radius;
    const float x = std::clamp(s.from.x, r + 12.0f, std::max(r + 12.0f, c.size.x - r - 12.0f));
    const float y = std::max(s.from.y - r - 44.0f, safe.edges.top + r + 12.0f);
    const int at = s.pick(items.size());
    const Vec2 d = s.finger - s.from;
    const float far = std::hypot(d.x, d.y), keep = far > 22.0f ? 22.0f / far : 1.0f;
    Node ring = ring_detail::disc(c, items, at, r, Vec2{d.x * keep, d.y * keep}, at >= 0 ? items[static_cast<std::size_t>(at)].says : std::string{}, true,
                                  [](std::size_t, auto cap) { return cap.build(); });
    return (z(box() | width(pct(100)) | height(pct(100)) | bg(colors::black.fade(0.42f)),
              h(std::move(ring)) | absolute(x - r, y - r) | size(2.0f * r, 2.0f * r) | scale(0.72f + 0.28f * s.shown) | moves)
            | width(pct(100)) | height(pct(100)) | opacity(s.shown) | role(a11y::Role::dialog) | label("Ring") | id_of(id)).build();
}

/// The ring lying still; Clicked on part_id(id, i). `at`: the place being changed.
template <ControlContext C>
[[nodiscard]] inline Node touch_ring_map(const C& c, std::string_view id, const std::vector<RingItem>& items, int at, TouchRing o = {}) {
    return ring_detail::disc(c, items, at, o.radius, {}, at >= 0 && at < static_cast<int>(items.size()) ? items[static_cast<std::size_t>(at)].says : std::string{}, false,
                             [&](std::size_t i, auto cap) { return (std::move(cap) | role(a11y::Role::button) | selected(static_cast<int>(i) == at) | label(items[i].says) | id_of(id, i)).build(); });
}

}  // namespace mayag::dsl
