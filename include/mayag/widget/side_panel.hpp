#pragma once
// mayag::widget side_panel — what every view of a window's sidebar shares
//
//   ▤ ⇄ │ the view's own band ...
//   ^^^ side_tabs: which view the sidebar shows (Files, Hosts), as icons at
//       the start of its title band -- no activity bar of its own: a closed
//       sidebar leaves nothing behind.
//
// The views (file_pane, host_list) put side_tabs first in their band and
// carry the same chrome props, so switching between them changes what is
// inside the panel and nothing about the panel itself.

#include "control.hpp"
#include "icons.hpp"
#include "../app/handlers.hpp"

#include <string>
#include <type_traits>
#include <vector>

namespace mayag::dsl {

/// One view the sidebar can show.
struct SideTab {
    Icon        icon = Icon::folder;
    std::string tip;   ///< "Files (ctrl+shift+e)"
};

/// The sidebar's view icons: the active one lit, the rest quiet; `pick(i)`
/// is the message for choosing view i. Nothing when there is only one view.
template <ControlContext C, class Pick>
[[nodiscard]] inline Node side_tabs(const C& c, std::string_view id, const std::vector<SideTab>& tabs, int active,
                                    Color<Srgb> band_bg, float cell, Pick pick) {
    if (tabs.size() < 2) return (box() | size(0.0f, 0.0f)).build();
    const Theme& t = c.theme;
    const auto ink = t.text_primary;
    std::vector<Node> icons;
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        const auto pid = part_id(std::string{id} + ".side", i);
        const bool on = static_cast<int>(i) == active, hov = c.hovered(pid);
        icons.push_back((h(node(icon_node(tabs[i].icon, 13.0f, on ? t.accent : hov ? ink : mix(ink, band_bg, 0.5f))))
                         | size(cell, cell) | center | radius(t.rounded(5.0f))
                         | bg(on ? t.accent.fade(0.14f) : hov ? mix(band_bg, ink, 0.09f) : band_bg.fade(0.0f))
                         | pointer_cursor | tooltip(tabs[i].tip) | role(a11y::Role::tab) | selected(on) | label(tabs[i].tip)
                         | id_of_raw(pid) | on_click([pick, i] { return pick(static_cast<int>(i)); })).build());
    }
    // a hairline after them: the views' switch, then the view's own band
    icons.push_back((box() | size(1.0f, cell * 0.6f) | bg(mix(band_bg, ink, 0.14f)) | margin(0, 3.0f)).build());
    return (h_list(std::move(icons), 2.0f) | align(Align::center)).build();
}

/// Resizing by the grip. `begin`: the grip was pressed (remember the width
/// now); then `grow` is how many pixels wider than THAT width the panel should
/// be -- the pointer's travel since the press, so the edge stays under the
/// pointer (no summed deltas to drift, nothing lost to clamping).
struct SidePanelResize { bool begin = false; float grow = 0.0f; bool end = false; };

/// The panel around a view's parts: its paper, the inner edge that is the
/// accent while it has the keyboard, and (with `on_resize`) the 5 px grip
/// over that edge. Every view wears this, so switching views never moves a
/// pixel of the panel itself.
template <ControlContext C, class OnResize = std::nullptr_t>
[[nodiscard]] inline Node side_panel_frame(const C& c, std::string_view id, std::vector<Node> parts, float pw, bool left,
                                           bool focused, std::string_view what, OnResize on_resize = nullptr) {
    const Theme& t = c.theme;
    const auto paper = t.background, ink = t.text_primary, line = mix(paper, ink, 0.09f);
    const std::string base{id};
    Node body = (v(std::move(parts))
                 | width(pw) | height(pct(100)) | bg(focused ? mix(mix(paper, ink, 0.025f), t.accent, 0.025f) : mix(paper, ink, 0.025f))
                 | inner_shadow(0.0f, focused ? t.accent.fade(0.85f) : line, {left ? -2.0f : 2.0f, 0.0f})
                 | role(a11y::Role::group) | label(std::string{what}) | id_of_raw(node_id(base))).build();
    if constexpr (std::is_same_v<OnResize, std::nullptr_t>) {
        return body;
    } else {   // a 5 px grip over the inner edge: a hairline that lights while held
        const auto gid = node_id(base + ".grip");
        const bool hot = c.hovered(gid) || c.pressed(gid);
        Node hair = (box() | width(hot ? 2.0f : 0.0f) | height(pct(100)) | bg(t.accent)).build();
        Node inner = left ? h(spacer(), node(std::move(hair))).build() : h(node(std::move(hair))).build();
        Node grip = (node(std::move(inner)) | width(5.0f) | height(pct(100)) | cursor(CursorShape::resize_h) | role(a11y::Role::separator)
                     | label("resize " + std::string{what}) | id_of_raw(gid)
                     | on_press([on_resize](const Pressed&) { return on_resize(SidePanelResize{.begin = true}); })
                     | on_release([on_resize](const Released&) { return on_resize(SidePanelResize{.end = true}); })
                     | on_drag([on_resize, left](const Dragged& dr) {
                           return on_resize(SidePanelResize{.grow = left ? dr.travel.x() : -dr.travel.x()});
                       })).build();
        return (z(std::move(body), node(std::move(grip)) | absolute(left ? pw - 5.0f : 0.0f, 0.0f) | height(pct(100)))
                | width(pw) | height(pct(100))).build();
    }
}

}  // namespace mayag::dsl
