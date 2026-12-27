// tests/test_overlay.cpp — menus, modals and tooltips must land on screen.
//
// The overlay layer is implemented across 10 headers and had NO tests. It is
// also the subsystem where bugs are least visible in review and most obvious
// to a user: a dropdown that hangs off the bottom of the window, a submenu
// that opens off the right edge, a modal that is not centred, a menu that
// stops dismissing when clicked outside.
//
// The geometry is the part worth pinning. Placement is a preference; what
// must ALWAYS hold is that the overlay ends up inside the viewport, because
// content the user cannot reach is worse than content in the wrong corner.

#include <mayag/mayag.hpp>

#include <cmath>
#include <cstdio>
#include <iterator>
#include <string>
#include <vector>

using namespace mayag;

namespace {

int checks = 0, failures = 0;
void check(bool ok, const std::string& what) {
    ++checks;
    std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}
void section(const std::string& s) { std::printf("\n%s\n", s.c_str()); }

constexpr Vec2 kViewport{800.0f, 600.0f};
constexpr float kGap = 4.0f;

bool inside(const Rect& r, Vec2 viewport) {
    return r.left() >= -0.01f && r.top() >= -0.01f &&
           r.right() <= viewport.x + 0.01f &&
           r.bottom() <= viewport.y + 0.01f;
}

}  // namespace

int main() {
    std::printf("mayag overlays\n==============\n");

    // ── the invariant that matters ───────────────────────────────────
    section("an overlay always lands inside the viewport");
    {
        // Sweep an anchor across the whole viewport, including hard against
        // every edge and corner, with overlays both small and awkwardly
        // large. Every result must be reachable.
        const Vec2 sizes[] = {{120, 90}, {300, 240}, {40, 20}, {200, 400}};
        const Placement places[] = {
            Placement::below_start, Placement::below_end,
            Placement::above_start, Placement::above_end,
            Placement::right_start, Placement::left_start,
            Placement::centered,    Placement::cursor,
            Placement::over_start,
        };

        int off_screen = 0, total = 0;
        Vec2 worst_pos{}, worst_size{};
        Placement worst_place = Placement::below_start;

        for (float ax = 0.0f; ax <= kViewport.x; ax += 97.0f) {
            for (float ay = 0.0f; ay <= kViewport.y; ay += 71.0f) {
                const Rect anchor{ax, ay, 60.0f, 24.0f};
                for (const Vec2 size : sizes) {
                    for (const Placement p : places) {
                        const Rect r =
                            overlay::resolve(p, anchor, size, kViewport, kGap, {ax, ay});
                        ++total;
                        if (!inside(r, kViewport)) {
                            ++off_screen;
                            worst_pos = r.origin; worst_size = size; worst_place = p;
                        }
                    }
                }
            }
        }

        if (off_screen != 0) {
            std::printf("    worst: placement=%d size=%.0fx%.0f -> pos=%.1f,%.1f\n",
                        static_cast<int>(worst_place), double(worst_size.x), double(worst_size.y),
                        double(worst_pos.x), double(worst_pos.y));
        }
        check(off_screen == 0,
              "all " + std::to_string(total) +
                  " placements land on screen (" + std::to_string(off_screen) +
                  " off)");
    }

    // ── flipping, which is the point of the clamp ────────────────────
    section("a dropdown with no room below opens above");
    {
        // An anchor near the bottom: below would overflow, above fits.
        const Rect anchor{100.0f, kViewport.y - 40.0f, 60.0f, 24.0f};
        const Vec2 size{120.0f, 200.0f};
        const Rect r = overlay::resolve(Placement::below_start, anchor, size,
                                        kViewport, kGap, {});
        check(r.bottom() <= kViewport.y + 0.01f,
              "it fits vertically");
        check(r.top() < anchor.top(),
              "and it opened ABOVE the anchor rather than being squashed");
    }

    section("a menu taller than the room either side stays whole, over its row");
    {
        const Rect anchor{100.0f, kViewport.y * 0.5f - 12.0f, 60.0f, 24.0f};
        const Vec2 size{120.0f, kViewport.y * 0.8f};
        const Rect shortened = overlay::resolve(Placement::below_start, anchor, size, kViewport, kGap, {});
        check(shortened.size.y < size.y, "a dropdown is shortened to keep its trigger clear");
        const Rect r = overlay::resolve(Placement::below_start, anchor, size, kViewport, kGap, {}, true);
        check(r.size.y == size.y && r.top() >= 0.0f && r.bottom() <= kViewport.y + 0.01f,
              "a menu keeps every item, slid inside the window");
    }

    section("a menu that has to slide back in keeps clear of the edge");
    {
        const Vec2 size{200.0f, 300.0f};
        const Vec2 corner{kViewport.x - 20.0f, kViewport.y - 20.0f};
        const Rect flat = overlay::resolve(Placement::cursor, {}, size, kViewport, 0.0f, corner);
        check(flat.right() == kViewport.x && flat.bottom() == kViewport.y, "with no margin asked for it is flat against the edge");
        const Rect r = overlay::resolve(Placement::cursor, {}, size, kViewport, 0.0f, corner, false, 6.0f);
        check(r.right() == kViewport.x - 6.0f && r.bottom() == kViewport.y - 6.0f, "with one, that far from both");
        const Rect in = overlay::resolve(Placement::cursor, {}, size, kViewport, 0.0f, {2.0f, 2.0f}, false, 6.0f);
        check(in.left() == 2.0f && in.top() == 2.0f, "one that fits where it was put stays there");
        const Rect big = overlay::resolve(Placement::cursor, {}, {kViewport.x, kViewport.y}, kViewport, 0.0f, {50.0f, 50.0f}, false, 6.0f);
        check(big.left() == 0.0f && big.top() == 0.0f, "one as large as the window is not pushed off it");
    }

    section("a submenu with no room right opens left");
    {
        const Rect anchor{kViewport.x - 50.0f, 100.0f, 40.0f, 24.0f};
        const Vec2 size{200.0f, 120.0f};
        const Rect r = overlay::resolve(Placement::right_start, anchor, size,
                                        kViewport, kGap, {});
        check(r.right() <= kViewport.x + 0.01f, "it fits horizontally");
        check(r.left() < anchor.left(), "and it opened to the LEFT");
    }

    section("a modal is centred regardless of its anchor");
    {
        const Vec2 size{300.0f, 200.0f};
        const Rect far_anchor{700.0f, 550.0f, 20.0f, 20.0f};
        const Vec2 a = overlay::resolve(Placement::centered, far_anchor, size,
                                        kViewport, kGap, {}).origin;
        const Vec2 b = overlay::resolve(Placement::centered, Rect{0, 0, 10, 10}, size,
                                        kViewport, kGap, {}).origin;
        check(a.x == b.x && a.y == b.y, "the anchor does not move it");
        check(std::abs(a.x - (kViewport.x - size.x) * 0.5f) < 0.01f &&
              std::abs(a.y - (kViewport.y - size.y) * 0.5f) < 0.01f,
              "and it is actually centred");
    }

    // ── the degenerate case ──────────────────────────────────────────
    section("an overlay larger than the viewport is still reachable");
    {
        // Nothing can make this fit. What must NOT happen is a negative
        // origin, which would put the top-left -- the part with the title and
        // the close button -- outside the window entirely.
        const Vec2 size{1000.0f, 900.0f};
        const Rect anchor{400.0f, 300.0f, 60.0f, 24.0f};
        for (const Placement p : {Placement::below_start, Placement::centered,
                                  Placement::right_start}) {
            const Rect r = overlay::resolve(p, anchor, size, kViewport, kGap, {});
            check(r.left() >= -0.01f && r.top() >= -0.01f,
                  "oversized overlay keeps its origin on screen (placement " +
                      std::to_string(static_cast<int>(p)) + ")");
        }
    }

    section("a context menu opens at the cursor");
    {
        const Vec2 cursor{250.0f, 180.0f};
        const Vec2 size{140.0f, 100.0f};
        const Rect r = overlay::resolve(Placement::cursor, Rect{0, 0, 0, 0}, size,
                                        kViewport, kGap, cursor);
        check(std::abs(r.left() - cursor.x) < 0.01f &&
              std::abs(r.top() - cursor.y) < 0.01f,
              "with room, it sits exactly at the pointer");

        // Near the corner it must slide back in, not hang off.
        const Vec2 corner{kViewport.x - 10.0f, kViewport.y - 10.0f};
        const Rect cr = overlay::resolve(Placement::cursor, Rect{0, 0, 0, 0}, size,
                                        kViewport, kGap, corner);
        check(inside(cr, kViewport),
              "and near a corner it slides back on screen");
    }

    {
        // Kept inside an editor's code area: a caret near the area's bottom
        // (with a status bar below it, still in the window) flips above.
        const Rect area{100, 50, 600, 400};                 // bottom at 450; the window goes on to 800
        const Rect caret{300, 420, 2, 18};
        const Vec2 menu{200, 90};
        const Rect r = overlay::resolve_within(Placement::below_start, caret, menu, area, 2.0f);
        check(r.bottom() <= caret.top() && r.top() >= area.top() && r.left() >= area.left() && r.right() <= area.right(),
              "within a node: it flips above the caret instead of covering what is below the node");
    }

    section("a tooltip's card holds its words");
    {
        // the words as they are DRAWN, at every scale: each glyph inside the card
        auto stack = typo::system::default_stack();
        const typo::StackMeasurer meas{*stack};
        const typo::StackGlyphRenderer glyphs{*stack};
        const char* words[] = {
            "Close (esc)",
            "hand \u00B7 nvim \u00B7 ~/Projects/hand/external/mayag/include/mayag/widget",
            "APCA lightness contrast: 90 fluent text, 75 body text, 60 content, 45 large text, 30 the least for text",
            "/home/someone/Projects/hand/external/mayag/third_party/icons/include/icons/display/clock_with_a_long_name.hpp",
            "two\nlines",
            "\u7AEF\u672B\u306E\u30BF\u30D6\u306E\u540D\u524D\u304C\u3068\u3066\u3082\u9577\u3044\u5834\u5408\u306F\u6298\u308A\u8FD4\u3055\u308C\u308B\u306F\u305A\u3067\u3059\u3002\u7AEF\u672B\u306E\u30BF\u30D6",
        };
        std::string endless;
        for (int i = 0; i < 400; ++i) endless += "word" + std::to_string(i) + ' ';
        std::vector<std::string> all(std::begin(words), std::end(words));
        all.push_back(endless);
        for (std::size_t n = 4; n < 90; n += 3) all.push_back(endless.substr(0, n));   // every length around the width it wraps at
        int cards = 0;
        std::string out;
        for (const float fs : {11.0f, 13.0f, 16.0f, 22.0f})
            for (const float dpi : {1.0f, 1.25f, 1.5f, 2.0f})
                for (const Vec2 room : {Vec2{1600, 1000}, Vec2{300, 400}})
                    for (const char* keys : {"", "ctrl shift w"})
                        for (const std::string& s : all) {
                            Theme th{};
                            th.font_size = fs;
                            Node card = detail::tooltip_card(th, s, keys, room, meas);
                            const Vec2 natural = layout::measure(card, layout::Constraints{room.x, room.y}, meas);
                            layout::arrange(card, overlay::resolve(Placement::below_start, Rect{40.3f, 20.6f, 60, 24}, natural, room, 6.0f), meas);
                            DrawList dl;
                            render::PaintOptions po{};
                            po.dpi_scale = dpi; po.measurer = &meas; po.glyphs = &glyphs;
                            render::paint(card, dl, po);
                            const Rect f = card.frame().scale(dpi);
                            ++cards;
                            for (const Instance& i : dl.instances())
                                if (i.kind == static_cast<std::uint32_t>(ShapeKind::glyph) && out.empty() &&
                                    (i.rect.x < f.left() - 1 || i.rect.y < f.top() - 1 || i.rect.x + i.rect.z > f.right() + 1 || i.rect.y + i.rect.w > f.bottom() + 1))
                                    out = "font " + std::to_string(fs) + " dpi " + std::to_string(dpi) + " keys '" + keys + "': " + s.substr(0, 60);
                        }
        check(out.empty(), std::to_string(cards) + " tooltips: every glyph drawn inside its card" + (out.empty() ? "" : " -- not: " + out));

        // ... and no wider than they need, whichever face the theme gives them
        // (two faces of known widths: the machine may have only one)
        struct TwoFaces final : layout::TextMeasurer {
            float advance(std::string_view s, const TextStyle& st) const override {
                return static_cast<float>(s.size()) * (st.family == FontFamily::mono ? 8.0f : 5.0f);
            }
            Vec2 measure(std::string_view s, const TextStyle& st, float max_width) const override {
                const float w = advance(s, st);
                return {num::min(w, max_width), w > max_width ? 40.0f : 20.0f};
            }
            float ascent(const TextStyle&) const override { return 10.0f; }
        };
        const TwoFaces two;
        const std::string said = "a copy of this scheme, as your own";
        for (const FontFamily face : {FontFamily::ui, FontFamily::mono}) {
            Theme th{};
            th.font_family = face;
            const Vec2 room{1600, 1000};
            Node card = detail::tooltip_card(th, said, "", room, two);
            cascade_static(card, th, room);
            TextStyle ts{};
            ts.family = face;
            const float spare = layout::measure(card, layout::Constraints{room.x, room.y}, two).x - 2.0f * th.spaced(9) - two.advance(said, ts);
            check(spare >= 0.0f && spare < 4.0f, std::string{"a tooltip's card is as wide as its words in the theme's face ("} +
                  (face == FontFamily::ui ? "ui" : "mono") + "): " + std::to_string(spare) + " px to spare");
        }

        // what was wrong underneath: a box narrower than its room by its own max_width
        using namespace dsl;
        const auto capped = (h(text_owned(endless.substr(0, 200)) | font(14.0f) | wrap_text | shrink() | min_size(0, 0)) | max_size(300.0f, 1e4f)).build();
        const auto fixed = (h(text_owned(endless.substr(0, 200)) | font(14.0f) | wrap_text | shrink() | min_size(0, 0)) | width(300.0f)).build();
        const layout::Constraints c{1600, 1000};
        check(layout::measure(capped, c, meas).y == layout::measure(fixed, c, meas).y, "a box with a max_width is as tall as its text is at that width");
    }

    std::printf("\n%s  %d checks, %d failures\n",
                failures == 0 ? "PASS" : "FAIL", checks, failures);
    return failures == 0 ? 0 : 1;
}
