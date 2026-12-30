#pragma once
// mayag touch scrollbar -- how far one has read, and a hold on it
//
//   touch_scrollbar(c, "bar", {.room = z, .at = 0.4f, .part = 0.1f, .lit = m.lit, .grown = m.grown, .says = "make test"})
//
// A line at the edge while something scrolls, and gone after. It is thin to see
// and wide to touch: taken hold of it swells, its track comes up with a mark
// for everything worth finding on it, and what is there is said beside the
// finger, which hides it.
//
// Interaction: Scrolled on node_id(id): the thumb is BarSpan::of(), and a
// finger `off` px below its top at `y` means BarSpan::at(y - off); `off` is
// where in the target it came down, less BarSpan::kReach.

#include "controls.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace mayag::dsl {

/// Where a bar's thumb is on its track, px.
struct BarSpan {
    static constexpr float kEnds = 8.0f, kLeast = 52.0f;   ///< room at either end; a thumb is no shorter: a finger has to find it
    static constexpr float kReach = 8.0f;                  ///< its target goes on by this much, over it and under it
    float track = 0.0f, y = 0.0f, tall = 0.0f;
    [[nodiscard]] static constexpr BarSpan of(float room, float at, float part) noexcept {
        BarSpan b;
        b.track = std::max(room - 2.0f * kEnds, 1.0f);
        b.tall = std::min(std::max(b.track * num::saturate(part), kLeast), b.track);
        b.y = kEnds + (b.track - b.tall) * num::saturate(at);
        return b;
    }
    /// How far down its way a thumb with its top at `top` is, 0..1.
    [[nodiscard]] constexpr float at(float top) const noexcept { return track > tall ? num::saturate((top - kEnds) / (track - tall)) : 0.0f; }
};

struct BarMark { float at = 0.0f; Color<Srgb> tone{}; };   ///< 0 the oldest, 1 the newest
struct TouchScrollbar {
    Vec2  room{};
    float at = 1.0f, part = 1.0f;
    float lit = 1.0f;      ///< it is there, 0..1
    float grown = 0.0f;    ///< it is held, 0..1
    std::string says{}, more{};
    float beside = 0.0f;   ///< px of the edge that something drawn there takes: what is said stands clear of it
    std::vector<BarMark> marks{};
};

template <ControlContext C>
[[nodiscard]] inline Node touch_scrollbar(const C& c, std::string_view id, const TouchScrollbar& o) {
    constexpr float kTarget = 36.0f;
    const Theme& t = c.theme;
    const BarSpan b = BarSpan::of(o.room.y, o.at, o.part);
    const float g = num::saturate(o.grown), wide = 4.0f + 6.0f * g, right = o.room.x - 5.0f;
    std::vector<Node> all;
    if (g > 0.01f) {
        all.push_back((box() | size(2.0f, b.track) | absolute(right - wide * 0.5f - 1.0f, BarSpan::kEnds) | radius(1.0f) | bg(t.text_primary.fade(0.16f * g))).build());
        for (const BarMark& m : o.marks)
            all.push_back((box() | size(4.0f + 8.0f * g, 2.0f) | absolute(right - wide * 0.5f - (4.0f + 8.0f * g) * 0.5f, BarSpan::kEnds + b.track * num::saturate(m.at) - 1.0f) | radius(1.0f) | bg(m.tone.fade(0.75f * g))).build());
    }
    all.push_back((box() | size(wide, b.tall) | absolute(right - wide, b.y) | radius(wide * 0.5f) | bg(mix(t.text_secondary, t.accent, g).fade(0.55f + 0.45f * g))
                   | border(1.0f, t.background.fade(0.5f))).build());
    if (g > 0.05f && !o.says.empty()) {
        const float tall = o.more.empty() ? 40.0f : 56.0f, y = std::clamp(b.y + b.tall * 0.5f - tall * 0.5f, 4.0f, std::max(o.room.y - tall - 4.0f, 4.0f));
        std::vector<Node> in;
        in.push_back((text_owned(o.says) | type(Tier::small) | semibold | fg(t.text_primary) | ellipsis | width(pct(100))).build());
        if (!o.more.empty()) in.push_back((text_owned(o.more) | type(Tier::small) | fg(t.text_secondary) | ellipsis | width(pct(100))).build());
        const float w = std::min(o.room.x - 72.0f - o.beside, 220.0f);
        all.push_back((v(std::move(in)) | justify(Justify::center) | gap(2.0f) | pad(0.0f, 14.0f) | size(w, tall) | absolute(right - 26.0f - o.beside - w + 14.0f * (1.0f - g), y)
                       | radius(touch::rounded(t, 14.0f)) | bg(t.surface_raised) | border(touch::line_of(t).width, touch::line_of(t).color) | shadow(18.0f, colors::black.fade(0.3f), {0.0f, 4.0f}) | opacity(g)).build());
    }
    if (o.lit > 0.3f)   // (what is not seen takes no finger from what is under it)
        all.push_back((box() | size(kTarget, b.tall + 2.0f * BarSpan::kReach) | absolute(o.room.x - kTarget, b.y - BarSpan::kReach) | role(a11y::Role::slider) | a11y_value(num::saturate(o.at)) | label("How far one has read") | id_of(id)).build());
    return (z(std::move(all)) | size(o.room.x, o.room.y) | absolute(0.0f, 0.0f) | opacity(num::saturate(o.lit))).build();
}

}  // namespace mayag::dsl
