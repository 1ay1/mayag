#pragma once
// mayag::widget color_picker — the parts of a colour editor, in Oklch.
//
// Oklch is lightness, chroma and hue on a perceptual scale: equal steps look
// equal, a lighter colour keeps its hue, and contrast can be reasoned about
// from L alone. Every part here edits one OklchPick and reports the value
// under the pointer; the app keeps the value (and so the hue through a
// grey, where a colour has none of its own).
//
//   color_ramp(stops, w, h)                       any number of stops as one strip
//   color_area(c, id, okhsv, on, {...})           the design-tool square: saturation x value at a
//                                                 hue, in Okhsv (perceptual, full to its corners)
//   hue_slider(c, id, okhsv, on, {...})           Okhsv's hue, evenly stepped
//   gradient_slider(c, id, stops, at, knob, on, name)  any one axis as a bar and a knob
//   color_plane(c, id, v, on, {...})              lightness x chroma at the hue; past sRGB's edge
//                                                 the plane is empty, so the gamut is its shape
//   color_channel(c, id, ColorChannel::hue, v, on, {...})
//                                                 one axis as a strip in its true colours, a knob
//                                                 filled with the colour itself
//   color_chip(c, base, i, colour, {...})         a palette slot: its label legible on it, a ring
//                                                 outside when chosen, a mark when it reads poorly
//   contrast_readout(c, text, ground)             WCAG 2 ratio and grade, APCA Lc
//   hex_well(c, id, colour, draft)                the colour and its hex; a draft (being typed)
//                                                 shows its digits and a caret
//
// Interaction: `on(OklchPick next, bool held)` returns the app's message;
// held is true on press and drag, false on release (the end of one edit --
// one undo step). Ids: color_plane / color_channel are `id`; chips are
// part_id(base, i).

#include "color_swatch.hpp"
#include "control.hpp"
#include "icons.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mayag::dsl {

/// The colour being edited, in Oklch: L 0..1, C 0..~0.37, h degrees.
struct OklchPick {
    float l = 0.5f, c = 0.0f, h = 0.0f;
    [[nodiscard]] Color<Srgb> srgb() const noexcept { return gamut_map(oklch(l, c, h)); }
    /// From a colour; a grey (no hue of its own) keeps `keep_h`.
    [[nodiscard]] static OklchPick of(Color<Srgb> s, float keep_h = 0.0f) noexcept {
        const auto v = s.to<Oklch>();
        return {v.c0, v.c1, v.c1 > 0.002f ? v.c2 : keep_h};
    }
    friend constexpr bool operator==(const OklchPick&, const OklchPick&) = default;
};

/// A strip through any number of stops. The renderer's gradients take two
/// stops, so each neighbouring pair is a box of its own; interpolated in
/// sRGB, as the stops are already the colours wanted (and a grey stop has no
/// hue for an Oklch sweep to start from).
[[nodiscard]] inline Node color_ramp(std::span<const GradientStop> stops, float w, float h) {
    std::vector<Node> parts;
    for (std::size_t i = 0; i + 1 < stops.size(); ++i) {
        const float a = stops[i].position * w, b = stops[i + 1].position * w;
        if (b <= a) continue;
        parts.push_back((box() | size(b - a + 0.75f, h)   // a hair over: no seam between neighbours
                         | linear_gradient(stops[i].color, stops[i + 1].color, {0.0f, 0.5f}, {1.0f, 0.5f}) | srgb_interpolation
                         | absolute(a, 0.0f)).build());
    }
    return (z(std::move(parts)) | size(w, h)).build();
}

// ── the plane ─────────────────────────────────────────────────────────────

struct ColorPlaneProps {
    float width = 240.0f, height = 160.0f;
    float max_chroma = 0.37f;   ///< the right edge: past sRGB's most saturated colour (blue, ~0.31)
    int   rows = 96;            ///< bands of lightness, each a strip to the gamut's edge
};

/// Lightness (up) by chroma (right) at the pick's hue. The colours sRGB has
/// fill it; beyond the gamut the plane is empty -- so its shape is the
/// gamut's, and a pick dragged past the edge lands on it (gamut_map).
template <ControlContext C, class On>
[[nodiscard]] inline Node color_plane(const C& c, std::string_view id, const OklchPick& v, On on, const ColorPlaneProps& p = {}) {
    const Theme& t = c.theme;
    const auto nid = node_id(id);
    const bool hot = c.hovered(nid) || c.pressed(nid);
    const float W = p.width, H = p.height, rh = H / static_cast<float>(std::max(p.rows, 1));
    std::vector<Node> parts;
    parts.reserve(static_cast<std::size_t>(p.rows) * 4 + 4);
    for (int y = 0; y < p.rows; ++y) {
        const float l = 1.0f - (static_cast<float>(y) + 0.5f) / static_cast<float>(p.rows);
        const float cmax = std::min(max_srgb_chroma(l, v.h), p.max_chroma);
        const float w = std::max(cmax / p.max_chroma * W, 1.0f);
        std::array<GradientStop, 5> st{};
        for (std::size_t i = 0; i < st.size(); ++i) {
            const float f = static_cast<float>(i) / static_cast<float>(st.size() - 1);
            st[i] = {f, gamut_map(oklch(l, f * cmax, v.h))};
        }
        parts.push_back((node(color_ramp(st, w, rh + 0.6f)) | absolute(0.0f, static_cast<float>(y) * rh)).build());
    }
    // the pick: a ring in the colour itself, white edged, shadowed so it reads on any of them
    const float mx = std::clamp(v.c / p.max_chroma, 0.0f, 1.0f) * W, my = (1.0f - std::clamp(v.l, 0.0f, 1.0f)) * H;
    const float d = hot ? 18.0f : 16.0f;
    parts.push_back((box() | size(d, d) | radius(d * 0.5f) | bg(v.srgb()) | border(2.5f, colors::white)
                     | shadow(5.0f, colors::black.fade(0.55f), {0.0f, 1.0f}) | absolute(mx - d * 0.5f, my - d * 0.5f)).build());
    const auto at = [v, p, W, H](Vec2 q) {
        return OklchPick{std::clamp(1.0f - q.y / H, 0.0f, 1.0f), std::clamp(q.x / W, 0.0f, 1.0f) * p.max_chroma, v.h};
    };
    char val[48];
    std::snprintf(val, sizeof val, "lightness %.0f%%, chroma %.3f", static_cast<double>(v.l * 100.0f), static_cast<double>(v.c));
    return (z(std::move(parts)) | size(W, H) | radius(t.rounded(8.0f)) | clip
            | bg(mix(t.background, t.text_primary, 0.05f)) | border(t.stroke(1), mix(t.background, t.text_primary, hot ? 0.2f : 0.1f))
            | pointer_cursor | role(a11y::Role::slider) | label(val) | id_of(id)
            | on_slide([on, at](Vec2 q) { return on(at(q), true); })
            | on_release([on, at](const Released& r) { return on(at(r.local), false); })).build();
}

// ── one channel ───────────────────────────────────────────────────────────

enum class ColorChannel : std::uint8_t { hue, chroma, lightness };

struct ColorChannelProps {
    float width = 220.0f;
    float max_chroma = 0.37f;
};

/// One Oklch axis as a strip in its true colours at the other two (hue at a
/// lightness and chroma where hues are told apart, so a grey's hue strip is
/// still a rainbow), its knob filled with the pick's colour.
template <ControlContext C, class On>
[[nodiscard]] inline Node color_channel(const C& c, std::string_view id, ColorChannel ch, const OklchPick& v, On on,
                                        const ColorChannelProps& p = {}) {
    const Theme& t = c.theme;
    const auto nid = node_id(id);
    const bool grab = c.pressed(nid), hot = grab || c.hovered(nid);
    constexpr float kBar = 14.0f, kRow = 22.0f;
    const float W = p.width, knob = grab ? 20.0f : hot ? 19.0f : 18.0f, span = W - kRow;
    std::array<GradientStop, 25> hue{};
    std::array<GradientStop, 9> lin{};
    std::span<const GradientStop> stops;
    float at = 0.0f;
    switch (ch) {
        case ColorChannel::hue:
            for (std::size_t i = 0; i < hue.size(); ++i) {
                const float f = static_cast<float>(i) / static_cast<float>(hue.size() - 1);
                hue[i] = {f, gamut_map(oklch(std::clamp(v.l, 0.55f, 0.8f), std::max(v.c, 0.12f), f * 360.0f))};
            }
            stops = hue; at = v.h / 360.0f;
            break;
        case ColorChannel::chroma:
            for (std::size_t i = 0; i < lin.size(); ++i) {
                const float f = static_cast<float>(i) / static_cast<float>(lin.size() - 1);
                lin[i] = {f, gamut_map(oklch(v.l, f * p.max_chroma, v.h))};
            }
            stops = lin; at = v.c / p.max_chroma;
            break;
        case ColorChannel::lightness:
            for (std::size_t i = 0; i < lin.size(); ++i) {
                const float f = static_cast<float>(i) / static_cast<float>(lin.size() - 1);
                lin[i] = {f, gamut_map(oklch(f, v.c, v.h))};
            }
            stops = lin; at = v.l;
            break;
    }
    // the strip runs between the knob's centres at either end, so the knob covers its value
    auto bar = (node(color_ramp(stops, span, kBar)) | radius(kBar * 0.5f) | clip
                | border(t.stroke(1), mix(t.background, t.text_primary, hot ? 0.22f : 0.14f))
                | absolute(kRow * 0.5f, (kRow - kBar) * 0.5f)).build();
    const float x = kRow * 0.5f + std::clamp(at, 0.0f, 1.0f) * span;
    auto dot = (box() | size(knob, knob) | radius(knob * 0.5f) | bg(v.srgb()) | border(hot ? 3.0f : 2.5f, colors::white)
                | shadow(hot ? 7.0f : 4.0f, colors::black.fade(0.5f), {0.0f, 1.0f}) | absolute(x - knob * 0.5f, (kRow - knob) * 0.5f)).build();
    const auto pick = [ch, v, p, span](Vec2 q) {
        const float f = std::clamp((q.x - kRow * 0.5f) / span, 0.0f, 1.0f);
        OklchPick n = v;
        if (ch == ColorChannel::hue) n.h = f * 360.0f;
        else if (ch == ColorChannel::chroma) n.c = f * p.max_chroma;
        else n.l = f;
        return n;
    };
    return (z(std::move(bar), std::move(dot)) | size(W, kRow) | pointer_cursor | role(a11y::Role::slider)
            | label(ch == ColorChannel::hue ? "hue" : ch == ColorChannel::chroma ? "chroma" : "lightness") | id_of(id)
            | on_slide([on, pick](Vec2 q) { return on(pick(q), true); })
            | on_release([on, pick](const Released& r) { return on(pick(r.local), false); })).build();
}

// ── the Okhsv area: what a production picker is ─────────────────────────────────
// The square every design tool has -- saturation across, value up, full to
// its corners -- in Okhsv, so the hue holds as a colour pales or darkens
// and two hues at one value look equally light.

struct ColorAreaProps {
    float width = 280.0f, height = 180.0f;
    int   rows = 48;    ///< bands of value
    int   stops = 9;    ///< colours along each band (sRGB between them: Okhsv bends little within a ninth)
};

template <ControlContext C, class On>
[[nodiscard]] inline Node color_area(const C& c, std::string_view id, const Okhsv& v, On on, const ColorAreaProps& p = {}) {
    const Theme& t = c.theme;
    const auto nid = node_id(id);
    const bool grab = c.pressed(nid), hot = grab || c.hovered(nid);
    const float W = p.width, H = p.height, rh = H / static_cast<float>(std::max(p.rows, 1));
    const int n = std::clamp(p.stops, 2, 16);
    std::vector<Node> parts;
    parts.reserve(static_cast<std::size_t>(p.rows) + 2);
    std::array<GradientStop, 16> st{};
    for (int y = 0; y < p.rows; ++y) {
        const float val = 1.0f - (static_cast<float>(y) + 0.5f) / static_cast<float>(p.rows);
        for (int i = 0; i < n; ++i) {
            const float f = static_cast<float>(i) / static_cast<float>(n - 1);
            st[static_cast<std::size_t>(i)] = {f, okhsv_to_srgb({v.h, f, val})};
        }
        parts.push_back((node(color_ramp(std::span{st.data(), static_cast<std::size_t>(n)}, W, rh + 0.6f))
                         | absolute(0.0f, static_cast<float>(y) * rh)).build());
    }
    // the pick: a white ring around the colour itself, shadowed so it reads on any of them
    const float mx = std::clamp(v.s, 0.0f, 1.0f) * W, my = (1.0f - std::clamp(v.v, 0.0f, 1.0f)) * H;
    const float d = grab ? 22.0f : hot ? 20.0f : 18.0f;
    parts.push_back((box() | size(d, d) | radius(d * 0.5f) | bg(okhsv_to_srgb(v)) | border(3.0f, colors::white)
                     | shadow(6.0f, colors::black.fade(0.5f), {0.0f, 1.0f}) | absolute(mx - d * 0.5f, my - d * 0.5f)).build());
    const auto at = [v, W, H](Vec2 q) { return Okhsv{v.h, std::clamp(q.x / W, 0.0f, 1.0f), std::clamp(1.0f - q.y / H, 0.0f, 1.0f)}; };
    char val[48];
    std::snprintf(val, sizeof val, "saturation %.0f%%, value %.0f%%", static_cast<double>(v.s * 100.0f), static_cast<double>(v.v * 100.0f));
    return (z(std::move(parts)) | size(W, H) | radius(t.rounded(10.0f)) | clip
            | border(t.stroke(1), colors::black.fade(0.25f))
            | CursorMod{CursorShape::crosshair} | role(a11y::Role::slider) | label(val) | id_of(id)
            | on_slide([on, at](Vec2 q) { return on(at(q), true); })
            | on_release([on, at](const Released& r) { return on(at(r.local), false); })).build();
}

struct GradientSliderProps {
    float width = 280.0f;
    float height = 14.0f;   ///< the bar; the row is the knob's height
};

/// A bar through `stops` with a knob at `at` (0..1) filled with `knob`:
/// a hue, an alpha, any one axis. `on(f, held)` gets the place under the pointer.
template <ControlContext C, class On>
[[nodiscard]] inline Node gradient_slider(const C& c, std::string_view id, std::span<const GradientStop> stops, float at,
                                          Color<Srgb> knob, On on, std::string_view name, const GradientSliderProps& p = {}) {
    const Theme& t = c.theme;
    const auto nid = node_id(id);
    const bool grab = c.pressed(nid), hot = grab || c.hovered(nid);
    const float W = p.width, row = p.height + 8.0f, k = grab ? row + 2.0f : hot ? row + 1.0f : row, span = W - row;
    auto bar = (node(color_ramp(stops, span + row, p.height)) | radius(p.height * 0.5f) | clip
                | border(t.stroke(1), colors::black.fade(0.22f)) | absolute(0.0f, (row - p.height) * 0.5f)).build();
    const float x = row * 0.5f + std::clamp(at, 0.0f, 1.0f) * span;
    auto dot = (box() | size(k, k) | radius(k * 0.5f) | bg(knob) | border(3.0f, colors::white)
                | shadow(hot ? 7.0f : 4.0f, colors::black.fade(0.5f), {0.0f, 1.0f}) | absolute(x - k * 0.5f, (row - k) * 0.5f)).build();
    const auto f_of = [row, span](Vec2 q) { return std::clamp((q.x - row * 0.5f) / span, 0.0f, 1.0f); };
    return (z(std::move(bar), std::move(dot)) | size(W, row) | pointer_cursor | role(a11y::Role::slider) | label(name) | id_of(id)
            | on_slide([on, f_of](Vec2 q) { return on(f_of(q), true); })
            | on_release([on, f_of](const Released& r) { return on(f_of(r.local), false); })).build();
}

/// Okhsv's hue as a slider: a rainbow whose steps look even.
template <ControlContext C, class On>
[[nodiscard]] inline Node hue_slider(const C& c, std::string_view id, const Okhsv& v, On on, const GradientSliderProps& p = {}) {
    std::array<GradientStop, 25> st{};
    for (std::size_t i = 0; i < st.size(); ++i) {
        const float f = static_cast<float>(i) / static_cast<float>(st.size() - 1);
        st[i] = {f, okhsv_to_srgb({f * 360.0f, 0.85f, 0.95f})};
    }
    return gradient_slider(c, id, st, v.h / 360.0f, okhsv_to_srgb({v.h, 0.85f, 0.95f}),
                           [on, v](float f, bool held) { return on(Okhsv{f * 360.0f, v.s, v.v}, held); }, "hue", p);
}

// ── a palette slot ────────────────────────────────────────────────────────

struct ColorChipProps {
    float       width = 56.0f, height = 34.0f;
    std::string label;          ///< drawn on the chip, legible on its colour ("1", "bg")
    bool        selected = false;
    bool        follows = false;   ///< it has no colour of its own: shows the one it follows, marked "auto"
    bool        warn = false;      ///< it reads poorly where it is used: a mark in its corner
};

/// A palette slot. The selected ring sits outside, so the colour is never
/// covered; hover lifts the edge.
template <ControlContext C>
[[nodiscard]] inline auto color_chip(const C& c, std::string_view base, std::size_t index, Color<Srgb> colour,
                                     const ColorChipProps& p = {}) {
    const Theme& t = c.theme;
    const auto pid = part_id(base, index);
    const bool hov = c.hovered(pid);
    const auto ink = readable_on(colour);
    std::vector<Node> in;
    if (!p.label.empty()) in.push_back((text_owned(p.label) | font(t.type(Tier::fine)) | semibold | fg(ink.fade(0.82f))).build());
    if (p.follows) in.push_back((text_owned("auto") | font(t.type(Tier::fine)) | fg(ink.fade(0.6f))).build());
    if (p.warn)
        in.push_back((box() | size(7.0f, 7.0f) | radius(3.5f) | bg(t.danger) | border(1.0f, ink.fade(0.7f))).build());
    return h(std::move(in)) | gap(5.0f) | align(Align::center) | justify(Justify::center)
         | size(p.width, p.height) | radius(t.rounded(7.0f)) | bg(colour)
         | border(p.selected ? 2.0f : t.stroke(1),
                  p.selected ? t.accent : c.focused(pid) ? t.focus_ring : hov ? t.text_primary.fade(0.55f) : colors::black.fade(0.2f),
                  p.selected ? StrokeAlign::outside : StrokeAlign::inside)
         | shadow(p.selected ? 10.0f : hov ? 6.0f : 0.0f, p.selected ? t.accent.fade(0.45f) : colors::black.fade(hov ? 0.35f : 0.0f), {0.0f, 0.0f})
         | pointer_cursor | role(a11y::Role::radio) | checked(p.selected) | id_of(base, index);
}

// ── contrast ──────────────────────────────────────────────────────────────

/// How `text` reads on `ground`: the WCAG 2 ratio and its grade (AAA 7,
/// AA 4.5, AA large 3), and APCA's Lc, which tracks what eyes see on dark
/// grounds better than the ratio does.
template <ControlContext C>
[[nodiscard]] inline Node contrast_readout(const C& c, Color<Srgb> text, Color<Srgb> ground) {
    const Theme& t = c.theme;
    const float ratio = contrast_ratio(text, ground), lc = num::abs(apca_contrast(text, ground));
    const auto [grade, tone] = ratio >= 7.0f ? std::pair{"AAA", t.success} : ratio >= 4.5f ? std::pair{"AA", t.success}
                             : ratio >= 3.0f ? std::pair{"AA large", t.warning} : std::pair{"low", t.danger};
    char r[16], l[16];
    std::snprintf(r, sizeof r, "%.2f:1", static_cast<double>(ratio));
    std::snprintf(l, sizeof l, "Lc %.0f", static_cast<double>(lc));
    // the sample: an "Aa" in the text colour on the ground, as it will be read
    auto sample = h(text_owned("Aa") | font(t.type(Tier::body)) | semibold | fg(text))
                | size(34.0f, 26.0f) | center | radius(t.rounded(6.0f)) | bg(ground) | border(t.stroke(1), mix(t.background, t.text_primary, 0.12f));
    return (h(std::move(sample),
              text_owned(r) | font(t.type(Tier::body)) | monospace | semibold | fg(t.text_primary),
              h(text_owned(grade) | font(t.type(Tier::fine)) | semibold | fg(tone)) | pad(1.0f, 6.0f) | radius(t.rounded(4.0f)) | bg(tone.fade(0.16f)),
              text_owned(l) | font(t.type(Tier::small)) | monospace | fg(t.text_secondary)
                  | tooltip("APCA lightness contrast: 90 fluent text, 75 body text, 60 content, 45 large text, 30 the least for text"))
            | gap(9.0f) | align(Align::center)).build();
}

// ── the hex ───────────────────────────────────────────────────────────────

/// The colour and its hex. With a draft (digits being typed) it shows them
/// and a caret, in the accent's edge; the app owns the typing.
template <ControlContext C>
[[nodiscard]] inline auto hex_well(const C& c, std::string_view id, Color<Srgb> colour, const std::optional<std::string>& draft,
                                   float w = 148.0f) {
    const Theme& t = c.theme;
    const auto nid = node_id(id);
    const bool hov = c.hovered(nid), typing = draft.has_value();
    const auto line = mix(t.background, t.text_primary, 0.1f);
    auto value = [&] {
        if (!typing) return hex(colour);
        std::string s = "#" + *draft;
        return s;
    }();
    std::vector<Node> parts;
    parts.push_back((box() | size(22.0f, 22.0f) | radius(t.rounded(5.0f)) | bg(colour) | border(t.stroke(1), line)).build());
    parts.push_back((text_owned(std::move(value)) | font(t.type(Tier::body)) | monospace | fg(t.text_primary)).build());
    if (typing) parts.push_back((box() | size(2.0f, 16.0f) | radius(1.0f) | bg(t.accent)).build());
    return h(std::move(parts)) | gap(8.0f) | align(Align::center) | height(34.0f) | width(w) | pad(0, 7.0f)
         | radius(t.rounded(7.0f)) | bg(mix(t.background, t.text_primary, typing ? 0.06f : hov ? 0.05f : 0.035f))
         | border(typing ? 1.5f : t.stroke(1), typing ? t.accent : hov ? mix(t.background, t.text_primary, 0.2f) : line)
         | pointer_cursor | role(a11y::Role::text_field) | label("hex colour") | id_of(id);
}

}  // namespace mayag::dsl
