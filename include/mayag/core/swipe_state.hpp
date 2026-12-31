#pragma once
// mayag::SwipeState -- a thing a finger pulls along one axis, that settles on
// one of its stops when let go.
//
// A row that opens onto its actions, a sheet that is flung away, a drawer. It
// lives in the model like a ScrollState and is as plain: drag() while the
// finger moves, release() when it lifts, step() each frame while it is
// moving(). Where it settles is decided by where the throw would have carried
// it, so a short quick flick opens what a slow pull has to pull halfway.

#include "animation.hpp"
#include "math.hpp"

#include <cmath>

namespace mayag {

/// `x` px (or parts) from where it goes, at `v` a second: `dt` later. `w` rad/s
/// is how quick; `bounce` 0 never passes its end, 0.2 does by 1.5 % of the way,
/// 0.3 by 5 %. Exact, so no frame rate changes where it is.
inline void spring_toward(float& x, float& v, float w, float bounce, float dt) noexcept {
    const float z = 1.0f - num::clamp(bounce, 0.0f, 0.9f), e = std::exp(-z * w * dt);
    if (z > 0.999f) {
        const float k = v + w * x;
        x = (x + k * dt) * e;
        v = (v - w * k * dt) * e;
        return;
    }
    const float wd = w * std::sqrt(1.0f - z * z), c = std::cos(wd * dt), s = std::sin(wd * dt), was = x;
    x = e * (was * c + (v + z * w * was) / wd * s);
    v = e * (v * c - (w * w * was + z * w * v) / wd * s);
}

struct SwipeState {
    float at = 0.0f;        ///< where it is, px from rest
    float target = 0.0f;    ///< the stop it goes to
    float velocity = 0.0f;  ///< px/s
    bool  held = false;     ///< under a finger

    friend constexpr bool operator==(const SwipeState&, const SwipeState&) = default;

    [[nodiscard]] constexpr bool moving() const noexcept { return !held && (at != target || velocity != 0.0f); }
    /// How far of the way to `stop`, 0..1.
    [[nodiscard]] constexpr float toward(float stop) const noexcept { return stop == 0.0f ? 0.0f : num::saturate(at / stop); }

    /// The finger moved `d`. Between `lo` and `hi` it follows exactly; past
    /// them it gives a third of the way, so the end is felt.
    constexpr void drag(float d, float lo, float hi) noexcept {
        held = true;
        velocity = 0.0f;
        const bool past = (at <= lo && d < 0.0f) || (at >= hi && d > 0.0f);
        at += past ? d / 3.0f : d;
    }
    /// The finger lifted at `v` px/s: on to 0 or to `stop`, whichever the throw
    /// lands nearer to. Returns true for `stop`.
    constexpr bool release(float v, float stop) noexcept {
        constexpr float kThrow = 0.12f;   // s of travel a throw is worth
        held = false;
        velocity = v;
        const float lands = at + v * kThrow;
        const bool there = stop > 0.0f ? lands > stop * 0.5f : lands < stop * 0.5f;
        target = there ? stop : 0.0f;
        return there;
    }
    /// `push`: 1/s of the way it starts with, once for each way. From rest a spring is slow for its first frames, which a finger that tapped takes for a delay.
    constexpr void go(float to, float push = 0.0f) noexcept { held = false; if (to != target) velocity += push * (to - at); target = to; }
    constexpr void put(float to) noexcept { *this = SwipeState{.at = to, .target = to}; }

    /// In steps no frame rate changes the end of. True while it moves.
    bool step(float dt, float stiffness = 420.0f, float bounce = 0.0f) noexcept {
        if (!moving() || dt <= 0.0f) return false;
        float x = at - target;
        spring_toward(x, velocity, std::sqrt(stiffness), bounce, dt);
        at = target + x;
        if (std::abs(at - target) < 0.25f && std::abs(velocity) < 8.0f) { at = target; velocity = 0.0f; }
        return moving();
    }
};

/// A thing that is there or not, and how far on its way: 0 away, 1 there.
///
/// It starts as softly as it ends, unless it is pushed. Turned around on its way
/// it keeps its speed, and a finger may take it over at any moment (hold), as
/// the system's back gesture does.
struct Presence {
    float at = 0.0f, target = 0.0f, velocity = 0.0f;
    bool  held = false;

    friend constexpr bool operator==(const Presence&, const Presence&) = default;

    [[nodiscard]] constexpr bool moving() const noexcept { return !held && (at != target || velocity != 0.0f); }
    [[nodiscard]] constexpr bool gone() const noexcept { return !held && at == 0.0f && target == 0.0f && velocity == 0.0f; }
    /// At rest where it is seen whole.
    [[nodiscard]] constexpr bool settled() const noexcept { return !held && at == 1.0f && target == 1.0f && velocity == 0.0f; }
    constexpr void put(bool there) noexcept { *this = Presence{}; at = target = there ? 1.0f : 0.0f; }
    /// `push`: as SwipeState's.
    constexpr void go(bool there, float push = 0.0f) noexcept { held = false; const float to = there ? 1.0f : 0.0f; if (to != target) velocity += push * (to - at); target = to; }
    constexpr void hold(float where) noexcept { held = true; at = where; velocity = 0.0f; }
    /// `pace`: 1 is a third of a second or so. With a `bounce`, `at` goes past 0 and 1 by a little.
    bool step(float dt, float pace = 1.0f, float bounce = 0.0f) noexcept {
        if (!moving() || dt <= 0.0f) return false;
        float x = at - target;
        spring_toward(x, velocity, 19.0f * pace, bounce, dt);
        at = target + x;
        // (it may stand for a whole screen's way: what is left has to be less than a pixel of that)
        if (std::abs(at - target) < 0.0003f && std::abs(velocity) < 0.05f) { at = target; velocity = 0.0f; }
        return moving();
    }
};

}  // namespace mayag
