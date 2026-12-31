#pragma once
// mayag touch tuning -- controls that change something while it is looked at
//
//   touch_slider(c, "size", {.name = "Text size", .value = "13", .at = 0.4f})    Scrolled along x -> slide_by()
//   touch_switch(c, "live", {.name = "Live cards", .on = true})                  Clicked on node_id(id)
//   touch_choice(c, "bar", "Where it is", {"Top", "Bottom"}, 0)                  Clicked on part_id(id, i)
//   touch_swatches(c, "tint", colours, 2)                                        Clicked on part_id(id, i)
//   touch_hue(c, "hue", 300.0f)                                                  as a slider, 0..360
//   touch_chips(c, "acts", chips, 4)                                             Clicked on part_id(id, i)
//
// Every one is a whole row to the finger: a slider is dragged from anywhere on
// it, by how far the finger goes and not to where it is, so nothing jumps.

#include "controls.hpp"

#include <algorithm>
#include <array>
#include <span>
#include <string>
#include <vector>

namespace mayag::dsl {

/// Where a drag over a slider `wide` px across takes a value in lo..hi.
[[nodiscard]] constexpr float slide_by(float value, const Scrolled& e, float wide, float lo, float hi) noexcept {
    if (e.ended || e.momentum || wide <= 0.0f) return value;
    return std::clamp(value + e.delta.x / wide * (hi - lo), lo, hi);
}

struct TouchSlider {
    std::string name, value;
    float at = 0.0f;                      ///< 0..1
    std::vector<GradientStop> track{};    ///< its own colours, end to end; none: filled to the thumb
    std::optional<Color<Srgb>> thumb{};
};

template <ControlContext C>
[[nodiscard]] inline Node touch_slider(const C& c, std::string_view id, const TouchSlider& o) {
    const Theme& t = c.theme;
    const float at = num::saturate(o.at);
    constexpr float kThumb = 26.0f, kTrack = 8.0f;
    std::vector<Node> under;
    if (!o.track.empty()) {   // (a gradient has four stops at the most: one between each two of these)
        std::vector<Node> piece;
        const std::size_t n = o.track.size();
        for (std::size_t i = 0; i + 1 < n; ++i) {
            const float l = i == 0 ? 7.0f : 0.0f, r = i + 2 == n ? 7.0f : 0.0f;
            piece.push_back((box() | width(0.0f) | grow(o.track[i + 1].position - o.track[i].position) | height(kTrack + 6.0f) | radius(l, r, r, l)
                             | linear_gradient(o.track[i].color, o.track[i + 1].color, {0.0f, 0.5f}, {1.0f, 0.5f})).build());
        }
        under.push_back((h(std::move(piece)) | width(pct(100))).build());
    } else {
        std::vector<Node> bar;
        if (at > 0.0f) bar.push_back((box() | width(pct(at * 100.0f)) | height(kTrack) | radius(4) | bg(t.accent)).build());
        under.push_back((h(std::move(bar)) | width(pct(100)) | height(kTrack) | radius(4) | bg(t.overlay)).build());
    }
    return (v(h(text_owned(o.name) | type(Tier::body) | fg(t.text_primary) | grow() | shrink() | ellipsis,
                text_owned(o.value) | type(Tier::small) | weight(FontWeight::medium) | fg(t.text_secondary)) | align(Align::center) | width(pct(100)),
              z(v(std::move(under)) | justify(Justify::center) | width(pct(100)) | height(kThumb),
                h(box() | grow(at) | height(1),
                  box() | size(kThumb, kThumb) | shrink(0.0f) | radius(touch::rounded(t, kThumb * 0.5f)) | bg(o.thumb.value_or(t.accent)) | border(3.0f, t.text_primary)
                      | shadow(8.0f, colors::black.fade(0.35f), {0.0f, 2.0f}),
                  box() | grow(1.0f - at) | height(1)) | align(Align::center) | width(pct(100)) | height(kThumb))
                  | width(pct(100)) | height(kThumb))
            | gap(t.spaced(8)) | justify(Justify::center) | height(72) | width(pct(100)) | role(a11y::Role::slider) | a11y_value(at) | label(o.name) | id_of(id)).build();
}

/// Every hue at one lightness, as a slider's track.
template <ControlContext C>
[[nodiscard]] inline Node touch_hue(const C& c, std::string_view id, float hue, float lightness = 0.78f, float chroma = 0.12f) {
    std::vector<GradientStop> all;
    for (int i = 0; i <= 12; ++i) all.push_back({static_cast<float>(i) / 12.0f, Color<Oklch>{lightness, chroma, std::min(static_cast<float>(i) * 30.0f, 359.0f)}.to<Srgb>()});
    return touch_slider(c, id, {.name = "Hue", .value = std::to_string(static_cast<int>(hue)), .at = hue / 360.0f, .track = std::move(all),
                                .thumb = Color<Oklch>{lightness, chroma, hue}.to<Srgb>()});
}

struct TouchSwitch { std::string name, says; bool on = false; };

template <ControlContext C>
[[nodiscard]] inline auto touch_switch(const C& c, std::string_view id, const TouchSwitch& o) {
    const Theme& t = c.theme;
    std::vector<Node> words;
    words.push_back((text_owned(o.name) | type(Tier::body) | fg(t.text_primary) | ellipsis | width(pct(100))).build());
    if (!o.says.empty()) words.push_back((text_owned(o.says) | type(Tier::small) | fg(t.text_secondary) | wrap_text | width(pct(100))).build());
    return h(v(std::move(words)) | gap(t.spaced(3)) | grow() | shrink() | min_size(0, 0),
             h(box() | size(24, 24) | radius(touch::rounded(t, 12.0f)) | bg(o.on ? t.on_accent : t.text_secondary) | translate(o.on ? 20.0f : 0.0f, 0.0f) | transition(var::motion_emphasis))
                 | align(Align::center) | size(52, 32) | pad(4.0f) | shrink(0.0f) | radius(touch::rounded(t, 16.0f)) | bg(o.on ? t.accent : t.overlay) | transition())
         | align(Align::center) | gap(t.spaced(16)) | min_size(0, 56) | width(pct(100)) | role(a11y::Role::checkbox) | checked(o.on) | label(o.name) | id_of(id);
}

/// One of a few, all in sight.
template <ControlContext C>
[[nodiscard]] inline Node touch_choice(const C& c, std::string_view id, std::string name, std::span<const std::string_view> options, int at) {
    const Theme& t = c.theme;
    std::vector<Node> seg;
    for (std::size_t i = 0; i < options.size(); ++i) {
        const bool on = static_cast<int>(i) == at;
        seg.push_back((h(text_of(options[i]) | type(Tier::small) | weight(FontWeight::medium) | fg(on ? t.on_accent : t.text_secondary) | ellipsis)
                       | center | width(0.0f) | grow() | height(44) | radius(std::max(t.radius_small - 2.0f, 0.0f)) | bg(on ? t.accent : t.accent.fade(0.0f)) | transition()
                       | role(a11y::Role::button) | checked(on) | label(options[i]) | id_of(id, i)).build());
    }
    std::vector<Node> in;
    if (!name.empty()) in.push_back((text_owned(std::move(name)) | type(Tier::body) | fg(t.text_primary)).build());
    in.push_back((h(std::move(seg)) | gap(2.0f) | pad(2.0f) | width(pct(100)) | radius(t.radius_small) | bg(t.surface_raised) | border(touch::line_of(t).width, touch::line_of(t).color)).build());
    return (v(std::move(in)) | gap(t.spaced(8)) | width(pct(100)) | pad(6.0f, 0.0f)).build();
}

template <ControlContext C>
[[nodiscard]] inline Node touch_swatches(const C& c, std::string_view id, std::span<const Color<Srgb>> all, int at) {
    (void)c;
    std::vector<Node> in;
    for (std::size_t i = 0; i < all.size(); ++i) {
        const bool on = static_cast<int>(i) == at;
        in.push_back((h(box() | size(on ? 24.0f : 32.0f, on ? 24.0f : 32.0f) | radius(16) | bg(all[i]) | transition()) | center | size(36, 36) | radius(18)
                      | border(2.0f, on ? all[i] : all[i].fade(0.0f)) | role(a11y::Role::button) | checked(on) | label("Colour " + std::to_string(i + 1))).build());
        in.back() = (h(std::move(in.back())) | center | height(touch::kTarget) | width(0.0f) | grow() | id_of(id, i)).build();
    }
    return (h(std::move(in)) | width(pct(100))).build();
}

struct TouchChip { std::string cap{}, says{}; std::optional<Icon> icon{}; bool on = false; };

/// Many small things to pick from, `columns` across, all of one size.
template <ControlContext C>
[[nodiscard]] inline Node touch_chips(const C& c, std::string_view id, std::span<const TouchChip> chips, int columns, std::size_t first = 0) {
    const Theme& t = c.theme;
    const auto n = static_cast<std::size_t>(std::max(columns, 1));
    std::vector<Node> rows;
    for (std::size_t i = 0; i < chips.size(); i += n) {
        std::vector<Node> row;
        for (std::size_t k = i; k < i + n; ++k) {
            if (k >= chips.size()) { row.push_back((box() | width(0.0f) | grow() | height(1)).build()); continue; }   // (the last row's are as wide as the others')
            const TouchChip& x = chips[k];
            const Color<Srgb> ink = x.on ? t.on_accent : t.text_primary;
            row.push_back((h(x.icon ? Node(icon(c, *x.icon, 18.0f, ink)) : (text_owned(x.cap) | type(Tier::small) | weight(FontWeight::medium) | fg(ink) | ellipsis | shrink() | min_size(0, 0)).build())
                           | center | width(0.0f) | grow() | min_size(0, 0) | clip | height(touch::kTarget) | pad(0.0f, 6.0f) | radius(t.radius_small) | bg(x.on ? t.accent : t.surface_raised) | border(touch::line_of(t).width, touch::line_of(t).color)
                           | when(state::pressed, bg(x.on ? t.accent_active : t.overlay)) | transition()
                           | role(a11y::Role::button) | checked(x.on) | label(x.says.empty() ? x.cap : x.says) | id_of(id, first + k)).build());
        }
        rows.push_back((h(std::move(row)) | gap(8.0f) | width(pct(100))).build());
    }
    return (v(std::move(rows)) | gap(8.0f) | width(pct(100))).build();
}

struct TouchScheme {
    std::string name;
    Color<Srgb> paper{}, ink{}, accent{};
    std::array<Color<Srgb>, 6> tones{};
    bool on = false;
};

/// A set of colours, shown in itself: its name in its ink on its paper.
template <ControlContext C>
[[nodiscard]] inline auto touch_scheme(const C& c, std::string_view id, std::size_t part, const TouchScheme& o) {
    const Theme& t = c.theme;
    std::vector<Node> dots;
    for (const auto& x : o.tones) dots.push_back((box() | size(8, 8) | radius(4) | bg(x)).build());
    return v(h(box() | size(18, 4) | radius(2) | bg(o.accent), box() | size(10, 4) | radius(2) | bg(o.ink.fade(0.5f))) | gap(4.0f),
             spacer(), text_owned(o.name) | type(Tier::small) | semibold | fg(o.ink) | ellipsis | width(pct(100)), h(std::move(dots)) | gap(4.0f))
         | gap(t.spaced(6)) | width(0.0f) | grow() | height(84) | pad(12.0f) | radius(t.radius_small) | bg(o.paper)
         | border(o.on ? 3.0f : 1.0f, o.on ? t.accent : t.border) | when(state::pressed, scale(0.97f)) | moves | transition()
         | role(a11y::Role::button) | checked(o.on) | label(o.name) | id_of(id, part);
}

/// A heading between tuning rows, and what to know about them.
template <ControlContext C>
[[nodiscard]] inline Node touch_caption(const C& c, std::string words, std::string more = {}) {
    const Theme& t = c.theme;
    std::vector<Node> in;
    in.push_back((text_owned(std::move(words)) | type(Tier::body) | semibold | fg(t.text_primary) | wrap_text | width(pct(100))).build());
    if (!more.empty()) in.push_back((text_owned(std::move(more)) | type(Tier::small) | fg(t.text_secondary) | wrap_text | width(pct(100))).build());
    return (v(std::move(in)) | gap(t.spaced(4)) | width(pct(100)) | pad(8.0f, 0.0f, 0.0f, 0.0f)).build();
}

}  // namespace mayag::dsl
