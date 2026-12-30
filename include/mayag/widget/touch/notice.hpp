#pragma once
// mayag touch notices -- what happened, and what stands in the way
//
//   touch_notice(c, "n", {.words = "Tab closed", .action = "Undo"})        floats, for a moment
//   touch_banner(c, "b", {.icon = Icon::plug, .title = "Reconnecting"})     stays, in the page
//
// Interaction: Clicked on node_id(id) runs the action.

#include "controls.hpp"

#include <string>

namespace mayag::dsl {

struct TouchNotice { std::string words, action; std::optional<Icon> icon{}; };

/// One line over the page. Inverted, so it is told from everything under it.
template <ControlContext C>
[[nodiscard]] inline Node touch_notice(const C& c, std::string_view id, const TouchNotice& n) {
    const Theme& t = c.theme;
    const Color<Srgb> paper = t.text_primary, ink = t.background;
    std::vector<Node> in;
    if (n.icon) in.push_back(Node(icon(c, *n.icon, 18.0f, ink)));
    in.push_back((text_owned(n.words) | type(Tier::small) | weight(FontWeight::medium) | fg(ink) | grow() | shrink() | ellipsis).build());
    if (!n.action.empty())
        in.push_back((h(text_owned(n.action) | type(Tier::small) | semibold | fg(legible(t.accent, paper, 4.5f))) | center | height(touch::kTarget) | pad(0.0f, 12.0f)
                      | role(a11y::Role::button) | label(n.action) | id_of(id)).build());
    return (h(std::move(in)) | align(Align::center) | gap(t.spaced(10)) | height(52.0f) | pad(0.0f, n.action.empty() ? 20.0f : 8.0f, 0.0f, 20.0f) | width(pct(100))
            | radius(t.radius_medium) | bg(paper) | starting(opacity(0.0f), translate(0.0f, 16.0f)) | transition()).build();
}

struct TouchBanner { Icon icon = Icon::info; std::string title, body, action; std::optional<Color<Srgb>> tone{}; };

/// Something to know or to do, on a wash of its own colour.
template <ControlContext C>
[[nodiscard]] inline Node touch_banner(const C& c, std::string_view id, const TouchBanner& b) {
    const Theme& t = c.theme;
    const Color<Srgb> tone = b.tone.value_or(t.warning);
    std::vector<Node> in, all;
    in.push_back(Node(icon(c, b.icon, 20.0f, tone)));
    in.push_back((text_owned(b.title) | type(Tier::body) | weight(FontWeight::medium) | fg(t.text_primary) | wrap_text | grow() | shrink() | min_size(0, 0)).build());
    if (!b.action.empty())
        in.push_back((h(text_owned(b.action) | type(Tier::small) | semibold | fg(t.readable(tone))) | center | shrink(0.0f) | height(touch::kTarget) | pad(0.0f, 14.0f) | radius(t.radius_large)
                      | bg(tone.fade(0.16f)) | role(a11y::Role::button) | label(b.action) | id_of(id)).build());
    all.push_back((h(std::move(in)) | align(Align::center) | gap(t.spaced(12)) | width(pct(100))).build());
    // (under both, and not beside the action: a long word in half the width would make a tower)
    if (!b.body.empty()) all.push_back((v(text_owned(b.body) | type(Tier::small) | fg(t.text_secondary) | wrap_text | width(pct(100))) | width(pct(100)) | pad(0.0f, 4.0f, 0.0f, 0.0f)).build());
    return (v(std::move(all)) | justify(Justify::center) | gap(t.spaced(6)) | pad(12.0f, 12.0f, 12.0f, 16.0f) | min_size(0, 64) | width(pct(100)) | radius(t.radius_large)
            | bg(tone.fade(0.10f))).build();
}

/// Where one is among `n`, for pages swiped between.
template <ControlContext C>
[[nodiscard]] inline Node touch_dots(const C& c, std::size_t n, std::size_t at) {
    const Theme& t = c.theme;
    std::vector<Node> d;
    for (std::size_t i = 0; i < n && n > 1 && n <= 9; ++i)
        d.push_back((box() | size(i == at ? 18.0f : 6.0f, 6.0f) | radius(3) | bg(i == at ? t.accent : t.text_disabled.fade(0.6f)) | transition()).build());
    return (h(std::move(d)) | gap(5.0f) | align(Align::center)).build();
}

}  // namespace mayag::dsl
