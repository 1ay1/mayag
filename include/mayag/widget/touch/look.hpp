#pragma once
// mayag touch look -- every widget, for a finger
//
//   static Theme theme(const Model& m) { return looks::touch({.accent = m.accent}); }
//
// What changes from a desktop look, and why:
//
//   size     16 px body text, and nothing a finger is meant for under 48 px
//   hover    none: a finger has no hover, and what it last touched kept one
//   press    answers at once and gives a little (scale), since the finger
//            covers what it presses
//   depth    tone, not lines: each surface a step lighter than the one under
//            it. Hairlines only between the rows of one card
//   accent   the one main action, and what is on. Never decoration

#include "../../app/context.hpp"
#include "../sheet.hpp"

namespace mayag {

namespace touch {
/// The least a finger is given to hit, and the page's measures, logical px.
inline constexpr float kTarget = 48.0f;
inline constexpr float kRow    = 68.0f;   ///< a row of two lines
inline constexpr float kBar    = 56.0f;   ///< the bar on top of a page
inline constexpr float kEdge   = 16.0f;   ///< from the screen's side to what is on it
/// `px` of corner as the theme rounds: its large radius is 24 when it comes.
[[nodiscard]] constexpr float rounded(const Theme& t, float px) noexcept { return px * t.radius_large / 24.0f; }

/// mayag's looks, at a finger's size: soft is touch's own.
enum class Style : std::uint8_t { soft, brutal, glass, refined, terminal, count_ };
}  // namespace touch

namespace sheets {

[[nodiscard]] inline const Sheet& touch() {
    using namespace dsl;
    static const Sheet s = [] {
        Sheet x = Sheet::standard();
        x.label = look(font(var::font_md), semibold);

        x.button = look(
            pad(0.0f, var::space(2.5f)), radius(var::radius_lg), bg(var::surface_raised), fg(var::text_primary),
            pressed(bg(var::overlay), scale(0.96f)),
            focus_visible(border(var::line_focus, var::focus_ring)),
            when(state::disabled, opacity(0.4f)), transition(var::motion_emphasis), moves);   // (`moves`: pressed, its words are not drawn anew at every size on the way)
        x.primary = extend(x.button, bg(var::accent), fg(var::on_accent), pressed(bg(var::accent_active), scale(0.96f)));
        x.danger  = extend(x.button, bg(var::danger), fg(var::on_danger), pressed(opacity(0.8f), scale(0.96f)));   // (solid: what cannot be undone is not whispered)
        x.ghost   = extend(x.button, bg(var::surface_raised.fade(0.0f)), fg(var::accent), pressed(bg(var::accent.fade(0.14f)), scale(0.96f)));

        x.card  = look(bg(var::surface), radius(var::radius_lg));
        x.panel = look(bg(var::surface), radius(var::radius_lg), shadow(40.0f, colors::black.fade(0.34f), {0.0f, 8.0f}, -4.0f));
        x.glass = look(bg(var::surface.fade(0.84f)), backdrop_blur(28.0f));

        x.item = look(bg(var::surface_raised.fade(0.0f)), fg(var::text_primary),
                      pressed(bg(var::surface_raised)),
                      when(state::selected, bg(var::accent.fade(0.14f))),
                      when(state::disabled, opacity(0.4f)), transition());
        x.icon_button = look(radius(var::radius_full), bg(var::surface_raised.fade(0.0f)), fg(var::text_primary),
                             pressed(bg(var::surface_raised), scale(0.88f)),
                             when(state::selected, bg(var::accent.fade(0.16f)), fg(var::accent)),
                             when(state::disabled, opacity(0.4f)), transition(var::motion_emphasis), moves);
        x.segment = look(radius(var::radius_md), bg(var::surface_raised.fade(0.0f)), fg(var::text_secondary),
                         when(state::checked, bg(var::surface_raised), fg(var::text_primary)), transition());
        return x;
    }();
    return s;
}

/// The touch sheet in one of mayag's looks. The sizes are touch's: a look is
/// what edges, fills and presses are like, never how big a target is.
[[nodiscard]] inline const Sheet& touch(::mayag::touch::Style style) {
    using namespace dsl;
    using Style = ::mayag::touch::Style;
    static const auto outlined = [](auto edge, auto fill, auto pressed_) {
        Sheet x = touch();
        x.button  = extend(x.button, edge, fill, pressed_);
        x.primary = extend(x.primary, edge);
        x.danger  = extend(x.danger, edge);
        return x;
    };
    static const Sheet brutal = [] {
        Sheet x = outlined(border(2.0f, var::text_primary), shadow(0.5f, var::text_primary, {3.0f, 3.0f}), pressed(translate(2.0f, 2.0f)));
        x.label   = look(font(var::font_md), bold);
        x.primary = extend(x.primary, shadow(0.5f, var::text_primary, {3.0f, 3.0f}), pressed(translate(2.0f, 2.0f)));
        x.card    = extend(x.card, border(2.0f, var::text_primary), shadow(0.5f, var::text_primary, {4.0f, 4.0f}));
        return x;
    }();
    static const Sheet glass = [] {
        Sheet x = outlined(border(1.0f, var::text_primary.fade(0.18f)), bg(var::text_primary.fade(0.08f)), pressed(bg(var::text_primary.fade(0.18f))));
        x.card  = extend(x.card, bg(var::text_primary.fade(0.06f)), border(1.0f, var::text_primary.fade(0.14f)));
        return x;
    }();
    static const Sheet refined = [] {
        Sheet x = outlined(border(1.0f, var::border), bg(var::surface_raised), pressed(bg(var::surface)));
        x.label = look(font(var::font_md), weight(FontWeight::medium));
        x.card  = extend(x.card, border(1.0f, var::border));
        return x;
    }();
    static const Sheet terminal = [] {
        Sheet x = outlined(border(1.0f, var::accent), bg(var::accent.fade(0.0f)), pressed(bg(var::accent.fade(0.25f))));
        x.label = look(font(var::font_md), bold, tracking(0.8f));
        x.card  = extend(x.card, border(1.0f, var::accent.fade(0.45f)));
        return x;
    }();
    switch (style) {
        case Style::brutal: return brutal;
        case Style::glass: return glass;
        case Style::refined: return refined;
        case Style::terminal: return terminal;
        default: return touch();
    }
}

}  // namespace sheets

namespace touch {
[[nodiscard]] inline Style style_of(const Theme& t) {
    for (int i = 1; i < static_cast<int>(Style::count_); ++i)
        if (t.sheet == &sheets::touch(static_cast<Style>(i))) return static_cast<Style>(i);
    return Style::soft;
}
/// The line round a surface, and the hard shadow under it (px; 0: none).
struct Edge { float width = 0.0f; Color<Srgb> color{}; float drop = 0.0f; };
[[nodiscard]] inline Edge edge_of(const Theme& t) {
    switch (style_of(t)) {
        case Style::brutal: return {2.0f, t.text_primary, 3.0f};
        case Style::glass: return {1.0f, t.text_primary.fade(0.16f)};
        case Style::refined: return {1.0f, t.border_strong};
        case Style::terminal: return {1.0f, t.accent.fade(0.45f)};
        default: return {1.0f, t.border};
    }
}
/// ...round a control or a sheet, which touch's own look tells by tone alone.
[[nodiscard]] inline Edge line_of(const Theme& t) { return style_of(t) == Style::soft ? Edge{0.0f, t.border} : edge_of(t); }
}  // namespace touch

namespace looks {
[[nodiscard]] inline Theme touch(Seed s = {.accent = rgb<0xCBA6F7>, .mode = Mode::dark}) {
    Theme t = derive(s);
    t.font_size     = 16.0f * s.type;
    t.radius_small  = 12.0f * s.roundness;
    t.radius_medium = 16.0f * s.roundness;
    t.radius_large  = 24.0f * s.roundness;
    // A filled button is the one thing read at arm's length: its label takes
    // whichever of the two inks stands out more, not the first that passes.
    const Color<Srgb> light = colors::white, dark = Color<Oklch>{0.18f, 0.02f, t.accent.to<Oklch>().c2}.to<Srgb>();
    t.on_accent = contrast_ratio(light, t.accent) > contrast_ratio(dark, t.accent) ? light : dark;
    if (contrast_ratio(t.on_accent, t.accent) < 4.5f)   // (an accent in the middle: one of the two ends always does)
        t.on_accent = contrast_ratio(light, t.accent) > contrast_ratio(colors::black, t.accent) ? light : colors::black;
    t.on_danger = contrast_ratio(colors::white, t.danger) > contrast_ratio(colors::black, t.danger) ? colors::white : colors::black;
    t.sheet = &sheets::touch();
    t.motion_emphasis = {480.0f, 28.0f};   // (what a finger lets go of springs back at once, and once)
    return t;
}
/// ...in one of mayag's looks; a square one has no corners whatever the seed says.
[[nodiscard]] inline Theme touch(Seed s, ::mayag::touch::Style style) {
    if (style == ::mayag::touch::Style::brutal || style == ::mayag::touch::Style::terminal) s.roundness = 0.0f;
    Theme t = touch(s);
    t.sheet = &sheets::touch(style);
    return t;
}
}  // namespace looks

namespace dsl {
/// What the system draws over the edges, from any control context.
template <class C>
[[nodiscard]] SafeArea safe_of(const C& c) noexcept {
    if constexpr (requires { { c.safe } -> std::convertible_to<SafeArea>; }) return c.safe;
    else if constexpr (requires { { c.c.safe } -> std::convertible_to<SafeArea>; }) return c.c.safe;
    else return {};
}
}  // namespace dsl

}  // namespace mayag
