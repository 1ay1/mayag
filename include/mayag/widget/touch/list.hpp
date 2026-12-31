#pragma once
// mayag touch list -- cards of rows, and what a page says when it has none
//
//   touch_group(c, "Tabs", {touch_row(c, "t1", {.title = "vim"}) | on_click(Open{1}), ...})
//   swipe_row(c, "t1", m.swipe, row, {.icon = Icon::close, .says = "Close"}) | ...
//   touch_empty(c, {.icon = Icon::server, .title = "...", .body = "..."})
//
// Interaction: Clicked on a row's id. A swipe row: Scrolled along x on the id
// of the row in it -> swipe_drag(); its action is Clicked on part_id(id, part_swipe).

#include "controls.hpp"
#include "../../app/handlers.hpp"
#include "../../core/swipe_state.hpp"

#include <string>
#include <vector>

namespace mayag::dsl {

/// A word on how something is: "live", "asleep". The dot says it before the word is read.
template <ControlContext C>
[[nodiscard]] inline Node touch_status(const C& c, std::string words, Color<Srgb> tone, bool busy = false) {
    const Theme& t = c.theme;
    float lit = 1.0f;
    if (busy) lit = 0.45f + 0.55f * (0.5f + 0.5f * std::sin(static_cast<float>(ambient_time(frame_time(c))) * 4.4f));
    return (h(box() | size(8, 8) | radius(4) | bg(tone.fade(lit)), text_owned(std::move(words)) | type(Tier::small) | fg(t.text_secondary))
            | align(Align::center) | gap(t.spaced(6))).build();
}

struct TouchRow {
    std::string title, subtitle;
    std::string detail;                ///< at the end of the line: an age, a count
    std::optional<Icon> icon{};
    std::optional<Color<Srgb>> tone{}; ///< the icon's own colour
    bool opens = false;                ///< a chevron: it leads somewhere
    bool on = false;                   ///< the one in use
};

/// A row: a leading glyph on a tile, two lines, a detail. All of it is the target.
template <ControlContext C>
[[nodiscard]] inline auto touch_row(const C& c, std::string_view id, const TouchRow& r) {
    const Theme& t = c.theme;
    const Color<Srgb> tone = r.tone.value_or(t.text_secondary);
    std::vector<Node> in;
    if (r.icon)
        in.push_back((h(Node(icon(c, *r.icon, 20.0f, tone))) | center | size(40, 40) | shrink(0.0f) | radius(t.radius_small) | bg(mix(t.surface, tone, 0.15f))).build());
    std::vector<Node> lines;
    lines.push_back((text_owned(r.title) | type(Tier::body) | weight(FontWeight::medium) | fg(t.text_primary) | ellipsis | width(pct(100))).build());
    if (!r.subtitle.empty()) lines.push_back((text_owned(r.subtitle) | type(Tier::small) | fg(t.text_secondary) | ellipsis | width(pct(100))).build());
    in.push_back((v(std::move(lines)) | gap(t.spaced(3)) | grow() | shrink() | min_size(0, 0)).build());
    if (!r.detail.empty()) in.push_back((text_owned(r.detail) | type(Tier::small) | fg(t.text_secondary)).build());
    if (r.opens) in.push_back(Node(icon(c, Icon::chevron_right, 16.0f, t.text_disabled)));
    return h(std::move(in)) | align(Align::center) | gap(t.spaced(14)) | height(r.subtitle.empty() ? 56.0f : touch::kRow) | pad(0.0f, touch::kEdge)
         | width(pct(100)) | surface_caps | with_look(sheet_of(t).item, t) | selected(r.on) | role(a11y::Role::button) | label(r.title) | id_of(id);
}

/// Rows of one kind on one card, a hairline between them; `caption` above it.
template <ControlContext C>
[[nodiscard]] inline Node touch_group(const C& c, std::string caption, std::vector<Node> rows, float line_from = touch::kEdge) {
    const Theme& t = c.theme;
    std::vector<Node> in;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (i > 0) in.push_back((h(box() | width(line_from) | height(1), box() | grow() | height(1) | bg(t.border)) | width(pct(100))).build());
        in.push_back(std::move(rows[i]));
    }
    Node card = (v(std::move(in)) | pad(6.0f, 0.0f) | width(pct(100)) | surface_caps | with_look(sheet_of(t).card, t) | clip).build();
    if (caption.empty()) return card;
    return (v(text_owned(std::move(caption)) | type(Tier::body) | semibold | fg(t.text_primary) | wrap_text | width(pct(100)), std::move(card))
            | gap(t.spaced(10)) | width(pct(100))).build();
}

/// A thing and what it holds: its name and how it is, then its cards. Closer to
/// each other than to the next section, so which is whose needs no line. With an
/// `id` its head is a target, and leads to what there is to set about it.
template <ControlContext C>
[[nodiscard]] inline Node touch_section(const C& c, std::string name, Node state, std::vector<Node> cards, std::string_view id = {}) {
    const Theme& t = c.theme;
    std::vector<Node> in, head;
    std::string said = name;
    head.push_back((text_owned(std::move(name)) | type(Tier::large) | semibold | fg(t.text_primary) | grow() | shrink() | ellipsis).build());
    head.push_back(std::move(state));
    if (id.empty()) in.push_back((h(std::move(head)) | align(Align::center) | height(32) | width(pct(100))).build());
    else {
        head.push_back((h(Node(icon(c, Icon::settings, 18.0f, t.text_secondary))) | center | size(32, 32) | shrink(0.0f)).build());
        in.push_back((h(std::move(head)) | align(Align::center) | gap(t.spaced(8)) | height(touch::kTarget) | width(pct(100)) | radius(t.radius_small)
                      | when(state::pressed, opacity(0.6f)) | transition() | role(a11y::Role::button) | label(said) | id_of(id)).build());
    }
    for (Node& n : cards) in.push_back(std::move(n));
    return (v(std::move(in)) | gap(t.spaced(8)) | width(pct(100)) | glides("section " + (id.empty() ? said : std::string{id}))).build();
}

inline constexpr std::size_t part_swipe = part_dec + 40;
inline constexpr float kSwipeOpen = 88.0f;   ///< how far a row opens

/// A finger's Scrolled over a swipe row. False: it goes the other way (up the list).
inline bool swipe_drag(SwipeState& s, const Scrolled& e) noexcept {
    if (e.momentum) return false;
    if (e.ended) { if (!s.held) return false; (void)s.release(e.velocity.x, -kSwipeOpen); return true; }
    if (e.delta.x == 0.0f) return false;
    s.drag(e.delta.x, -kSwipeOpen, 0.0f);
    if (s.at > 0.0f) s.at = 0.0f;
    return true;
}

struct SwipeAction { Icon icon = Icon::close; std::string says; std::optional<Color<Srgb>> tone{}; };

/// `row`, over one action that pulling it left uncovers.
template <ControlContext C, class M>
[[nodiscard]] inline Node swipe_row(const C& c, std::string_view id, const SwipeState& s, Node row, const SwipeAction& a, M act, float tall = touch::kRow) {
    const Theme& t = c.theme;
    if (s.at == 0.0f) return row;   // (shut: a row, at a row's cost)
    const Color<Srgb> tone = a.tone.value_or(t.danger);
    const float open = -s.at, lit = num::saturate(open / kSwipeOpen);
    return (z(h(spacer(),
                v(Node(icon(c, a.icon, 20.0f, t.on_danger)), text_owned(a.says) | type(Tier::small) | semibold | fg(t.on_danger))
                    | center | gap(t.spaced(4)) | width(std::max(open, 1.0f)) | height(pct(100)) | bg(tone) | opacity(0.4f + 0.6f * lit) | clip
                    | role(a11y::Role::button) | label(a.says) | id_of(id, part_swipe) | on_click(std::move(act)))
                  | width(pct(100)) | height(pct(100)),
              v(std::move(row)) | width(pct(100)) | bg(t.surface) | translate(s.at, 0.0f))
            | width(pct(100)) | height(tall) | clip).build();
}

struct TouchEmpty { Icon icon = Icon::terminal; std::string title, body; };

/// A page with nothing on it yet: what it is for, not that it is empty.
template <ControlContext C>
[[nodiscard]] inline Node touch_empty(const C& c, const TouchEmpty& e) {
    const Theme& t = c.theme;
    return (v(h(Node(icon(c, e.icon, 32.0f, t.accent))) | center | size(80, 80) | radius(t.radius_large) | bg(t.accent.fade(0.14f)),
              text_owned(e.title) | type(Tier::large) | semibold | fg(t.text_primary) | text_align(TextAlign::center) | wrap_text | width(pct(100)),
              text_owned(e.body) | type(Tier::body) | fg(t.text_secondary) | text_align(TextAlign::center) | wrap_text | width(pct(100)))
            | align(Align::center) | gap(t.spaced(14)) | width(pct(100)) | pad(t.spaced(24), t.spaced(24))).build();
}

}  // namespace mayag::dsl
