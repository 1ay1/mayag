#pragma once
// mayag touch reading -- further up in a terminal, without losing either end of it
//
//   touch_live(c, "live", box, {.grid = &newest, .theme = th, .view = o, .rows = 4, .ease = m.live, .fresh = 12}, &foot)
//   touch_command(c, "command", box, {.line = "make test", .time = "41s", .state = CommandState::ok, .through = 0.4f, .ease = m.head})
//
// Two leaves of the terminal's own paper, one from either edge. At the foot the
// newest lines, as they are now, and how many came since: a tap goes there. At
// the head the command whose output is being read, how it went, and along
// its edge how far through that one is: a tap goes to its prompt.
//
// `ease` 0..1 is how far each is in. Interaction: Clicked on node_id(id).

#include "controls.hpp"
#include "../terminal/history.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace mayag::dsl {

namespace touch_leaf {
/// A leaf over a terminal: its paper, a step nearer the ink, and its edge.
struct Leaf { Color<Srgb> paper, line, ink, dim; float round = 16.0f; };
[[nodiscard]] inline Leaf leaf_of(const Theme& t, const TermTheme& th) {
    const Color<Srgb> paper = rgb_of(th.bg), ink = rgb_of(th.fg);
    return {mix(paper, ink, 0.07f), mix(paper, ink, 0.20f), ink, mix(ink, paper, 0.38f), touch::rounded(t, 16.0f)};
}
[[nodiscard]] constexpr float eased(float at) noexcept { const float u = 1.0f - num::saturate(at); return 1.0f - u * u; }
/// "7", "999", "12k": as short as it can be said.
[[nodiscard]] inline std::string few(std::int64_t n) {
    return n < 10'000 ? std::to_string(n) : n < 1'000'000 ? std::to_string(n / 1000) + "k" : std::to_string(n / 1'000'000) + "M";
}
}  // namespace touch_leaf

struct TouchLive {
    const TermGrid* grid = nullptr;   ///< the newest `rows` lines
    TermTheme       theme{};
    TermViewOptions view{};           ///< the terminal's own: its font, its column
    int             rows = 4;
    float           ease = 1.0f;
    std::int64_t    fresh = 0;        ///< lines that came since one left the newest
};

inline constexpr float kLivePad = 8.0f, kLiveTag = 28.0f;

/// The leaf first, then the tag on its edge. `takes`: px of the foot it covers.
template <ControlContext C>
[[nodiscard]] inline std::vector<Node> touch_live(const C& c, std::string_view id, const TermBox& b, const TouchLive& p, float* takes = nullptr) {
    const Theme& t = c.theme;
    const float e = touch_leaf::eased(p.ease), full = static_cast<float>(std::max(p.rows, 1)) * b.cell_h + 2.0f * kLivePad, y = b.size.y - full * e;
    if (takes != nullptr) *takes = full * e;
    std::vector<Node> out;
    if (p.grid == nullptr || p.ease <= 0.0f) return out;
    const touch_leaf::Leaf leaf = touch_leaf::leaf_of(t, p.theme);
    TermViewOptions v_ = p.view;
    v_.focused = v_.cursor_on = v_.takes_typing = false;
    v_.cursor_trail_a = v_.cursor_glow = v_.cursor_dx = v_.cursor_dy = v_.y_offset = 0.0f;
    v_.opacity = 0.0f;   // (the leaf is what it lies on)
    v_.origin_y = kLivePad;
    v_.says.clear();
    Node lines = terminal_view(c, std::string{id} + " lines", *p.grid, p.theme, v_);
    lines.style().id = 0;   // (what is touched is the leaf)
    out.push_back((v(node(std::move(lines)) | width(pct(100)) | height(full))
                   | size(b.size.x + 2.0f, full + 1.0f) | pad(0.0f, 1.0f) | absolute(-1.0f, y) | radius(leaf.round, leaf.round, 0.0f, 0.0f) | bg(leaf.paper) | border(1.0f, leaf.line)
                   | shadow(28.0f, colors::black.fade(0.34f * e), {0.0f, -6.0f}) | role(a11y::Role::button) | label("Go to the newest line") | id_of(id)).build());
    const bool fresh = p.fresh > 0;
    const Color<Srgb> on = fresh ? t.on_accent : leaf.ink, under = fresh ? t.accent : mix(leaf.paper, leaf.ink, 0.08f);
    std::vector<Node> tag;
    if (!fresh) tag.push_back((box() | size(7.0f, 7.0f) | radius(3.5f) | shrink(0.0f) | bg(t.accent)).build());
    tag.push_back((text_owned(fresh ? touch_leaf::few(p.fresh) + " new" : std::string{"Live"}) | type(Tier::small) | semibold | fg(on)).build());
    tag.push_back(Node(icon(c, Icon::arrow_down, 14.0f, on)));
    out.push_back((h(spacer(), h(std::move(tag)) | align(Align::center) | gap(6.0f) | height(kLiveTag) | pad(0.0f, 10.0f, 0.0f, 12.0f) | radius(touch::rounded(t, kLiveTag * 0.5f)) | bg(under)
                                   | border(1.0f, fresh ? under : leaf.line) | shadow(10.0f, colors::black.fade(0.28f), {0.0f, 2.0f}))
                   | width(b.size.x) | height(kLiveTag) | pad(0.0f, 30.0f, 0.0f, 0.0f) | absolute(0.0f, y - kLiveTag * 0.72f) | opacity(e)).build());   // (clear of the scrollbar)
    return out;
}

struct TouchCommand {
    std::string  line, time;          ///< as it was typed; "41s"
    CommandState state = CommandState::ok;
    int          exit_code = 0;
    float        through = 0.0f;      ///< 0..1: how much of its output is above
    float        ease = 1.0f;
};

inline constexpr float kCommandTall = 44.0f;

template <ControlContext C>
[[nodiscard]] inline Node touch_command(const C& c, std::string_view id, const TermBox& b, const TermTheme& th, const TouchCommand& p) {
    const Theme& t = c.theme;
    const touch_leaf::Leaf leaf = touch_leaf::leaf_of(t, th);
    const float e = touch_leaf::eased(p.ease), wide = b.size.x + 2.0f, r = std::max(leaf.round, 2.0f), line = std::max(wide - 2.0f * r, 0.0f);
    const Color<Srgb> tone = legible(p.state == CommandState::failed ? t.danger : p.state == CommandState::ok ? t.success : t.accent, leaf.paper, 3.0f);
    std::vector<Node> row;
    if (p.state == CommandState::running) row.push_back((box() | size(9.0f, 9.0f) | radius(4.5f) | shrink(0.0f) | bg(tone)).build());
    else row.push_back(Node(icon(c, p.state == CommandState::failed ? Icon::close : Icon::check, 16.0f, tone)));
    row.push_back((term_detail::mono(p.line.empty() ? std::string{"command"} : p.line, b.font_size, leaf.ink) | semibold | grow() | shrink() | ellipsis | min_size(0, 0)).build());
    const std::string how = p.state == CommandState::failed ? "exit " + std::to_string(p.exit_code) : p.state == CommandState::running ? "running" : "";
    if (!how.empty()) row.push_back((text_owned(how) | type(Tier::small) | semibold | fg(tone) | shrink(0.0f)).build());
    if (!p.time.empty()) row.push_back((text_owned(p.time) | type(Tier::small) | fg(leaf.dim) | shrink(0.0f)).build());
    row.push_back(Node(icon(c, Icon::chevron_up, 16.0f, leaf.dim)));
    return (z(box() | size(line, 2.0f) | absolute(r, kCommandTall - 3.0f) | radius(1.0f) | bg(leaf.ink.fade(0.10f)),
              box() | size(line * num::saturate(p.through), 2.0f) | absolute(r, kCommandTall - 3.0f) | radius(1.0f) | bg(tone),
              h(std::move(row)) | align(Align::center) | gap(10.0f) | width(pct(100)) | height(pct(100)) | pad(0.0f, 16.0f))
            | size(wide, kCommandTall) | absolute(-1.0f, -kCommandTall * (1.0f - e) - 1.0f) | radius(0.0f, 0.0f, leaf.round, leaf.round) | bg(leaf.paper) | border(1.0f, leaf.line)
            | shadow(24.0f, colors::black.fade(0.30f * e), {0.0f, 6.0f}) | role(a11y::Role::button) | label("To the start of " + (p.line.empty() ? std::string{"this command"} : p.line)) | id_of(id)).build();
}

}  // namespace mayag::dsl
