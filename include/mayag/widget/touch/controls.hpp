#pragma once
// mayag touch controls -- what a finger presses or types into
//
//   touch_button(c, "add", "Add a computer", {.icon = Icon::plus, .wide = true}) | on_click(Add{})
//   touch_icon(c, "back", Icon::chevron_left, "Back")                            | on_click(Back{})
//   touch_field(c, "host", m.host, {.label = "Address", .placeholder = "user@address"})
//
// Interaction: Clicked on node_id(id). A field takes typing while it is
// focused (its text is a TextEditState in the model, as text_field's).

#include "look.hpp"
#include "../control.hpp"
#include "../icons.hpp"
#include "../text_field.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace mayag::dsl {

enum class TouchTone : std::uint8_t { primary, plain, quiet, danger };

struct TouchButton {
    TouchTone tone = TouchTone::primary;
    std::optional<Icon> icon{};
    bool wide = false;       ///< as wide as its place: a page's main action
    bool off = false;        ///< it cannot be pressed now
};

/// A button: 48 px tall, 56 when it is the page's own.
template <ControlContext C>
[[nodiscard]] inline auto touch_button(const C& c, std::string_view id, std::string words, TouchButton o = {}) {
    const Theme& t = c.theme;
    const Sheet& s = sheet_of(t);
    const Look& look = o.tone == TouchTone::primary ? s.primary : o.tone == TouchTone::danger ? s.danger : o.tone == TouchTone::quiet ? s.ghost : s.button;
    const Color<Srgb> ink = o.tone == TouchTone::primary ? t.on_accent : o.tone == TouchTone::danger ? t.on_danger : o.tone == TouchTone::quiet ? legible(t.readable(t.accent), t.background, 4.5f) : t.text_primary;   // (it lies on a card or on the page)
    std::vector<Node> in;
    if (o.icon) in.push_back(Node(icon(c, *o.icon, 18.0f, ink)));
    std::string said = words;
    in.push_back((text_owned(std::move(words)) | with_look(s.label)).build());
    return h(std::move(in)) | center | gap(t.spaced(8)) | height(o.wide ? 56.0f : touch::kTarget) | min_size(touch::kTarget, touch::kTarget)
         | width(o.wide ? pct(100) : auto_length) | surface_caps | with_look(look, t) | fg(ink) | disabled(o.off)
         | role(a11y::Role::button) | label(said) | id_of(id);
}

/// A glyph alone, on a full target. `says`: its name, for who cannot see it.
template <ControlContext C>
[[nodiscard]] inline auto touch_icon(const C& c, std::string_view id, Icon glyph, std::string_view says, std::optional<Color<Srgb>> ink = {}) {
    const Theme& t = c.theme;
    return h(Node(icon(c, glyph, 20.0f, ink.value_or(t.text_primary)))) | center | size(touch::kTarget, touch::kTarget) | surface_caps
         | with_look(sheet_of(t).icon_button, t) | role(a11y::Role::button) | label(says) | id_of(id);
}

struct TouchField {
    std::string label, placeholder;
    std::string hint;       ///< under it, quietly
    std::string wrong;      ///< instead of the hint, when what is there will not do
    bool secret = false;    ///< dots for letters
    std::optional<bool> active{};   ///< whether it takes what is typed, when the program says so and not the focus (a sheet's one field, a form's next)
};

/// A line of text, its name above it and what is wrong with it below.
template <ControlContext C>
[[nodiscard]] inline auto touch_field(const C& c, std::string_view id, const TextEditState& text, TouchField o = {}) {
    const Theme& t = c.theme;
    const auto nid = node_id(id);
    const bool on = o.active.value_or(c.focused(nid)), bad = !o.wrong.empty();
    TextEditState shown = text;
    if (o.secret) {   // a dot a character, the caret after as many
        const auto dots = [](std::string_view s) {
            std::string d;
            for (const char ch : s) if ((static_cast<unsigned char>(ch) & 0xC0) != 0x80) d += "\u2022";
            return d;
        };
        const std::string_view all = text.text;
        shown.caret = dots(all.substr(0, std::min(text.caret, all.size()))).size();
        shown.anchor = dots(all.substr(0, std::min(text.anchor, all.size()))).size();
        shown.text = dots(all);
    }
    const Color<Srgb> line = bad ? t.danger : on ? t.accent : t.border_strong.fade(0.0f);
    std::vector<Node> col;
    if (!o.label.empty()) col.push_back((text_owned(o.label) | type(Tier::small) | fg(bad ? t.danger : t.text_secondary)).build());
    // text_field's own box, at a finger's size: one frame, all of it the target
    Node field = text_field(t, shown, on, nid, o.placeholder).build();
    Style& s = field.style();
    const float line_h = std::ceil(t.type(Tier::body) * 1.25f);
    s.layout.width = pct(100);
    s.layout.height = px(56.0f);
    s.layout.padding = Insets{(56.0f - line_h) * 0.5f, t.spaced(16)};
    s.corners = Corners{t.radius_medium};
    bg(t.surface_raised).apply(s);
    border(2.0f, line).apply(s);
    col.push_back(std::move(field));
    if (bad || !o.hint.empty())
        col.push_back((text_owned(bad ? o.wrong : o.hint) | type(Tier::small) | fg(bad ? t.danger : t.text_secondary) | wrap_text | width(pct(100))).build());
    return v(std::move(col)) | gap(t.spaced(8)) | width(pct(100));
}

}  // namespace mayag::dsl
