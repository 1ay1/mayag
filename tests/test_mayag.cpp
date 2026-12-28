// tests/test_mayag.cpp — mayag's test suite
//
// Three layers, matching the three ways this framework can be wrong:
//
//   1. NUMERIC   — colour conversions, SDFs, and math kernels, checked against
//                  known-good values. Most of these are already `static_assert`
//                  in the headers; these are the ones needing runtime tolerance.
//   2. LAYOUT    — flexbox arithmetic against hand-computed expected rects.
//   3. PIXEL     — render a scene and assert on actual sampled pixels. This is
//                  the layer that catches "compiles, lays out, draws nothing".

#include <mayag/mayag.hpp>
#include <mayag/widget/badge.hpp>
#include <mayag/widget/button.hpp>
#include <mayag/widget/card.hpp>
#include <mayag/widget/kbd.hpp>
#include <mayag/widget/progress.hpp>
#include <mayag/backend/tiled.hpp>
#include <mayag/layout/audit.hpp>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace mayag;
using namespace mayag::dsl;

namespace {

int failures = 0;
int checks   = 0;

void check(bool cond, const std::string& what) {
    ++checks;
    if (!cond) {
        ++failures;
        std::printf("  FAIL  %s\n", what.c_str());
    }
}

void near(float got, float want, float eps, const std::string& what) {
    ++checks;
    if (num::abs(got - want) > eps) {
        ++failures;
        std::printf("  FAIL  %s: got %.4f want %.4f (eps %.4f)\n",
                    what.c_str(), static_cast<double>(got), static_cast<double>(want), static_cast<double>(eps));
    }
}

void section(const char* name) { std::printf("\n%s\n", name); }

// A deterministic, dependency-free FontStack for tests that need to put ink on
// the canvas without relying on whatever fonts the CI box happens to have.
// It holds the synthesized last-resort face — the same one `default_stack()`
// falls back to — so these tests exercise the real engine, not a stub.
[[nodiscard]] std::shared_ptr<typo::FontStack> last_resort_stack() {
    auto s = std::make_shared<typo::FontStack>();
    s->add(typo::lastresort::face());
    return s;
}

// ── pixel helpers ───────────────────────────────────────────────────────

struct Image {
    std::vector<std::uint8_t> px;
    int w = 0, h = 0;

    [[nodiscard]] Color<Srgb> at(int x, int y) const {
        const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 4;
        return rgb8(px[i], px[i + 1], px[i + 2], px[i + 3]);
    }
};

template <typename Ui>
Image render(const Ui& ui, Vec2 size, const RenderOptions& o = {}) {
    Image img;
    img.px = render_to_pixels(ui, size, o);
    img.w  = static_cast<int>(size.x * o.dpi_scale);
    img.h  = static_cast<int>(size.y * o.dpi_scale);
    return img;
}

/// Perceptual distance — the right metric for "is this the colour I asked for".
float delta(Color<Srgb> a, Color<Srgb> b) {
    const auto x = a.to<Oklab>(), y = b.to<Oklab>();
    return Vec2{x.c0 - y.c0, x.c1 - y.c1}.length() + num::abs(x.c2 - y.c2);
}

void same_color(Color<Srgb> got, Color<Srgb> want, const std::string& what) {
    ++checks;
    const float d = delta(got, want);
    if (d > 0.05f) {
        ++failures;
        std::printf("  FAIL  %s: got (%.3f %.3f %.3f) want (%.3f %.3f %.3f) dE=%.3f\n",
                    what.c_str(), double(got.c0), double(got.c1), double(got.c2),
                    double(want.c0), double(want.c1), double(want.c2), double(d));
    }
}

// ════════════════════════════════════════════════════════════════════════

void test_color() {
    section("color");

    // Round-trips through every space.
    constexpr auto c = rgb<0xE5484D>;
    same_color(c.to<Linear>().to<Srgb>(), c, "srgb -> linear -> srgb");
    same_color(c.to<Oklab>().to<Srgb>(),  c, "srgb -> oklab -> srgb");
    same_color(c.to<Oklch>().to<Srgb>(),  c, "srgb -> oklch -> srgb");

    // The transfer function must have the linear toe, not a naive 2.2 gamma.
    near(gray(0.5f).to<Linear>().c0, 0.2140f, 1e-3f, "sRGB 0.5 -> linear");
    near(gray(0.5f).to<Linear>().c0, num::pow(0.5f, 2.2f), 0.02f, "close to gamma 2.2");
    check(num::abs(gray(0.5f).to<Linear>().c0 - num::pow(0.5f, 2.2f)) > 1e-4f,
          "but NOT identical to gamma 2.2 (real sRGB curve in use)");

    // Perceptual mixing must beat naive linear mixing on chroma preservation.
    const auto naive  = mix(colors::red, colors::blue, 0.5f);
    const auto smart  = mix_perceptual(colors::red, colors::blue, 0.5f);
    check(smart.to<Oklch>().c1 > naive.to<Oklch>().c1,
          "oklch mix keeps more chroma than srgb mix");

    // Hue-shortest-path: red(29 deg) -> magenta(~350 deg) must not cross green.
    const auto a = Color<Oklch>{0.6f, 0.15f,  10.0f};
    const auto b = Color<Oklch>{0.6f, 0.15f, 350.0f};
    const auto m = mix(a, b, 0.5f);
    check(m.c2 > 340.0f || m.c2 < 20.0f, "hue interpolation takes the short way");

    // Contrast solving.
    for (std::uint32_t hue = 0; hue < 360; hue += 30) {
        const auto accent = Color<Oklch>{0.65f, 0.16f, static_cast<float>(hue)}.to<Srgb>();
        const Theme th = make_theme(accent, Mode::dark);
        check(contrast_ratio(th.on_accent, th.accent) >= 4.5f,
              "generated theme meets AA at hue " + std::to_string(hue));
        check(contrast_ratio(th.text_primary, th.background) >= 4.5f,
              "generated body text meets AA at hue " + std::to_string(hue));
    }

    check(pack_rgba8(colors::white) == 0xFFFFFFFFu, "pack white");
    check(pack_rgba8(rgb<0xFF0000>) == 0xFF0000FFu, "pack red as ABGR");
}

void test_sdf() {
    section("sdf");

    near(sdf::box({}, {50, 50}), -50.0f, 1e-4f, "box centre distance");
    near(sdf::box({60, 0}, {50, 50}), 10.0f, 1e-4f, "box outside distance");
    near(sdf::circle({30, 40}, 50.0f), 0.0f, 1e-4f, "point on circle");

    // Zero radii must agree EXACTLY with the sharp box, else radius(0)
    // renders differently from no radius.
    for (float x : {0.0f, 10.0f, 49.9f, 50.1f, 80.0f}) {
        near(sdf::rounded_box({x, 12.0f}, {50, 50}, {}),
             sdf::box({x, 12.0f}, {50, 50}), 1e-4f,
             "rounded_box(r=0) == box at x=" + std::to_string(x));
    }

    // Fully rounded == circle.
    near(sdf::rounded_box({30, 0}, {50, 50}, {50, 50, 50, 50}),
         sdf::circle({30, 0}, 50.0f), 1e-4f, "max radius == circle");

    // The unit-gradient property: |grad| == 1 makes AA scale-correct.
    const float eps = 0.01f;
    for (Vec2 p : {Vec2{20, 5}, Vec2{55, 30}, Vec2{-40, -40}}) {
        const float dx = (sdf::rounded_box(p + Vec2{eps, 0}, {50, 40}, {8, 8, 8, 8}) -
                          sdf::rounded_box(p - Vec2{eps, 0}, {50, 40}, {8, 8, 8, 8})) / (2 * eps);
        const float dy = (sdf::rounded_box(p + Vec2{0, eps}, {50, 40}, {8, 8, 8, 8}) -
                          sdf::rounded_box(p - Vec2{0, eps}, {50, 40}, {8, 8, 8, 8})) / (2 * eps);
        near(Vec2{dx, dy}.length(), 1.0f, 0.05f, "sdf gradient is unit length");
    }

    near(sdf::segment({0, 5}, {-10, 0}, {10, 0}, 2.0f), 4.0f, 1e-4f, "capsule distance");
    near(sdf::coverage(0.0f), 0.5f, 1e-4f, "coverage at boundary");
    check(sdf::coverage(-5.0f) == 1.0f && sdf::coverage(5.0f) == 0.0f, "coverage saturates");
}

void test_layout() {
    section("layout");

    const auto& tm = layout::default_measurer();

    // Row: 50 + gap10 + spacer + gap10 + 30, in 400 with pad 8.
    {
        auto ui = h(box() | size(50, 20), spacer(), box() | size(30, 20)) | gap(10) | pad(8);
        Node n = ui.build();
        layout::layout_tree(n, {400, 100}, tm);
        near(n.children()[0].frame().left(), 8.0f, 0.01f, "first child at padding");
        near(n.children()[2].frame().right(), 392.0f, 0.01f, "last child at right padding");
        near(n.children()[1].frame().width(), 284.0f, 0.01f, "spacer absorbs remainder");
    }

    // justify: space_between on three fixed items.
    {
        auto ui = h(box() | size(40, 10), box() | size(40, 10), box() | size(40, 10))
                | justify(Justify::space_between) | width(400);
        Node n = ui.build();
        layout::layout_tree(n, {400, 50}, tm);
        near(n.children()[0].frame().left(), 0.0f, 0.01f, "space_between first at 0");
        near(n.children()[1].frame().left(), 180.0f, 0.01f, "space_between middle centred");
        near(n.children()[2].frame().right(), 400.0f, 0.01f, "space_between last at end");
    }

    // grow shares proportionally: 1 : 3 over 400.
    {
        auto ui = h(box() | grow(1.0f), box() | grow(3.0f)) | width(400);
        Node n = ui.build();
        layout::layout_tree(n, {400, 50}, tm);
        near(n.children()[0].frame().width(), 100.0f, 0.01f, "grow 1 of 4");
        near(n.children()[1].frame().width(), 300.0f, 0.01f, "grow 3 of 4");
    }

    // align: center on the cross axis.
    {
        auto ui = h(box() | size(20, 20)) | align(Align::center) | size(200, 100);
        Node n = ui.build();
        layout::layout_tree(n, {200, 100}, tm);
        near(n.children()[0].frame().top(), 40.0f, 0.01f, "cross-axis centred");
    }

    // stretch fills the cross axis.
    {
        auto ui = v(box() | height(20)) | align(Align::stretch) | size(200, 100);
        Node n = ui.build();
        layout::layout_tree(n, {200, 100}, tm);
        near(n.children()[0].frame().width(), 200.0f, 0.01f, "stretch fills cross axis");
    }

    // Percentage lengths resolve against the parent.
    {
        auto ui = v(box() | width(pct(50)) | height(10)) | size(300, 100);
        Node n = ui.build();
        layout::layout_tree(n, {300, 100}, tm);
        near(n.children()[0].frame().width(), 150.0f, 0.01f, "pct(50) of 300");
    }

    // min/max clamping wins over grow.
    {
        auto ui = h(box() | grow() | max_size(60, 20), box() | grow()) | width(400);
        Node n = ui.build();
        layout::layout_tree(n, {400, 50}, tm);
        near(n.children()[0].frame().width(), 60.0f, 0.01f, "max_size clamps a grown child");
    }

    // Absolutely positioned children leave the flow entirely.
    {
        auto ui = h(box() | size(50, 20),
                    box() | size(10, 10) | absolute(5, 5)) | width(400);
        Node n = ui.build();
        layout::layout_tree(n, {400, 100}, tm);
        near(n.children()[1].frame().left(), 5.0f, 0.01f, "absolute child at its offset");
        near(n.children()[0].frame().left(), 0.0f, 0.01f, "flow sibling unaffected");
    }

    // REGRESSION: cross-axis default must be `stretch`, not `start`.
    // With `start`, an auto-sized child inside a column collapses to zero
    // width and the panel renders as an invisible sliver. This was a real
    // bug, found by sampling pixels and getting the background colour back
    // where a surface colour was expected.
    {
        auto ui = v(box() | grow() | bg(colors::white)) | size(200, 100);
        Node n = ui.build();
        layout::layout_tree(n, {200, 100}, tm);
        near(n.children()[0].frame().width(), 200.0f, 0.01f,
             "auto child stretches across the cross axis by default");
        near(n.children()[0].frame().height(), 100.0f, 0.01f,
             "grow fills the main axis");
    }

    // `pill` must clamp to the box rather than invert the SDF.
    {
        auto ui = box() | size(120, 30) | pill | bg(colors::red);
        Node n = ui.build();
        layout::layout_tree(n, {200, 60}, tm);
        near(n.style().corners.clamp_to(n.frame().size).tl, 15.0f, 0.01f,
             "pill radius clamps to half the short side");
    }

    // Baseline alignment: a big and a small text on one row share a text
    // baseline. With the monospace metric ascent = size*0.8, so a 32px and a
    // 14px text put the small one DOWN by (32-14)*0.8 = 14.4px, and their
    // baselines (top + ascent) coincide.
    {
        auto ui = h(text<"9"> | font(32), text<"kg"> | font(14)) | baseline;
        Node n = ui.build();
        layout::layout_tree(n, {200, 60}, tm);
        const Node& big   = n.children()[0];
        const Node& small = n.children()[1];
        const float big_base   = big.frame().top()   + tm.ascent(big.style().text);
        const float small_base = small.frame().top() + tm.ascent(small.style().text);
        near(small_base, big_base, 0.5f, "baseline row aligns text baselines");
        check(small.frame().top() > big.frame().top() + 1.0f,
              "smaller text is pushed down so its baseline meets the larger");
    }

    // Flex wrap: five 100px boxes in a 250px row break onto three lines
    // (2 + 2 + 1), each line stacked below the last by height + gap.
    {
        auto ui = h(box() | size(100, 20), box() | size(100, 20), box() | size(100, 20),
                    box() | size(100, 20), box() | size(100, 20))
                | width(250) | wrap | gap(10);
        Node n = ui.build();
        layout::layout_tree(n, {250, 200}, tm);
        const auto& k = n.children();
        near(k[0].frame().top(), 0.0f,  0.01f, "wrap line 1 at y=0");
        near(k[1].frame().top(), 0.0f,  0.01f, "wrap keeps two per line");
        near(k[2].frame().top(), 30.0f, 0.01f, "wrap line 2 stacks below (h+gap)");
        near(k[4].frame().top(), 60.0f, 0.01f, "wrap line 3 stacks below line 2");
        near(k[0].frame().left(), 0.0f,   0.01f, "wrap line restarts at the left");
        near(k[2].frame().left(), 0.0f,   0.01f, "second line also starts at left");
    }

    // A wrapping container MEASURES as its lines, so its frame contains
    // every child. It used to measure as one line: line two was laid out
    // below the parent's frame, where the hit test never looks, so every
    // control past the first line was dead to the pointer.
    {
        auto ui = v(h(box() | size(100, 20), box() | size(100, 20), box() | size(100, 20))
                    | wrap | gap(10))
                | width(250);
        Node n = ui.build();
        layout::layout_tree(n, {250, 400}, tm);
        const Node& row = n.children()[0];
        near(row.frame().height(), 50.0f, 0.01f, "a wrapped row is as tall as its two lines");
        check(row.frame().contains(row.children()[2].frame().center()),
              "so the wrapped child lies inside its parent (hit-testable)");
    }

    // Items stretch to their LINE's cross size, not the container's (CSS
    // align-content: flex-start). Stretching every card in a wrapped grid to
    // the grid's full height pushed line two off the end.
    {
        auto ui = h(box() | width(100), box() | width(100) | height(40), box() | width(100) | height(20))
                | width(250) | height(300) | wrap | gap(10);
        Node n = ui.build();
        layout::layout_tree(n, {250, 300}, tm);
        const auto& k = n.children();
        near(k[0].frame().height(), 40.0f, 0.01f, "an auto-height item stretches to its line, not the container");
        near(k[2].frame().top(), 50.0f, 0.01f, "so line two starts right after line one");
    }

    // Rich inline text: paragraph() flows styled fragments across wrapping
    // baseline-aligned lines, each fragment keeping its own style.
    {
        auto p = paragraph(text<"aaa ">, text<"bbb "> | bold,
                           text<"ccc "> | font(24), text<"ddd eee fff">)
               | width(120);
        Node n = p.build();
        layout::layout_tree(n, {120, 120}, tm);
        int rows = 0; float prev = -1.0f;
        for (const auto& c : n.children())
            if (c.frame().top() != prev) { ++rows; prev = c.frame().top(); }
        check(rows >= 2, "paragraph wraps its fragments onto multiple lines");
        check(n.children().size() == 4, "paragraph keeps every styled fragment");
    }

    // v_list: a runtime-sized column of children (the dynamic-list case). It
    // must place a std::vector<Node> the same way v(...) places fixed children.
    {
        std::vector<Node> rows;
        for (int i = 0; i < 3; ++i)
            rows.push_back((box() | size(100, 20)).build());
        auto ui = v_list(std::move(rows), 10.0f) | width(120);
        Node n = ui.build();
        layout::layout_tree(n, {120, 200}, tm);
        check(n.children().size() == 3, "v_list holds every runtime child");
        near(n.children()[0].frame().top(), 0.0f,  0.01f, "v_list first child at top");
        near(n.children()[1].frame().top(), 30.0f, 0.01f, "v_list stacks by height + gap");
        near(n.children()[2].frame().top(), 60.0f, 0.01f, "v_list third child stacked");
    }
}

void test_draw_list() {
    section("draw list");

    DrawList dl;
    dl.fill_rect({0, 0, 10, 10}, colors::red);
    dl.fill_rect({10, 0, 10, 10}, colors::blue);
    check(dl.batches().size() == 1, "same state merges into one batch");
    check(dl.size() == 2, "two instances");

    dl.push_clip({0, 0, 5, 5});
    dl.fill_rect({0, 0, 2, 2}, colors::green);
    check(dl.batches().size() == 2, "clip change opens a new batch");
    dl.pop_clip();

    // Many rects at once are the instances, batches and covers of each alone.
    {
        std::vector<DrawList::RectFill> bars;
        for (int i = 0; i < 300; ++i)
            bars.push_back({Rect{0.1f * static_cast<float>(i % 40), 1.7f * static_cast<float>(i), 1.0f + 0.3f * static_cast<float>(i % 7), 1.4f},
                            rgb8(static_cast<std::uint8_t>(i), static_cast<std::uint8_t>(i * 7), static_cast<std::uint8_t>(255 - i)).fade(i % 3 ? 0.22f : 0.95f)});
        const Vec2 at{3.3f, 5.1f}, k{1.0f, 0.98f};
        DrawList one, many;
        for (DrawList* d : {&one, &many}) {
            d->fill_rect({0, 0, 400, 400}, colors::black);
            d->set_text_backdrop(colors::black);
            d->push_clip({0, 0, 60, 300});
        }
        for (const auto& [r, c] : bars) one.fill_rect(Rect{at.x + r.left() * k.x, at.y + r.top() * k.y, r.width() * k.x, r.height() * k.y}, c);
        many.fill_rects(bars, at, k);
        many.fill_rects({}, at, k);
        const auto a = one.text_backdrop(), b = many.text_backdrop();
        check(one.size() == many.size() && std::memcmp(one.instances().data(), many.instances().data(), one.size() * sizeof(Instance)) == 0,
              "fill_rects: the instances of fill_rect for each");
        check(one.batches().size() == many.batches().size() && one.batches().back().count == many.batches().back().count,
              "fill_rects: the same batches");
        check(a.cover_count == b.cover_count && a.bound == b.bound, "fill_rects: the same covers");

        // the byte table gives to<Linear>()'s very values, and so does a colour off it
        bool exact = true;
        const auto same = [&](Color<Srgb> c) {
            DrawList d;
            d.fill_rect({0, 0, 1, 1}, c);
            const auto l = c.to<Linear>();
            const Vec4 want{l.c0 * l.a, l.c1 * l.a, l.c2 * l.a, l.a};
            exact = exact && std::memcmp(&d.instances()[0].color, &want, sizeof want) == 0;
        };
        for (int n = 0; n < 256; ++n) same(rgb8(static_cast<std::uint8_t>(n), static_cast<std::uint8_t>(255 - n), 128, 200));
        for (const float v : {-0.2f, 0.00123f, 0.5f, 0.99999f, 1.0f, 1.3f}) same({v, 1.0f - v, v * 0.7f, 0.6f});
        check(exact, "colours convert to exactly to<Linear>()'s values");
    }

    // Nested clips intersect rather than replace.
    DrawList d2;
    d2.push_clip({0, 0, 100, 100});
    d2.push_clip({50, 50, 100, 100});
    check(d2.clip() == Rect(50, 50, 50, 50), "nested clips intersect");
    d2.pop_clip();
    check(d2.clip() == Rect(0, 0, 100, 100), "pop restores the outer clip");

    // Colours must reach the GPU premultiplied and linear.
    DrawList d3;
    d3.fill_rect({0, 0, 10, 10}, colors::white.fade(0.5f));
    const auto& inst = d3.instances()[0];
    near(inst.color.w, 0.5f, 1e-3f, "alpha preserved");
    near(inst.color.x, 0.5f, 1e-3f, "rgb premultiplied by alpha");
}

void test_pixels() {
    section("pixels");

    // A solid red square on black: centre must be red, corner must be black.
    {
        auto ui = v(box() | size(50, 50) | bg(colors::red)) | pad(25);
        RenderOptions o; o.background = colors::black;
        const Image img = render(ui, {100, 100}, o);
        same_color(img.at(50, 50), colors::red, "fill centre is the fill colour");
        same_color(img.at(2, 2), colors::black, "outside the shape is background");
    }

    // Rounded corners must actually cut the corner.
    {
        auto ui = v(box() | size(80, 80) | bg(colors::white) | radius(20)) | pad(10);
        RenderOptions o; o.background = colors::black;
        const Image img = render(ui, {100, 100}, o);
        same_color(img.at(50, 50), colors::white, "rounded box centre filled");
        same_color(img.at(12, 12), colors::black, "rounded box corner cut away");
        same_color(img.at(50, 12), colors::white, "mid-edge still filled");
    }

    // Antialiasing: a CURVED edge must produce intermediate coverage.
    // Note the row matters: at the circle's vertical midline the edge is
    // vertical and lands exactly on an integer pixel boundary, where a hard
    // 0->1 transition is the CORRECT answer. Sampling there tests nothing,
    // so scan the whole disc and count genuinely partial pixels.
    {
        auto ui = v(box() | size(60, 60) | bg(colors::white) | radius(30)) | pad(20);
        RenderOptions o; o.background = colors::black;
        const Image img = render(ui, {100, 100}, o);
        int intermediates = 0;
        for (int y = 0; y < 100; ++y) {
            for (int x = 0; x < 100; ++x) {
                const float lum = luminance(img.at(x, y));
                if (lum > 0.02f && lum < 0.98f) ++intermediates;
            }
        }
        // A 60px-diameter circle has ~190px of circumference; most of it is
        // partially covered.
        check(intermediates >= 50, "circle edge is antialiased (found " +
                                   std::to_string(intermediates) + " partial pixels)");

        // And the AA must be a smooth ramp, not dithering: along a diagonal
        // the coverage should increase monotonically into the shape.
        const float a = luminance(img.at(28, 28));
        const float b = luminance(img.at(30, 30));
        const float c = luminance(img.at(32, 32));
        check(a <= b + 0.01f && b <= c + 0.01f, "AA ramp is monotonic into the shape");
    }

    // Edge coverage is the EXACT area of the pixel under the shape, not a ramp of
    // its distance: scan every pixel of a rounded box and a disc against a 16x16
    // supersample of the ideal shape (the ramp this replaced was off by 0.09 at
    // fractional positions and up to 0.125 on diagonals).
    {
        const auto exact_error = [&](const char* what, double r, double side, double inset) {
            auto ui = v(box() | size(static_cast<float>(side), static_cast<float>(side)) | bg(colors::white) | radius(static_cast<float>(r))) | pad(static_cast<float>(inset));
            RenderOptions o; o.background = colors::black;
            const Image img = render(ui, {100, 100}, o);
            const double x0 = inset, x1 = inset + side;
            double sum = 0, worst = 0;
            for (int y = 0; y < 100; ++y)
                for (int x = 0; x < 100; ++x) {
                    int hit = 0;
                    for (int sy = 0; sy < 16; ++sy)
                        for (int sx = 0; sx < 16; ++sx) {
                            const double px = x + (sx + 0.5) / 16, py = y + (sy + 0.5) / 16;
                            if (px < x0 || px > x1 || py < x0 || py > x1) continue;
                            const double cx = px < x0 + r ? x0 + r : px > x1 - r ? x1 - r : px;
                            const double cy = py < x0 + r ? x0 + r : py > x1 - r ? x1 - r : py;
                            hit += std::hypot(px - cx, py - cy) <= r ? 1 : 0;
                        }
                    const double e = std::fabs(static_cast<double>(luminance(img.at(x, y))) - hit / 256.0);
                    sum += e; worst = std::max(worst, e);
                }
            std::printf("    %s: mean error %.4f, worst %.4f (coverage 0..1)\n", what, sum / 10000.0, worst);
            check(sum / 10000.0 < 0.0015 && worst < 0.03, std::string(what) + ": edge coverage is the exact area");
        };
        exact_error("rounded box r=20", 20, 80, 10);
        exact_error("disc r=30", 30, 60, 20);
        exact_error("small corner r=3", 3, 50, 10);
    }

    // A border must paint on the edge and NOT in the middle.
    {
        auto ui = v(box() | size(60, 60) | border(4, colors::white)) | pad(20);
        RenderOptions o; o.background = colors::black;
        const Image img = render(ui, {100, 100}, o);
        same_color(img.at(50, 50), colors::black, "border does not fill the interior");
        check(luminance(img.at(21, 50)) > 0.5f, "border paints on the left edge");
        check(luminance(img.at(78, 50)) > 0.5f, "border paints on the right edge");
    }

    // Gradients must vary along their axis.
    {
        auto ui = v(box() | size(80, 80)
                          | linear_gradient(colors::black, colors::white, {0, 0}, {1, 0}))
                | pad(10);
        RenderOptions o; o.background = colors::slate;
        const Image img = render(ui, {100, 100}, o);
        const float left  = luminance(img.at(15, 50));
        const float right = luminance(img.at(85, 50));
        check(right > left + 0.3f, "horizontal gradient ramps left to right");
    }

    // The dither of a faint gradient: every one of 64 levels once in 8x8, even about zero, and none unless asked for.
    {
        float sum = 0.0f, light = 0.0f;
        std::uint64_t levels = 0;
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) {
                const kernel::vec2 at{static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f};
                const float d = kernel::dither_at(at);
                sum += d;
                levels |= std::uint64_t{1} << static_cast<int>((d + 0.5f) * 64.0f);
                light += kernel::dithered({0.01f, 0.01f, 0.01f, 0.01f}, 0.004f, at).x;
            }
        check(levels == ~std::uint64_t{0} && std::abs(sum) < 1e-4f, "dither: 64 levels, even about zero");
        check(std::abs(light / 64.0f - 0.01f) < 1e-6f, "dither: the light is as much as it was");
        check(kernel::dithered({0.1f, 0.2f, 0.3f, 0.4f}, 0.0f, {3.5f, 2.5f}).x == 0.1f && Fill{}.dither == 0.0f, "dither: only where asked for");
    }

    // Multi-stop radial gradient: bright centre, dark rim. The centre pixel
    // must be brighter than the corners, and a mid-radius stop must land
    // between the two — proving the 3-stop radial builder wires end to end.
    {
        auto ui = box() | size(80, 80)
                        | radial_gradient<GradientStop{0.0f, rgb<0xFFFFFF>},
                                          GradientStop{0.5f, rgb<0x808080>},
                                          GradientStop{1.0f, rgb<0x000000>}>();
        RenderOptions o; o.background = colors::black;
        const Image img = render(ui, {80, 80}, o);
        const float centre = luminance(img.at(40, 40));
        const float corner = luminance(img.at(4, 4));
        check(centre > corner + 0.3f, "radial gradient is bright at centre, dark at rim");
    }

    // Multi-stop conic (angular) sweep: verify the builder produces a correct
    // angular Fill with all stops (the renderer's angular shading is covered
    // elsewhere; here we pin the DSL builder that feeds it).
    {
        Style cs;
        (conic_gradient<GradientStop{0.0f, rgb<0xFF0000>},
                        GradientStop{0.5f, rgb<0x00FF00>},
                        GradientStop{1.0f, rgb<0xFF0000>}>()).apply(cs);
        check(cs.fill.kind == FillKind::angular_gradient, "conic_gradient sets angular kind");
        check(cs.fill.stop_count == 3, "conic_gradient keeps all three stops");
        check(cs.fill.stops[1].color == rgb<0x00FF00>, "conic middle stop is the given colour");

        // The 2-colour convenience form too.
        Style cs2;
        conic_gradient(rgb<0xFFFFFF>, rgb<0x000000>).apply(cs2);
        check(cs2.fill.kind == FillKind::angular_gradient && cs2.fill.stop_count == 2,
              "2-colour conic_gradient builds a 2-stop angular fill");
    }

    // REGRESSION: gradients must interpolate in Ok**LCH** (polar), not Oklab
    // (Cartesian) and not linear RGB. Both of the wrong choices desaturate
    // through the middle of a hue sweep; only the polar path holds chroma.
    //
    // This was a real bug twice over: first the `srgb_interpolation` flag was
    // ignored entirely, then the fix used Cartesian Oklab and came out LESS
    // vivid than plain linear RGB.
    {
        constexpr auto from = rgb<0x0090FF>;   // blue
        constexpr auto to   = rgb<0xF76B15>;   // orange (near-opposite hue)

        auto perceptual = box() | size(100, 20)
                                | linear_gradient(from, to, {0, 0}, {1, 0});
        auto naive      = box() | size(100, 20)
                                | linear_gradient(from, to, {0, 0}, {1, 0})
                                | srgb_interpolation;

        RenderOptions o; o.background = colors::black;
        const Image a = render(perceptual, {100, 20}, o);
        const Image b = render(naive,      {100, 20}, o);

        // The midpoint is where the difference is largest.
        const float chroma_perceptual = a.at(50, 10).to<Oklch>().c1;
        const float chroma_naive      = b.at(50, 10).to<Oklch>().c1;
        check(chroma_perceptual > chroma_naive + 0.05f,
              "oklch gradient keeps more chroma at the midpoint than srgb");

        // Chroma must stay roughly FLAT across a same-chroma sweep, rather
        // than sagging in the middle.
        float lo = 1.0f, hi = 0.0f;
        for (int x = 5; x < 95; ++x) {
            const float c = a.at(x, 10).to<Oklch>().c1;
            lo = num::min(lo, c);
            hi = num::max(hi, c);
        }
        check(hi - lo < 0.03f,
              "oklch ramp holds chroma flat end to end (spread " +
              std::to_string(hi - lo) + ")");

        // And the rasteriser must agree with the reference in color.hpp.
        same_color(a.at(50, 10), mix_perceptual(from, to, 0.5f),
                   "rasterised gradient midpoint == mix_perceptual()");

        // The srgb_interpolation flag must actually do something.
        check(delta(a.at(50, 10), b.at(50, 10)) > 0.05f,
              "srgb_interpolation changes the rendered result");
    }

    // Opacity composites IN LINEAR LIGHT. 50% black over white must land at
    // linear 0.5 — which encodes to sRGB ~0.735 (188/255), NOT sRGB 0.5.
    // Getting 128 here would mean the blend happened in gamma space.
    {
        auto ui = z(box() | size(100, 100) | bg(colors::white),
                    box() | size(100, 100) | bg(colors::black) | opacity(0.5f))
                | size(100, 100);
        RenderOptions o; o.background = colors::white;
        const Image img = render(ui, {100, 100}, o);
        near(luminance(img.at(50, 50)), 0.5f, 0.02f,
             "50% black over white is linear 0.5");
        near(img.at(50, 50).c0, 0.735f, 0.02f,
             "...which encodes to sRGB 0.735, proving linear-space blending");
    }

    // Clipping must actually cut children.
    {
        auto ui = v(box() | size(200, 200) | bg(colors::red))
                | size(50, 50) | clip | bg(colors::black);
        RenderOptions o; o.background = colors::blue;
        const Image img = render(ui, {100, 100}, o);
        same_color(img.at(25, 25), colors::red, "inside the clip the child paints");
        same_color(img.at(75, 75), colors::blue, "outside the clip it does not");
    }

    // Text must put ink on the canvas.
    {
        auto ui = v(text<"HELLO MAYAG"> | font(24) | fg(colors::white)) | pad(10);
        RenderOptions o;
        o.background = colors::black;
        o.fonts = last_resort_stack();
        const Image img = render(ui, {240, 60}, o);
        int lit = 0;
        for (int y = 0; y < img.h; ++y)
            for (int x = 0; x < img.w; ++x)
                if (luminance(img.at(x, y)) > 0.4f) ++lit;
        check(lit > 100, "text renders visible glyph pixels (" + std::to_string(lit) + ")");
    }

    // Shadows must darken outside the box without touching the far corner.
    {
        auto ui = v(box() | size(40, 40) | bg(colors::white) | shadow(12.0f, colors::black, {0, 0}))
                | pad(30);
        RenderOptions o; o.background = colors::white;
        const Image img = render(ui, {100, 100}, o);
        check(luminance(img.at(26, 50)) < 0.95f, "shadow darkens just outside the box");
        check(luminance(img.at(2, 2)) > 0.95f, "shadow has fallen off by the far corner");
    }

    // Backdrop blur (frosted glass) must soften a hard edge behind it. A red
    // bar meets a blue bar at x=60; a frosted panel over the seam turns the
    // hard step into a red→purple→blue gradient, so the pixel AT the seam
    // carries both red and blue.
    {
        auto ui = z(h(box() | size(60, 120) | bg(rgb<0xFF3020>),
                      box() | size(60, 120) | bg(rgb<0x2040FF>)),
                    box() | size(120, 120) | backdrop_blur(10.0f, 1.0f))
                  | width(120) | height(120);
        RenderOptions o; o.background = colors::black;
        const Image img = render(ui, {120, 120}, o);
        const Color<Srgb> mid = img.at(60, 60);
        check(mid.c0 > 0.15f && mid.c2 > 0.15f,
              "backdrop blur blends the seam (mid pixel is purple, not a hard edge)");
        // Far from the seam, inside the panel, the colour is still mostly its
        // side's hue — the blur is local, not a full-panel average.
        const Color<Srgb> left = img.at(10, 60);
        check(left.c0 > left.c2, "the blur is local: the left edge stays red-dominant");
    }
}

void test_determinism() {
    section("determinism");

    auto ui = card(themes::midnight,
                   text<"Title"> | font(16) | bold | fg(colors::white),
                   text<"Body">  | font(12) | fg(colors::slate));

    RenderOptions o;
    o.fonts = last_resort_stack();
    const auto a = render_to_pixels(ui, {200, 100}, o);
    const auto b = render_to_pixels(ui, {200, 100}, o);
    check(a == b, "rendering is deterministic across runs");

    // DPI scaling must produce proportional output, not a resample.
    RenderOptions o2 = o;
    o2.dpi_scale = 2.0f;
    const auto hi = render_to_pixels(ui, {200, 100}, o2);
    check(hi.size() == a.size() * 4, "2x dpi yields 4x the pixels");
}

void test_png() {
    section("png");

    // A 2x2 known image must survive the encoder intact.
    const std::vector<std::uint8_t> px{
        255, 0, 0, 255,   0, 255, 0, 255,
        0, 0, 255, 255,   255, 255, 255, 255,
    };
    const auto bytes = imageio::encode_png(px, 2, 2);
    check(bytes.size() > 40, "png has content");
    check(bytes[0] == 0x89 && bytes[1] == 'P' && bytes[2] == 'N' && bytes[3] == 'G',
          "png signature");
    // IHDR immediately follows the 8-byte signature + 4-byte length.
    check(bytes[12] == 'I' && bytes[13] == 'H' && bytes[14] == 'D' && bytes[15] == 'R',
          "IHDR chunk present");
    const std::string tail(reinterpret_cast<const char*>(bytes.data() + bytes.size() - 8), 4);
    check(tail == "IEND", "IEND chunk terminates the file");
}

void test_batching() {
    section("batching");

    // The headline claim: a whole UI collapses into a handful of draws.
    constexpr Theme t = themes::midnight;
    auto ui = v(card(t, text<"A"> | fg(t.text_primary), text<"B"> | fg(t.text_primary)),
                card(t, text<"C"> | fg(t.text_primary), text<"D"> | fg(t.text_primary)),
                h(button<"OK">(t), button<"Cancel">(t, ButtonVariant::secondary)) | gap(8))
            | gap(12) | pad(16);

    Node n = ui.build();
    auto stack = last_resort_stack();
    typo::StackMeasurer measurer{*stack};
    typo::StackGlyphRenderer glyphs{*stack};
    layout::layout_tree(n, {400, 300}, measurer);

    DrawList dl;
    render::PaintOptions po;
    po.measurer = &measurer;
    po.glyphs = &glyphs;
    render::paint(n, dl, po);

    check(dl.size() > 20, "the scene produced real instances (" + std::to_string(dl.size()) + ")");
    check(dl.batches().size() <= 4,
          "whole UI batches into <= 4 draw calls (got " +
          std::to_string(dl.batches().size()) + ")");
}

/// The boxes a present tells the compositor (render::damage) hold every
/// pixel that differs between two frames: both drawn whole by the reference
/// rasteriser, compared outside the boxes. The lists are made as a window
/// makes them -- recordings replayed, storage traded with the frame before.
void test_present_damage() {
    section("present damage");
    std::uint32_t seed = 31337;
    std::uint64_t rec_ids = 0;   // each recording its own name, as a painter gives them
    const auto rnd = [&](int n) { seed = seed * 1664525u + 1013904223u; return static_cast<int>((seed >> 8) % static_cast<std::uint32_t>(n)); };
    const int W = 200, H = 140;
    const Color<Srgb> tints[] = {rgb<0xF38BA8>, rgb<0xA6E3A1>, rgb<0x89B4FA>, rgb<0xF9E2AF>, rgba<0xCBA6F780>};
    struct Item { int kind; float x, y, w, h; int tint; };
    const auto draw_item = [&](DrawList& dl, const Item& it, Vec2 o) {
        const Rect r{it.x + o.x, it.y + o.y, it.w, it.h};
        const Color<Srgb> c = tints[it.tint % 5];
        switch (it.kind) {
            case 0: dl.fill_rect(r, c); break;
            case 1: dl.fill_rect(r, c, Corners{4.0f}); break;
            case 2: dl.shadow(r, Shadow{.offset = {1.0f, 2.0f}, .blur = 6.0f, .spread = 1.0f, .color = rgba<0x00000080>}, Corners{3.0f}); break;
            case 3: dl.line(r.origin, Vec2{r.origin.x + it.w, r.origin.y + it.h}, 1.5f, c); break;
            case 4: dl.stroke_rect(r, 1.0f, c, Corners{2.0f}); break;
            case 5: dl.backdrop(Rect{r.origin.x, r.origin.y, it.w + 20.0f, it.h + 16.0f}, 4.0f, 1.0f, 1.0f, {}); break;   // frosted glass
            default: {   // a strip of bars, pushed at once: a group
                std::vector<DrawList::RectFill> bars;
                for (int i = 0; i < 70; ++i)
                    bars.push_back({Rect{static_cast<float>((i * 7 + it.tint) % 30), static_cast<float>((i * 2) % 60), 3.0f + static_cast<float>(i % 5), 2.0f}, tints[(it.tint + i) % 5]});
                dl.fill_rects(bars, r.origin);
            } break;
        }
    };
    const auto item = [&] { return Item{rnd(5), static_cast<float>(rnd(W)) - 10.0f, static_cast<float>(rnd(H)) - 10.0f, 4.0f + static_cast<float>(rnd(40)), 3.0f + static_cast<float>(rnd(20)), rnd(5)}; };
    // rows: recordings replayed, as a painter's memo gives them
    std::vector<DrawList::Recording> rows(6);
    const auto record = [&](DrawList::Recording& rec) {
        DrawList scratch;
        const int n = rnd(4) == 0 ? 64 + rnd(20) : 2 + rnd(6);   // some long enough to be a group of shapes
        for (int i = 0; i < n; ++i) {
            Item it = item();
            it.y = static_cast<float>(rnd(12));
            draw_item(scratch, it, Vec2{});
        }
        scratch.record_since(0, scratch.clip(), rec, ++rec_ids);
    };
    for (auto& r : rows) record(r);
    struct Part { bool replay; int row; Vec2 d; Item it; bool clip; Rect clip_rect; };
    const auto part = [&] {
        Part p{};
        p.replay = rnd(2) == 0;
        p.row = rnd(6);
        p.d = Vec2{static_cast<float>(rnd(60)), static_cast<float>(rnd(H))};
        p.it = item();
        if (rnd(10) == 0) p.it.kind = 5;
        else if (rnd(8) == 0) p.it.kind = 6;
        p.clip = rnd(6) == 0;
        p.clip_rect = Rect{static_cast<float>(rnd(100)), static_cast<float>(rnd(70)), 30.0f + static_cast<float>(rnd(100)), 20.0f + static_cast<float>(rnd(80))};
        return p;
    };
    std::vector<Part> scene;
    for (int i = 0; i < 30; ++i) scene.push_back(part());
    const auto draw = [&](DrawList& dl) {
        dl.clear();
        dl.fill_rect(Rect{0.0f, 0.0f, static_cast<float>(W), static_cast<float>(H)}, rgb<0x1E1E2E>);
        for (const Part& p : scene) {
            if (p.clip) dl.push_clip(p.clip_rect);
            if (p.replay) dl.replay(rows[static_cast<std::size_t>(p.row)], p.d);
            else draw_item(dl, p.it, Vec2{});
            if (p.clip) dl.pop_clip();
        }
    };
    DrawList dl, last;
    draw(last);
    bool held = true, same_none = true;
    int told = 0, small = 0, frames = 0;
    long outside_bad = 0;
    std::vector<DrawList::Range> changed;
    std::vector<render::DamageBox> boxes;
    for (int t = 0; t < 400 && held; ++t) {
        for (int edits = rnd(3); edits > 0 && !scene.empty(); --edits) {
            const auto at = static_cast<std::size_t>(rnd(static_cast<int>(scene.size())));
            switch (rnd(8)) {
                case 0: scene[at].it.tint += 1; break;                                      // in place: a colour
                case 1: scene[at].it.x += 3.0f; scene[at].d.y += 2.0f; break;               // in place: it moved
                case 2: scene.erase(scene.begin() + static_cast<std::ptrdiff_t>(at)); break;   // one went
                case 3: scene.insert(scene.begin() + static_cast<std::ptrdiff_t>(at), part()); break;   // one came
                case 4: record(rows[static_cast<std::size_t>(rnd(6))]); break;              // a row drawn afresh
                case 5: scene[at].clip = !scene[at].clip; break;                            // its clip
                case 6: if (rnd(4) == 0) for (Part& p : scene) p.d.y -= 2.0f; break;        // a scroll
                default: scene.push_back(part()); break;
            }
        }
        draw(dl);
        dl.diff(last, changed);
        const bool known = render::damage(dl, last, changed, W, H, boxes);
        backend::Framebuffer was{W, H}, now{W, H};
        was.clear(rgb<0x000000>);
        now.clear(rgb<0x000000>);
        backend::Software::render(last, was);
        backend::Software::render(dl, now);
        ++frames;
        if (known) {
            ++told;
            long area = 0;
            for (const auto& b : boxes) area += static_cast<long>(b.x1 - b.x0) * (b.y1 - b.y0);
            if (area * 4 < static_cast<long>(W) * H) ++small;
            bool any = false;
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    const Vec4 p = was.at(x, y), q = now.at(x, y);
                    if (p.x == q.x && p.y == q.y && p.z == q.z && p.w == q.w) continue;
                    any = true;
                    bool in = false;
                    for (const auto& b : boxes) in = in || (x >= b.x0 && x < b.x1 && y >= b.y0 && y < b.y1);
                    if (!in) ++outside_bad;
                }
            held = outside_bad == 0;
            if (boxes.empty() && any) same_none = false;
        }
        if (rnd(6) != 0) last.swap_commands(dl);   // shown; else dropped, and the next frame is against the one before
    }
    std::printf("       %d of %d frames told in boxes, %d of them under a quarter of the target\n", told, frames, small);
    check(held, "no pixel differs outside the boxes (400 frames of edits, against the reference rasteriser)");
    check(same_none, "no boxes only for the same picture");
    check(told > frames / 2 && small > frames / 8, "and most frames are told in boxes, many of them small");
}

/// A text run drawn again with nothing changed but where it is comes back
/// from the renderer's run cache. Replayed quads must be exactly what a
/// fresh renderer draws there, and any change to what the quads depend on
/// (text, colour, sub-pixel phase, box size) must draw afresh.
void test_text_run_replay() {
    section("text run replay");
    auto stack = last_resort_stack();
    typo::StackGlyphRenderer warm{*stack};
    TextStyle st; st.size = 15; st.color = colors::white;
    const auto quads = [&](const typo::StackGlyphRenderer& r, std::string_view s, Rect box, const TextStyle& ts) {
        DrawList dl; r.draw_text(dl, s, box, ts);
        return std::vector<Instance>(dl.instances().begin(), dl.instances().end());
    };
    const auto same = [](const std::vector<Instance>& a, const std::vector<Instance>& b) {
        return a.size() == b.size() && !a.empty() && std::memcmp(a.data(), b.data(), a.size() * sizeof(Instance)) == 0;
    };
    stack->begin_frame(1);
    (void)quads(warm, "Replay me, ok", Rect{10.25f, 5.5f, 180, 22}, st);
    // Moves by whole pixels, across frames: replayed, identical to fresh.
    bool all = true;
    for (int f = 0; f < 4; ++f) {
        stack->begin_frame(2 + static_cast<std::uint64_t>(f));
        const float ff = static_cast<float>(f);
        const Rect at{10.25f + 13.0f * ff, 5.5f - 3.0f * ff, 180, 22};
        typo::StackGlyphRenderer fresh{*stack};
        all = all && same(quads(warm, "Replay me, ok", at, st), quads(fresh, "Replay me, ok", at, st));
    }
    check(all, "a run moved by whole pixels replays exactly what a fresh draw makes");
    // Anything the quads depend on differs: never the old quads.
    const Rect at{40.25f, 9.5f, 180, 22};
    const auto base = quads(warm, "Replay me, ok", at, st);
    TextStyle red = st; red.color = colors::red;
    check(!same(quads(warm, "Replay me, ok", at, red), base), "a colour change draws afresh");
    check(!same(quads(warm, "Replay me, OK", at, st), base), "a text change draws afresh");
    const Rect phase{40.75f, 9.5f, 180, 22};
    typo::StackGlyphRenderer fresh{*stack};
    check(same(quads(warm, "Replay me, ok", phase, st), quads(fresh, "Replay me, ok", phase, st)),
          "a sub-pixel move draws what a fresh renderer draws");
    const Rect narrow{40.25f, 9.5f, 40, 22};   // ellipsis
    check(same(quads(warm, "Replay me, ok", narrow, st), quads(fresh, "Replay me, ok", narrow, st)),
          "a narrower box draws what a fresh renderer draws");
}

}  // namespace

/// The tiled parallel renderer must be BIT-IDENTICAL to the reference.
///
/// That equivalence is what makes it safe as the default: any divergence
/// would be a rendering bug that only appears on some machines, at some core
/// counts, in some tiles — the worst class of bug to chase. So it is checked
/// mechanically on scenes that stress every path.
void test_tiled_equivalence() {
    section("tiled renderer");

    std::printf("  simd=%s  threads=%zu\n",
                backend::simd::backend_name(),
                backend::shared_pool().worker_count() + 1);

    constexpr Theme th = themes::midnight;

    struct Scene { const char* name; Node root; };
    std::vector<Scene> scenes;

    // Shapes, shadows, gradients, clipping, blending, transparency — each is
    // a different branch in the shading kernel.
    scenes.push_back({"boxes + radii",
        (v(box() | size(200, 90) | bg(th.accent) | radius(16),
           box() | size(200, 90) | bg(th.success),
           box() | size(200, 40) | bg(th.warning) | pill) | gap(10) | pad(12)).build()});

    scenes.push_back({"shadows",
        (v(box() | size(160, 80) | bg(th.surface) | radius(12) | elevation(24),
           box() | size(160, 80) | bg(th.accent)  | radius(12)
                 | shadow(28.0f, th.accent.fade(0.7f), {0, 10})) | gap(30) | pad(40)).build()});

    scenes.push_back({"gradients",
        (v(box() | size(240, 100) | radius(12)
                 | linear_gradient(rgb<0x0090FF>, rgb<0xF76B15>, {0, 0}, {1, 0}),
           box() | size(240, 100) | radius(12)
                 | radial_gradient(colors::white, th.accent, {0.5f, 0.5f}, 0.6f))
         | gap(10) | pad(12)).build()});

    scenes.push_back({"clip + alpha",
        (v(box() | size(400, 200) | bg(th.danger) | opacity(0.55f))
         | size(120, 90) | clip | bg(th.surface) | radius(10) | pad(6)).build()});

    scenes.push_back({"borders + blend",
        (h(box() | size(90, 90) | border(6, th.accent) | radius(12),
           box() | size(90, 90) | bg(th.success) | blend(BlendMode::additive),
           box() | size(90, 90) | bg(th.warning) | blend(BlendMode::multiply))
         | gap(8) | pad(10)).build()});

    // Frosted glass spanning many tiles over a busy background: the blur
    // reads pixels from NEIGHBOURING tiles, so per-tile rendering made a
    // mosaic. Tiled now renders in phases around each backdrop.
    scenes.push_back({"backdrop across tiles",
        (z(h(box() | size(80, 220) | bg(th.danger), box() | size(80, 220) | bg(th.accent),
             box() | size(80, 220) | bg(th.success), box() | size(80, 220) | bg(th.warning)),
           box() | size(220, 160) | radius(18) | backdrop_blur(24.0f, 1.4f) | bg(th.surface.fade(0.3f))
               | absolute(40, 30))
         | pad(10)).build()});

    for (auto& sc : scenes) {
        for (float scale : {1.0f, 2.0f}) {
            const Vec2 viewport{320, 260};
            Node root = sc.root;
            layout::layout_tree(root, viewport, layout::default_measurer());

            DrawList dl;
            render::PaintOptions po;
            po.dpi_scale = scale;
            render::paint(root, dl, po);

            const int w = static_cast<int>(viewport.x * scale);
            const int h = static_cast<int>(viewport.y * scale);

            backend::Framebuffer ref{w, h}, tiled{w, h};
            ref.clear(th.background);
            backend::Software::render(dl, ref, nullptr);
            backend::Tiled::render(dl, tiled, nullptr, &backend::shared_pool(), th.background);

            const auto a = ref.to_rgba8();
            const auto b = tiled.to_rgba8();

            std::size_t differing = 0;
            int worst = 0;
            for (std::size_t i = 0; i < a.size(); ++i) {
                const int d = std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
                if (d != 0) { ++differing; worst = num::max(worst, d); }
            }
            check(differing == 0,
                  std::string{"tiled == reference: "} + sc.name + " @" +
                  std::to_string(static_cast<int>(scale)) + "x (" +
                  std::to_string(differing) + " bytes differ, max " +
                  std::to_string(worst) + ")");
        }
    }

    // Parallel encode must match the serial one too.
    {
        backend::Framebuffer fb{200, 200};
        fb.clear(rgb<0x336699>);
        for (int y = 0; y < 200; ++y) {
            for (int x = 0; x < 200; ++x) {
                fb.at(x, y) = Vec4{static_cast<float>(x) / 200.0f, static_cast<float>(y) / 200.0f, 0.5f,
                                   static_cast<float>(x + y) / 400.0f};
            }
        }
        std::vector<std::uint8_t> serial, parallel;
        fb.write_rgba8(serial);
        backend::Tiled::encode_parallel(fb, parallel, &backend::shared_pool());
        check(serial == parallel, "parallel encode == serial encode");
    }

    // A pool with zero workers must still produce the same answer.
    {
        backend::ThreadPool solo{0};
        std::atomic<int> sum{0};
        solo.parallel_for(100, [&](std::size_t i) { sum += static_cast<int>(i); });
        check(sum == 4950, "an inline pool runs every index exactly once");

        std::atomic<int> par{0};
        backend::shared_pool().parallel_for(10000, [&](std::size_t) { ++par; });
        check(par == 10000, "the shared pool runs every index exactly once");
    }
}

/// The layout guarantees mayag promises.
///
/// Each of these encodes a specific way UIs break in practice. They exist
/// because mayag's own dashboard shipped with a sidebar squeezed from 196px
/// to 63px, labels wrapping one character per line, and a header pushed to
/// x=2976 in a 980px window — all from flex defaults inherited from CSS.
void test_layout_guarantees() {
    section("layout guarantees");

    const auto& tm = layout::default_measurer();

    // ── an explicit size is a GUARANTEE, not a suggestion ───────────────
    {
        auto ui = h(box() | width(196) | height(100),
                    v(box() | width(800) | height(100)) | grow())
                | width(pct(100));
        Node n = ui.build();
        layout::layout_tree(n, {500, 200}, tm);
        near(n.children()[0].frame().width(), 196.0f, 0.01f,
             "a fixed sidebar keeps its width beside an oversized sibling");
    }

    // The same, several levels deep — the real dashboard shape.
    {
        auto ui = h(v(box() | height(20), box() | height(20)) | width(196) | pad(16),
                    v(box() | width(900) | height(50)) | grow() | pad(24))
                | width(pct(100)) | height(pct(100));
        Node n = ui.build();
        layout::layout_tree(n, {600, 300}, tm);
        near(n.children()[0].frame().width(), 196.0f, 0.01f,
             "and keeps it when nested inside padded containers");
    }

    // ── grow() must also SHRINK ─────────────────────────────────────────
    //
    // A node that fills leftover space is the one that should compress when
    // there is none. `grow()` alone silently overflowed and pushed content
    // hundreds of pixels off-screen.
    {
        auto ui = h(box() | width(200) | height(50),
                    v(box() | width(600) | height(50)) | grow())
                | width(pct(100));
        Node n = ui.build();
        layout::layout_tree(n, {400, 100}, tm);
        const Rect grown = n.children()[1].frame();
        check(grown.right() <= 401.0f,
              "grow() compresses rather than overflowing (right edge " +
              std::to_string(static_cast<int>(grown.right())) + " of 400)");
    }

    // ── opting OUT is still possible ────────────────────────────────────
    {
        auto ui = h(box() | width(300) | height(50) | rigid,
                    box() | width(300) | height(50) | rigid)
                | width(pct(100));
        Node n = ui.build();
        layout::layout_tree(n, {400, 100}, tm);
        near(n.children()[0].frame().width(), 300.0f, 0.01f,
             "rigid children refuse to compress, and overflow visibly instead");
    }

    // ── text never wraps into an unreadable ribbon ──────────────────────
    {
        TextStyle ts;
        ts.size = 13.0f;
        ts.overflow = TextOverflow::wrap;

        const float sane = tm.measure("Overview Pipelines", ts, 200.0f).y;
        for (float w : {12.0f, 4.0f, 1.0f, 0.0f}) {
            const float h = tm.measure("Overview Pipelines", ts, w).y;
            check(h <= sane * 4.0f,
                  "a " + std::to_string(static_cast<int>(w)) +
                  "px box does not wrap to one char per line");
        }
    }

    // ── the auditor finds real faults ───────────────────────────────────
    {
        // A deliberately broken tree: a rigid child far wider than its
        // clipping parent.
        auto bad = v(box() | size(500, 50) | bg(colors::red) | rigid)
                 | size(100, 60) | clip | bg(colors::black);
        Node n = bad.build();
        layout::layout_tree(n, {200, 100}, tm);

        const auto issues = layout::audit(n, &tm);
        bool found = false;
        for (const auto& i : issues) {
            if (i.kind == layout::Issue::Kind::overflow) found = true;
        }
        check(found, "audit() reports children overflowing a clipped parent");
    }

    // ── dead grow() is reported ─────────────────────────────────────────
    //
    // `grow()` on an element whose MAIN-axis size is pinned is dead code. The
    // DSL cannot catch it (which axis is "main" is the PARENT's property, and
    // an element cannot see its parent), so it belongs in the auditor.
    {
        auto ui = h(box() | width(200) | height(20) | grow(),
                    box() | height(20) | grow()) | width(pct(100));
        Node n = ui.build();
        layout::layout_tree(n, {500, 100}, tm);

        int dead = 0;
        for (const auto& i : layout::audit(n, &tm)) {
            if (i.kind == layout::Issue::Kind::dead_grow) ++dead;
        }
        check(dead == 1, "audit() reports grow() with a pinned main-axis size");
    }

    // The same size on the CROSS axis is legitimate and must stay silent.
    {
        auto ui = h(box() | height(20) | grow()) | width(pct(100));
        Node n = ui.build();
        layout::layout_tree(n, {500, 100}, tm);
        for (const auto& i : layout::audit(n, &tm)) {
            check(i.kind != layout::Issue::Kind::dead_grow,
                  "a pinned CROSS-axis size does not trigger dead_grow");
        }
    }

    // ── impossible constraints ──────────────────────────────────────────
    {
        auto ui = v(box() | min_size(200, 20) | max_size(100, 100) | height(20));
        Node n = ui.build();
        layout::layout_tree(n, {400, 100}, tm);

        bool found = false;
        for (const auto& i : layout::audit(n, &tm)) {
            if (i.kind == layout::Issue::Kind::contradiction) found = true;
        }
        check(found, "audit() reports min_width > max_width");
    }

    {
        // A healthy tree must be silent, or the auditor is useless.
        auto good = v(box() | size(80, 20) | bg(colors::blue),
                      box() | size(80, 20) | bg(colors::green))
                  | gap(8) | pad(10) | size(120, 90) | bg(colors::black);
        Node n = good.build();
        layout::layout_tree(n, {200, 150}, tm);
        check(layout::audit(n, &tm).empty(), "audit() is silent on a healthy tree");
    }

    // ── DEFAULTS that make the failure mode impossible ──────────────────
    //
    // Four bugs shipped in mayag's own examples, all the same shape: an API
    // whose DEFAULT was the dangerous choice, so getting it right required
    // remembering to opt out. The fix each time was to flip the default, not
    // to patch the call site.
    {
        // Text defaults to ellipsis, not wrap. A wrapping label in a tight
        // row becomes an unreadable vertical ribbon that looks like the text
        // engine failed.
        TextStyle st;
        check(st.overflow == TextOverflow::ellipsis,
              "text defaults to ellipsis, so labels degrade gracefully");

        auto para = text<"x"> | wrap_text;
        check(para.style.get().text.overflow == TextOverflow::wrap,
              "paragraphs opt IN to wrapping");
    }

    {
        // z() sizes to its FIRST child. Making every child absolute leaves
        // the stack nothing to size from, so it collapses — and since
        // z-stacks are usually clipped, it crops its own contents.
        // Nested, because a root element fills its viewport by definition;
        // what matters is that the stack takes its size from the first child
        // when it is free to.
        auto ui = v(z(box() | size(100, 40), box() | size(20, 20)));
        Node n = ui.build();
        layout::layout_tree(n, {300, 200}, tm);

        const Node& stack = n.children()[0];
        near(stack.children()[0].frame().height(), 40.0f, 0.01f,
             "z() keeps its first child in flow");
        near(stack.frame().height(), 40.0f, 0.01f,
             "so the stack sizes to it rather than collapsing");
    }

    {
        // A clipping parent CROPS absolutely positioned children too, so
        // they must be part of the overflow check. Excluding them hid the
        // exact bug that shipped: a text field 19.6px tall around 22.4px of
        // text, and the auditor said nothing.
        auto bad = z(box() | size(10, 10),
                     box() | size(200, 60) | absolute(0, 0))
                 | size(100, 20) | clip;
        Node n = bad.build();
        layout::layout_tree(n, {300, 200}, tm);

        bool found = false;
        for (const auto& i : layout::audit(n, &tm)) {
            if (i.kind == layout::Issue::Kind::overflow) found = true;
        }
        check(found, "audit() reports absolute children cropped by a clipping parent");
    }

    {
        // Text taller than its box is reported in EVERY overflow mode, not
        // just clip. The common fault is a parent that reserved a height
        // using its own font size while the text renders at another.
        auto bad = v(text<"Hello"> | font(16) | height(10));
        Node n = bad.build();
        layout::layout_tree(n, {200, 100}, tm);

        bool found = false;
        for (const auto& i : layout::audit(n, &tm)) {
            if (i.kind == layout::Issue::Kind::text_clipped) found = true;
        }
        check(found, "audit() reports text taller than its own box");
    }

    {
        // A scroll viewport is SUPPOSED to hold more than it shows, so
        // overflow there is not a fault. An auditor that cries wolf on the
        // most common container gets switched off.
        ScrollState sc;
        std::vector<Node> rows;
        for (int i = 0; i < 20; ++i) rows.push_back((box() | size(80, 30)).build());
        auto ui = list(Axis::vertical, std::move(rows)) | size(100, 100) | scroll(sc);
        Node n = ui.build();
        layout::layout_tree(n, {200, 200}, tm);

        for (const auto& i : layout::audit(n, &tm)) {
            check(i.kind != layout::Issue::Kind::overflow,
                  "a scroll viewport is not reported as overflowing");
        }
    }

    // ── every shipped example must audit clean ──────────────────────────
    //
    // This is the test that would have caught the broken dashboard before it
    // ever reached a screenshot.
    {
        constexpr Theme th = themes::midnight;
        auto page = v(h(v(text<"mayag"> | font(16) | bold | fg(th.text_primary),
                          text<"Overview"> | font(13) | fg(th.text_secondary),
                          text<"Pipelines"> | font(13) | fg(th.text_secondary))
                        | gap(6) | pad(16) | width(196) | bg(th.surface),
                        v(text<"Overview"> | font(22) | bold | fg(th.text_primary),
                          progress(th, 0.6f),
                          h(badge<"live">(th, th.success), kbd<"T">(th)) | gap(8))
                        | gap(12) | pad(24) | grow())
                      | height(pct(100)))
                    | width(pct(100)) | height(pct(100)) | bg(th.background);

        Node n = page.build();
        layout::layout_tree(n, {900, 500}, tm);
        const auto issues = layout::audit(n, &tm);
        check(issues.empty(),
              "a realistic app layout audits clean:\n" + layout::format_issues(issues));
    }
}

/// The GPU instance layout must match the shader's struct EXACTLY.
///
/// This is the one place a mistake is both silent and total: the buffer is
/// uploaded raw, so a single wrong offset makes every frame garbage with no
/// error anywhere. The MSL struct is 7 x float4 followed by 4 x uint.
void test_gpu_layout() {
    section("gpu layout");

    static_assert(sizeof(Instance) == 128,
                  "Instance must stay 128 bytes to match the shader struct");
    static_assert(alignof(Instance) >= 16, "float4 fields need 16-byte alignment");

    check(offsetof(Instance, rect)   ==   0, "rect at 0");
    check(offsetof(Instance, radii)  ==  16, "radii at 16");
    check(offsetof(Instance, color)  ==  32, "color at 32");
    check(offsetof(Instance, color2) ==  48, "color2 at 48");
    check(offsetof(Instance, axis)   ==  64, "axis at 64");
    check(offsetof(Instance, uv)     ==  80, "uv at 80");
    check(offsetof(Instance, params) ==  96, "params at 96");
    check(offsetof(Instance, kind)   == 112, "kind at 112, after the float4 block");
    check(offsetof(Instance, flags)  == 116, "flags at 116");
    check(sizeof(Instance) == 128, "the whole instance is 128 bytes");

    // The shader reads these as literals, so a renumbering would silently
    // change what every instance draws.
    check(static_cast<std::uint32_t>(ShapeKind::rounded_box) == 0, "rounded_box is kind 0");
    check(static_cast<std::uint32_t>(ShapeKind::glyph)  == 4, "glyph is kind 4");
    check(static_cast<std::uint32_t>(ShapeKind::shadow) == 6, "shadow is kind 6");
    check(instance_flags::gradient  == 1u,   "gradient flag is bit 0");
    check(instance_flags::stroke_only == 16u, "stroke flag is bit 4");
    check(instance_flags::glyph_sdf == 128u, "glyph_sdf flag is bit 7");

    // Both shader stages must exist in the source the backend compiles.
    const std::string msl = std::string{render::shaders::msl_kernel} +
                            std::string{render::shaders::msl_shaders};
    check(msl.find("mayag_vertex") != std::string::npos, "MSL declares mayag_vertex");
    check(msl.find("mayag_fragment") != std::string::npos, "MSL declares mayag_fragment");
    check(msl.find("mg_rounded_box") != std::string::npos,
          "and shares the SDF kernel with the CPU path");
}

// Kinetic scrolling: a fling glides under friction and settles cleanly, an
// edge kills momentum, and a fresh grab halts a coasting list.
void test_kinetic_scroll() {
    section("kinetic scroll");

    // A fling coasts a good distance, then settles to rest.
    {
        ScrollState s; s.max_offset = {0, 2400};
        s.fling({0, -1500});                 // upward flick reveals content below
        check(s.coasting(), "a fling starts momentum");
        check(s.velocity.y > 0, "upward flick drives the offset down the content");

        int frames = 0;
        while (s.step(1.0f / 60.0f) && frames < 1000) ++frames;
        check(frames > 10, "the glide lasts many frames, not one");
        check(!s.coasting(), "and settles to rest on its own");
        check(s.offset.y > 150.0f && s.offset.y <= 2400.0f,
              "it glided a meaningful, in-bounds distance");
    }

    // Friction is monotonic: speed only decreases.
    {
        ScrollState s; s.max_offset = {0, 100000};
        s.fling({0, -3000});
        float prev = num::abs(s.velocity.y);
        for (int i = 0; i < 30; ++i) {
            s.step(1.0f / 60.0f);
            const float now = num::abs(s.velocity.y);
            check(now <= prev + 0.01f, "momentum never speeds up under friction");
            prev = now;
        }
    }

    // Hitting the top edge kills momentum rather than fighting the clamp.
    {
        ScrollState s; s.max_offset = {0, 2400}; s.offset = {0, 30};
        s.fling({0, 1500});                  // downward flick scrolls toward top
        int frames = 0;
        while (s.step(1.0f / 60.0f) && frames < 1000) ++frames;
        check(s.offset.y == 0.0f, "the glide lands exactly at the top edge");
        check(!s.coasting(), "and momentum is spent, not bouncing forever");
    }

    // A fresh grab halts a coasting list instantly.
    {
        ScrollState s; s.max_offset = {0, 2400};
        s.fling({0, -2000});
        s.step(1.0f / 60.0f);
        check(s.coasting(), "still coasting mid-glide");
        s.halt();
        check(!s.coasting(), "halt() stops it immediately");
    }

    // A tap (tiny release velocity) does not coast on noise.
    {
        ScrollState s; s.max_offset = {0, 2400};
        s.fling({0, -10});
        check(!s.coasting(), "a tap-sized flick is ignored, not turned into drift");
    }

    // ── overscroll rubber-banding (opt-in) ──────────────────────────────

    // Pulling past an edge is resisted: 100 px of gesture moves less than 100.
    {
        ScrollState s; s.max_offset = {0, 2400}; s.overscroll = true;
        s.scroll_by({0, 100});   // gesture at the top pulls past it (negative)
        check(s.offset.y < 0.0f && s.offset.y > -100.0f,
              "overscroll resists: content moves less than the gesture past an edge");
    }

    // The overshoot is bounded by the soft ceiling however hard you pull.
    {
        ScrollState s; s.max_offset = {0, 2400}; s.overscroll = true;
        for (int i = 0; i < 50; ++i) s.scroll_by({0, 200});
        check(s.offset.y >= -s.overscroll_limit - 1.0f,
              "overshoot asymptotes at overscroll_limit, never runs away");
    }

    // Released past the edge, it springs back exactly to the edge and settles.
    {
        ScrollState s; s.max_offset = {0, 2400}; s.overscroll = true;
        s.offset = {0, -80};
        int frames = 0;
        while (s.step(1.0f / 60.0f) && frames < 600) ++frames;
        check(frames > 3, "the spring-back takes several frames");
        check(s.offset.y == 0.0f && !s.coasting(),
              "and lands exactly on the edge, then rests");
    }

    // A hard fling into the edge overshoots, then bounces back to rest.
    {
        ScrollState s; s.max_offset = {0, 2400}; s.overscroll = true;
        s.offset = {0, 20};
        s.fling({0, 2500});      // strong flick toward the top
        float peak = 0.0f; int frames = 0;
        while (s.step(1.0f / 60.0f) && frames < 600) {
            if (s.offset.y < peak) peak = s.offset.y;
            ++frames;
        }
        check(peak < 0.0f, "the fling overshoots past the edge (the bounce)");
        check(s.offset.y == 0.0f, "and settles back exactly at the edge");
    }

    // With overscroll OFF (the default), the edge is a hard stop — no bounce.
    {
        ScrollState s; s.max_offset = {0, 2400};   // overscroll defaults false
        s.scroll_by({0, 100});
        check(s.offset.y == 0.0f, "without overscroll the top edge is a hard stop");
    }
}

// ── a shape clipped away entirely draws nothing ─────────────────────────────
//
// mayag_studio segfaulted at -O3: a frosted-glass panel scrolled below its
// scroll view's clip intersected to an EMPTY rect at a fractional position,
// pixel_snap_out() rounded that outward into a real 1x1 pixel outside the
// framebuffer, and the blur read and wrote past the end of the buffer.
void test_clipped_away_shapes() {
    section("shapes clipped away draw nothing");
    check(Rect{Vec2{684.7f, 691.0f}, Vec2{}}.pixel_snap_out().empty(), "an empty rect snaps to empty");
    check(Rect{Vec2{0, 0}, Vec2{std::nanf(""), 4}}.empty(), "a NaN-sized rect is empty");

    const int W = 64, H = 40;
    for (const bool tiled : {false, true}) {
        DrawList dl;
        dl.push_clip(Rect{Vec2{4, 4}, Vec2{40, 30}});
        // Entirely below the clip, at fractional coordinates, partly off-screen.
        dl.backdrop(Rect{Vec2{20.66f, 41.96f}, Vec2{30.6f, 19.6f}}, 28.0f, 1.8f, 1.0f);
        dl.fill_rect(Rect{Vec2{20.66f, 41.96f}, Vec2{30.6f, 19.6f}}, rgb<0xFF0000>);
        dl.pop_clip();
        backend::Framebuffer fb{W, H};
        fb.clear(rgb<0x101010>);
        const auto before = fb.to_rgba8();
        if (tiled) backend::Tiled::render(dl, fb, nullptr, &backend::shared_pool(), rgb<0x101010>);
        else       backend::Software::render(dl, fb, nullptr);
        check(fb.to_rgba8() == before, tiled ? "tiled: nothing is drawn" : "reference: nothing is drawn");
    }
}

/// The tiled rasteriser keeps tiles whose inputs did not change. A frame
/// drawn into a REUSED framebuffer must be bit-identical to the same frame
/// drawn from scratch -- through scrolling, typing, colour changes, a clear
/// colour change and a text sampler whose atlas changes under it.
void test_tiled_damage() {
    std::printf("\n-- tiled damage tracking --\n");
    constexpr int W = 300, H = 200;
    struct Atlasy final : backend::CoverageSampler {
        std::uint64_t ver = 1;
        float bias = 0.5f;
        [[nodiscard]] float sample(std::uint32_t, float u, float v) const override { return num::saturate(bias + 0.3f * (u - v)); }
        [[nodiscard]] std::uint64_t version() const noexcept override { return ver; }
    } atlas;
    backend::Framebuffer kept{W, H};
    bool all_same = true;
    int reused_total = 0;
    for (int f = 0; f < 12; ++f) {
        DrawList dl;
        const float scroll = static_cast<float>((f / 3) * 17);
        for (int r = 0; r < 10; ++r)
            dl.fill_rect(Rect{Vec2{0.0f, static_cast<float>(r) * 20.0f - scroll}, Vec2{280.0f, 18.0f}}, r % 2 ? rgb<0x223344> : rgb<0x334455>);
        dl.fill_rect(Rect{Vec2{10.0f + static_cast<float>(f % 3) * 7.0f, 150.0f}, Vec2{8.0f, 14.0f}}, rgb<0xFFCC00>);   // the cursor
        dl.glyph(Rect{Vec2{40.0f, 40.0f}, Vec2{12.0f, 16.0f}}, Rect{Vec2{0.0f, 0.0f}, Vec2{1.0f, 1.0f}}, rgb<0xEEEEEE>, false, 0.0f, 0.0f);
        if (f == 7) atlas.ver++, atlas.bias = 0.8f;   // the atlas changed: every glyph tile must re-shade
        const Color<Srgb> clear = f >= 10 ? rgb<0x000000> : rgb<0x101418>;
        const auto st = backend::Tiled::render(dl, kept, &atlas, &backend::shared_pool(), clear);
        reused_total += st.tiles_reused;
        backend::Framebuffer fresh{W, H};
        backend::Tiled::render(dl, fresh, &atlas, &backend::shared_pool(), clear);
        if (kept.to_rgba8() != fresh.to_rgba8()) { all_same = false; std::printf("    frame %d differs\n", f); }
    }
    check(all_same, "a reused framebuffer matches a fresh render, every frame");
    check(reused_total > 0, "unchanged tiles are actually reused");
    // A pane being resized (a divider dragged): its background's width changes
    // every frame, but tiles wholly inside it paint the same flat colour, so
    // they're kept; and every frame still matches a fresh render, including
    // a rounded, bordered and a translucent panel beside it.
    {
        backend::Framebuffer fb{W, H};
        bool same = true;
        int kept_tiles = 0, frames = 0;
        for (int f = 0; f < 10; ++f) {
            DrawList dl;
            const float split = 120.0f + static_cast<float>(f) * 3.0f;
            dl.fill_rect(Rect{Vec2{0.0f, 0.0f}, Vec2{split, 200.0f}}, rgb<0x1E1E2E>);
            dl.fill_rect(Rect{Vec2{split + 2.0f, 0.0f}, Vec2{300.0f - split - 2.0f, 200.0f}}, rgb<0x181825>, Corners{6.0f});
            dl.fill_rect(Rect{Vec2{split + 20.0f, 30.0f}, Vec2{60.0f, 40.0f}}, rgba<0xFFFFFF40>);
            dl.stroke_rect(Rect{Vec2{10.0f, 10.0f}, Vec2{split - 20.0f, 60.0f}}, 2.0f, rgb<0x89B4FA>);
            const auto st = backend::Tiled::render(dl, fb, nullptr, &backend::shared_pool(), rgb<0x000000>);
            if (f > 0) { kept_tiles += st.tiles_reused; ++frames; }
            backend::Framebuffer fresh{W, H};
            backend::Tiled::render(dl, fresh, nullptr, &backend::shared_pool(), rgb<0x000000>);
            if (fb.to_rgba8() != fresh.to_rgba8()) { same = false; std::printf("    resize frame %d differs\n", f); }
        }
        check(same, "a resizing pane: every frame matches a fresh render");
        check(kept_tiles >= frames, "a resizing pane: tiles inside its background are kept (was 0)");
    }
    // encode_damaged keeps an encoded buffer equal to a full encode
    {
        backend::Framebuffer fb{W, H};
        std::vector<std::uint8_t> px;
        bool ok = true;
        for (int f = 0; f < 5; ++f) {
            DrawList dl;
            dl.fill_rect(Rect{Vec2{static_cast<float>(f * 30), 20.0f}, Vec2{20.0f, 20.0f}}, rgb<0x44AA88>);
            backend::Tiled::render(dl, fb, nullptr, &backend::shared_pool(), rgb<0x101418>);
            backend::Tiled::encode_damaged(fb, px, &backend::shared_pool());
            if (px != fb.to_rgba8()) ok = false;
        }
        check(ok, "encoding only the damaged tiles gives the full encode");
    }
    // The window itself resized (its edge dragged): the framebuffer resizes
    // in place, tiles whose content and extent didn't change are kept, and
    // every frame (pixels and the incrementally encoded copy) matches a
    // fresh render at that size.
    {
        backend::Framebuffer fb{W - 40, H - 30};
        std::vector<std::uint8_t> px;
        bool same = true;
        int kept_tiles = 0, frames = 0;
        for (int f = 0; f < 8; ++f) {
            const int w = W + (f % 4) * 37 - 40, h = H + (f % 3) * 23 - 30;
            if (f > 0) {
                backend::Framebuffer::resize_encoded(px, fb.width(), fb.height(), w, h);
                fb.resize(w, h, backend::tile_size);
            }
            DrawList dl;
            dl.fill_rect(Rect{Vec2{0.0f, 0.0f}, Vec2{static_cast<float>(w), static_cast<float>(h)}}, rgb<0x1E1E2E>);
            dl.fill_rect(Rect{Vec2{8.0f, 8.0f}, Vec2{70.0f, 120.0f}}, rgb<0x313244>, Corners{6.0f});   // fixed to the top left
            dl.fill_rect(Rect{Vec2{static_cast<float>(w) - 50.0f, static_cast<float>(h) - 30.0f}, Vec2{40.0f, 20.0f}}, rgb<0xF38BA8>);   // pinned to the corner
            const auto st = backend::Tiled::render(dl, fb, nullptr, &backend::shared_pool(), rgb<0x000000>);
            backend::Tiled::encode_damaged(fb, px, &backend::shared_pool());
            if (f > 0) { kept_tiles += st.tiles_reused; ++frames; }
            backend::Framebuffer fresh{w, h};
            backend::Tiled::render(dl, fresh, nullptr, &backend::shared_pool(), rgb<0x000000>);
            if (fb.to_rgba8() != fresh.to_rgba8() || px != fresh.to_rgba8()) { same = false; std::printf("    window resize frame %d differs\n", f); }
        }
        check(same, "a resized window: every frame matches a fresh render");
        check(kept_tiles >= frames, "a resized window: tiles that didn't change are kept (was 0)");
    }
}

/// DrawList::quad (the cursor trail's shape): a slanted 4-gon fills its
/// inside and nothing outside, its slanted edge is antialiased, a corner
/// order that folds it still draws, and the tiled path agrees exactly.
void test_quad() {
    std::printf("\n-- quad --\n");
    constexpr int W = 80, H = 40;
    const auto at = [&](const std::vector<std::uint8_t>& px, int x, int y) { return static_cast<int>(px[(static_cast<std::size_t>(y) * W + x) * 4]); };
    std::vector<std::uint8_t> ref;
    for (const bool tiled : {false, true}) {
        DrawList dl;   // a parallelogram leaning right: bottom edge 10..30, top edge 40..60
        dl.quad(Vec2{40, 5}, Vec2{60, 5}, Vec2{30, 35}, Vec2{10, 35}, rgb<0xFFFFFF>);
        backend::Framebuffer fb{W, H};
        fb.clear(rgb<0x000000>);
        if (tiled) backend::Tiled::render(dl, fb, nullptr, &backend::shared_pool(), rgb<0x000000>);
        else       backend::Software::render(dl, fb, nullptr);
        const auto px = fb.to_rgba8();
        if (!tiled) {
            ref = px;
            check(at(px, 35, 20) == 255 && at(px, 50, 7) == 255 && at(px, 20, 33) == 255, "quad: its inside is filled");
            check(at(px, 15, 8) == 0 && at(px, 65, 30) == 0 && at(px, 5, 20) == 0, "quad: outside stays clear (not its bounding box)");
            int partial = 0;
            for (int x = 0; x < W; ++x) { const int v = at(px, x, 20); if (v > 8 && v < 247) ++partial; }
            check(partial >= 2, "quad: a slanted edge is antialiased");
        } else {
            check(px == ref, "quad: the tiled rasteriser draws it identically");
        }
    }
    {   // corners crossing over (a trail whose corners lag differently): a bow-tie
        DrawList dl;
        dl.quad(Vec2{10, 5}, Vec2{70, 35}, Vec2{70, 5}, Vec2{10, 35}, rgb<0xFFFFFF>);
        backend::Framebuffer fb{W, H};
        fb.clear(rgb<0x000000>);
        backend::Software::render(dl, fb, nullptr);
        const auto px = fb.to_rgba8();
        check(at(px, 20, 20) == 255 && at(px, 60, 20) == 255, "quad: a folded corner order still draws both lobes");
    }
    {   // a comet: one colour fading along the ramp, from opaque at one end to clear at the other
        std::vector<std::uint8_t> soft;
        for (const bool tiled : {false, true}) {
            DrawList dl;
            dl.quad(Vec2{5, 18}, Vec2{75, 5}, Vec2{75, 35}, Vec2{5, 22}, rgb<0xFFFFFF>, rgb<0xFFFFFF>.fade(0.002f), Vec2{75, 20}, Vec2{5, 20});
            backend::Framebuffer fb{W, H};
            fb.clear(rgb<0x000000>);
            if (tiled) backend::Tiled::render(dl, fb, nullptr, &backend::shared_pool(), rgb<0x000000>);
            else       backend::Software::render(dl, fb, nullptr);
            const auto px = fb.to_rgba8();
            if (tiled) { check(px == soft, "quad ramp: the tiled rasteriser draws it identically"); continue; }
            soft = px;
            check(at(px, 74, 20) > 245 && at(px, 40, 20) > 120 && at(px, 40, 20) < 230 && at(px, 6, 20) < 60,
                  "quad ramp: opaque at its head, half-way along the body, nearly clear at its tail");
            check(at(px, 40, 20) > at(px, 25, 20) && at(px, 60, 20) > at(px, 40, 20), "quad ramp: it falls off steadily toward the tail");
            check(at(px, 40, 4) == 0 && at(px, 40, 36) == 0, "quad ramp: still only inside its four corners");
        }
    }
}

int main() {
    std::printf("mayag test suite\n================");
    test_quad();
    test_clipped_away_shapes();
    test_tiled_damage();

    test_color();
    test_sdf();
    test_layout();
    test_draw_list();
    test_pixels();
    test_determinism();
    test_png();
    test_batching();
    test_present_damage();
    test_text_run_replay();
    test_tiled_equivalence();
    test_layout_guarantees();
    test_gpu_layout();
    test_kinetic_scroll();

    std::printf("\n%s  %d checks, %d failures\n",
                failures == 0 ? "PASS" : "FAIL", checks, failures);
    return failures == 0 ? 0 : 1;
}
