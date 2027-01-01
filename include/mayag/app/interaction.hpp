#pragma once
// mayag::Interaction — pointer and focus state machine
//
// The piece that turns a stream of coordinates into semantic gestures.
// It answers the questions every GUI must answer and most get subtly wrong:
//
//   * Which node is under the cursor? (topmost hit, respecting clip rects)
//   * Did a click happen? (press and release on the SAME node — dragging off
//     a button and releasing must NOT fire it)
//   * Which node has keyboard focus, and where does Tab go next?
//   * Is this the second click of a double-click? (time AND distance)
//
// Deliberately a plain value type with a pure `handle()` method: given the
// previous interaction state, a laid-out tree, and an event, produce the new
// state plus a list of gestures. No callbacks, no globals, no ownership. That
// makes the whole interaction model unit-testable without a window.

#include "../scene/node.hpp"
#include "../core/event.hpp"

#include <chrono>
#include <cstdint>
#include <vector>

namespace mayag {

/// A semantic gesture, resolved to a node.
struct Gesture {
    /// Note there is no separate `double_click`: a double click IS a click,
    /// with `click_count == 2`. Emitting both (as an earlier version did)
    /// meant an app handling each fired its single-click action on every
    /// double — a bug the API invited rather than prevented.
    enum class Kind : std::uint8_t {
        click, press, release, enter, leave, drag, scroll,
        /// Enter/Space on the focused node. Delivered exactly like a click so
        /// a control needs one handler, not two.
        activate,
    };

    Kind          kind = Kind::click;
    std::uint64_t node_id = 0;
    Vec2          position{};        ///< window coordinates
    Vec2          local{};           ///< relative to the node's frame origin
    Vec2          delta{};           ///< drag/scroll amount (drag: since the last drag gesture, exact)
    MouseButton   button = MouseButton::left;

    /// How many clicks this one completes: 1 single, 2 double, 3 triple, ...
    ///
    /// Carried on the gesture rather than encoded in `kind` because the two
    /// are orthogonal, and because a UI that only cares about "was clicked"
    /// should not have to enumerate every count. A text field wanting
    /// select-word on double and select-line on triple reads this directly.
    int           click_count = 1;
    /// Modifiers held at the press (alt-click adds a caret, shift extends).
    Mods          mods{};
    /// Drag: from the press to here (window px).
    Vec2          total{};
    /// Scroll: the finger that dragged lifted, at `velocity` px/s.
    bool          ended = false;
    Vec2          velocity{};
    bool          momentum = false;
    Vec2          at{};              ///< scroll: the finger, now (window px)

    friend bool operator==(const Gesture&, const Gesture&) = default;
};

class Interaction {
  public:
    // ── observable state (what `view()` reads to style itself) ──────────

    [[nodiscard]] std::uint64_t hovered() const noexcept { return hovered_; }
    [[nodiscard]] std::uint64_t pressed() const noexcept { return pressed_; }
    [[nodiscard]] std::uint64_t focused() const noexcept { return focused_; }
    [[nodiscard]] Vec2 cursor() const noexcept { return cursor_; }
    [[nodiscard]] bool dragging() const noexcept { return pressed_ != 0 && dragged_; }

    /// Forget the press in progress: the window manager took the pointer
    /// (an interactive move), so no release will arrive for it.
    void cancel_press() noexcept { pressed_ = 0; dragged_ = false; }

    /// Re-resolve hover against a NEW tree under a pointer that has not
    /// moved: a menu closed, a list scrolled, a row was rebuilt. Without
    /// this, hover is only updated by motion, so whatever was under the
    /// pointer before the change stays lit (or a vanished overlay's node
    /// stays "hovered") until the user wiggles the mouse. Not while a
    /// button is held: a press keeps its node (pointer capture). Returns the
    /// leave/enter gestures the change implies.
    [[nodiscard]] std::vector<Gesture> rehover(const Node& root, bool pointer_inside = true) {
        std::vector<Gesture> out;
        if (pressed_ != 0) return out;
        const std::uint64_t now_over = pointer_inside ? identify(root, cursor_) : 0;
        hover_chain_.clear();
        if (pointer_inside) chain_recurse(root, cursor_, hover_chain_);   // a rebuilt tree: the same node may sit in new parents
        if (now_over == hovered_) return out;
        if (hovered_ != 0) out.push_back(Gesture{Gesture::Kind::leave, hovered_, cursor_});
        hovered_ = now_over;
        if (hovered_ != 0) out.push_back(Gesture{Gesture::Kind::enter, hovered_, cursor_});
        return out;
    }

    /// The pointer is over `id` or over anything inside it -- CSS's :hover.
    /// A row stays hovered while the pointer is on the buttons it shows on
    /// hover; with innermost-only hover those buttons un-hovered the row,
    /// vanished, re-hovered it and came back, a flicker every frame.
    [[nodiscard]] bool is_hovered(std::uint64_t id) const noexcept {
        if (id == 0) return false;
        if (hovered_ == id) return true;
        for (const std::uint64_t a : hover_chain_) if (a == id) return true;
        return false;
    }
    [[nodiscard]] bool is_pressed(std::uint64_t id) const noexcept {
        return id != 0 && pressed_ == id;
    }
    [[nodiscard]] bool is_focused(std::uint64_t id) const noexcept {
        return id != 0 && focused_ == id;
    }

    /// Focus arrived by keyboard (Tab, or the app moving it after a key).
    /// The cascade's `focus_visible` state: rings for keyboard users, none
    /// after a click.
    [[nodiscard]] bool focus_visible() const noexcept { return focused_ != 0 && focus_by_key_; }
    /// The pressed node is still under the pointer (press styling releases
    /// when you drag off, which is the cue that letting go will cancel).
    [[nodiscard]] bool press_inside() const noexcept { return press_inside_; }

    /// The app moved focus (a `focus` effect). Treated as keyboard-visible:
    /// focus moved by code is usually a response to a key, and an invisible
    /// focus jump is the worse failure.
    void set_focus_visible(std::uint64_t id) noexcept { focused_ = id; focus_by_key_ = true; }

    void set_focus(std::uint64_t id) noexcept { focused_ = id; }

    // ── the state machine ───────────────────────────────────────────────

    /// Process one event against the laid-out tree. Returns the gestures it
    /// produced (usually zero or one; a move across a boundary produces both
    /// a `leave` and an `enter`).
    [[nodiscard]] std::vector<Gesture> handle(const Event& ev, const Node& root,
                                              double now_seconds) {
        std::vector<Gesture> out;

        std::visit([&](const auto& e) {
            using T = std::decay_t<decltype(e)>;

            if constexpr (std::is_same_v<T, MouseMove>) {
                cursor_ = e.position;

                // While a button is held, the pressed node keeps the pointer
                // ("pointer capture"). Without this, dragging a slider stops
                // working the moment the cursor leaves the knob.
                if (pressed_ != 0) {
                    dragged_ = dragged_ || (e.position - press_origin_).length() > drag_threshold;
                    press_inside_ = identify_control(root, e.position) == pressed_;
                    if (dragged_) {
                        if (const Node* n = root.find(pressed_)) {
                            // The motion comes from POSITIONS this layer saw,
                            // not the event's delta: a host that coalesces
                            // moves (one per frame) drops the deltas of the
                            // moves it skips, and a drag summing them fell
                            // further behind the pointer the faster it went.
                            Gesture g{Gesture::Kind::drag, pressed_, e.position,
                                      e.position - n->frame().origin, e.position - drag_last_, press_button_};
                            g.total = e.position - press_origin_;
                            out.push_back(g);
                            drag_last_ = e.position;
                        }
                    }
                    return;
                }

                const std::uint64_t now_over = identify(root, e.position);
                hover_chain_.clear();
                chain_recurse(root, e.position, hover_chain_);
                if (now_over != hovered_) {
                    if (hovered_ != 0) {
                        out.push_back(Gesture{Gesture::Kind::leave, hovered_, e.position});
                    }
                    hovered_ = now_over;
                    if (hovered_ != 0) {
                        out.push_back(Gesture{Gesture::Kind::enter, hovered_, e.position});
                    }
                }
            }

            else if constexpr (std::is_same_v<T, MouseDown>) {
                cursor_ = e.position;
                const std::uint64_t hit = identify_control(root, e.position);
                const double t = e.time >= 0.0 ? e.time : now_seconds;

                pressed_           = hit;
                press_inside_      = true;
                press_origin_      = e.position;
                drag_last_         = e.position;
                press_button_      = e.button;
                press_mods_        = e.mods;
                // The multi-click COUNT is decided here, at the press: an
                // editor selects the word on the SECOND PRESS of a double
                // click (and drags by words from there), not on its release.
                // The platform's count when it has one; otherwise derived
                // from this press's time and place against the last press.
                press_click_count_ = e.click_count > 0 ? e.click_count : synthesise_count(hit, e.position, t, e.button);
                last_press_time_   = t;
                last_press_pos_    = e.position;
                last_press_node_   = hit;
                last_press_button_ = e.button;
                last_press_count_  = press_click_count_;
                dragged_           = false;

                // Clicking moves keyboard focus there -- including to nothing,
                // which is how you dismiss a text field. Except MOMENTARY
                // controls (buttons, tabs, menu items): as on macOS, GTK and
                // the web, a mouse click does not leave them holding focus,
                // or the next Space typed into the editor beside them would
                // press them again. Tab still reaches every control.
                {
                    const Node* n = hit ? root.find(hit) : nullptr;
                    using R = a11y::Role;
                    const R r = n ? n->style().a11y_role : R::none;
                    const bool momentary = r == R::button || r == R::tab || r == R::menu_item;
                    focused_ = momentary ? 0 : hit;
                    // ...but Tab continues FROM it (the sequential focus
                    // navigation starting point of the HTML spec).
                    tab_anchor_ = hit;
                }
                focus_by_key_ = false;

                if (hit != 0) {
                    const Node* n = root.find(hit);
                    const Vec2 local = n ? e.position - n->frame().origin : Vec2{};
                    Gesture g{Gesture::Kind::press, hit, e.position, local, Vec2{}, e.button};
                    g.click_count = press_click_count_;
                    g.mods = e.mods;
                    out.push_back(g);
                }
            }

            else if constexpr (std::is_same_v<T, MouseUp>) {
                cursor_ = e.position;
                const std::uint64_t hit = identify_control(root, e.position);
                const std::uint64_t was = pressed_;

                if (was != 0) {
                    const Node* n = root.find(was);
                    const Vec2 local = n ? e.position - n->frame().origin : Vec2{};
                    out.push_back(Gesture{Gesture::Kind::release, was, e.position, local,
                                          Vec2{}, e.button});

                    // A click requires press AND release on the same node.
                    // Dragging off a button and letting go must not fire it —
                    // that is the affordance that lets a user cancel.
                    //
                    // But note the condition is about WHERE THE RELEASE
                    // HAPPENED, not about whether the pointer ever moved far.
                    // Wandering off a button and coming back before releasing
                    // IS a click, on every platform. An earlier version also
                    // required `!dragged_`, which broke exactly that case.
                    if (hit == was && !e.cancelled) {
                        // The click completes the press, so it carries the
                        // count the press was given (see MouseDown above).
                        Gesture g{Gesture::Kind::click, was, e.position, local,
                                  Vec2{}, e.button};
                        g.click_count = press_click_count_ > 0 ? press_click_count_ : 1;
                        g.mods = press_mods_;
                        out.push_back(g);
                    } else {
                        // Released elsewhere: a cancelled click does not
                        // continue a sequence.
                        last_press_count_ = 0;
                    }
                }
                // A drag ends any sequence: the next press is a fresh click.
                if (dragged_) last_press_count_ = 0;

                pressed_ = 0;
                dragged_ = false;
                hovered_ = identify(root, e.position);
                hover_chain_.clear();
                chain_recurse(root, e.position, hover_chain_);
            }

            else if constexpr (std::is_same_v<T, ScrollEvent>) {
                cursor_ = e.position;

                // A wheel event targets the innermost SCROLLABLE node under
                // the cursor, not the innermost named one.
                //
                // The cursor is almost always over a leaf — a row, a label —
                // and reporting that leaf means the scroll subscription on the
                // enclosing list never fires. Every real UI bubbles the wheel
                // to the nearest scrollable ancestor; without it, a list is
                // unscrollable exactly when the pointer is over its content,
                // which is always.
                std::uint64_t target = 0;
                Vec2 local{};
                scroll_target(root, e.position, target, local);
                // A finger going across a list that only goes up and down is not
                // the list's: it is of the row under it (a swipe).
                if (e.touch && target != 0 && num::abs(e.delta.x) > num::abs(e.delta.y))
                    if (const Node* n = root.find(target); n != nullptr && n->style().layout.scroll != nullptr &&
                                                           n->style().layout.scroll->axis == ScrollAxis::vertical) target = 0;
                if (e.touch) {
                    if (touching_ || e.momentum) target = touch_target_ != 0 ? touch_target_ : target;
                    else touch_target_ = target != 0 ? target : identify(root, e.position);
                    touching_ = !e.ended && !e.momentum;
                    if (touch_target_ != 0) {
                        target = touch_target_;
                        if (const Node* n = root.find(target); n != nullptr) local = e.position - n->frame().origin;
                    }
                    if (e.momentum) glide_spent_ = spent(root, target, e.delta);
                }
                if (target == 0) {
                    // Nothing here scrolls: the innermost named node hears the
                    // wheel, so a list that moves a selection (a palette, a
                    // menu, a tab strip) can act on it.
                    target = identify(root, e.position);
                    if (const Node* n = target != 0 ? root.find(target) : nullptr) local = e.position - n->frame().origin;
                }

                if (target != 0) {
                    out.push_back(Gesture{.kind = Gesture::Kind::scroll, .node_id = target, .position = e.position, .local = local,
                                          .delta = e.delta, .ended = e.ended, .velocity = e.velocity, .momentum = e.momentum, .at = e.at});
                }
            }

            else if constexpr (std::is_same_v<T, FocusEvent>) {
                // Losing window focus must clear hover/press, or the UI is
                // left with a stuck highlight when you alt-tab away.
                if (!e.focused) {
                    hovered_ = 0;
                    hover_chain_.clear();
                    pressed_ = 0;
                    dragged_ = false;
                }
            }
        }, ev);

        return out;
    }

    /// Move keyboard focus to the next (or previous) named node, in tree
    /// order. This is Tab handling, and having it here means every mayag app
    /// gets keyboard navigation without writing any.
    ///
    /// `controls_only`: stop only at what can be pressed or typed into (an
    /// on_click handler, a text field), not at every node that has a name.
    void focus_next(const Node& root, bool backward = false, bool controls_only = false) {
        focus_by_key_ = true;
        std::vector<std::uint64_t> order;
        collect_focusable(root, order, controls_only);
        if (order.empty()) { focused_ = 0; return; }

        const std::uint64_t from = focused_ != 0 ? focused_ : tab_anchor_;
        tab_anchor_ = 0;
        auto it = std::find(order.begin(), order.end(), from);
        if (it == order.end()) {
            focused_ = backward ? order.back() : order.front();
            return;
        }
        const auto idx = static_cast<std::ptrdiff_t>(it - order.begin());
        const auto n   = static_cast<std::ptrdiff_t>(order.size());
        focused_ = order[static_cast<std::size_t>(((idx + (backward ? -1 : 1)) % n + n) % n)];
    }

    // ── tuning ──────────────────────────────────────────────────────────

    /// Movement beyond this (logical px) turns a press into a drag. Matches
    /// the platform convention that a slightly shaky click is still a click.
    static constexpr float drag_threshold = 4.0f;

    /// Multi-click window, used ONLY when the platform does not report a
    /// click count. Settable so a backend can install the real system value
    /// (macOS: `NSEvent.doubleClickInterval`, Windows: `GetDoubleClickTime`,
    /// X11: the Xt multi-click time) instead of this fallback.
    void set_multi_click_interval(double seconds) noexcept {
        multi_click_seconds_ = seconds > 0.0 ? seconds : 0.5;
    }
    [[nodiscard]] double multi_click_interval() const noexcept { return multi_click_seconds_; }

    /// How far the pointer may move between clicks of a sequence.
    void set_multi_click_slop(float px) noexcept { multi_click_slop_ = px; }

    // -- hit testing --------------------------------------------------------

    /// Topmost NAMED node containing `p`. Unnamed nodes are transparent to
    /// hit testing: a `v(...)` wrapper should not swallow clicks meant for
    /// the button inside it, and requiring an explicit `id<>` to be clickable
    /// makes that rule predictable.
    [[nodiscard]] static std::uint64_t identify(const Node& root, Vec2 p) {
        std::uint64_t found = 0;
        hit_recurse(root, p, found, false);
        return found;
    }
    /// The innermost CONTROL under `p`: like identify(), but a node that is
    /// only hit-testable so the cascade can hover it is looked through. A
    /// hover-styled card must not swallow the click meant for the button
    /// inside it, nor become the click target itself.
    [[nodiscard]] static std::uint64_t identify_control(const Node& root, Vec2 p) {
        std::uint64_t found = 0;
        hit_recurse(root, p, found, true);
        return found;
    }
    /// The click count a press gets -- the platform's when it reports one,
    /// else this layer's (time and place against the last press). The host
    /// stamps it on the MouseDown before any program sees it, so an app
    /// reading the raw event agrees with the gestures (Wayland reports none:
    /// without this every press reached on(MouseDown) as count 0).
    [[nodiscard]] int count_for(const MouseDown& e, const Node& root, double now_seconds) const noexcept {
        if (e.click_count > 0) return e.click_count;
        return synthesise_count(identify_control(root, e.position), e.position, e.time >= 0.0 ? e.time : now_seconds, e.button);
    }

    /// The last glide step moved nothing (once): the platform ends the glide, so
    /// that the next touch is a tap and does not "catch" what stands still.
    [[nodiscard]] bool take_glide_spent() noexcept { return std::exchange(glide_spent_, false); }

  private:
    /// Whether a glide by `d` moves nothing any more: its viewport is at that
    /// end; or it goes across something that is no viewport -- a row, a slider,
    /// a tab, which went where it goes when the finger lifted (SwipeState).
    [[nodiscard]] static bool spent(const Node& root, std::uint64_t target, Vec2 d) noexcept {
        const Node* n = target != 0 ? root.find(target) : nullptr;
        if (n == nullptr || n->style().no_glide) return true;
        const ScrollState* s = n->style().layout.scroll;
        if (s == nullptr) return d.y == 0.0f;
        const auto stuck = [](float by, float at, float most) { return by == 0.0f || (by > 0.0f ? at <= 0.5f : at >= most - 0.5f); };
        return stuck(s->axis == ScrollAxis::vertical ? 0.0f : d.x, s->offset.x, s->max_offset.x) &&
               stuck(s->axis == ScrollAxis::horizontal ? 0.0f : d.y, s->offset.y, s->max_offset.y);
    }

    /// Innermost node under `p` that is BOTH named and a scroll viewport.
    ///
    /// Falls back to the innermost named node when nothing scrolls, so a
    /// non-scrolling region can still observe the wheel if it subscribes.
    static void scroll_target(const Node& n, Vec2 p,
                              std::uint64_t& best, Vec2& local) noexcept {
        if (!n.frame().contains(p)) return;

        if (n.style().id != 0 && n.style().layout.scroll != nullptr) {
            best  = n.style().id;
            local = p - n.frame().origin;
        }
        for (const auto& kid : n.children()) scroll_target(kid, p, best, local);
    }

    /// Derive a click count from timing and distance.
    ///
    /// Only reached when the platform reports nothing. Deliberately generic:
    /// it counts to any depth rather than stopping at "double", so a text
    /// field can implement select-word / select-line / select-paragraph
    /// without the interaction layer needing to know those concepts exist.
    ///
    /// A sequence is the SAME BUTTON pressed again within the interval and
    /// the slop of the previous press. The node is compared only when both
    /// presses hit a stable control: a view that rebuilt between the two
    /// presses (a toggled row, a selection redraw -- what the first click
    /// is usually FOR) may give the same place a fresh id, and requiring id
    /// equality is exactly how a double click on a list row turned into two
    /// singles. Position is what the user's hand did.
    [[nodiscard]] int synthesise_count(std::uint64_t node, Vec2 p, double now, MouseButton b) const noexcept {
        const bool same_place = (p - last_press_pos_).length() < multi_click_slop_ &&
                                (node == last_press_node_ || node == 0 || last_press_node_ == 0 ||
                                 (p - last_press_pos_).length() < multi_click_slop_ * 0.5f);
        const bool continues = last_press_count_ > 0 && b == last_press_button_ && same_place &&
                               now >= last_press_time_ && (now - last_press_time_) < multi_click_seconds_;
        return continues ? last_press_count_ + 1 : 1;
    }

    /// Every named node on the path to the topmost one under `p` (the same
    /// path identify() takes: children back to front, the first that hits).
    static bool chain_recurse(const Node& n, Vec2 p, std::vector<std::uint64_t>& out) {
        if (!n.frame().contains(p)) return false;
        for (auto it = n.children().rbegin(); it != n.children().rend(); ++it)
            if (chain_recurse(*it, p, out)) {
                if (n.style().id != 0) out.push_back(n.style().id);
                return true;
            }
        if (n.style().id != 0) { out.push_back(n.style().id); return true; }
        return false;
    }

    static void hit_recurse(const Node& n, Vec2 p, std::uint64_t& found, bool controls_only) {
        if (found != 0) return;                  // already settled, higher up
        if (!n.frame().contains(p)) return;
        // Clipping parents cull their subtree — a scrolled-away child is not
        // clickable even though its frame still says it contains the point.
        if (n.style().clip && !n.frame().contains(p)) return;

        // Children paint on top of parents, and LATER siblings paint on top
        // of earlier ones, so search back-to-front and take the first hit.
        //
        // Forward order with a `found == 0` guard looks equivalent and is the
        // exact opposite: it lets the BOTTOM-most sibling win. Nothing caught
        // it while only one node in each stack had an id -- the bug appears
        // the moment a background gets one. Giving the video picture an id so
        // it could take a double-click made it swallow every click meant for
        // the controls painted over it.
        for (auto it = n.children().rbegin(); it != n.children().rend(); ++it) {
            hit_recurse(*it, p, found, controls_only);
            if (found != 0) return;
        }

        if (n.style().id != 0 && !(controls_only && n.style().hit_only)) found = n.style().id;
    }

    static void collect_focusable(const Node& n, std::vector<std::uint64_t>& out, bool controls_only) {
        if (n.style().skip_tab) return;
        if (n.style().id != 0 && !n.style().hit_only && (!controls_only || is_control(n))) out.push_back(n.style().id);
        for (const auto& kid : n.children()) collect_focusable(kid, out, controls_only);
    }
    /// Says itself what a press does, or takes text.
    [[nodiscard]] static bool is_control(const Node& n) {
        if (n.style().a11y_role == a11y::Role::text_field) return true;
        if (n.cascade() == nullptr) return false;
        for (const auto& h : n.cascade()->handlers) if (h.on == On::click) return true;
        return false;
    }

    std::uint64_t hovered_ = 0;
    std::vector<std::uint64_t> hover_chain_;   ///< hovered_ and every named node around it
    std::uint64_t pressed_ = 0;
    std::uint64_t touch_target_ = 0;     // what the finger that scrolls began on
    bool          touching_ = false;
    bool          glide_spent_ = false;
    std::uint64_t focused_ = 0;
    bool          focus_by_key_ = false;
    bool          press_inside_ = true;
    Vec2          cursor_{-1.0f, -1.0f};   ///< off the window until the pointer comes in (where the platforms park one that left): nothing at the corner starts hovered
    Vec2          press_origin_{};
    Vec2          drag_last_{};   // where the last drag gesture was (its delta's start)
    MouseButton   press_button_ = MouseButton::left;
    bool          dragged_ = false;

    // The previous press, for multi-click sequences (synthesise_count).
    std::uint64_t last_press_node_ = 0;
    double        last_press_time_ = -1.0e9;
    Vec2          last_press_pos_{};
    MouseButton   last_press_button_ = MouseButton::left;
    int           last_press_count_ = 0;
    Mods          press_mods_{};
    std::uint64_t tab_anchor_ = 0;   ///< where Tab continues from after a click on a momentary control
    /// Click count reported by the platform on the current press; 0 when the
    /// backend does not supply one.
    int           press_click_count_ = 0;

    double        multi_click_seconds_ = 0.5;
    float         multi_click_slop_    = 6.0f;
};

}  // namespace mayag
