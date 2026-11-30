#pragma once
// mayag::widget terminal/cursor_fx — the cursor's movement and the little shows around it
//
//   movement   none · glide (eased) · spring (overshoots, settles) · smear (the
//              cursor is at its cell at once; only the trail travels: kitty)
//   effects    ripple · sonicboom · wireframe · pixiedust · railgun · torpedo ·
//              fireworks (on Enter) -- a tiny particle system
//   trail      kitty's: one quad whose corners chase the cursor's corners,
//              the leading ones fast, the trailing ones slow (Trail)
//
// Pure model (State, Trail) + physics (emit / step / move_* / trail_*) +
// drawing (draw: absolute nodes over a terminal_view in its own coordinates;
// the trail is drawn BY terminal_view, under the cursor). The app owns them,
// steps them on frame ticks and emits on typed cursor moves.

#include "../control.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace mayag::dsl {

/// How the drawn cursor travels between cells.
enum class CursorMotion : std::uint8_t { none, glide, spring, smear };
/// A little show at the cursor as you type.
enum class CursorFx : std::uint8_t { none, ripple, sonicboom, wireframe, pixiedust, railgun, torpedo, fireworks };

namespace cursor_fx {

using CursorAnim = CursorMotion;

struct Particle {
    float x = 0, y = 0, vx = 0, vy = 0, g = 0;   ///< px, px/s, px/s²
    float life = 0, max = 1;                     ///< s
    float size = 2, w = 0, h = 0;
    std::uint8_t kind = 0;                       ///< 0 dot, 1 ring, 2 disc, 3 frame
    std::uint32_t rgb = 0xFFFFFF;
};

struct State {
    std::vector<Particle> ps;
    std::uint32_t seed = 0x9E3779B9u;
    int  last_col = -1, last_row = -1;
    double typed_at = -10.0, enter_at = -10.0;   ///< app clock
    float vx = 0.0f, vy = 0.0f;                  ///< spring velocity, cells/s
    [[nodiscard]] bool busy() const noexcept { return !ps.empty(); }
};

/// The box the cursor is drawn in, in cells (a beam is a sliver of one).
struct TrailBox {
    float l = 0.0f, t = 0.0f, r = 0.0f, b = 0.0f;
    friend constexpr bool operator==(const TrailBox&, const TrailBox&) = default;
};

/// kitty's cursor trail (kitty/cursor_trail.c; Neovide's smear is the same
/// idea). Four corners, top-left, top-right, bottom-right, bottom-left, each
/// easing exponentially toward the same corner of the cursor's box. How fast
/// depends on which way it points: the corners leading the move (pointing
/// along it, away from the box's centre) decay in `fast` seconds, the ones
/// behind in `slow`, the rest in between. So the shape stretches from where
/// the cursor was to where it is and the tail snaps in after it -- one
/// continuous, antialiased shape. kitty measures direction in NDC, which
/// skews with the window's aspect; this takes the cell size so it is in px.
struct Trail {
    float x[4]{}, y[4]{};    ///< corners, cells
    TrailBox to{};           ///< the box they are heading for
    float opacity = 0.0f;    ///< fades with the cursor's visibility
    bool  known = false;     ///< has a box (else the first aim lands)
    bool  moving = false;    ///< not yet at its box: draw it, want frames
};

inline void trail_snap(Trail& s, TrailBox b) {
    s.x[0] = b.l; s.y[0] = b.t;
    s.x[1] = b.r; s.y[1] = b.t;
    s.x[2] = b.r; s.y[2] = b.b;
    s.x[3] = b.l; s.y[3] = b.b;
    s.to = b;
    s.known = true;
    s.moving = false;
}

/// Aim the trail at the cursor's box. From rest, a move under `threshold`
/// cells on both axes snaps (typing, a TUI redrawing round its cursor):
/// kitty's cursor_trail_start_threshold, default 2. `animate = false` snaps
/// whatever the distance -- kitty's cases: output of a running command,
/// the jump to the next prompt, a resize, a hidden cursor.
inline void trail_aim(Trail& s, TrailBox to, bool animate, float threshold = 2.0f) {
    if (!s.known) { trail_snap(s, to); return; }
    if (to == s.to) return;
    // kitty compares the resting top-right corner with the new one, in whole cells
    const bool small = !s.moving && std::fabs(std::round(s.x[1] - to.r)) < threshold &&
                       std::fabs(std::round(s.y[1] - to.t)) < threshold;
    if (!animate || small) { trail_snap(s, to); return; }
    s.to = to;
    s.moving = true;
}

/// Every corner within half a pixel of its target: kitty's needs_render test.
inline bool trail_settled(const Trail& s, float cw, float ch) {
    const float tx[4] = {s.to.l, s.to.r, s.to.r, s.to.l}, ty[4] = {s.to.t, s.to.t, s.to.b, s.to.b};
    for (int i = 0; i < 4; ++i)
        if (std::fabs(tx[i] - s.x[i]) * cw >= 0.5f || std::fabs(ty[i] - s.y[i]) * ch >= 0.5f) return false;
    return true;
}

/// One frame of kitty's corner decay. `fast`/`slow`: the seconds a leading /
/// trailing corner takes to close all but 1/1024 of its distance (kitty's
/// cursor_trail_decay, default 0.1 0.4). Frame-rate independent.
inline void trail_step(Trail& s, float dt, float cw, float ch, float fast, float slow, bool visible = true) {
    // kitty fades the trail with the cursor's visibility; at rest nothing
    // shows, so it lands at once (an idle window draws no frames to fade in)
    if (!s.moving) { s.opacity = visible ? 1.0f : 0.0f; return; }
    const float fade = slow > 0.0f ? dt / slow : 1.0f;
    s.opacity = visible ? std::min(1.0f, s.opacity + fade) : std::max(0.0f, s.opacity - fade);
    if (!visible && s.opacity <= 0.0f) { trail_snap(s, s.to); return; }
    if (slow <= 0.0f || fast <= 0.0f || cw <= 0.0f || ch <= 0.0f) { trail_snap(s, s.to); return; }
    const float tx[4] = {s.to.l, s.to.r, s.to.r, s.to.l}, ty[4] = {s.to.t, s.to.t, s.to.b, s.to.b};
    const float cx = (s.to.l + s.to.r) * 0.5f, cy = (s.to.t + s.to.b) * 0.5f;
    const float half_diag = std::max(std::hypot((s.to.r - s.to.l) * cw, (s.to.b - s.to.t) * ch) * 0.5f, 1e-3f);
    float dx[4], dy[4], dot[4];
    float lo = 1e30f, hi = -1e30f;
    for (int i = 0; i < 4; ++i) {
        dx[i] = (tx[i] - s.x[i]) * cw;   // px, so the direction test is isotropic
        dy[i] = (ty[i] - s.y[i]) * ch;
        if (std::fabs(dx[i]) < 1e-4f && std::fabs(dy[i]) < 1e-4f) {
            dx[i] = dy[i] = dot[i] = 0.0f;
        } else {   // cosine between the way it must go and the way it points from the centre
            dot[i] = (dx[i] * (tx[i] - cx) * cw + dy[i] * (ty[i] - cy) * ch) / half_diag / std::hypot(dx[i], dy[i]);
        }
        lo = std::min(lo, dot[i]);
        hi = std::max(hi, dot[i]);
    }
    for (int i = 0; i < 4; ++i) {
        if (dx[i] == 0.0f && dy[i] == 0.0f) continue;
        const float decay = hi == lo ? slow : slow + (fast - slow) * (dot[i] - lo) / (hi - lo);
        const float k = 1.0f - std::exp2(-10.0f * dt / decay);
        s.x[i] += dx[i] / cw * k;
        s.y[i] += dy[i] / ch * k;
    }
    if (trail_settled(s, cw, ch)) trail_snap(s, s.to);
}

inline bool cursor_settled(const State& s, CursorAnim anim, float x, float y, float tx, float ty);

namespace detail {

constexpr std::size_t kMaxParticles = 500;

inline float rnd(State& s, float lo, float hi) {
    s.seed = s.seed * 1664525u + 1013904223u;
    return lo + (hi - lo) * static_cast<float>(s.seed >> 8) / static_cast<float>(1u << 24);
}

template <class Pal>
std::uint32_t pick_colour(State& s, const Pal& p) {
    static constexpr int slots[] = {1, 2, 3, 4, 5, 6, 9, 10, 11, 12, 13, 14};
    return p.ansi[slots[static_cast<int>(rnd(s, 0.0f, 11.999f))]];
}

inline void push(State& s, const Particle& p) {
    if (s.ps.size() >= kMaxParticles) s.ps.erase(s.ps.begin());
    s.ps.push_back(p);
}

inline Color<Srgb> col(std::uint32_t v, float a) {
    return rgb8(static_cast<std::uint8_t>(v >> 16), static_cast<std::uint8_t>(v >> 8), static_cast<std::uint8_t>(v)).fade(a);
}

}  // namespace detail

/// The cursor moved after typing: emit `fx` at the new cell's centre (cx,cy px).
/// `pal` is any palette with `.cursor` and `.ansi[16]` (0xRRGGBB).
template <class Pal>
void emit(State& s, CursorFx fx, float cx, float cy, float dirx, float diry, float cw, float ch, bool enter,
          const Pal& pal) {
    const std::uint32_t cur = pal.cursor;
    switch (fx) {
        case CursorFx::none: break;
        case CursorFx::ripple:
            detail::push(s, {.x = cx, .y = cy, .life = 0.45f, .max = 0.45f, .size = ch * 1.5f, .kind = 1, .rgb = cur});
            break;
        case CursorFx::sonicboom:
            detail::push(s, {.x = cx, .y = cy, .life = 0.38f, .max = 0.38f, .size = ch * 2.0f, .kind = 2, .rgb = cur});
            break;
        case CursorFx::wireframe:
            detail::push(s, {.x = cx, .y = cy, .life = 0.35f, .max = 0.35f, .w = cw, .h = ch, .kind = 3, .rgb = cur});
            break;
        case CursorFx::pixiedust:
            for (int i = 0; i < 9; ++i) {
                const float life = detail::rnd(s, 0.45f, 0.9f);
                detail::push(s, {.x = cx + detail::rnd(s, -cw * 0.5f, cw * 0.5f), .y = cy + detail::rnd(s, -ch * 0.4f, ch * 0.4f),
                         .vx = detail::rnd(s, -45.0f, 45.0f), .vy = detail::rnd(s, -110.0f, -25.0f), .g = 170.0f,
                         .life = life, .max = life, .size = detail::rnd(s, 1.8f, 3.6f), .kind = 0, .rgb = detail::pick_colour(s, pal)});
            }
            break;
        case CursorFx::railgun: {
            const float len = std::max(std::hypot(dirx, diry), 0.001f);
            const float ux = -dirx / len, uy = -diry / len;   // shoot out the back
            for (int i = 0; i < 14; ++i) {
                const float sp = detail::rnd(s, 180.0f, 520.0f), side = detail::rnd(s, -70.0f, 70.0f);
                const float life = detail::rnd(s, 0.18f, 0.42f);
                detail::push(s, {.x = cx, .y = cy, .vx = ux * sp - uy * side, .vy = uy * sp + ux * side,
                         .life = life, .max = life, .size = detail::rnd(s, 1.5f, 2.6f), .kind = 0, .rgb = cur});
            }
            break;
        }
        case CursorFx::torpedo:
            for (int i = 0; i < 5; ++i)
                detail::push(s, {.x = cx, .y = cy, .vx = detail::rnd(s, -30.0f, 30.0f), .vy = detail::rnd(s, -30.0f, 30.0f),
                         .life = 0.3f, .max = 0.3f, .size = detail::rnd(s, 2.0f, 4.0f), .kind = 0, .rgb = cur});
            break;
        case CursorFx::fireworks:
            if (!enter) {   // typing: a spark; Enter: the show
                detail::push(s, {.x = cx, .y = cy, .vx = detail::rnd(s, -20.0f, 20.0f), .vy = detail::rnd(s, -60.0f, -20.0f), .g = 120.0f,
                         .life = 0.35f, .max = 0.35f, .size = 2.0f, .kind = 0, .rgb = detail::pick_colour(s, pal)});
                break;
            }
            for (int burst = 0; burst < 3; ++burst) {
                const float bx = cx + detail::rnd(s, 0.0f, cw * 14.0f), by = cy - detail::rnd(s, ch * 1.0f, ch * 4.0f);
                const std::uint32_t c = detail::pick_colour(s, pal);
                for (int i = 0; i < 22; ++i) {
                    const float a = 6.2831853f * static_cast<float>(i) / 22.0f + detail::rnd(s, -0.1f, 0.1f);
                    const float sp = detail::rnd(s, 90.0f, 210.0f), life = detail::rnd(s, 0.6f, 1.05f);
                    detail::push(s, {.x = bx, .y = by, .vx = std::cos(a) * sp, .vy = std::sin(a) * sp, .g = 210.0f,
                             .life = life, .max = life, .size = detail::rnd(s, 1.8f, 3.0f), .kind = 0, .rgb = c});
                }
            }
            break;
    }
}

/// While the drawn cursor travels (torpedo): a puff where it is now.
template <class Pal>
void travel(State& s, CursorFx fx, float cx, float cy, float ch, const Pal& pal) {
    if (fx != CursorFx::torpedo) return;
    for (int i = 0; i < 2; ++i)
        detail::push(s, {.x = cx + detail::rnd(s, -2.0f, 2.0f), .y = cy + detail::rnd(s, -ch * 0.3f, ch * 0.3f),
                 .vx = detail::rnd(s, -12.0f, 12.0f), .vy = detail::rnd(s, -12.0f, 12.0f),
                 .life = 0.4f, .max = 0.4f, .size = detail::rnd(s, 3.5f, 6.0f), .kind = 0,
                 .rgb = detail::rnd(s, 0.0f, 1.0f) < 0.5f ? pal.cursor : pal.ansi[4]});
}

inline void step(State& s, float dt) {
    for (auto& p : s.ps) {
        p.vy += p.g * dt;
        p.vx *= std::exp(-dt * 1.5f);   // a touch of drag
        p.x += p.vx * dt;
        p.y += p.vy * dt;
        p.life -= dt;
    }
    std::erase_if(s.ps, [](const Particle& p) { return p.life <= 0.0f; });
}

inline std::vector<Node> draw(const State& s) {
    std::vector<Node> out;
    out.reserve(s.ps.size());
    for (const auto& p : s.ps) {
        const float a = std::clamp(p.life / p.max, 0.0f, 1.0f);
        const float e = 1.0f - a;                                   // 0 -> 1 over its life
        const float out3 = 1.0f - (1.0f - e) * (1.0f - e) * (1.0f - e);   // ease-out
        switch (p.kind) {
            case 1: {   // ring
                const float r = std::max(p.size * out3, 1.0f);
                out.push_back((box() | size(2 * r, 2 * r) | radius(r) | border(1.5f, detail::col(p.rgb, 0.9f * a))
                               | absolute(p.x - r, p.y - r)).build());
                break;
            }
            case 2: {   // disc
                const float r = std::max(p.size * out3, 1.0f);
                out.push_back((box() | size(2 * r, 2 * r) | radius(r) | bg(detail::col(p.rgb, 0.32f * a))
                               | absolute(p.x - r, p.y - r)).build());
                break;
            }
            case 3: {   // frame
                const float k = 1.0f + 1.7f * out3;
                const float w = p.w * k, h = p.h * k;
                out.push_back((box() | size(w, h) | border(1.2f, detail::col(p.rgb, a)) | absolute(p.x - w * 0.5f, p.y - h * 0.5f)).build());
                break;
            }
            default: {   // dot
                const float d = std::max(p.size * (0.35f + 0.65f * a), 0.8f);
                out.push_back((box() | size(d, d) | radius(d * 0.5f) | bg(detail::col(p.rgb, a)) | absolute(p.x - d * 0.5f, p.y - d * 0.5f)).build());
            }
        }
    }
    return out;
}

inline void move_cursor(State& s, CursorAnim anim, float& x, float& y, float tx, float ty, float dt) {
    switch (anim) {
        // smear: the cursor is at its cell at once -- the Trail is what travels
        case CursorAnim::none: case CursorAnim::smear: x = tx; y = ty; s.vx = s.vy = 0.0f; return;
        case CursorAnim::glide: {
            const float k = 1.0f - std::exp(-dt * 26.0f);
            x += (tx - x) * k;
            y += (ty - y) * k;
            break;
        }
        case CursorAnim::spring: {   // underdamped: overshoots, then settles (ζ ≈ 0.45)
            constexpr float K = 560.0f, C = 21.0f;
            for (float left = dt; left > 0.0f; left -= 1.0f / 240.0f) {
                const float h = std::min(left, 1.0f / 240.0f);
                s.vx += (K * (tx - x) - C * s.vx) * h;
                s.vy += (K * (ty - y) - C * s.vy) * h;
                x += s.vx * h;
                y += s.vy * h;
            }
            break;
        }
    }
    if (cursor_settled(s, anim, x, y, tx, ty)) { x = tx; y = ty; s.vx = s.vy = 0.0f; }
}

inline bool cursor_settled(const State& s, CursorAnim anim, float x, float y, float tx, float ty) {
    const bool near = std::fabs(tx - x) < 0.01f && std::fabs(ty - y) < 0.01f;
    return anim == CursorAnim::spring ? near && std::fabs(s.vx) < 0.05f && std::fabs(s.vy) < 0.05f : near;
}

}  // namespace cursor_fx
}  // namespace mayag::dsl
