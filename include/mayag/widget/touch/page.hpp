#pragma once
// mayag touch page -- a screen, edge to edge, its actions where the thumb is
//
//   touch_page(c, "home", m.scroll, {.title = "Computers", .detail = "3 online"},
//              std::move(content), std::move(action))        | on_scroll(...)
//
//   ├── content       scrolls under everything, and starts with the large title
//   ├── bar           clear while the large title is on the page; once it has
//   │                 gone under, solid, with the title small in it
//   └── action        floats over a fade at the bottom, above the system's strip
//                     and above the keyboard
//
// On a low screen (a square one, a phone on its side) the title is in the bar
// from the start; and where a keyboard leaves no room for an action to float
// in, it stands at the end of the page: it would lie on what is being filled in.
//
// Interaction: Scrolled on node_id(id) -> m.scroll.scroll_by(delta).

#include "controls.hpp"
#include "../../core/scroll_state.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace mayag::dsl {

inline constexpr float kLowScreen = 620.0f;   ///< px tall: under it a large title is a sixth of what one sees
inline constexpr float kDeckRoom = 300.0f;    ///< between the bar and the keyboard, for an action to float in

struct TouchPage {
    std::string title, detail;
    std::vector<Node> before{}, after{};   ///< icons at either end of the bar
    bool large = true;                     ///< the title starts large, on the page
    float widest = 680.0f;                 ///< what it says is in a column no wider: lines across a tablet are not read
    std::vector<Node> mark{};              ///< one node, a logo: in the bar instead of any title, always there
    float there = 1.0f;                    ///< a page on its way in (touch_push): each thing on it comes a little after the one above
};

/// The bar alone: icons, a title (with a line under it), icons.
template <ControlContext C>
[[nodiscard]] inline Node touch_bar(const C& c, std::string title, Node under, std::vector<Node> before, std::vector<Node> after, float shown = 1.0f) {
    const Theme& t = c.theme;
    std::vector<Node> in = std::move(before);
    in.push_back((v(text_owned(std::move(title)) | type(Tier::body) | semibold | fg(t.text_primary) | ellipsis | width(pct(100)), std::move(under))
                  | gap(t.spaced(2)) | grow() | shrink() | min_size(0, 0) | opacity(shown) | pad(0.0f, in.empty() ? touch::kEdge - 4.0f : 0.0f)).build());
    for (Node& n : after) in.push_back(std::move(n));
    return (h(std::move(in)) | align(Align::center) | gap(t.spaced(4)) | height(touch::kBar) | pad(0.0f, 4.0f) | width(pct(100))).build();
}

template <ControlContext C>
[[nodiscard]] inline Node touch_page(const C& c, std::string_view id, const ScrollState& scroll_, TouchPage p, std::vector<Node> content, std::vector<Node> action = {}) {
    const Theme& t = c.theme;
    if (!p.mark.empty()) {
        p.large = false;
        p.title.clear();
        p.before.push_back((h(std::move(p.mark.front())) | align(Align::center) | height(touch::kBar) | shrink(0.0f) | pad(0.0f, 0.0f, 0.0f, touch::kEdge - 4.0f)).build());
    }
    const SafeArea safe = safe_of(c);
    const bool low = p.large && c.size.y < kLowScreen;
    if (low) p.large = false;
    if (c.size.y - safe.edges.top - touch::kBar - safe.bottom() < kDeckRoom) {
        for (Node& n : action) content.push_back(std::move(n));
        action.clear();
    }
    const float edge = touch::kEdge + std::max(0.0f, (c.size.x - safe.edges.left - safe.edges.right - 2.0f * touch::kEdge - p.widest) * 0.5f);
    const float top = safe.edges.top + touch::kBar, foot = safe.bottom() + (action.empty() ? 24.0f : 56.0f + 32.0f + 24.0f);
    // the large title has gone under the bar between these two
    const float gone = p.large ? num::saturate((scroll_.offset.y - 24.0f) / 24.0f) : 1.0f;
    const float frosted = p.large ? num::saturate(scroll_.offset.y / 24.0f) : num::saturate(scroll_.offset.y / 8.0f);

    std::vector<Node> page;
    if (p.large) {
        std::vector<Node> head;
        head.push_back((text_owned(p.title) | type(Tier::display) | bold | fg(t.text_primary) | ellipsis | width(pct(100))).build());
        if (!p.detail.empty()) head.push_back((text_owned(p.detail) | type(Tier::small) | fg(t.text_secondary) | wrap_text | width(pct(100))).build());
        page.push_back((v(std::move(head)) | gap(t.spaced(4)) | width(pct(100)) | opacity(1.0f - gone)).build());
    }
    for (Node& n : content) page.push_back(std::move(n));
    if (p.there < 1.0f)
        for (std::size_t i = 0; i < page.size(); ++i) {
            Style& s = page[i].style();
            s.transform = Affine::translation({(1.0f - p.there) * (24.0f + 26.0f * static_cast<float>(std::min<std::size_t>(i, 8))), 0.0f}) * s.transform;
            s.moves = true;
        }

    const auto across = pad(0.0f, safe.edges.right, 0.0f, safe.edges.left);
    std::vector<Node> layers;
    layers.push_back((v(std::move(page)) | gap(t.spaced(20)) | pad(top + (p.large ? 0.0f : 8.0f), edge + safe.edges.right, foot, edge + safe.edges.left)
                      | scroll(scroll_) | width(pct(100)) | height(pct(100)) | id_of(id)).build());
    if (!action.empty()) {
        const float deck = safe.bottom() + 56.0f + 32.0f;
        layers.push_back((v(spacer(),
                            v(v(std::move(action)) | gap(t.spaced(8)) | width(pct(100)))
                                | justify(Justify::end) | width(pct(100)) | height(deck + 24.0f)
                                | pad(0.0f, edge + safe.edges.right, safe.bottom() + 12.0f, edge + safe.edges.left)
                                | linear_gradient(t.background.fade(0.0f), t.background, {0.0f, 0.0f}, {0.0f, 60.0f / (deck + 24.0f)}) | srgb_interpolation)   // (mixed by hue, a clear end greys)
                          | width(pct(100)) | height(pct(100))).build());
    }
    Node under = low && !p.detail.empty() ? (text_owned(p.detail) | type(Tier::small) | fg(t.text_secondary) | ellipsis | width(pct(100))).build() : (box() | size(0, 0)).build();
    Node bar = touch_bar(c, p.title, std::move(under), std::move(p.before), std::move(p.after), gone);
    layers.push_back((v(std::move(bar)) | across | justify(Justify::end) | width(pct(100)) | height(top)
                      | bg(t.background.fade(frosted))).build());
    if (touch::style_of(t) == touch::Style::glass)   // (what is seen through has to have something behind it)
        layers.insert(layers.begin(), (box() | width(pct(100)) | height(pct(100)) | radial_gradient(t.accent.fade(0.30f), t.accent.fade(0.0f), {0.85f, 0.05f}, 0.9f)).build());
    return (z(std::move(layers)) | width(pct(100)) | height(pct(100)) | bg(t.background)).build();
}

}  // namespace mayag::dsl
