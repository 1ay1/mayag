#pragma once
// mayag::widget context_menu — a right-click / dropdown menu
//
//   context_menu(c, "menu", m.menu_at, items, hovered_index)
//
// Items with shortcut hints, separators, disabled entries, checkmarks and a
// danger tone, posted as an overlay at a point (right-click) or under an
// anchor (a "+ ⌄" button). The terminal uses it for Copy / Paste / Split /
// Clear / profiles.
//
// Interaction: Clicked on part_id(id, i) -> run item i; Left on
// part_id(id, part_menu) -> dismissed by a click outside.

#include "control.hpp"
#include "../scene/overlay.hpp"

#include <optional>
#include <string>
#include <vector>

namespace mayag::dsl {

struct MenuItem {
    std::string label;
    std::string shortcut;
    bool        separator = false;   ///< draws a rule; label ignored
    bool        enabled = true;
    bool        checked = false;
    bool        danger = false;
    std::string section;             ///< a small header above this item
};

template <ControlContext C>
inline void context_menu(const C& c, std::string_view id, const std::vector<MenuItem>& items,
                         std::optional<Vec2> at, std::uint64_t anchor = 0, int keyboard_index = -1,
                         Placement anchored = Placement::below_end) {
    const Theme& t = c.theme;
    std::vector<Node> rows;
    bool any_check = false;
    for (const auto& it : items) any_check = any_check || it.checked;
    for (std::size_t i = 0; i < items.size(); ++i) {
        const MenuItem& it = items[i];
        if (!it.section.empty())
            rows.push_back((text_owned(it.section) | font(t.type(Tier::fine)) | semibold | tracking(0.6f)
                            | fg(var::text_disabled) | pad(t.spaced(6), t.spaced(10), t.spaced(2), t.spaced(10))).build());
        // a rule is a breath between groups, not a row: 1 px with 3 px of air
        if (it.separator) { rows.push_back((box() | height(1) | width(pct(100)) | bg(var::border) | margin(3, 6)).build()); continue; }
        const auto pid = part_id(id, i);
        const bool hov = it.enabled && (c.hovered(pid) || static_cast<int>(i) == keyboard_index);
        std::vector<Node> cells;
        if (any_check) cells.push_back((text_owned(it.checked ? "\u2713" : "") | font(t.type(Tier::body)) | fg(var::accent) | width(14)).build());
        cells.push_back((text_owned(it.label) | font(t.type(Tier::body))
                         | fg(!it.enabled ? t.text_disabled : it.danger ? t.readable(t.danger) : t.text_primary)
                         | ellipsis | grow() | min_size(0, 0)).build());
        if (!it.shortcut.empty())
            cells.push_back((text_owned(it.shortcut) | font(t.type(Tier::small)) | monospace
                             | fg(!it.enabled ? t.text_disabled.fade(0.6f) : hov ? t.text_secondary : t.text_disabled)).build());
        rows.push_back((h_list(std::move(cells), t.spaced(10)) | align(Align::center) | pad(0, t.spaced(10)) | height(24) | width(pct(100))
                        | bg(hov ? (it.danger ? t.tint(t.danger, 0.22f) : t.tint(t.accent, 0.22f)) : t.overlay.fade(0.0f))
                        | radius(t.rounded(4)) | cursor(it.enabled ? CursorShape::pointer : CursorShape::arrow)
                        | role(a11y::Role::menu_item) | disabled(!it.enabled) | label(it.label)
                        | id_of(id, i)).build());
    }
    c.overlay(Overlay{
        .content = (v(v_list(std::move(rows))) | pad(t.spaced(4)) | width(240)
                    | bg(var::overlay) | border(t.stroke(1), t.border_strong) | radius(t.radius_small) | elevation(t.lift(16))
                    | role(a11y::Role::menu)).build(),
        .id = part_id(id, part_menu),
        .anchor_id = anchor,
        .placement = at ? Placement::cursor : anchored,
        .dismiss = Dismiss::on_click_outside,
        .layer = 15,
        .at = at,
        .may_cover_anchor = true,
    });
}

}  // namespace mayag::dsl
