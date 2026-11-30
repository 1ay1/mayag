#pragma once
// mayag::widget toast — transient notifications: compact monospace chips, bottom-right
//
//   toasts(c, "toasts", m.toasts)    // the app expires them on its own clock
//
// Interaction: Clicked on part_id(id, i) -> dismiss toast i; Clicked on
// part_id(id, toast_part_action + i) -> run its action. Two targets: a click
// meant to wave a toast away must never run an "undo" it carries.

#include "control.hpp"
#include "hud.hpp"
#include "../scene/overlay.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace mayag::dsl {

inline constexpr std::size_t toast_part_action = part_dec + 7000;

struct Toast {
    std::string title;
    std::string body;
    enum class Kind : std::uint8_t { info, success, warning, error } kind = Kind::info;
    std::string action;   ///< a button label, or empty
};

template <ControlContext C>
inline void toasts(const C& c, std::string_view id, const std::vector<Toast>& items, Vec2 window_size) {
    if (items.empty()) return;
    const Theme& t = c.theme;
    // one compact monospace line per toast: [tag] title  body  ×   [action]
    std::vector<Node> cards;
    const float fs = t.type(Tier::body);
    const auto dim = mix(t.text_primary, t.background, 0.45f);
    float widest = 0.0f;
    for (std::size_t i = 0; i < items.size(); ++i) {
        const Toast& k = items[i];
        using K = Toast::Kind;
        const Color<Srgb> tone = k.kind == K::error ? t.danger : k.kind == K::warning ? t.warning
                               : k.kind == K::success ? t.success : t.info;
        const std::string tag = k.kind == K::error ? "ERR" : k.kind == K::warning ? "WARN" : k.kind == K::success ? "OK" : "INFO";
        std::vector<HudSeg> segs{{k.title, t.text_primary, true}};
        if (!k.body.empty()) segs.push_back({k.body.size() > 48 ? k.body.substr(0, 47) + "\u2026" : k.body, dim});
        if (k.action.empty()) segs.push_back({"\u00D7", dim});
        std::size_t chars = tag.size() + 4 + (k.action.empty() ? 0 : k.action.size() + 4);
        for (const auto& sg : segs) chars += sg.text.size() + 1;
        widest = std::max(widest, static_cast<float>(chars) * fs * 0.6f + (k.action.empty() ? 0.0f : 12.0f));
        Node chip = (hud_chip(c, segs, {.tag = tag, .tone = tone, .size = fs, .hot = c.hovered(part_id(id, i))})
                     | pointer_cursor | tooltip("dismiss") | id_of(id, i)).build();
        if (k.action.empty()) { cards.push_back(std::move(chip)); continue; }
        const auto aid = part_id(id, toast_part_action + i);
        const bool ahov = c.hovered(aid);
        cards.push_back((h(std::move(chip),
                           h(text_owned(k.action) | font(fs) | monospace | semibold | fg(ahov ? t.background : t.accent))
                               | height(std::round(fs * 1.75f)) | pad(0, 10.0f) | center | radius(t.rounded(5.0f))
                               | bg(ahov ? t.accent : t.accent.fade(0.14f)) | border(1.0f, t.accent.fade(0.5f))
                               | pointer_cursor | label(k.action) | id_of_raw(aid))
                         | gap(4.0f) | align(Align::center)).build());
    }
    const float row = std::round(fs * 1.75f) + 4.0f;
    c.overlay(Overlay{
        .content = (v(std::move(cards)) | gap(4.0f) | align(Align::end)).build(),
        .id = part_id(id, part_menu),
        .placement = Placement::cursor,
        .dismiss = Dismiss::never,
        .layer = 20,
        .at = Vec2{std::max(window_size.x - widest - 24.0f, 8.0f), window_size.y - 44.0f - row * static_cast<float>(items.size())},
    });
}

}  // namespace mayag::dsl
