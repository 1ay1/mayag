#pragma once
// mayag touch key bar -- the keys an on-screen keyboard has not
//
//   touch_keys(c, "keys", m.keys_scroll, {{"esc"}, {"ctrl", held}, ...}, {.rows = 2})
//
// Eleven caps on a phone's width are 29 px each, and are missed. So: caps of a
// full target in a row that scrolls, and in its middle, always there and in
// reach of either thumb, the pad -- one key for all four arrows:
//
//   tap a side      that arrow, once; also when the finger slips a little
//   hold a side     that arrow, on and on
//   swipe           that arrow, once, however far it goes
//   slide           a finger that stays, and takes its time: one more every `step`
//                   px; rest out there and it goes on by itself, the faster the
//                   farther. Turn, and it turns. Come
//                   back, and it stops. Beside the glass's edge "out there" is
//                   nearer, so it is in reach that way too.
//   hold its middle where a ring opens from (ring.hpp)
//
// Interaction: Clicked on part_id(id, i). The row: Scrolled on node_id(id), and
// with the pad in the middle its other half on part_id(id, part_far). The pad:
// Scrolled on part_id(id, part_pad) -> KeyPad::steps(), Clicked -> pad_tap(),
// a hold -> pad_side(), KeyPad::press() and move(); while KeyPad::held, tick()
// every frame. Both events' `local`, less TouchKeys::middle(), is from its middle.

#include "controls.hpp"
#include "../../core/scroll_state.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace mayag::dsl {

struct TouchKey {
    std::string cap;
    bool held = false;       ///< a modifier, for the next key
    bool locked = false;     ///< ...and for all after it, until it is pressed again
    std::string says{};      ///< its name, where the cap is a sign
    std::optional<Icon> icon{};   ///< instead of the cap
};

inline constexpr std::size_t part_pad = part_dec + 41, part_far = part_dec + 42;
inline constexpr float kPadStep = 16.0f;

struct PadSteps { int x = 0, y = 0; friend constexpr bool operator==(const PadSteps&, const PadSteps&) = default; };
/// The arrow at `off` from the pad's middle; none: the middle itself, `mid` px each way.
[[nodiscard]] constexpr PadSteps pad_side(Vec2 off, Vec2 mid = {9.0f, 8.0f}) noexcept {
    const float x = off.x < 0.0f ? -off.x : off.x, y = off.y < 0.0f ? -off.y : off.y;
    if (x <= mid.x && y <= mid.y) return {};
    return x >= y * 1.2f ? PadSteps{off.x > 0.0f ? 1 : -1, 0} : PadSteps{0, off.y > 0.0f ? 1 : -1};
}
/// ...of a tap: that means an arrow wherever it lands (a hold of the middle is something else), but for the very point.
[[nodiscard]] constexpr PadSteps pad_tap(Vec2 off) noexcept { return pad_side(off, {3.0f, 3.0f}); }

/// What a slide on the pad began with.
struct PadFrom {
    PadSteps side{};   ///< where the finger came down: its arrow, should it only have slipped (pad_tap)
    Vec2     glass{};  ///< how large the window is; nothing: there is room all around
};

/// A finger on the pad, as whole steps: near where it came down each `step` px
/// is one, farther out it is a stick that is held over.
struct KeyPad {
    using Steps = PadSteps;
    static constexpr float kFar = 32.0f;      ///< px out: here it goes on by itself
    static constexpr float kMost = 92.0f;     ///< farther is no faster, and the middle comes along: the way back is never long
    static constexpr float kSoon = 0.14f;     ///< s of rest out there before it does
    static constexpr float kFirst = 6.0f;     ///< px (of a drag, so past its slop) to the first step: a swipe is an arrow
    static constexpr float kSwipe = 0.3f;     ///< s a slide is taken for a swipe, which is that one arrow
    static constexpr float kSwift = 200.0f, kStill = 60.0f;   ///< px/s: faster, it is a swipe for longer; slower, the finger rests
    static constexpr float kSlow = 9.0f, kFast = 80.0f, kFastLines = 30.0f;   ///< steps a second, just out and all the way; up and down

    Vec2  out{}, rest{}, last{};  ///< from its middle to the finger; not yet a step; where it was
    Vec2  glass{};                ///< PadFrom::glass
    float beyond = 0.0f, ran = 0.0f, owed = 0.0f;
    float age = 0.0f, gone = 0.0f, pace = 0.0f;   ///< s it is held; px since the last tick; px/s, evened out
    bool  held = false, going = false;
    bool  slides = false;         ///< it is no swipe: the finger stayed
    bool  begun = false;          ///< it made a step
    bool  across = false;         ///< it leans up or down more than along
    int   made = 0;               ///< steps this way, for the eye
    Steps way{};
    friend constexpr bool operator==(const KeyPad&, const KeyPad&) = default;

    /// A drag's events. Steps right (+) and down (+); what is left waits for the next.
    [[nodiscard]] Steps steps(const Scrolled& e, float step = kPadStep, const PadFrom& from = {}) noexcept {
        if (e.ended || e.momentum) {
            // It never got as far as a step (or not even off its place, put on something that still glided): it was a tap
            // that slipped, on the side it came down on; from the middle, the way it slipped.
            const Steps tap = e.momentum || begun ? Steps{} : !(from.side == Steps{}) ? from.side : pad_side(out, {});
            *this = {};
            return tap;
        }
        // (the finger itself, not the drag's axis: a thumb goes right, then down, in one go)
        const bool at = e.at.x != 0.0f || e.at.y != 0.0f;
        const Vec2 d = held && at ? e.at - last : e.delta;
        if (!held) glass = from.glass;
        held = true;
        last = e.at;
        return lean_by(d, step);
    }
    /// A hold on one of its sides: that arrow now, and on.
    [[nodiscard]] Steps press(Vec2 at, Steps side) noexcept {
        *this = {};
        held = going = slides = true;
        last = at;
        out = Vec2{static_cast<float>(side.x), static_cast<float>(side.y)} * (kFar + 14.0f);
        across = side.y != 0;
        return count(side);
    }
    /// ...and the finger moves.
    [[nodiscard]] Steps move(Vec2 at, float step = kPadStep) noexcept {
        if (!held) return {};
        const Vec2 d = at - last;
        last = at;
        return lean_by(d, step);
    }
    void end() noexcept { *this = {}; }

    /// The steps `dt` seconds of being out there make.
    [[nodiscard]] Steps tick(float dt) noexcept {
        if (!held || dt <= 0.0f) return {};
        // (moves and frames do not come in step: a frame without one is no finger that rests)
        const float keep = std::exp(-dt / 0.03f);
        pace = pace * keep + gone / dt * (1.0f - keep);
        gone = 0.0f;
        age += dt;
        if (!slides && age >= kSwipe && pace < kSwift) { slides = true; rest = {}; }
        const float reach = num::abs(across ? out.y : out.x), most = room(), near = far(most);
        if (reach < near) { beyond = ran = owed = 0.0f; going = false; return {}; }
        beyond = going || pace < kStill ? beyond + dt : 0.0f;
        if (!going && (!slides || beyond < kSoon)) return {};
        if (!going) { going = true; rest = {}; }
        const float how = std::min((reach - near) / (most - near), 1.0f), top = across ? kFastLines : kFast;
        ran += dt;
        owed += (kSlow + (top - kSlow) * std::pow(how, 1.5f)) * (0.6f + 0.4f * std::min(ran / 0.7f, 1.0f)) * dt;
        const int n = static_cast<int>(owed);
        owed -= static_cast<float>(n);
        const int s = (across ? out.y : out.x) > 0.0f ? n : -n;
        return count(across ? Steps{0, s} : Steps{s, 0});
    }
    [[nodiscard]] bool running() const noexcept { return going; }
    /// How far it leans, -1..1 each way: for touch_keys to show.
    [[nodiscard]] Vec2 lean() const noexcept {
        const float l = out.length();
        return l < 1.0f ? Vec2{} : out * (std::min(l / far(room()), 1.0f) / l);
    }

  private:
    /// How far out it can be pushed the way it leans: at the edge of the glass a finger has no more of it.
    [[nodiscard]] float room() const noexcept {
        const float end = across ? glass.y : glass.x, by = across ? out.y : out.x, mid = (across ? last.y : last.x) - by;
        return end <= 0.0f ? kMost : num::clamp((by > 0.0f ? end - mid : mid) - 6.0f, 14.0f, kMost);
    }
    /// ...and from where it goes on by itself.
    [[nodiscard]] static float far(float most) noexcept { return std::min(kFar, most * 0.6f); }
    [[nodiscard]] Steps lean_by(Vec2 d, float step) noexcept {
        out = out + d;
        gone += d.length();
        if (const float l = out.length(); l > kMost) out = out * (kMost / l);
        // it stays with the way it goes until the other is clearly meant
        const float x = num::abs(out.x), y = num::abs(out.y);
        if (!begun) across = y > x;
        else if (across ? x > y * 1.3f : y > x * 1.3f) { across = !across; ran = 0.0f; }
        if (going || (begun && !slides)) return {};   // (the stick is out: moving it is how fast, and no steps of its own; or it is a swipe, and has its arrow)
        rest = rest + d;
        // one way at a time: a slide along is not also a slide across
        const bool along = num::abs(rest.x) >= num::abs(rest.y);
        float& by = along ? rest.x : rest.y;
        int n = 0;
        if (const float first = std::min(kFirst, step); !begun && num::abs(by) >= first) { n = by > 0.0f ? 1 : -1; by -= static_cast<float>(n) * first; }
        if (slides) { const int more = static_cast<int>(by / step); by -= static_cast<float>(more) * step; n += more; }
        if (n == 0) return {};
        (along ? rest.y : rest.x) = 0.0f;
        beyond = 0.0f;   // (while the finger makes the steps, it does not also go by itself)
        return count(along ? Steps{n, 0} : Steps{0, n});
    }
    Steps count(Steps s) noexcept {
        if (s == Steps{}) return s;
        begun = true;
        const Steps w{s.x > 0 ? 1 : s.x < 0 ? -1 : 0, s.y > 0 ? 1 : s.y < 0 ? -1 : 0};
        if (!(w == way)) { way = w; made = 0; }
        made += std::abs(s.x) + std::abs(s.y);
        return s;
    }
};

struct TouchKeys {
    enum class Pad : std::uint8_t { middle, right, left, none };
    static constexpr float kPad = 60.0f;   ///< the pad's width: a key's and a half. What it does it does by sliding, so it needs no more
    static constexpr float kEdge = 8.0f;   ///< the bar's own margin at either end: a pad that stands there has it in its target
    int   rows = 1;
    float cap = 40.0f;      ///< a cap's height; alone in its row, its target is kTarget at the least
    Pad   pad = Pad::middle;
    const ScrollState* far = nullptr;   ///< the half after the pad, when that is in the middle: the program's own (layout writes to it); none: it does not scroll
    Vec2  lean{};           ///< the pad, while a finger is on it (KeyPad::lean)
    bool  running = false;  ///< ...and it goes on by itself
    /// All of it, px. Nothing to show: nothing taken.
    [[nodiscard]] constexpr float height(bool keys) const noexcept {
        if (!keys) return pad != Pad::none ? 56.0f : 0.0f;
        return std::max(cap + 16.0f, 56.0f) + static_cast<float>(std::max(rows, 1) - 1) * (cap + 6.0f);
    }
    /// The pad's middle in its target: that is as tall as the bar, and goes to the edge it stands at.
    [[nodiscard]] constexpr Vec2 middle(bool keys) const noexcept { return {(pad == Pad::left ? kEdge : 0.0f) + kPad * 0.5f, height(keys) * 0.5f}; }
};

template <ControlContext C>
[[nodiscard]] inline Node touch_keys(const C& c, std::string_view id, const ScrollState& at, const std::vector<TouchKey>& keys, const TouchKeys& o = {}) {
    const Theme& t = c.theme;
    const std::size_t rows = keys.empty() ? 1 : static_cast<std::size_t>(std::max(o.rows, 1));
    const float target = rows > 1 ? o.cap + 6.0f : std::max(touch::kTarget, o.cap + 6.0f), whole = o.height(!keys.empty());
    const touch::Edge line = touch::line_of(t);
    std::vector<Node> caps;
    for (std::size_t i = 0; i < keys.size(); ++i) {
        const TouchKey& k = keys[i];
        const Color<Srgb> ink = k.held ? t.on_accent : t.text_primary;
        // (the cap is drawn a little inside its target, which touches its neighbours')
        caps.push_back((h(v(k.icon ? Node(icon(c, *k.icon, 18.0f, ink)) : (text_owned(k.cap) | type(Tier::small) | weight(FontWeight::medium) | fg(ink)).build(),
                            box() | size(k.locked ? 14.0f : 0.0f, k.locked ? 2.0f : 0.0f) | radius(1) | bg(ink)) | justify(Justify::center) | align(Align::center) | gap(k.locked ? 2.0f : 0.0f)
                              | height(o.cap) | min_size(44, o.cap) | pad(0.0f, 10.0f) | radius(t.radius_small) | bg(k.held ? t.accent : t.surface_raised) | border(line.width, line.color)
                              | when(state::group(state::pressed), bg(k.held ? t.accent_active : t.overlay)) | transition())
                          | center | shrink(0.0f) | height(target) | pad(0.0f, 2.0f) | group()
                          | role(a11y::Role::button) | checked(k.held) | label(k.says.empty() ? k.cap : k.says) | id_of(id, i)).build());
    }
    const auto arrow = [&](Icon i, float on) { return Node(icon(c, i, 12.0f, on > 0.35f ? t.accent : t.text_secondary)); };
    const auto the_pad = [&] {
        // its knob leans the way it is pushed, and grows while it goes by itself
        const float tall = rows > 1 ? whole - 14.0f : std::max(o.cap, 40.0f), dot = o.running ? 14.0f : o.lean.length() > 0.0f ? 12.0f : 8.0f;
        const auto knob = h(box() | size(dot, dot) | radius(dot * 0.5f) | bg(t.accent) | transition()) | center | size(8, 8) | translate(o.lean.x * 9.0f, o.lean.y * 7.0f);
        // (a key among keys: their corners, their edge, their height)
        auto drawn = h(arrow(Icon::chevron_left, -o.lean.x),
                  v(arrow(Icon::chevron_up, -o.lean.y), knob, arrow(Icon::chevron_down, o.lean.y)) | align(Align::center) | justify(Justify::center) | gap(2.0f),
                  arrow(Icon::chevron_right, o.lean.x))
                | center | gap(1.0f) | size(TouchKeys::kPad, tall) | shrink(0.0f) | radius(t.radius_small)
                | bg(o.lean.length() > 0.0f ? t.overlay : t.surface_raised) | border(o.running ? 2.0f : line.width, o.running ? t.accent : line.color)
                | when(state::group(state::pressed), bg(t.overlay)) | transition();
        const float before = o.pad == TouchKeys::Pad::left ? TouchKeys::kEdge : 0.0f, after = o.pad == TouchKeys::Pad::right ? TouchKeys::kEdge : 0.0f;
        return (h(std::move(drawn)) | align(Align::center) | pad(0.0f, after, 0.0f, before) | size(TouchKeys::kPad + before + after, whole) | shrink(0.0f) | group() | no_glide
                | role(a11y::Role::button) | label("Arrows: tap or hold a side, or slide and stay") | id_of(id, part_pad)).build();
    };
    // rows are one strip: they scroll together; a pad in the middle has half of the caps on either side
    const auto strip = [&](std::size_t from, std::size_t to, const ScrollState* s, std::uint64_t as) {
        std::vector<Node> lines;
        const std::size_t each = std::max<std::size_t>((to - from + rows - 1) / rows, 1);
        for (std::size_t i = from; i < to; i += each) {
            std::vector<Node> line_;
            for (std::size_t k = i; k < std::min(i + each, to); ++k) line_.push_back(std::move(caps[k]));
            lines.push_back((h(std::move(line_)) | align(Align::center) | shrink(0.0f)).build());
        }
        auto half_ = h(v(std::move(lines)) | shrink(0.0f)) | align(Align::center) | (s == nullptr ? width(0.0f) : width(pct(100))) | grow() | min_size(0, 0) | height(target * static_cast<float>(rows)) | id_of_raw(as);
        if (s == nullptr) return (std::move(half_) | clip).build();
        // where there are more of them they go off softly, and are not cut
        const auto soft = [&](bool right, float how) {
            const auto a = t.surface.fade(right ? 0.0f : how), b = t.surface.fade(right ? how : 0.0f);
            return (h(box() | width(18.0f) | height(pct(100)) | linear_gradient(a, b, {0.0f, 0.0f}, {1.0f, 0.0f}) | srgb_interpolation) | justify(right ? Justify::end : Justify::start) | width(pct(100)) | height(pct(100))).build();
        };
        return (z((std::move(half_) | scroll(*s, ScrollAxis::horizontal)).build(), soft(false, num::saturate(s->offset.x / 18.0f)), soft(true, num::saturate((s->max_offset.x - s->offset.x) / 18.0f)))
                | width(0.0f) | grow() | min_size(0, 0) | height(target * static_cast<float>(rows))).build();
    };
    std::vector<Node> bar;
    if (o.pad == TouchKeys::Pad::middle) {
        // The first keys are the ones that are wanted: three of them fit on either side of the pad, so the fourth
        // starts the far half and is not the first one out of view. (Each keeps its number: only its place changes.)
        const std::size_t all = caps.size(), half = (all + 1) / 2;
        if (constexpr std::size_t kSeen = 3; rows == 1 && half > kSeen)
            std::rotate(caps.begin() + kSeen, caps.begin() + std::min(2 * kSeen, all), caps.begin() + static_cast<std::ptrdiff_t>(std::max(half + kSeen, std::min(2 * kSeen, all))));
        bar.push_back(strip(0, half, &at, node_id(id)));
        bar.push_back(the_pad());
        bar.push_back(strip(half, all, o.far, part_id(id, part_far)));
    } else {
        if (o.pad == TouchKeys::Pad::left) bar.push_back(the_pad());
        bar.push_back(strip(0, caps.size(), &at, node_id(id)));
        if (o.pad == TouchKeys::Pad::right) bar.push_back(the_pad());
    }
    const float left = o.pad == TouchKeys::Pad::left ? 0.0f : TouchKeys::kEdge, right = o.pad == TouchKeys::Pad::right ? 0.0f : TouchKeys::kEdge;
    return (h(std::move(bar)) | align(Align::center) | gap(t.spaced(6)) | height(whole) | pad(0.0f, right, 0.0f, left) | width(pct(100)) | bg(t.surface)).build();
}

}  // namespace mayag::dsl
