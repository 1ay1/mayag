#pragma once
// mayag::motion — animation that follows real geometry
//
// The failure this exists to prevent: an app animating a MAGIC NUMBER that
// approximates a layout it cannot see. mayag's own todo example slid a filter
// underline with `indicator * 52.0f`, guessing the chips were 52px apart and
// 46px wide. They were at x=293/333/385 with widths 34/51/47, so the
// underline drifted further wrong with every tab — visibly, in a screenshot.
//
// The fix is not a better guess. It is to animate the MEASURED RECT of a real
// node:
//
//     // view
//     indicator(m.underline, node_id("filter-active"))   // follows that node
//
// `Tracked` remembers where a named node actually landed last frame, and the
// spring drives toward that. When the layout changes — different font, wider
// label, a resized window — the animation follows, because it never had a
// number of its own.
//
// The second half is `request_animation_frame()`: a widget that is mid-motion
// says so during the view pass, and the runtime folds that into the same
// "when do I next wake" decision it already makes for timers and frame
// subscriptions. There is no second clock, and an app cannot forget to stop
// animating because nothing was ever started.

#include "../core/animation.hpp"
#include "../core/geometry.hpp"
// No scene include: core never names Node (observe_all takes any tree with
// find(id) -> const T* exposing frame()).

#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace mayag {

// ── frame requests ──────────────────────────────────────────────────────

namespace detail {
/// Set during a view pass by anything that is mid-animation.
///
/// Thread-local because a headless test and a window can render on different
/// threads, and a stray request from one must not keep the other awake.
inline thread_local bool animation_requested = false;
/// The earliest time (on the view's clock, Ctx::time) at which something
/// drawn this frame looks different, when it is not changing continuously:
/// a spinner's next glyph, a countdown's next second, a caret's next blink.
/// Negative: nothing scheduled.
inline thread_local double next_change_at = -1.0;
}  // namespace detail

/// "I am animating; please schedule another frame."
///
/// Called from `view()` by widgets that are mid-motion. The runtime collects
/// these alongside timers and frame subscriptions, so animation participates
/// in the SAME wake computation as everything else — no separate clock, no
/// parallel pump, and no way to leave an app spinning after motion ends.
inline void request_animation_frame() noexcept {
    detail::animation_requested = true;
}

/// "What I drew changes at `t`" (seconds, the view's clock: Ctx::time).
///
/// For anything that is a pure function of time but steps rather than
/// flows -- a 12 fps spinner, a once-a-second countdown, a blinking caret.
/// The runtime draws again at `t` and not before, so a spinner costs 12
/// frames a second instead of the display's 120, and it NEVER stalls: it
/// does not depend on the app keeping a clock subscription alive or on some
/// unrelated message arriving to move a model clock. Earliest request wins.
inline void request_frame_at(double t) noexcept {
    if (detail::next_change_at < 0.0 || t < detail::next_change_at) detail::next_change_at = t;
}

[[nodiscard]] inline bool animation_was_requested() noexcept {
    return detail::animation_requested;
}
[[nodiscard]] inline double frame_requested_at() noexcept { return detail::next_change_at; }
inline void clear_animation_request() noexcept {
    detail::animation_requested = false;
    detail::next_change_at = -1.0;
}

/// A value that steps at `rate` Hz from time `t`, and asks for the frame
/// at its next step: what every frame-of-N animation (spinners, dots,
/// marching ants) is. Returns the step index.
[[nodiscard]] inline long stepper(double t, double rate) noexcept {
    const double s = t * rate;
    const double whole = static_cast<double>(static_cast<long>(s));
    request_frame_at((whole + 1.0) / rate);
    return static_cast<long>(whole);
}

/// The time an AMBIENT animation draws at: `t` quantised to `rate` Hz, with
/// the next step scheduled. For indicators that move smoothly but need not
/// move at the display's rate -- a busy ring turning, a status dot breathing:
/// 30 Hz reads as smooth at that size and costs a quarter of a 120 Hz
/// redraw, and the frames between steps are identical, so damage tracking
/// reuses them. Use request_animation_frame() only for motion the eye
/// follows (a dragged tab, a sliding panel).
[[nodiscard]] inline double ambient_time(double t, double rate = 30.0) noexcept {
    return static_cast<double>(stepper(t, rate)) / rate;
}

// ── tracked geometry ────────────────────────────────────────────────────

/// A rect that follows a named node's real layout position.
///
/// Holds the animated value AND the last measured target, so it can be driven
/// from `update()` (which has no tree) using geometry recorded during the
/// previous `view()`.
struct Tracked {
    // `mutable` for the same reason ScrollState's measurements are: `view()`
    // is a pure function of the model and takes it by const reference, but
    // the runtime genuinely learns the target rect during layout and must
    // record it somewhere.
    //
    // Safe because the target is DERIVED — recomputed from the tree every
    // frame — and the animation is a pure function of it. Two identical
    // models still produce identical frames.
    mutable Animated<Vec2> position{};
    mutable Animated<Vec2> extent{};

    /// Which node is being followed. Changing this retargets the spring, and
    /// because springs carry velocity, switching tabs mid-slide continues
    /// smoothly rather than restarting.
    mutable std::uint64_t target_id = 0;

    /// True once a real rect has been observed; before that the first
    /// observation SNAPS rather than animating in from the origin.
    mutable bool initialised = false;
    /// Glued: when the node it follows is the SAME one as last frame, a move
    /// is the layout's (the window resized, a tab opened beside it), not a
    /// choice the eye should follow -- the value moves with it (a slide in
    /// flight goes on from there, its offset kept). Only following a
    /// different node (switching tabs) animates. Without this, a marker
    /// under a dragged window edge trails its tab for a dozen frames, and
    /// never catches up while the drag goes on.
    ///
    /// And since the view drew from where it was BEFORE this frame's layout,
    /// a glued value that layout just moved makes the host build the frame
    /// once more (observe() says so): the follower lands on its node in the
    /// same frame, not the next.
    bool glue = false;
    mutable std::uint64_t observed_id = 0;   ///< the node the last observe() measured

    [[nodiscard]] Rect rect() const noexcept {
        return Rect{position.value(), extent.value()};
    }

    /// False until the target has been measured at least once.
    ///
    /// On frame ZERO the layout has not run yet, so there is no rect to
    /// follow. A view must not draw a follower before then — it would be a
    /// zero-size node at the origin, which is both invisible and (correctly)
    /// reported by `layout::audit()` as a collapsed node.
    [[nodiscard]] bool ready() const noexcept { return initialised; }
    [[nodiscard]] bool animating() const noexcept {
        return position.animating() || extent.animating();
    }

    /// Point at a different node.
    void follow(std::uint64_t id) const noexcept { target_id = id; }

    /// Record where the target actually is. Called by the runtime after
    /// layout, so the spring always chases a REAL rect rather than a guess.
    /// True when a glued value moved with its node: what was drawn from it
    /// this frame is a frame behind.
    bool observe(const Rect& r) const {
        const bool same = observed_id == target_id;
        observed_id = target_id;
        if (!initialised) {
            position.snap(r.origin);
            extent.snap(r.size);
            initialised = true;
            return false;
        }
        if (glue && same) {
            const Vec2 dp = r.origin - position.target(), ds = r.size - extent.target();
            position.carry_to(r.origin);
            extent.carry_to(r.size);
            return std::fabs(dp.x) + std::fabs(dp.y) + std::fabs(ds.x) + std::fabs(ds.y) > 0.25f;
        }
        position.to(r.origin);
        extent.to(r.size);
        return false;
    }

    /// Advance. Returns true while still moving.
    bool step(double dt, Spring spring = Spring::snappy()) const {
        const bool a = position.step(dt, spring);
        const bool b = extent.step(dt, spring);
        return a || b;
    }
};

/// Every `Tracked` in a Model, resolved after layout.
///
/// The runtime walks this once per frame: for each entry it finds the target
/// node's rect and calls `observe()`. That is the whole mechanism — an app
/// never queries the tree itself, and never has to.
class TrackedSet {
  public:
    void register_tracked(const Tracked* t) {
        if (t != nullptr) items_.push_back(t);
    }
    void clear() noexcept { items_.clear(); }

    /// Point every tracked value at its node's measured rect. True when a
    /// glued one moved with its node (Tracked::glue): draw the frame again.
    template <class Tree>
    bool observe_all(const Tree& root) {
        bool moved = false;
        for (const Tracked* t : items_) {
            if (t->target_id == 0) continue;
            if (const auto* n = root.find(t->target_id)) moved = t->observe(n->frame()) || moved;
        }
        return moved;
    }

    /// Advance every tracked value; returns true if any is still moving.
    bool step_all(double dt, Spring spring = Spring::snappy()) {
        bool moving = false;
        for (const Tracked* t : items_) moving |= t->step(dt, spring);
        return moving;
    }

    [[nodiscard]] bool animating() const noexcept {
        for (const Tracked* t : items_) if (t->animating()) return true;
        return false;
    }
    [[nodiscard]] std::size_t size() const noexcept { return items_.size(); }

  private:
    std::vector<const Tracked*> items_;
};

}  // namespace mayag
