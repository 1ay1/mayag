#pragma once
// mayag::widget terminal/cursor_fx — the cursor's movement and the little shows around it
//
//   movement   none · glide (eased) · spring (overshoots, settles) · smear (the
//              cursor is at its cell at once; only the trail travels: kitty)
//   effects    ripple · sonicboom · wireframe · pixiedust · railgun · torpedo ·
//              fireworks (on Enter) -- a tiny particle system
//   trail      a comet from where the cursor was to its cell: the head on the
//              cursor, the tail on a critically damped spring, fading (Trail)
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

/// The cursor's trail: a comet from where the cursor was to where it is.
///
/// kitty (cursor_trail.c) eases four corners on their own, the leading ones
/// fast; mid-flight that quad folds into a kite that floats loose of the
/// cursor and covers text in one flat colour. This is what Neovide's and
/// smear-cursor's smears look like instead:
///   * the head IS the cursor's box: attached every frame, never detached;
///   * the tail chases it on a critically damped spring (exact, frame-rate
///     independent): the streak holds for a moment, then pulls in fast and
///     lands without overshoot; a move mid-flight carries its speed on, so a
///     held `j` draws one steady streak, not a stutter of restarts;
///   * the body is the hull of the head and a smaller tail box (the corners
///     either side of the line of travel): a comet tapering with distance,
///     always convex, never folded;
///   * it fades from the cursor's colour at the head to nothing at the tail
///     (terminal_view draws it with a gradient), so text shows through.
struct Trail {
    float x[4]{}, y[4]{};         ///< the body: tail +, head +, head -, tail - (cells)
    TrailBox to{};                ///< the cursor's box: the head, where it is heading
    float tx = 0.0f, ty = 0.0f;   ///< the tail's centre, cells
    float vx = 0.0f, vy = 0.0f;   ///< ...its velocity, px/s
    float opacity = 0.0f;         ///< fades with the cursor's visibility
    bool  known = false;          ///< has a box (else the first aim lands)
    bool  moving = false;         ///< not yet at its box: draw it, want frames
};

inline void trail_snap(Trail& s, TrailBox b) {
    s.x[0] = b.l; s.y[0] = b.t;
    s.x[1] = b.r; s.y[1] = b.t;
    s.x[2] = b.r; s.y[2] = b.b;
    s.x[3] = b.l; s.y[3] = b.b;
    s.tx = (b.l + b.r) * 0.5f;
    s.ty = (b.t + b.b) * 0.5f;
    s.vx = s.vy = 0.0f;
    s.to = b;
    s.known = true;
    s.moving = false;
}

/// Aim the trail at the cursor's box. From rest, a move under `threshold`
/// cells on both axes snaps (typing, a TUI redrawing round its cursor):
/// kitty's cursor_trail_start_threshold, default 2. `animate = false` snaps
/// whatever the distance -- kitty's cases: output of a running command,
/// the jump to the next prompt, a resize, a hidden cursor. Mid-flight every
/// move is followed: the tail keeps chasing from where it is.
inline void trail_aim(Trail& s, TrailBox to, bool animate, float threshold = 2.0f) {
    if (!s.known) { trail_snap(s, to); return; }
    if (to == s.to) return;
    const bool small = !s.moving && std::fabs(std::round(s.to.r - to.r)) < threshold &&
                       std::fabs(std::round(s.to.t - to.t)) < threshold;
    if (!animate || small) { trail_snap(s, to); return; }
    s.to = to;
    s.moving = true;
}

/// The tail within half a pixel of the head and all but still.
inline bool trail_settled(const Trail& s, float cw, float ch, float hx = 0.0f, float hy = 0.0f) {
    const float ex = (s.tx - (s.to.l + s.to.r) * 0.5f - hx) * cw, ey = (s.ty - (s.to.t + s.to.b) * 0.5f - hy) * ch;
    return std::hypot(ex, ey) < 0.5f && std::hypot(s.vx, s.vy) < 30.0f;
}

/// How small the tail gets on a long jump (1: a stretched box, no taper).
inline constexpr float kTrailTaper = 0.3f;

/// One frame of the trail. `linger`: the seconds the tail takes to close
/// all but 1/1024 of the way (the spring's rate is 9.23 / linger; it is
/// mostly in by half that). `hx, hy`: the drawn cursor's offset from its
/// cell, in cells, for a cursor that glides itself: the head stays on it.
inline void trail_step(Trail& s, float dt, float cw, float ch, float linger, bool visible = true, float hx = 0.0f, float hy = 0.0f) {
    // kitty fades the trail with the cursor's visibility; at rest nothing
    // shows, so it lands at once (an idle window draws no frames to fade in)
    if (!s.moving) { s.opacity = visible ? 1.0f : 0.0f; return; }
    const float fade = linger > 0.0f ? dt / linger : 1.0f;
    s.opacity = visible ? std::min(1.0f, s.opacity + fade) : std::max(0.0f, s.opacity - fade);
    if (!visible && s.opacity <= 0.0f) { trail_snap(s, s.to); return; }
    if (linger <= 0.0f || cw <= 0.0f || ch <= 0.0f) { trail_snap(s, s.to); return; }
    // the head: the cursor's box, in px
    const float hcx = ((s.to.l + s.to.r) * 0.5f + hx) * cw, hcy = ((s.to.t + s.to.b) * 0.5f + hy) * ch;
    const float hw = (s.to.r - s.to.l) * 0.5f * cw, hh = (s.to.b - s.to.t) * 0.5f * ch;
    // the tail: a critically damped spring onto the head, stepped exactly
    //   e(t) = (e0 + (v0 + w e0) t) exp(-w t),  v(t) = (v0 - w (v0 + w e0) t) exp(-w t)
    const float w = 9.23f / linger;
    float ex = s.tx * cw - hcx, ey = s.ty * ch - hcy;
    const float decay = std::exp(-w * dt);
    const float bx = s.vx + w * ex, by = s.vy + w * ey;
    ex = (ex + bx * dt) * decay;
    ey = (ey + by * dt) * decay;
    s.vx = (s.vx - w * bx * dt) * decay;
    s.vy = (s.vy - w * by * dt) * decay;
    s.tx = (hcx + ex) / cw;
    s.ty = (hcy + ey) / ch;
    if (trail_settled(s, cw, ch, hx, hy)) { trail_snap(s, s.to); return; }
    // the body: from the tail box's corners either side of the line of travel
    // to the head box's. A side the line runs along takes the head's front
    // corners and the tail's back ones, so the body spans the whole move.
    const float dist = std::hypot(ex, ey);
    const float dx = dist > 1e-4f ? -ex / dist : 1.0f, dy = dist > 1e-4f ? -ey / dist : 0.0f;   // tail -> head
    const float nx = -dy, ny = dx;
    const float u = std::clamp(dist / (3.0f * ch), 0.0f, 1.0f);
    const float taper = 1.0f - (1.0f - kTrailTaper) * u * u * (3.0f - 2.0f * u);   // a comet on a long jump
    const auto sgn = [](float n, float along) { return n > 1e-4f ? 1.0f : n < -1e-4f ? -1.0f : (along >= 0.0f ? 1.0f : -1.0f); };
    const float tcx = s.tx * cw, tcy = s.ty * ch;
    const float px[4] = {tcx + sgn(nx, -dx) * hw * taper, hcx + sgn(nx, dx) * hw, hcx + sgn(-nx, dx) * hw, tcx + sgn(-nx, -dx) * hw * taper};
    const float py[4] = {tcy + sgn(ny, -dy) * hh * taper, hcy + sgn(ny, dy) * hh, hcy + sgn(-ny, dy) * hh, tcy + sgn(-ny, -dy) * hh * taper};
    for (int i = 0; i < 4; ++i) { s.x[i] = px[i] / cw; s.y[i] = py[i] / ch; }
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
