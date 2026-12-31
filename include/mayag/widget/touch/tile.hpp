#pragma once
// mayag touch tiles -- things known by their looks, side by side, each of them live
//
//   touch_tile(c, "t1", {.title = "nvim", .tone = blue, .stir = 0.6f, .size = {180, 150}}, touch_screen(c, "t1 look", grid, theme, {...}))
//   touch_tiles(c, 2, std::move(tiles))
//   edge_glow(c, blue, 0.5f)       light along the screen's edge, over a page
//
// A list says what a thing is called; a tile shows what it is doing. `stir` is
// how much has just happened there: its rim takes the tile's own colour and
// lets it go again, so the one that moved is found without being looked for.
//
// Interaction: Clicked on node_id(id).

#include "controls.hpp"
#include "../terminal_view.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace mayag::dsl {

struct TouchTile {
    std::string title, detail;
    std::optional<Color<Srgb>> tone{};
    float stir = 0.0f;     ///< 0..1: something happened just now
    bool  veiled = false;  ///< not to be had now: elsewhere, asleep, out of reach (its picture says so itself: TouchScreen::veil)
    bool  named = true;    ///< its name under it
    Vec2  size{160.0f, 148.0f};
};

inline constexpr float kTileFoot = 40.0f, kTileGap = 12.0f;

template <ControlContext C>
[[nodiscard]] inline auto touch_tile(const C& c, std::string_view id, const TouchTile& o, Node look) {
    const Theme& t = c.theme;
    const Color<Srgb> tone = o.tone.value_or(t.accent);
    const float stir = num::saturate(o.stir);
    const touch::Edge e = touch::edge_of(t);
    std::vector<Node> foot;
    foot.push_back((box() | size(8, 8) | radius(4) | shrink(0.0f) | bg(o.veiled ? t.text_disabled : tone)).build());
    foot.push_back((text_owned(o.title) | type(Tier::small) | weight(FontWeight::medium) | fg(t.text_primary) | ellipsis | grow() | shrink() | min_size(0, 0)).build());
    if (!o.detail.empty()) foot.push_back((text_owned(o.detail) | type(Tier::small) | fg(t.text_secondary) | shrink(0.0f)).build());
    // (a clip is square: what lies in the corners is rounded itself)
    const float r = std::max(t.radius_medium - 1.0f, 0.0f), foot_h = o.named ? kTileFoot : 0.0f, low = o.named ? 0.0f : r;
    look.style().corners = Corners{r, r, low, low};
    return v(v(std::move(look)) | width(pct(100)) | height(std::max(o.size.y - foot_h, 0.0f)) | clip,
             h(std::move(foot)) | align(Align::center) | gap(t.spaced(8)) | height(foot_h) | clip | width(pct(100)) | pad(0.0f, 12.0f))
         | size(o.size.x, o.size.y) | shrink(0.0f) | radius(t.radius_medium) | bg(t.surface)
         | border(e.width + stir, mix(e.color, tone, stir))
         // (its light ends short of the tile beside it: over the words there it would be a pass of its own, for every tile that prints)
         | shadow(e.drop > 0.0f ? 0.5f : (kTileGap - 1.0f) * stir, e.drop > 0.0f ? mix(e.color, tone, stir) : tone.fade(0.55f * stir), {e.drop, e.drop})
         // (only the press springs: `stir` comes in steps, and a spring after each is every refresh drawn.
         // `moves`: its words are not drawn anew at every size on the way)
         | when(state::pressed, scale(0.955f)) | moves | transition(var::motion_emphasis, transition_props::transform) | glides(id) | role(a11y::Role::button) | label(o.title) | id_of(id);
}

/// The place where another would be: what makes it.
template <ControlContext C>
[[nodiscard]] inline auto touch_tile_new(const C& c, std::string_view id, std::string says, Vec2 size_, std::optional<Color<Srgb>> tone = {}) {
    const Theme& t = c.theme;
    const Color<Srgb> ink = tone.value_or(t.accent);
    return v(Node(icon(c, Icon::plus, 24.0f, ink)), text_owned(says) | type(Tier::small) | weight(FontWeight::medium) | fg(t.text_secondary))
         | center | gap(t.spaced(8)) | size(size_.x, size_.y) | shrink(0.0f) | radius(t.radius_medium) | bg(mix(t.background, t.surface, 0.5f)) | border(touch::edge_of(t).width, mix(touch::edge_of(t).color, ink, 0.25f))
         | when(state::pressed, scale(0.955f)) | moves | transition(var::motion_emphasis) | glides(id) | role(a11y::Role::button) | label(says) | id_of(id);
}

/// `columns` to a row.
template <ControlContext C>
[[nodiscard]] inline Node touch_tiles(const C& c, int columns, std::vector<Node> tiles, float between = kTileGap) {
    (void)c;
    const auto n = static_cast<std::size_t>(std::max(columns, 1));
    std::vector<Node> rows;
    for (std::size_t i = 0; i < tiles.size(); i += n) {
        std::vector<Node> row;
        for (std::size_t k = i; k < std::min(i + n, tiles.size()); ++k) row.push_back(std::move(tiles[k]));
        rows.push_back((h(std::move(row)) | gap(between)).build());
    }
    return (v(std::move(rows)) | gap(between) | width(pct(100))).build();
}

struct TouchScreen {
    float font = 6.0f, line = 1.2f, inset = 8.0f;
    float veil = 0.0f;
};

/// How many lines of a screen fit `tall` px of a tile.
[[nodiscard]] inline int screen_lines(float tall, const TouchScreen& o) noexcept {
    return std::max(1, static_cast<int>((tall - o.inset) / std::max(o.font * o.line, 1.0f)));
}

/// A terminal, small: the lines given it, from its left edge, going off softly where the tile ends.
template <ControlContext C>
[[nodiscard]] inline Node touch_screen(const C& c, std::string_view id, const TermGrid& g, const TermTheme& th, const TouchScreen& o) {
    TermViewOptions v{};
    v.font_size = o.font;
    v.line_height = o.line;
    v.marks = false;
    v.origin_x = o.inset;
    v.origin_y = o.inset;
    v.veil = o.veil;
    v.focused = false;
    v.opacity = 0.0f;   // (the ground is this one's own, which has corners)
    Node view = terminal_view(c, id, g, th, v);
    view.style().id = 0;   // (a picture: what is touched is the tile)
    const Color<Srgb> paper = rgb_of(th.bg);
    // `spare`: at the side the words end where the first line still is within the round corner, and its rim
    const float r = std::max(c.theme.radius_medium - 1.0f, 0.0f), off = std::clamp(r + 1.0f - o.inset, 0.0f, r), spare = 1.0f + r - std::sqrt(std::max(r * r - off * off, 0.0f));
    const float wide = 2.0f * r + 20.0f + spare;   // (the tile's: a clip is square, and no corner is rounder than half its box)
    return (z(h(h(node(std::move(view))) | width(0.0f) | grow() | height(pct(100)) | clip, box() | width(spare) | shrink(0.0f)) | width(pct(100)) | height(pct(100)),
              h(spacer(), box() | width(wide) | height(pct(100)) | radius(0.0f, r, r, 0.0f) | linear_gradient(paper.fade(0.0f), paper, {1.0f - (20.0f + spare) / wide, 0.0f}, {1.0f - spare / wide, 0.0f}) | srgb_interpolation) | width(pct(100)) | height(pct(100)) | pad(0.0f, 0.0f, 12.0f, 0.0f))
            | width(pct(100)) | height(pct(100)) | bg(paper) | clip).build();
}

/// Light from the screen's edges inward. It takes no touch.
template <ControlContext C>
[[nodiscard]] inline Node edge_glow(const C& c, Color<Srgb> tone, float lit, float deep = 56.0f, float corner = 0.0f) {
    (void)c;
    const float e = num::saturate(lit);
    // two of them: one deep and faint, one at the rim. A single one ends in a line
    return (z(box() | width(pct(100)) | height(pct(100)) | radius(corner) | inner_shadow(deep * 1.6f, tone.fade(0.10f * e), {0.0f, 0.0f}),
              box() | width(pct(100)) | height(pct(100)) | radius(corner) | inner_shadow(deep * 0.45f, tone.fade(0.42f * e), {0.0f, 0.0f}) | border(1.5f, tone.fade(0.9f * e)))
            | width(pct(100)) | height(pct(100))).build();
}

}  // namespace mayag::dsl
