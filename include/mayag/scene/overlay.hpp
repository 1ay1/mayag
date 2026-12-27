#pragma once
// mayag::overlay — content that escapes its parent
//
// A menu, a modal, a tooltip and a dropdown all need the same three things,
// none of which normal flow layout provides:
//
//   1. ESCAPE THE CLIP. A dropdown inside a scrolling list must not be cut
//      off by that list's viewport. Ordinary children cannot do this — clip
//      rects are hierarchical by design.
//   2. PAINT ON TOP. Above every sibling, regardless of tree position. A
//      menu attached to the first toolbar button must cover the toolbar.
//   3. CAPTURE INPUT. A modal must swallow clicks aimed at what is behind it,
//      and clicking outside a menu should dismiss it rather than activating
//      whatever happens to be under the cursor.
//
// mayag models these as a separate LAYER rather than as flags on a node.
// Overlays are collected during the view pass and laid out afterwards against
// the viewport, so their geometry never depends on where in the tree they
// were declared — which is the property that makes "attach a menu to this
// button" work no matter how deeply that button is nested.

#include "../scene/node.hpp"
#include "../core/geometry.hpp"

#include <cstdint>
#include <optional>
#include <vector>

namespace mayag {

/// Where an overlay sits relative to its anchor.
enum class Placement : std::uint8_t {
    below_start,   ///< dropdown: under the anchor, left edges aligned
    below_end,
    above_start,
    above_end,
    right_start,   ///< submenu
    left_start,
    centered,      ///< modal: centred in the viewport, anchor ignored
    cursor,        ///< context menu: at the pointer
    over_start,    ///< ON the anchor, top-left aligned: a truncated row shown whole, in place
    over_end,      ///< ON the anchor, top-right aligned: a find bar over an editor's corner
};

/// How an overlay interacts with input.
enum class Dismiss : std::uint8_t {
    /// Clicking outside closes it, and that click is CONSUMED — a menu should
    /// not both close and activate whatever was behind it.
    on_click_outside,
    /// Clicks outside pass through untouched (tooltips, toasts).
    never,
    /// Modal: everything outside is blocked but nothing is dismissed except
    /// by the app.
    modal,
    /// Clicking outside closes it, and that click still LANDS on what it was
    /// aimed at: one click, not two. An editor's menus and completion popups,
    /// where the next click is the next thing the user means to do (close a
    /// tab, place the caret); a click that only closed the popup reads as a
    /// dead mouse.
    on_click_through,
};

/// Does a press outside close an overlay of this kind?
[[nodiscard]] constexpr bool closes_outside(Dismiss d) noexcept {
    return d == Dismiss::on_click_outside || d == Dismiss::on_click_through;
}

struct Overlay {
    Node          content;
    std::uint64_t id = 0;

    /// Node this is attached to; 0 means "viewport" (modals, toasts).
    std::uint64_t anchor_id = 0;

    /// The anchor as a rect (window coordinates) when it is not a node: a
    /// word in an editor's text, a mark on a chart. Placed and flipped
    /// against it exactly as against a node's frame; wins over anchor_id.
    std::optional<Rect> anchor_rect = std::nullopt;

    Placement placement = Placement::below_start;
    Dismiss   dismiss   = Dismiss::on_click_outside;

    /// Gap between the anchor and the overlay.
    float offset = 4.0f;

    /// Moved by this after placement (an inset from the anchor's edge, say).
    Vec2 shift{};

    /// Painted in ascending order, so a submenu declared later covers its
    /// parent menu without the caller managing z explicitly.
    int layer = 0;

    /// Dim everything behind. Modal dialogs want this; menus do not.
    float scrim = 0.0f;

    /// For Placement::cursor: the point to place at instead of the pointer
    /// (a marker, a point on a chart). Window coordinates.
    std::optional<Vec2> at = std::nullopt;

    /// Never takes the pointer: hit testing, hover and clicks go through
    /// it to what is underneath (a tooltip must not eat the click it is
    /// describing).
    bool passthrough = false;

    /// Keep it inside this node's rect instead of the window: a completion
    /// popup stays in its editor and flips above the caret rather than
    /// covering the status bar below. 0 means the window.
    std::uint64_t within_id = 0;

    /// A menu taller than the room on both sides of its anchor slides over
    /// the anchor and stays whole, instead of being shortened to fit one
    /// side (a dropdown's trigger must stay clickable; a menu's row need not).
    bool may_cover_anchor = false;

    /// Kept this far from the window's edge when it has to slide back in (a
    /// context menu opened near the bottom): a menu pressed flat against the
    /// edge reads as cut off. One placed there on purpose stays where it is.
    float edge = 0.0f;
};

/// The overlay layer for one frame.
///
/// Collected by `view()` and resolved by the runtime AFTER the main tree is
/// laid out — that ordering is what lets an overlay position itself against
/// an anchor whose final rect is not known until layout finishes.
class OverlayList {
  public:
    void clear() noexcept { items_.clear(); }
    void add(Overlay o) { items_.push_back(std::move(o)); }

    [[nodiscard]] bool empty() const noexcept { return items_.empty(); }
    [[nodiscard]] std::size_t size() const noexcept { return items_.size(); }
    [[nodiscard]] const std::vector<Overlay>& items() const noexcept { return items_; }
    [[nodiscard]] std::vector<Overlay>& items() noexcept { return items_; }

    /// True when any overlay blocks input to the content beneath it.
    [[nodiscard]] bool captures_input() const noexcept {
        for (const auto& o : items_) {
            if (o.dismiss != Dismiss::never && o.dismiss != Dismiss::on_click_through) return true;
        }
        return false;
    }

    /// The topmost overlay that should receive a click at `p`, or nullptr.
    [[nodiscard]] const Overlay* hit(Vec2 p) const noexcept {
        const Overlay* best = nullptr;
        for (const auto& o : items_) {
            if (!o.passthrough && o.content.frame().contains(p) && (best == nullptr || o.layer >= best->layer)) {
                best = &o;
            }
        }
        return best;
    }

    /// Overlays that a click at `p` should dismiss.
    [[nodiscard]] std::vector<std::uint64_t> dismissed_by(Vec2 p) const {
        std::vector<std::uint64_t> out;
        for (const auto& o : items_) {
            if (closes_outside(o.dismiss) && !o.content.frame().contains(p)) {
                out.push_back(o.id);
            }
        }
        return out;
    }
    /// Does closing overlay `id` by a press outside use that press up?
    [[nodiscard]] bool eats_press(std::uint64_t id) const noexcept {
        for (const auto& o : items_)
            if (o.id == id) return o.dismiss != Dismiss::on_click_through;
        return false;
    }

  private:
    std::vector<Overlay> items_;
};

namespace overlay {

/// Position an overlay against its anchor, keeping it on screen.
///
/// The clamping matters more than the placement: a dropdown near the bottom
/// of the window must flip above rather than hang off the edge, and one near
/// the right must slide left rather than be half-invisible. Every real menu
/// system does this and it is the first thing users notice missing.
[[nodiscard]] inline Rect resolve(Placement placement, const Rect& anchor,
                                  Vec2 size, Vec2 viewport, float gap,
                                  Vec2 cursor = {}, bool may_cover_anchor = false, float edge = 0.0f) {
    Vec2 pos{};

    switch (placement) {
        case Placement::below_start: pos = {anchor.left(), anchor.bottom() + gap}; break;
        case Placement::below_end:   pos = {anchor.right() - size.x, anchor.bottom() + gap}; break;
        case Placement::above_start: pos = {anchor.left(), anchor.top() - size.y - gap}; break;
        case Placement::above_end:   pos = {anchor.right() - size.x, anchor.top() - size.y - gap}; break;
        case Placement::right_start: pos = {anchor.right() + gap, anchor.top()}; break;
        case Placement::left_start:  pos = {anchor.left() - size.x - gap, anchor.top()}; break;
        case Placement::cursor:      pos = cursor; break;
        case Placement::over_start:  pos = anchor.origin; break;
        case Placement::over_end:    pos = {anchor.right() - size.x - gap, anchor.top() + gap}; break;
        case Placement::centered:
            pos = {(viewport.x - size.x) * 0.5f, (viewport.y - size.y) * 0.5f};
            break;
    }

    // ---- flip when there is no room ----
    //
    // Only for the anchored placements, and only when flipping actually
    // helps: flipping into an even smaller gap would be worse than clamping.
    if (placement == Placement::below_start || placement == Placement::below_end) {
        const float below_room = viewport.y - (anchor.bottom() + gap);
        const float above_room = anchor.top() - gap;
        if (size.y > below_room && above_room > below_room) {
            pos.y = anchor.top() - size.y - gap;
        }
    } else if (placement == Placement::above_start || placement == Placement::above_end) {
        const float above_room = anchor.top() - gap;
        const float below_room = viewport.y - (anchor.bottom() + gap);
        if (size.y > above_room && below_room > above_room) {
            pos.y = anchor.bottom() + gap;
        }
    } else if (placement == Placement::right_start) {
        if (pos.x + size.x > viewport.x && anchor.left() - size.x - gap >= 0.0f) {
            pos.x = anchor.left() - size.x - gap;
        }
    } else if (placement == Placement::left_start) {
        if (pos.x < 0.0f && anchor.right() + size.x + gap <= viewport.x) {
            pos.x = anchor.right() + gap;
        }
    }

    // ---- slide back on screen ----
    {
        const float max_x = num::max(viewport.x - size.x, 0.0f), max_y = num::max(viewport.y - size.y, 0.0f);
        pos.x = pos.x > max_x ? num::max(max_x - edge, 0.0f) : pos.x < 0.0f ? num::min(edge, max_x) : pos.x;
        pos.y = pos.y > max_y ? num::max(max_y - edge, 0.0f) : pos.y < 0.0f ? num::min(edge, max_y) : pos.y;
    }

    // ---- never cover the anchor ----
    // A dropdown taller than the room on either side would otherwise slide
    // up over its own trigger, and the next click on the trigger would land
    // in the menu. Keep it on the roomier side and shorten it instead (the
    // content clips; scrolling lists stay usable).
    const bool vertical = placement == Placement::below_start || placement == Placement::below_end ||
                          placement == Placement::above_start || placement == Placement::above_end;
    if (vertical && !may_cover_anchor && anchor.size.y > 0.0f && gap >= 0.0f) {   // a negative gap places INSIDE the anchor on purpose
        const float below_room = num::max(viewport.y - (anchor.bottom() + gap), 0.0f);
        const float above_room = num::max(anchor.top() - gap, 0.0f);
        const bool overlaps = pos.y < anchor.bottom() && pos.y + size.y > anchor.top();
        if (overlaps) {
            if (below_room >= above_room) { pos.y = anchor.bottom() + gap; size.y = num::min(size.y, below_room); }
            else { size.y = num::min(size.y, above_room); pos.y = anchor.top() - gap - size.y; }
        }
    }

    return Rect{pos, size};
}

/// The same, kept inside `bounds` (an editor's code area, say) rather than
/// the window: placement, flipping and clamping all happen in that rect.
[[nodiscard]] inline Rect resolve_within(Placement placement, const Rect& anchor, Vec2 size, const Rect& bounds,
                                         float gap, Vec2 cursor = {}, bool may_cover_anchor = false, float edge = 0.0f) {
    const Vec2 o = bounds.origin;
    Rect r = resolve(placement, Rect{anchor.origin - o, anchor.size}, size, bounds.size, gap, cursor - o, may_cover_anchor, edge);
    r.origin = r.origin + o;
    return r;
}

}  // namespace overlay

}  // namespace mayag
