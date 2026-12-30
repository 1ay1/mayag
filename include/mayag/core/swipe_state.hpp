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
    constexpr void go(float to) noexcept { held = false; target = to; }
    constexpr void put(float to) noexcept { *this = SwipeState{.at = to, .target = to}; }

    /// Critically damped, in steps no frame rate changes the end of. True while it moves.
    bool step(float dt, float stiffness = 420.0f) noexcept {
        if (!moving() || dt <= 0.0f) return false;
        const float w = std::sqrt(stiffness), x = at - target, k = velocity + w * x, e = std::exp(-w * dt);
        at = target + (x + k * dt) * e;
        velocity = (velocity - w * k * dt) * e;
        if (std::abs(at - target) < 0.25f && std::abs(velocity) < 8.0f) { at = target; velocity = 0.0f; }
        return moving();
    }
};

/// A thing that is there or not, and how far on its way: 0 away, 1 there.
///
/// Critically damped: it starts as softly as it ends. Turned around on its way
/// it keeps its speed, and a finger may take it over at any moment (hold), as
/// the system's back gesture does.
struct Presence {
    float at = 0.0f, target = 0.0f, velocity = 0.0f;
    bool  held = false;

    friend constexpr bool operator==(const Presence&, const Presence&) = default;

    [[nodiscard]] constexpr bool moving() const noexcept { return !held && at != target; }
    [[nodiscard]] constexpr bool gone() const noexcept { return !held && at == 0.0f && target == 0.0f; }
    /// At rest where it is seen whole.
    [[nodiscard]] constexpr bool settled() const noexcept { return !held && at == 1.0f && target == 1.0f; }
    constexpr void put(bool there) noexcept { *this = Presence{}; at = target = there ? 1.0f : 0.0f; }
    constexpr void go(bool there) noexcept { held = false; target = there ? 1.0f : 0.0f; }
    constexpr void hold(float where) noexcept { held = true; at = where; velocity = 0.0f; }
    /// `pace`: 1 is a third of a second or so.
    bool step(float dt, float pace = 1.0f) noexcept {
        if (!moving() || dt <= 0.0f) return false;
        const float w = 19.0f * pace, x = at - target, k = velocity + w * x, e = std::exp(-w * dt);
        at = target + (x + k * dt) * e;
        velocity = (velocity - w * k * dt) * e;
        // (it may stand for a whole screen's way: what is left has to be less than a pixel of that)
        if (std::abs(at - target) < 0.0003f && std::abs(velocity) < 0.05f) { at = target; velocity = 0.0f; }
        return moving();
    }
};

}  // namespace mayag
