#pragma once
// mayag touch studio -- a program changed while it runs, not described on a settings page
//
//   Node app = view of the program as it is, untouched
//   touch_studio(c, "studio", std::move(app), m.studio, {.sections = names, .at = 2}, m.scroll, m.chips, std::move(rows))
//
//   ├── stage     the program itself, live and smaller, a camera on the part
//   │             that is being changed. Tapping a part of it goes to that part's
//   │             settings
//   └── drawer    the sections, and the settings of the one that is open
//
// The state is a StudioState in the model: look(part) aims the camera at a
// rect of the app (in the app's own px), step() moves it there, app_at() says
// which point of the app a tap on the stage was.
//
// Interaction: Clicked on part_id(id, part_stage), local -> app_at(). A section:
// Clicked on part_id(id, i). Scrolled on node_id(id) (its rows) and on
// part_id(id, part_sections). Done: Clicked on part_id(id, part_done).

#include "controls.hpp"
#include "../../core/scroll_state.hpp"

#include <algorithm>
#include <cmath>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace mayag::dsl {

inline constexpr std::size_t part_stage = part_dec + 42, part_sections = part_dec + 43, part_done = part_dec + 44;

struct StudioState {
    bool  open = false;
    float shown = 0.0f;        ///< 0: the app has the screen. 1: it is on its stage
    Rect  part{};              ///< what the camera is to look at, app px
    Vec2  at{};                ///< the app's point in the middle of the stage
    float zoom = 1.0f;

    friend constexpr bool operator==(const StudioState&, const StudioState&) = default;

    static constexpr float kDrawer = 0.56f;   ///< of the screen's height
    struct Stage { Vec2 middle, size; };
    [[nodiscard]] static Stage stage(Vec2 screen, const SafeArea& safe) noexcept {
        const float top = safe.edges.top + 8.0f, tall = std::max(screen.y * (1.0f - kDrawer) - top - 12.0f, 80.0f);
        return {{screen.x * 0.5f, top + tall * 0.5f}, {screen.x - 32.0f, tall}};
    }
    struct Shot { Vec2 at; float zoom; };
    /// What shows `r` whole, as large as it can be; never larger than it is.
    [[nodiscard]] static Shot shot(const Rect& r, Vec2 screen, const SafeArea& safe) noexcept {
        const Stage s = stage(screen, safe);
        const float z = std::clamp(std::min(s.size.x / std::max(r.size.x, 1.0f), s.size.y / std::max(r.size.y, 1.0f)), 0.2f, 0.94f);
        // (not past the app's own ends, where there is nothing to look at)
        const float half = s.size.y * 0.5f / z;
        Vec2 mid = r.center();
        mid.y = 2.0f * half >= screen.y ? screen.y * 0.5f : std::clamp(mid.y, half, screen.y - half);
        return {mid, z};
    }
    [[nodiscard]] bool seen() const noexcept { return open || shown > 0.0f; }
    void enter(const Rect& r, Vec2 screen) noexcept {
        if (!seen()) { at = Vec2{screen.x * 0.5f, screen.y * 0.5f}; zoom = 1.0f; }
        open = true;
        part = r;
    }
    void look(const Rect& r) noexcept { part = r; }
    void leave() noexcept { open = false; }
    [[nodiscard]] bool moving(Vec2 screen, const SafeArea& safe) const noexcept {
        if (!open) return shown > 0.0f;
        const Shot to = shot(part, screen, safe);
        return shown < 1.0f || !(to.at == at) || to.zoom != zoom;
    }
    void step(float dt, Vec2 screen, const SafeArea& safe, float quick = 1.0f) noexcept {
        if (dt <= 0.0f || !seen()) return;
        const float k = quick <= 0.0f ? 1.0f : 1.0f - std::exp(-dt * 13.0f * quick);
        const Shot to = open ? shot(part, screen, safe) : Shot{Vec2{screen.x * 0.5f, screen.y * 0.5f}, 1.0f};
        const auto near = [k](float& v, float want, float close) { v += (want - v) * k; if (std::abs(want - v) < close) v = want; };
        near(shown, open ? 1.0f : 0.0f, 0.004f);
        near(at.x, to.at.x, 0.2f);
        near(at.y, to.at.y, 0.2f);
        near(zoom, to.zoom, 0.001f);
    }
    /// Where the camera's middle is on the screen: the stage's, as far as it is there.
    [[nodiscard]] Vec2 middle(Vec2 screen, const SafeArea& safe) const noexcept {
        const Vec2 full{screen.x * 0.5f, screen.y * 0.5f}, on = stage(screen, safe).middle;
        return Vec2{full.x + (on.x - full.x) * shown, full.y + (on.y - full.y) * shown};
    }
    /// The app's point under `p` of the screen.
    [[nodiscard]] Vec2 app_at(Vec2 p, Vec2 screen, const SafeArea& safe) const noexcept {
        const Vec2 m = middle(screen, safe);
        return Vec2{at.x + (p.x - m.x) / zoom, at.y + (p.y - m.y) / zoom};
    }
};

struct TouchStudio {
    std::span<const std::string_view> sections;
    int at = 0;
    bool can_undo = false;
};

template <ControlContext C, class Undo>
[[nodiscard]] inline Node touch_studio(const C& c, std::string_view id, Node app, const StudioState& s, const TouchStudio& o, const ScrollState& rows_at,
                                       const ScrollState& chips_at, std::vector<Node> rows, Undo undo) {
    const Theme& t = c.theme;
    const SafeArea safe = safe_of(c);
    const Vec2 z_ = c.size, mid{z_.x * 0.5f, z_.y * 0.5f}, m = s.middle(z_, safe);
    const float in = s.shown, rest = z_.y * StudioState::kDrawer, corner = touch::rounded(t, 28.0f) * in;
    const Vec2 to{m.x - mid.x - s.zoom * (s.at.x - mid.x), m.y - mid.y - s.zoom * (s.at.y - mid.y)};

    // with the keyboard in, the drawer stands on it and takes the stage's room: what is found is seen as it is typed
    const float keys = safe.keyboard, tall = rest + (z_.y - safe.edges.top - 8.0f - keys - rest) * num::saturate(keys / 200.0f);
    const Color<Srgb> around = mix(t.background, colors::black, t.mode == Mode::dark ? 0.35f : 0.12f);
    constexpr float kRim = 16.0f;
    std::vector<Node> layers;
    layers.push_back((v(node(std::move(app))) | width(z_.x) | height(z_.y) | absolute(0.0f, 0.0f)
                      | transform(Affine::translation(to) * Affine::scaling({s.zoom, s.zoom}))).build());
    // the app's corners are cut by what is around it, and its edge drawn, so that
    // the one is not taken for more of the other
    if (in > 0.0f)
        layers.push_back((box() | width(z_.x + 2.0f * kRim) | height(z_.y + 2.0f * kRim) | absolute(-kRim, -kRim) | radius(corner + kRim) | border(kRim, around)
                          | transform(Affine::translation(to) * Affine::scaling({s.zoom, s.zoom}))).build());
    layers.push_back((box() | width(z_.x) | height(z_.y) | absolute(0.0f, 0.0f) | radius(corner) | border(2.0f, t.border_strong.fade(in))
                      | transform(Affine::translation(to) * Affine::scaling({s.zoom, s.zoom}))).build());
    if (in > 0.0f) {   // the phone's own strip on top stays readable, whatever part of the app is up there
        const float strip = safe.edges.top, app_top = m.y - s.zoom * s.at.y;
        layers.push_back((v(box() | width(pct(100)) | height(strip) | bg(around), box() | width(pct(100)) | height(20.0f) | linear_gradient(around, around.fade(0.0f), {0.5f, 0.0f}, {0.5f, 1.0f}))
                          | width(pct(100)) | absolute(0.0f, 0.0f) | opacity(in * num::saturate((strip - app_top) / 16.0f))).build());
    }
    layers.push_back((box() | width(z_.x) | height(z_.y) | absolute(0.0f, 0.0f) | role(a11y::Role::button) | label("The app: tap a part to change it") | id_of(id, part_stage)).build());

    std::vector<Node> chips;
    for (std::size_t i = 0; i < o.sections.size(); ++i) {
        const bool on = static_cast<int>(i) == o.at;
        chips.push_back((h(h(text_of(o.sections[i]) | type(Tier::small) | semibold | fg(on ? t.on_accent : t.text_secondary)) | center | height(36) | pad(0.0f, 14.0f) | radius(touch::rounded(t, 18.0f))
                             | bg(on ? t.accent : t.surface_raised) | transition())
                         | center | shrink(0.0f) | height(touch::kTarget) | role(a11y::Role::tab) | selected(on) | label(o.sections[i]) | id_of(id, i)).build());
    }
    std::vector<Node> head;
    head.push_back((text_of("Make it yours") | type(Tier::large) | semibold | fg(t.text_primary) | grow()).build());
    if (o.can_undo) head.push_back((touch_icon(c, "studio undo", Icon::undo, "Undo") | on_click(std::move(undo))).build());
    head.push_back((h(text_of("Done") | type(Tier::body) | semibold | fg(t.accent)) | center | height(touch::kTarget) | min_size(64, touch::kTarget)
                    | role(a11y::Role::button) | label("Done") | id_of(id, part_done)).build());
    layers.push_back((v(h(std::move(head)) | align(Align::center) | height(56) | pad(0.0f, 8.0f, 0.0f, 20.0f) | width(pct(100)),
                        h(std::move(chips)) | gap(8.0f) | scroll(chips_at, ScrollAxis::horizontal) | pad(0.0f, 20.0f) | height(touch::kTarget) | width(pct(100)) | shrink(0.0f) | id_of(id, part_sections),
                        v(std::move(rows)) | gap(t.spaced(10)) | scroll(rows_at) | grow() | shrink() | min_size(0, 0) | width(pct(100))
                            | pad(12.0f, 20.0f, (keys > 0.0f ? 0.0f : safe.edges.bottom) + 24.0f, 20.0f) | id_of(id))
                      | width(pct(100)) | height(tall) | absolute(0.0f, z_.y - keys - tall) | radius(touch::rounded(t, 28.0f), touch::rounded(t, 28.0f), 0.0f, 0.0f) | bg(t.surface) | border(touch::line_of(t).width, touch::line_of(t).color)
                      | shadow(40.0f, colors::black.fade(0.4f * in), {0.0f, -8.0f}) | translate(0.0f, tall * (1.0f - in))
                      | role(a11y::Role::dialog) | label("Make it yours")).build());
    return (z(std::move(layers)) | width(pct(100)) | height(pct(100)) | bg(around) | clip).build();
}

/// What a tab grows out of, and goes back into: `whole` drawn as if it were
/// `from` when `t` is 0, the screen when it is 1.
[[nodiscard]] inline Node touch_grow(Node whole, const Rect& from, Vec2 screen, float t) {
    const float w = from.size.x / std::max(screen.x, 1.0f), s = w + (1.0f - w) * t;
    const Vec2 a{from.origin.x + from.size.x * 0.5f, from.origin.y + screen.y * w * 0.5f}, b{screen.x * 0.5f, screen.y * 0.5f};
    const Vec2 at{a.x + (b.x - a.x) * t - b.x, a.y + (b.y - a.y) * t - b.y};
    return (v(node(std::move(whole))) | width(screen.x) | height(screen.y) | clip | opacity(num::saturate(t * 3.0f))
            | transform(Affine::translation(at) * Affine::scaling({s, s}))).build();
}

}  // namespace mayag::dsl
