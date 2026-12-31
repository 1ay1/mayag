// tests/test_vulkan.cpp — the Vulkan backend
//
// mayag's correctness rule for any GPU backend: its output must match the
// software reference rasteriser, because a timing benchmark cannot tell a fast
// backend from one that draws nothing. This file renders the same scenes
// through VulkanDevice (offscreen) and through the tiled software rasteriser
// and asserts they agree.
//
// The whole file skips itself cleanly when no Vulkan device is available (a CI
// runner with no GPU and no llvmpipe), so it is meaningful where a GPU exists
// and silent where one does not — never a spurious red.

#include <optional>
#include <mayag/mayag.hpp>
#include <mayag/backend/vulkan.hpp>
#include <mayag/backend/tiled.hpp>
#include <mayag/widget/quad.hpp>

#include <cmath>
#include <array>
#include <algorithm>
#include <cstdio>
#include <string>
#include <string_view>

using namespace mayag;
using namespace mayag::dsl;

namespace {

int failures = 0, checks = 0;

void check(bool ok, std::string_view what) {
    ++checks;
    if (!ok) { ++failures; std::printf("  FAIL  %.*s\n",
                                       static_cast<int>(what.size()), what.data()); }
}
void section(std::string_view s) { std::printf("\n%.*s\n",
                                               static_cast<int>(s.size()), s.data()); }

// Render a laid-out tree both ways and report the mean absolute per-channel
// difference and the fraction of pixels that differ by more than 8/255. The
// two paths are NOT bit-identical — the GPU rasteriser's edge coverage differs
// slightly from the CPU's analytic coverage — but the interiors must match and
// the disagreement must be confined to antialiased edges.
struct Diff { double mean; int max; double frac_over8; };

// Compare one frame rendered both ways.
//
// `stack`, when given, wires a real font engine into BOTH paths: the glyph
// atlas is uploaded to the GPU and handed to the software rasteriser as its
// CoverageSampler. Without it neither path draws any glyphs, so a text bug is
// invisible — which is how a GPU-only missing stem-darkening correction went
// unnoticed. Any parity check that means to cover text MUST pass a stack.
Diff compare(backend::VulkanDevice& dev, const Node& tree, int w, int h, Color<Srgb> clear,
             typo::FontStack* stack = nullptr) {
    DrawList dl;
    render::PaintOptions po{};
    po.clear_color = clear;   // the frame is cleared to it, so text on no fill sits on it
    std::optional<typo::StackMeasurer>      meas;
    std::optional<typo::StackGlyphRenderer> glyphs;
    std::optional<typo::StackSampler>       sampler_store;
    if (stack != nullptr) {
        meas.emplace(*stack);
        glyphs.emplace(*stack);
        sampler_store.emplace(*stack);
        po.measurer = &*meas;
        po.glyphs   = &*glyphs;
    }
    render::paint(tree, dl, po);

    if (stack != nullptr) dev.sync_atlas(stack->atlas());

    std::vector<std::uint8_t> gpu;
    if (!dev.render_offscreen(dl, w, h, clear, gpu)) return {1e9, 255, 1.0};

    backend::Framebuffer fb{w, h};
    const backend::CoverageSampler* sampler =
        sampler_store.has_value()
            ? static_cast<const backend::CoverageSampler*>(&*sampler_store)
            : nullptr;
    backend::Tiled::render(dl, fb, sampler, &backend::shared_pool(), clear);
    std::vector<std::uint8_t> sw;
    backend::Tiled::encode_parallel(fb, sw, &backend::shared_pool());

    long long sum = 0, over = 0; int mx = 0;
    const std::size_t n = std::min(gpu.size(), sw.size());
    for (std::size_t i = 0; i < n; ++i) {
        const int d = std::abs(static_cast<int>(gpu[i]) - static_cast<int>(sw[i]));
        sum += d; if (d > mx) mx = d; if (d > 8) ++over;
    }
    return {static_cast<double>(sum) / static_cast<double>(n), mx,
            static_cast<double>(over) / static_cast<double>(n)};
}

Node laid_out(auto elem, int w, int h) {
    Node n = elem.build();
    layout::layout_tree(n, {static_cast<float>(w), static_cast<float>(h)},
                        layout::default_measurer());
    return n;
}

}  // namespace

int main() {
    std::printf("mayag vulkan backend\n====================\n");

    backend::VulkanDevice dev;
    if (!dev.init_offscreen()) {
        std::printf("\n(no Vulkan device available — skipped)\nPASS  0 checks, 0 failures\n");
        return 0;
    }
    std::printf("device: %s\n", dev.device_name());
    std::printf("text blend: %s\n", dev.encoded_text() ? "encoded (CoreGraphics)" : "linear approximation");

    // ── shapes match the reference ───────────────────────────────────────
    section("shapes");
    {
        const int W = 260, H = 160;
        auto ui = v(h(box() | size(64, 64) | bg(rgb<0xE0403A>) | radius(16),
                      box() | size(64, 64) | bg(rgb<0x40C060>) | radius(32),
                      box() | size(64, 64) | bg(rgb<0x4060E0>)) | gap(10),
                    box() | size(220, 18) | bg(rgb<0xF0A020>) | radius(9))
                  | gap(12) | pad(16) | bg(rgb<0x101418>);
        Node n = laid_out(ui, W, H);
        Diff d = compare(dev, n, W, H, rgb<0x101418>);
        std::printf("  shapes: mean|d|=%.3f max=%d edges>8=%.2f%%\n",
                    d.mean, d.max, d.frac_over8 * 100.0);
        check(d.mean < 3.0, "GPU shapes match the software rasteriser (mean)");
        check(d.frac_over8 < 0.06, "differences are confined to antialiased edges");
    }

    // ── solid interiors are essentially exact ────────────────────────────
    section("solid fill");
    {
        const int W = 120, H = 120;
        auto ui = box() | size(120, 120) | bg(rgb<0x3366CC>);   // fills the frame
        Node n = laid_out(ui, W, H);
        Diff d = compare(dev, n, W, H, colors::black);
        std::printf("  solid: mean|d|=%.3f max=%d\n", d.mean, d.max);
        // A flat interior has no antialiased edges to disagree on, so the two
        // paths should be within a rounding step everywhere.
        check(d.mean < 1.0, "a solid fill is near-identical on GPU and CPU");
    }

    // ── gradients ────────────────────────────────────────────────────────
    section("gradient");
    {
        const int W = 200, H = 80;
        auto ui = box() | size(200, 80)
                       | linear_gradient(rgb<0xE0403A>, rgb<0x4060E0>);
        Node n = laid_out(ui, W, H);
        Diff d = compare(dev, n, W, H, colors::black);
        std::printf("  gradient: mean|d|=%.3f max=%d\n", d.mean, d.max);
        check(d.mean < 4.0, "gradient interpolation agrees within tolerance");
    }
    {   // a glow a few steps of 8 bits tall: dithered, each 8x8 block is on average what was asked for, not the nearest step
        const int W = 64, H = 400;
        constexpr auto paper = rgb<0x282C34>;
        const auto faint = [&](float amount) {
            return laid_out(box() | size(64, 400) | linear_gradient(colors::white.fade(0.0154f), colors::white.fade(0.0f)) | dither(amount), W, H);
        };
        const auto worst_block = [&](const Node& n) {
            DrawList dl;
            render::PaintOptions po{};
            po.clear_color = paper;
            render::paint(n, dl, po);
            std::vector<std::uint8_t> px;
            if (!dev.render_offscreen(dl, W, H, paper, px)) return 1e9;
            double worst = 0.0;
            for (int by = 160; by + 8 <= H; by += 8) {   // the slow part of the ramp, a step many rows tall: where bands are seen
                double got = 0.0, want = 0.0;
                for (int y = by; y < by + 8; ++y) {
                    const float t = (static_cast<float>(y) + 0.5f) / static_cast<float>(H), under = mayag::detail::srgb_to_linear(paper.c0);
                    const auto lit = kernel::mix_oklch({0.0154f, 0.0154f, 0.0154f, 0.0154f}, {}, t);
                    want += static_cast<double>(mayag::detail::linear_to_srgb(under * (1.0f - lit.w) + lit.x)) * 255.0 * 8.0;
                    for (int x = 0; x < 8; ++x) got += px[static_cast<std::size_t>((y * W + x) * 4)];
                }
                worst = std::max(worst, std::abs(got - want) / 64.0);
            }
            return worst;
        };
        const Node plain = faint(0.0f), soft = faint(dither_step(paper));
        const double steps = worst_block(plain), smooth = worst_block(soft);
        const Diff d = compare(dev, soft, W, H, paper);
        std::printf("  a faint glow: off by %.2f of a step at worst, dithered %.2f; GPU and CPU max=%d\n", steps, smooth, d.max);
        check(steps > 0.4 && smooth < 0.25, "a faint gradient dithered has no steps");   // (a card's own blend rounds by up to 0.17)
        check(d.max <= 1, "...and the same pattern on the GPU and the CPU");
    }
    {   // a cursor's comet: a quad fading from its head to its tail (the ramp's ends ride in params)
        const int W = 200, H = 80;
        std::vector<Node> layers;
        layers.push_back(quad_node(Vec2{10, 36}, Vec2{180, 10}, Vec2{190, 70}, Vec2{10, 44}, rgb<0x89B4FA>,
                                   rgb<0x89B4FA>.fade(0.002f), Vec2{185, 40}, Vec2{10, 40}));
        auto ui = z(h_list(std::move(layers))) | size(200, 80);
        Node n = laid_out(ui, W, H);
        Diff d = compare(dev, n, W, H, rgb<0x1E1E2E>);
        std::printf("  comet quad: mean|d|=%.3f max=%d\n", d.mean, d.max);
        check(d.mean < 1.0 && d.max <= 24, "a fading quad (the cursor's comet) agrees on GPU and CPU");
    }

    // ── determinism: two GPU renders of one scene are identical ──────────
    section("determinism");
    {
        const int W = 150, H = 100;
        auto ui = h(box() | size(60, 60) | bg(rgb<0xCC5522>) | radius(12),
                    box() | size(60, 60) | bg(rgb<0x22AA88>) | radius(30))
                  | gap(8) | pad(12) | bg(rgb<0x0B0D10>);
        Node n = laid_out(ui, W, H);
        DrawList dl; render::paint(n, dl, {});
        std::vector<std::uint8_t> a, b;
        const bool ra = dev.render_offscreen(dl, W, H, rgb<0x0B0D10>, a);
        const bool rb = dev.render_offscreen(dl, W, H, rgb<0x0B0D10>, b);
        check(ra && rb && a == b, "two GPU renders of the same scene are bit-identical");
    }

    // ── colour emoji on the GPU ──────────────────────────────────────────
    section("colour emoji");
    {
        auto stack = typo::system::default_stack();
        const auto [fi, gid] = stack->resolve(0x1F600);
        if (gid == 0 || stack->face_at(fi) == nullptr ||
            !stack->face_at(fi)->is_color()) {
            std::printf("  (no colour emoji font — skipped)\n");
        } else {
            const int W = 200, H = 90;
            auto ui = v(text_owned("Hi \xF0\x9F\x98\x80") | font(44) | fg(colors::white))
                      | pad(16) | bg(colors::black);
            Node n = ui.build();
            typo::StackMeasurer meas{*stack};
            layout::layout_tree(n, {static_cast<float>(W), static_cast<float>(H)}, meas);
            DrawList dl; typo::StackGlyphRenderer gr{*stack};
            render::PaintOptions po; po.measurer = &meas; po.glyphs = &gr;
            render::paint(n, dl, po);
            dev.sync_atlas(stack->atlas());   // upload coverage + colour planes
            std::vector<std::uint8_t> px;
            const bool ok = dev.render_offscreen(dl, W, H, colors::black, px);
            int coloured = 0;
            for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
                if (std::abs(int(px[i]) - int(px[i + 1])) > 25 ||
                    std::abs(int(px[i + 1]) - int(px[i + 2])) > 25) ++coloured;
            }
            check(ok && coloured > 150,
                  std::string{"GPU renders colour emoji from the RGBA atlas ("} +
                  std::to_string(coloured) + " px)");
        }
    }

    // ── backdrop blur on the GPU ────────────────────────────────────
    //
    // A frosted panel over a hard red|blue seam blends it. The GPU path
    // snapshots the background mid-frame and the shader blurs the snapshot,
    // so the pixel at the seam under the panel carries both colours — the
    // same result the software rasteriser gives.
    section("backdrop blur");
    {
        const int W = 120, H = 120;
        auto ui = z(h(box() | size(60, 120) | bg(rgb<0xFF3020>),
                      box() | size(60, 120) | bg(rgb<0x2040FF>)),
                    box() | size(120, 120) | backdrop_blur(10.0f, 1.0f))
                  | width(120) | height(120);
        Node n = ui.build();
        layout::layout_tree(n, {static_cast<float>(W), static_cast<float>(H)},
                            layout::default_measurer());
        DrawList dl; render::paint(n, dl, {});
        std::vector<std::uint8_t> px;
        const bool ok = dev.render_offscreen(dl, W, H, colors::black, px);
        auto at = [&](int x, int y) {
            const std::size_t i = (static_cast<std::size_t>(y) * W + x) * 4;
            return std::array<int, 3>{px[i], px[i + 1], px[i + 2]};
        };
        const auto mid = at(60, 60);
        check(ok, "the GPU backdrop frame rendered");
        check(mid[0] > 40 && mid[2] > 40,
              "GPU frosted glass blends the seam (mid pixel carries red AND blue)");
        // The background outside the panel still rendered — the two-segment
        // split did not clobber it.
        const auto edge = at(10, 10);
        check(edge[0] > 150, "the background survives the backdrop split");
    }

    // ── the parity gate ─────────────────────────────────────────────
    //
    // The checks above are shape-by-shape and forgiving. THIS one is the
    // regression gate for the single-source-of-truth property: a realistic
    // frame, on a NON-BLACK background, exercising every failure mode that
    // once slipped through because each was invisible to the older tests.
    //
    //   * non-black clear   — a linear-vs-sRGB clear mismatch is identical to
    //                         a correct one when the clear is black, which is
    //                         precisely why that bug survived so long;
    //   * light text on dark — catches a missing stem-darkening correction and
    //                         any glyph-quad placement drift;
    //   * dark text on light — the opposite polarity, so a gamma applied with
    //                         the wrong sign cannot pass by symmetry;
    //   * a gradient         — catches interpolation-space divergence;
    //   * translucent overlap — catches gamma-space alpha blending, which only
    //                         shows up where coverage is partial.
    //
    // The tolerance is tight on PURPOSE. GPU and CPU rasterisers differ by a
    // hair at edge pixels (different but equally valid coverage arithmetic), so
    // demanding bit-equality would be wrong. Demanding this much says: nothing
    // SYSTEMATIC differs. A whole-image mean above ~1/255, or any pixel off by
    // more than a third of the range, means a backend has re-derived some part
    // of the pixel program instead of inheriting it from render/kernel.hpp.
    section("parity: one realistic frame, both paths");
    {
        const int W = 420, H = 300;
        const auto bg_color = rgb<0x141821>;   // deliberately NOT black

        auto stack = typo::system::default_stack();

        auto ui = v(
            text<"Light on dark"> | font(18) | fg(rgb<0xF2F5FA>),
            box() | size(400, 44) | radius(12)
                  | linear_gradient(rgb<0x0090FF>, rgb<0xF76B15>, {0, 0}, {1, 0}),
            h(box() | size(120, 40) | radius(10) | bg(rgb<0xF2F5FA>),
              box() | size(120, 40) | radius(10) | bg(rgb<0x5B8CFF>)
                    | opacity(0.55f)) | gap(-40),
            box() | size(400, 44) | radius(8) | bg(rgb<0xF2F5FA>),
            text<"Dark on light"> | font(18) | fg(rgb<0x11151C>),
            box() | size(400, 2) | bg(rgb<0x2A3040>)
        ) | gap(8) | pad(16) | width(420) | height(300);

        Node n = ui.build();
        typo::StackMeasurer measurer{*stack};
        layout::layout_tree(n, {static_cast<float>(W), static_cast<float>(H)}, measurer);

        Diff d = compare(dev, n, W, H, bg_color, stack.get());
        std::printf("  parity: mean|d|=%.3f max=%d over8=%.2f%%\n",
                    d.mean, d.max, d.frac_over8 * 100.0);

        // These bounds sit just above the measured steady state (mean ~0.26,
        // over8 ~1.05%), which is pure edge-pixel disagreement between two
        // legitimate rasterisers. They are deliberately snug: dropping the
        // shader's stem-darkening call — the exact bug that shipped — moves
        // these to ~0.30 / ~1.27% and trips the gate. If a change to
        // render/kernel.hpp moves them, that is expected and BOTH paths moved
        // together; if only one moved, a backend has re-derived the pixel
        // program and that is the failure this test exists to catch.
        check(d.mean < 0.29,
              "GPU and CPU agree on a real frame with text (mean < 0.29/255)");
        check(d.max < 85,
              "no pixel differs systematically (max < 85/255)");
        check(d.frac_over8 < 0.0115,
              "fewer than 1.15% of pixels differ by more than 8/255");

        // Glyphs that come later are all that is sent of the atlas then, and those before stay as they were.
        bool same = true;
        std::string said;
        for (const char* more : {"@", "Qx%", "&jW~", "{}|", "gyp#"}) {
            said += more;
            Node t = (v(text_owned(said) | font(22) | fg(rgb<0xF2F5FA>)) | pad(16) | width(420) | height(120)).build();
            layout::layout_tree(t, {420.0f, 120.0f}, measurer);
            const Diff now = compare(dev, t, 420, 120, bg_color, stack.get());
            same = same && now.mean < 0.29 && now.max < 85;
        }
        check(same, "glyphs added a few at a time are drawn as the CPU draws them");
    }

    // ── coloured text blends as CoreGraphics does ─────────────────────────
    // The reference draws glyphs with an ENCODED-space lerp
    // (Framebuffer::blend_text). A GPU blending in linear light can only
    // approximate that through coverage reshaping, which is exact for grey
    // text on black or white and off by up to ~60/255 for saturated text on
    // a light or coloured backdrop: blue links on white, accent text on a
    // tinted card. With the encoded text pass (a UNORM view of the target)
    // the GPU's edge pixels must match the reference's.
    section("coloured text: encoded-space blend");
    {
        const int W = 420, H = 220;
        auto stack = typo::system::default_stack();
        auto ui = v(
            h(text<"Links and accents"> | font(20) | fg(rgb<0x0060FF>)) | bg(rgb<0xFFFFFF>) | pad(6),
            h(text<"Mauve on base"> | font(20) | fg(rgb<0xCBA6F7>)) | bg(rgb<0x1E1E2E>) | pad(6),
            h(text<"Peach on surface"> | font(20) | fg(rgb<0xFAB387>)) | bg(rgb<0x313244>) | pad(6),
            h(text<"Red on cream"> | font(20) | fg(rgb<0xD20F39>)) | bg(rgb<0xEFF1F5>) | pad(6),
            h(text<"White on blue"> | font(20) | fg(rgb<0xFFFFFF>)) | bg(rgb<0x0060FF>) | pad(6)
        ) | gap(4) | pad(8) | width(420) | height(220);
        Node n = ui.build();
        typo::StackMeasurer measurer{*stack};
        layout::layout_tree(n, {static_cast<float>(W), static_cast<float>(H)}, measurer);
        Diff d = compare(dev, n, W, H, rgb<0x808080>, stack.get());
        std::printf("  coloured text: mean|d|=%.3f max=%d over8=%.2f%%\n",
                    d.mean, d.max, d.frac_over8 * 100.0);
        // The same boxes without their text: what the shapes alone disagree
        // by (edge antialiasing), so the check isolates the TEXT blend.
        auto bare = v(
            h() | bg(rgb<0xFFFFFF>) | pad(6) | height(36), h() | bg(rgb<0x1E1E2E>) | pad(6) | height(36),
            h() | bg(rgb<0x313244>) | pad(6) | height(36), h() | bg(rgb<0xEFF1F5>) | pad(6) | height(36),
            h() | bg(rgb<0x0060FF>) | pad(6) | height(36)
        ) | gap(4) | pad(8) | width(420) | height(220);
        Node nb = bare.build();
        layout::layout_tree(nb, {static_cast<float>(W), static_cast<float>(H)}, measurer);
        const Diff base = compare(dev, nb, W, H, rgb<0x808080>, stack.get());
        std::printf("  boxes only:    mean|d|=%.3f max=%d over8=%.2f%%\n",
                    base.mean, base.max, base.frac_over8 * 100.0);
        // Measured on NVIDIA and lavapipe: with the encoded blend the text
        // adds NOTHING over the boxes' own edge disagreement (max 30 either
        // way, mean slightly lower: glyphs cover some box edges). The
        // linear-light approximation adds +0.27 mean and a 63/255 max.
        check(d.max <= base.max + 4, "text adds no outlier pixels over its backdrops (max)");
        check(d.mean <= base.mean + 0.05, "coloured text matches the reference (mean)");
    }

    // ── subpixel text: the GPU blends per channel as the CPU does ─────────
    // Dual-source blending (source 1 = what each channel keeps). Black text
    // on white is grey at every pixel in greyscale; with an LCD stripe its
    // edges carry colour, and the GPU's must be the CPU's.
    section("subpixel text");
    if (!dev.lcd_text()) {
        std::printf("  (this device cannot blend subpixel text: dual-source blending is off)\n");
    } else {
        const int W = 420, H = 150;
        auto stack = typo::system::default_stack();
        auto ui = v(
            h(text<"Subpixel text on white"> | font(18) | fg(rgb<0x000000>)) | bg(rgb<0xFFFFFF>) | pad(6),
            h(text<"Coloured, on a tint"> | font(18) | fg(rgb<0x0060FF>)) | bg(rgb<0xEFF1F5>) | pad(6),
            h(text<"Light on dark: wWmM 0123"> | font(18) | fg(rgb<0xCBA6F7>)) | bg(rgb<0x1E1E2E>) | pad(6)
        ) | gap(4) | pad(8) | width(420) | height(150);
        Node n = ui.build();
        typo::StackMeasurer measurer{*stack};
        layout::layout_tree(n, {static_cast<float>(W), static_cast<float>(H)}, measurer);
        const Diff grey = compare(dev, n, W, H, rgb<0x808080>, stack.get());
        stack->set_lcd(typo::LcdMode::rgb);
        const Diff lcd = compare(dev, n, W, H, rgb<0x808080>, stack.get());
        std::printf("  greyscale: mean|d|=%.3f max=%d   lcd: mean|d|=%.3f max=%d over8=%.2f%%\n",
                    grey.mean, grey.max, lcd.mean, lcd.max, lcd.frac_over8 * 100.0);
        check(lcd.mean <= grey.mean + 0.05, "subpixel text matches the reference (mean)");
        check(lcd.max <= grey.max + 6, "subpixel text adds no outlier pixels (max)");

        // It really is subpixel: the first row of text carries colour.
        DrawList dl;
        render::PaintOptions po{};
        po.clear_color = rgb<0xFFFFFF>;
        typo::StackGlyphRenderer glyphs{*stack};
        po.measurer = &measurer; po.glyphs = &glyphs;
        render::paint(n, dl, po);
        dev.sync_atlas(stack->atlas());
        std::vector<std::uint8_t> px;
        check(dev.render_offscreen(dl, W, H, rgb<0xFFFFFF>, px), "the GPU renders the frame");
        int coloured = 0;
        for (int y = 14; y < 40; ++y)
            for (int x = 8; x < 200; ++x) {
                const std::uint8_t* p = &px[(static_cast<std::size_t>(y) * W + x) * 4];
                if (std::abs(p[0] - p[2]) > 24) ++coloured;
            }
        check(coloured > 40, "black text on white has coloured edges (" + std::to_string(coloured) + " pixels)");
        stack->set_lcd(typo::LcdMode::off);
    }

    // ── linear-light text (the FreeType look): GPU = CPU ──────────────────
    // Light text's coverage is reshaped (kernel::linear_light_coverage); the
    // software path uses a table encode, the shader the exact curve.
    section("linear-light text");
    {
        const int W = 420, H = 150;
        auto stack = typo::system::default_stack();
        auto ui = v(
            h(text<"Light on dark: wWmM 0123"> | font(15) | fg(rgb<0xFFE6C7>)) | bg(rgb<0x1B0C18>) | pad(6),
            h(text<"Mauve on base gjpqy"> | font(15) | fg(rgb<0xCBA6F7>)) | bg(rgb<0x1E1E2E>) | pad(6),
            h(text<"Dark on light is untouched"> | font(15) | fg(rgb<0x202020>)) | bg(rgb<0xF5F5F5>) | pad(6)
        ) | gap(4) | pad(8) | width(420) | height(150);
        Node n = ui.build();
        typo::StackMeasurer measurer{*stack};
        layout::layout_tree(n, {static_cast<float>(W), static_cast<float>(H)}, measurer);
        stack->set_look(typo::TextLook::portable());
        const Diff grey = compare(dev, n, W, H, rgb<0x808080>, stack.get());
        std::printf("  greyscale: mean|d|=%.3f max=%d over8=%.2f%%\n", grey.mean, grey.max, grey.frac_over8 * 100.0);
        check(grey.mean <= 0.35, "linear-light text matches the reference (mean)");
        check(grey.frac_over8 <= 0.002, "linear-light text: almost no pixel off by more than 8");
        if (dev.lcd_text()) {
            stack->set_lcd(typo::LcdMode::rgb);
            const Diff lcd = compare(dev, n, W, H, rgb<0x808080>, stack.get());
            std::printf("  lcd:       mean|d|=%.3f max=%d over8=%.2f%%\n", lcd.mean, lcd.max, lcd.frac_over8 * 100.0);
            check(lcd.mean <= grey.mean + 0.05, "linear-light subpixel text matches the reference (mean)");
            stack->set_lcd(typo::LcdMode::off);
        }
        stack->set_look(typo::TextLook::standard());
    }

    // ── the pass planner keeps painter order ──────────────────────────────
    section("frame planner");
    {
        render::FramePlanner planner;
        const auto glyph_at = [](DrawList& dl, float x, float y) {
            dl.glyph(Rect{Vec2{x, y}, Vec2{8, 12}}, Rect{Vec2{0, 0}, Vec2{0.01f, 0.01f}}, rgb<0xFFFFFF>);
        };
        // Ten cards, each with a label on top: 2 passes, not 20.
        DrawList cards;
        for (int i = 0; i < 10; ++i) {
            const float y = static_cast<float>(i) * 40.0f;
            cards.fill_rect(Rect{Vec2{0, y}, Vec2{200, 36}}, rgb<0x313244>);
            glyph_at(cards, 10, y + 10);
            glyph_at(cards, 20, y + 10);
        }
        const auto& p = planner.plan(cards, 400, 400, true);
        check(p.passes() == 2, "cards with labels: one shape pass, one text pass");
        check(!p.steps.empty() && p.steps.back().kind == render::PassStep::Kind::text,
              "labels draw after their cards");

        // A shape painted OVER text must stay over it.
        DrawList cover;
        glyph_at(cover, 10, 10);
        cover.fill_rect(Rect{Vec2{0, 0}, Vec2{50, 50}}, rgb<0x000000>);
        const auto& q = planner.plan(cover, 100, 100, true);
        check(q.passes() == 2 && q.steps.front().kind == render::PassStep::Kind::text,
              "a shape over text: text pass first, then the shape");

        // Disjoint text and shapes commute: still 2 passes.
        DrawList apart;
        glyph_at(apart, 10, 10);
        apart.fill_rect(Rect{Vec2{200, 200}, Vec2{50, 50}}, rgb<0x000000>);
        glyph_at(apart, 300, 300);
        check(planner.plan(apart, 400, 400, true).passes() == 2, "disjoint items commute");

        // Without a UNORM view everything is one pass, in list order.
        check(planner.plan(cards, 400, 400, false).passes() == 1, "no text view: one pass");

        // Every instance drawn exactly once.
        std::vector<int> seen(cards.size(), 0);
        const auto& c = planner.plan(cards, 400, 400, true);
        for (const auto& r : c.runs) for (std::uint32_t k = 0; k < r.count; ++k) ++seen[r.first + k];
        bool once = true;
        for (int s : seen) once = once && s == 1;
        check(once, "every instance is drawn exactly once");

        // The pruned overlap scan gives the layers the plain rule does: each
        // instance above everything earlier it overlaps. Random stacks of
        // cards, text and covers, checked against every pair -- and of strips
        // across the target, on the lines between its bands of tiles and off
        // them (a wide box is kept by the band, and one over a whole band is its floor).
        std::uint32_t seed = 12345;
        const auto rnd = [&](int n) { seed = seed * 1664525u + 1013904223u; return static_cast<float>((seed >> 8) % static_cast<std::uint32_t>(n)); };
        bool same = true;
        for (int round = 0; round < 300 && same; ++round) {
            DrawList dl;
            const int n = 5 + static_cast<int>(rnd(200));
            for (int i = 0; i < n; ++i) {
                if (round % 2 == 1 && rnd(8) < 0.5f) {
                    const float x = rnd(3) < 0.5f ? rnd(60) : 0.0f, y = rnd(12) * 32.0f + (rnd(3) < 0.5f ? rnd(9) : 0.0f);
                    dl.fill_rect(Rect{Vec2{x, y}, Vec2{rnd(3) < 0.5f ? 280 + rnd(120) : 400.0f, 32.0f * (1 + rnd(3)) + (rnd(3) < 0.5f ? rnd(7) : 0.0f)}},
                                 rgb<0x181825>);
                }
                else if (rnd(3) > 0.5f) glyph_at(dl, rnd(300), rnd(300));
                else dl.fill_rect(Rect{Vec2{rnd(300), rnd(300)}, Vec2{4 + rnd(120), 4 + rnd(60)}}, rgb<0x313244>);
            }
            const auto& in = dl.instances();
            const auto box = [&](std::size_t i) {
                const float pad = ink_pad(in[i]);
                const float x0 = std::max(in[i].rect.x - pad, 0.0f), y0 = std::max(in[i].rect.y - pad, 0.0f);
                return std::array<float, 4>{x0, y0, std::min(in[i].rect.x + in[i].rect.z + pad, 400.0f), std::min(in[i].rect.y + in[i].rect.w + pad, 400.0f)};
            };
            const auto text = [&](std::size_t i) { return in[i].kind == static_cast<std::uint32_t>(ShapeKind::glyph); };
            std::vector<int> want(in.size(), 0);
            for (std::size_t i = 0; i < in.size(); ++i) {
                const auto layer = [&](bool as_text) {
                    int need = as_text ? 1 : 0;
                    const auto a = box(i);
                    for (std::size_t j = 0; j < i; ++j) {
                        const auto b = box(j);
                        if (b[0] >= a[2] || b[2] <= a[0] || b[1] >= a[3] || b[3] <= a[1]) continue;
                        need = std::max(need, want[j] + (((want[j] & 1) != 0) == as_text ? 0 : 1));
                    }
                    return need;
                };
                want[i] = layer(text(i));
                if (text(i) && want[i] > render::FramePlanner::max_text_layer) want[i] = layer(false);
            }
            const auto& pl = planner.plan(dl, 400, 400, true);
            std::vector<std::size_t> order, expect;
            for (const auto& r : pl.runs) for (std::uint32_t k = 0; k < r.count; ++k) order.push_back(r.first + k);
            for (int L = 0; L <= *std::max_element(want.begin(), want.end()); ++L)
                for (std::size_t i = 0; i < in.size(); ++i) if (want[i] == L) expect.push_back(i);
            same = order == expect;
        }
        check(same, "the pruned planner draws in the order the plain rule gives (300 random frames)");
    }

    // ── a line of glyphs, a row of shapes: placed as one ─────────────────
    section("frame planner: groups");
    {
        render::FramePlanner planner;
        std::uint32_t seed = 4242;
        std::uint64_t rec_ids = 0;   // each recording its own name, as a painter gives them
        const auto rnd = [&](int n) { seed = seed * 1664525u + 1013904223u; return static_cast<float>((seed >> 8) % static_cast<std::uint32_t>(n)); };
        const auto glyph_at = [](DrawList& dl, float x, float y) {
            dl.glyph(Rect{Vec2{x, y}, Vec2{8, 12}}, Rect{Vec2{0, 0}, Vec2{0.01f, 0.01f}}, rgb<0xFFFFFF>);
        };
        bool once = true, order = true, classes = true, told = true, roomy = true;
        std::size_t grouped = 0, entries = 0;
        for (int round = 0; round < 300 && once && order && classes; ++round) {
            // recordings as a painter makes them: rows of text (some on cell
            // backgrounds), strips of many bars, and a mix
            std::vector<DrawList::Recording> recs(6);
            DrawList scratch;
            for (auto& rec : recs) {
                const std::size_t from = scratch.size();
                switch (static_cast<int>(rnd(3))) {
                    case 0: {
                        if (rnd(2) > 0.5f) scratch.fill_rect(Rect{Vec2{rnd(60), 0}, Vec2{40 + rnd(80), 14}}, rgb<0x313244>);
                        const int n = 2 + static_cast<int>(rnd(40));
                        for (int i = 0; i < n; ++i) glyph_at(scratch, static_cast<float>(i) * 8.0f, rnd(3));
                        if (rnd(3) < 0.5f) scratch.fill_rect(Rect{Vec2{rnd(60), 12}, Vec2{60, 1}}, rgb<0xFF0000>);   // an underline, over the text
                    } break;
                    case 1: {
                        const int n = 64 + static_cast<int>(rnd(60));
                        for (int i = 0; i < n; ++i) scratch.fill_rect(Rect{Vec2{rnd(30), rnd(200)}, Vec2{2 + rnd(20), 2}}, rgb<0x45475A>);
                    } break;
                    default: {
                        const int n = 1 + static_cast<int>(rnd(12));
                        for (int i = 0; i < n; ++i) {
                            if (rnd(2) > 0.5f) glyph_at(scratch, rnd(120), rnd(40));
                            else scratch.fill_rect(Rect{Vec2{rnd(120), rnd(40)}, Vec2{4 + rnd(50), 4 + rnd(20)}}, rgb<0x313244>);
                        }
                    } break;
                }
                scratch.record_since(from, scratch.clip(), rec, ++rec_ids);
            }
            DrawList dl;
            const int n = 4 + static_cast<int>(rnd(30));
            for (int i = 0; i < n; ++i) {
                const bool clip = rnd(5) < 0.5f;
                if (clip) dl.push_clip(Rect{Vec2{rnd(200), rnd(200)}, Vec2{40 + rnd(200), 40 + rnd(200)}});
                switch (static_cast<int>(rnd(6))) {
                    case 0: glyph_at(dl, rnd(300), rnd(300)); break;
                    case 1: dl.fill_rect(Rect{Vec2{rnd(300), rnd(300)}, Vec2{4 + rnd(120), 4 + rnd(60)}}, rgb<0x313244>); break;
                    case 2: {   // a strip of bars, pushed at once
                        std::vector<DrawList::RectFill> bars(static_cast<std::size_t>(40 + rnd(80)));
                        for (auto& bar : bars) bar = {Rect{Vec2{rnd(20), rnd(150)}, Vec2{1 + rnd(12), 2}}, rgb<0x89B4FA>};
                        dl.fill_rects(bars, Vec2{rnd(300), rnd(200)});
                    } break;
                    case 3: if (rnd(4) < 0.5f) dl.backdrop(Rect{Vec2{rnd(300), rnd(300)}, Vec2{60, 40}}, 4.0f, 1.0f, 1.0f, {}); break;
                    default: dl.replay(recs[static_cast<std::size_t>(rnd(6))], Vec2{rnd(250), rnd(330)}); break;
                }
                if (clip) dl.pop_clip();
            }
            for (const auto& g : dl.groups()) { grouped += g.count; ++entries; }
            const auto& in = dl.instances();
            std::vector<std::uint32_t> batch(in.size(), 0);
            for (std::uint32_t b = 0; b < dl.batches().size(); ++b)
                for (std::uint32_t k = 0; k < dl.batches()[b].count; ++k) batch[dl.batches()[b].first + k] = b;
            const auto box = [&](std::size_t i) {
                float pad = ink_pad(in[i]);
                if (in[i].kind == static_cast<std::uint32_t>(ShapeKind::backdrop)) pad = kernel::backdrop_reach(in[i].params.x);
                std::array<float, 4> r{in[i].rect.x - pad, in[i].rect.y - pad, in[i].rect.x + in[i].rect.z + pad, in[i].rect.y + in[i].rect.w + pad};
                const Rect& c = dl.batches()[batch[i]].clip;
                if (c.size.x < 1e8f && c.size.y < 1e8f && c.size.x > 0.0f && c.size.y > 0.0f) {
                    r[0] = std::max(r[0], c.left()); r[1] = std::max(r[1], c.top());
                    r[2] = std::min(r[2], c.right()); r[3] = std::min(r[3], c.bottom());
                }
                return std::array<float, 4>{std::max(r[0], 0.0f), std::max(r[1], 0.0f), std::min(r[2], 400.0f), std::min(r[3], 400.0f)};
            };
            const auto text = [&](std::size_t i) { return in[i].kind == static_cast<std::uint32_t>(ShapeKind::glyph); };
            const auto& pl = planner.plan(dl, 400, 400, true);
            std::vector<int> at(in.size(), -1);
            int pos = 0;
            bool fell = false;
            for (const auto& st : pl.steps)
                for (std::uint32_t r = st.runs_begin; r < st.runs_end; ++r)
                    for (std::uint32_t k = 0; k < pl.runs[r].count; ++k) {
                        const std::size_t i = pl.runs[r].first + k;
                        once = once && at[i] < 0;
                        at[i] = pos++;
                        // (what the GPU is given of the target for this run's pass holds all of it)
                        const auto b = box(i);
                        const auto& run = pl.runs[r];
                        roomy = roomy && (b[2] <= b[0] || b[3] <= b[1] || (run.x0 <= b[0] && run.y0 <= b[1] && run.x1 >= b[2] && run.y1 >= b[3]));
                        // a shape never draws through the text view; a glyph only with the shapes past the last text layer
                        if (st.kind == render::PassStep::Kind::text) classes = classes && text(i);
                        else if (text(i)) { classes = classes && pl.passes() > render::FramePlanner::max_text_layer; fell = true; }
                    }
            told = told && (!fell || pl.fell_back);
            // (one its clip hides altogether may be left out)
            for (std::size_t i = 0; i < in.size(); ++i) {
                const auto b = box(i);
                once = once && (at[i] >= 0 || b[2] <= b[0] || b[3] <= b[1]);
            }
            // what the picture depends on: of two that overlap, the later one draws later
            for (std::size_t j = 0; j < in.size() && once && order; ++j) {
                const auto b = box(j);
                if (b[2] <= b[0] || b[3] <= b[1]) continue;
                for (std::size_t i = 0; i < j; ++i) {
                    const auto a = box(i);
                    if (a[0] >= b[2] || a[2] <= b[0] || a[1] >= b[3] || a[3] <= b[1] || a[2] <= a[0] || a[3] <= a[1]) continue;
                    if (at[i] > at[j]) { order = false; break; }
                }
            }
        }
        check(grouped > 10000 && entries > 500, "replayed rows of text and strips of bars are known as groups");
        check(once, "with groups: every instance that shows is drawn exactly once");
        check(order, "with groups: of two instances that overlap, the later draws later (300 random frames)");
        check(classes, "with groups: glyphs in text passes, shapes in shape passes");
        check(roomy, "with groups: what a run draws is in what it says it covers");
        check(told, "with groups: a plan that draws a glyph with the shapes says so (fell_back: no boxes for that frame)");

        // a terminal: every row replayed, each its backgrounds then its text -- still two passes
        std::vector<DrawList::Recording> rows(40);
        DrawList scratch;
        for (auto& rec : rows) {
            const std::size_t from = scratch.size();
            scratch.fill_rect(Rect{Vec2{40, 0}, Vec2{80, 16}}, rgb<0x313244>);
            for (int c = 0; c < 100; ++c) glyph_at(scratch, static_cast<float>(c) * 8.0f, 2.0f);
            scratch.record_since(from, scratch.clip(), rec, ++rec_ids);
        }
        DrawList term;
        term.fill_rect(Rect{Vec2{0, 0}, Vec2{800, 640}}, rgb<0x1E1E2E>);
        for (int r = 0; r < 40; ++r) term.replay(rows[static_cast<std::size_t>(r)], Vec2{0.0f, static_cast<float>(r) * 16.0f});
        check(term.groups().size() == 40 && planner.plan(term, 800, 640, true).passes() == 2, "a screen of replayed rows: 40 lines, two passes");

        // a header whose words have a shape over them, above a page: that third pass is the header's, and says so
        DrawList page;
        page.fill_rect(Rect{Vec2{0, 0}, Vec2{800, 640}}, rgb<0x1E1E2E>);
        glyph_at(page, 20.0f, 10.0f);
        page.fill_rect(Rect{Vec2{18, 14}, Vec2{12, 2}}, rgb<0xFF0000>);
        for (int c = 0; c < 90; ++c) glyph_at(page, 20.0f + static_cast<float>(c) * 8.0f, 300.0f);
        const auto& three = planner.plan(page, 800, 640, true);
        bool above = three.passes() == 3;
        for (std::uint32_t r = three.steps.back().runs_begin; r < three.steps.back().runs_end; ++r) above = above && three.runs[r].y1 < 32.0f;
        check(above, "a pass over a header's words reaches no further than the header");
    }

    // ── what a list knows of itself: spans, and the storage it was in ────
    section("draw list spans");
    {
        std::uint32_t seed = 99;
        std::uint64_t rec_ids = 0;
        const auto rnd = [&](int n) { seed = seed * 1664525u + 1013904223u; return static_cast<int>((seed >> 8) % static_cast<std::uint32_t>(n)); };
        std::vector<DrawList::Recording> rows(40);
        {
            DrawList scratch;
            for (int r = 0; r < 40; ++r) {
                const std::size_t from = scratch.size();
                if (r % 5 == 0) scratch.fill_rect(Rect{Vec2{40, 0}, Vec2{80, 16}}, rgb<0x313244>);
                for (int c = 0; c < 60; ++c)
                    scratch.glyph(Rect{Vec2{static_cast<float>(c) * 8.0f, 1.0f + static_cast<float>((c + r) % 3)}, Vec2{8, 12}}, Rect{Vec2{0, 0}, Vec2{0.01f, 0.01f}}, rgb<0xFFFFFF>);
                scratch.record_since(from, scratch.clip(), rows[static_cast<std::size_t>(r)], ++rec_ids);
            }
        }
        // a frame: the rows from `scroll` on, row `loose` pushed instance by instance, a cursor over them
        const auto frame = [&](DrawList& dl, int scroll, int loose, bool replayed) {
            dl.clear();
            dl.fill_rect(Rect{Vec2{0, 0}, Vec2{800, 640}}, rgb<0x000000>);
            for (int r = 0; r < 40; ++r) {
                const auto& rec = rows[static_cast<std::size_t>((r + scroll) % 40)];
                const Vec2 d{0.0f, static_cast<float>(r) * 16.0f};
                if (replayed && r != loose) dl.replay(rec, d);
                else dl.push_text_run(rec.instances.data(), rec.instances.size(), d);
            }
            dl.fill_rect(Rect{Vec2{100, 100}, Vec2{8, 16}}, rgb<0xFFFFFF>);
        };
        const auto bytes_equal = [](const DrawList& a, const DrawList& b) {
            return a.size() == b.size() && (a.empty() || std::memcmp(a.instances().data(), b.instances().data(), a.size() * sizeof(Instance)) == 0);
        };
        DrawList a, b, plain;
        frame(a, 0, -1, true);
        frame(b, 0, -1, true);
        frame(plain, 0, -1, false);
        std::vector<DrawList::Range> changed;
        a.diff(b, changed);
        check(a.same_as(b) && changed.empty() && !a.spans().empty(), "two frames of the same replays: the same, and nothing to send");
        check(a.same_as(plain) && plain.same_as(a), "...and the same as one pushed instance by instance");
        frame(b, 1, -1, true);
        check(!a.same_as(b), "a frame scrolled by a row is another");

        // a list filled frame after frame, trading storage with the window's
        // as a window does: what it finds lying in its storage is what a
        // fresh list is given, and diff() misses nothing that changed
        DrawList dl, last;
        bool same = true, exact = true;
        std::size_t found = 0;
        for (int t = 0; t < 1500 && same && exact; ++t) {
            const int scroll = rnd(6) == 0 ? rnd(3) : 0, loose = rnd(3) == 0 ? rnd(50) - 5 : -1;
            const bool replayed = rnd(9) != 0;
            frame(dl, scroll, loose, replayed);
            DrawList fresh;
            frame(fresh, scroll, loose, replayed);
            same = bytes_equal(dl, fresh) && dl.same_batches(fresh) && dl.same_as(fresh);
            dl.diff(last, changed);
            std::vector<char> told(dl.size(), 0);
            for (const auto& r : changed) for (std::uint32_t k = 0; k < r.count; ++k) told[r.first + k] = 1;
            for (std::size_t k = 0; k < dl.size() && exact; ++k)
                exact = told[k] != 0 || (k < last.size() && std::memcmp(&dl.instances()[k], &last.instances()[k], sizeof(Instance)) == 0);
            exact = exact && dl.same_as(last) == (bytes_equal(dl, last) && dl.same_batches(last));
            found += dl.spans().size();
            if (rnd(5) != 0) last.swap_commands(dl);   // presented; else skipped as the same picture, or dropped
            if (rnd(40) == 0) { DrawList copy = dl; dl = copy; }
            if (rnd(50) == 0 && dl.instances().capacity() < 100000) dl.reserve(dl.instances().capacity() + 1000);
        }
        check(same && found > 0, "a list filled over what its storage held is byte for byte a fresh one (1500 frames)");
        check(exact, "diff tells every instance that changed, same_as agrees with the bytes");
    }

    // ── a recording replayed is the pushes it stands for ───────────────
    section("draw list recordings");
    {
        std::uint32_t seed = 777;
        const auto rnd = [&](int n) { seed = seed * 1664525u + 1013904223u; return static_cast<float>((seed >> 8) % static_cast<std::uint32_t>(n)); };
        bool same = true, covers = true;
        for (int round = 0; round < 400 && same && covers; ++round) {
            const Vec2 d{rnd(3) - 1.0f, rnd(40) - 20.0f};
            const std::uint32_t s0 = seed;
            // the same random drawing at an offset, inside an outer clip
            const auto draw = [&](DrawList& dl, Vec2 o) {
                seed = s0;
                const int n = 1 + static_cast<int>(rnd(30));
                for (int i = 0; i < n; ++i) {
                    const Vec2 at{100 + rnd(100) + o.x, 100 + rnd(100) + o.y};
                    switch (static_cast<int>(rnd(6))) {
                        case 0: dl.line(at, Vec2{at.x + 9, at.y + 4}, 1.0f, rgb<0xFF0000>); break;
                        case 1: dl.glyph(Rect{at, Vec2{8, 12}}, Rect{Vec2{0, 0}, Vec2{0.01f, 0.01f}}, rgb<0xFFFFFF>); break;
                        case 2: dl.push_clip(Rect{at, Vec2{30, 30}}); dl.fill_rect(Rect{at, Vec2{50, 9}}, rgb<0x00FF00>); dl.pop_clip(); break;
                        case 3: dl.backdrop(Rect{at, Vec2{20, 20}}, 4.0f, 1.0f, 1.0f, {}); break;
                        case 4: dl.textured(Rect{at, Vec2{10, 10}}, Rect{0, 0, 1, 1}, 3); break;
                        default: dl.fill_rect(Rect{at, Vec2{12, 7}}, rgb<0x3344FF>); break;
                    }
                }
            };
            DrawList a, b, first;
            const Rect clip1{Vec2{0, 0}, Vec2{500, 500}}, clip2{Vec2{0, 0}, Vec2{600, 700}};
            for (DrawList* l : {&a, &b, &first}) { l->set_text_backdrop(rgb<0x101010>); l->fill_rect(Rect{Vec2{0, 0}, Vec2{9, 9}}, rgb<0x111111>); }
            first.push_clip(clip1);
            DrawList::Recording rec;
            const std::size_t from = first.size();
            draw(first, Vec2{});
            first.record_since(from, first.clip(), rec);
            a.push_clip(clip2);
            draw(a, d);
            a.pop_clip();
            b.push_clip(clip2);
            b.replay(rec, d);
            b.pop_clip();
            same = a.same_as(b);
            // and what a glyph drawn next is told of its backdrop
            for (int i = 0; i < 20; ++i) {
                const Rect g{Vec2{90 + rnd(130), 90 + rnd(130)}, Vec2{8, 12}};
                a.glyph(g, Rect{}, rgb<0xFFFFFF>);
                b.glyph(g, Rect{}, rgb<0xFFFFFF>);
            }
            covers = a.same_as(b);
        }
        check(same, "a replay moved and re-clipped equals drawing it there (400 random recordings)");
        check(covers, "...and hides the backdrop from the glyphs after it alike");
        DrawList frost;
        frost.fill_rect(Rect{Vec2{0, 0}, Vec2{9, 9}}, rgb<0x111111>);
        const bool none = !frost.has_backdrop();
        frost.backdrop(Rect{Vec2{0, 0}, Vec2{20, 20}}, 4.0f, 1.0f, 1.0f, {});
        frost.fill_rect(Rect{Vec2{0, 0}, Vec2{9, 9}}, rgb<0x111111>);
        check(none && frost.has_backdrop(), "has_backdrop sees frosted glass between other batches");
    }

    // ── recordings that stay out of the list ────────────────────────────
    section("recordings kept away");
    {
        std::uint32_t seed = 31337;
        std::uint64_t rec_ids = 0;
        const auto rnd = [&](int n) { seed = seed * 1664525u + 1013904223u; return static_cast<int>((seed >> 8) % static_cast<std::uint32_t>(n)); };
        const auto frnd = [&](int n) { return static_cast<float>(rnd(n)); };
        const int W = 320, H = 240;
        const Color<Srgb> clear = rgb<0x0B0D10>;
        const Color<Srgb> inks[4] = {rgb<0xF38BA8>, rgb<0xA6E3A1>, rgb<0x89B4FA>, rgb<0xF9E2AF>};
        // a recording as a painter makes one: a row of text on cells, a
        // strip of bars, lines and textures, glass (which never stays), few
        // instances (which are not worth keeping), a clip of its own
        const auto record = [&](DrawList::Recording& rec) {
            DrawList scratch;
            scratch.push_clip(Rect{Vec2{0, 0}, Vec2{static_cast<float>(W), static_cast<float>(H)}});
            const std::size_t from = scratch.size();
            const int kind = rnd(8);
            if (kind <= 2) {
                if (rnd(2) == 0) scratch.fill_rect(Rect{Vec2{frnd(60), 0}, Vec2{40 + frnd(80), 14}}, rgb<0x313244>);
                const int n = 24 + rnd(30);
                for (int i = 0; i < n; ++i)
                    scratch.fill_rect(Rect{Vec2{static_cast<float>(i) * 6.0f + 0.25f * frnd(4), 2.0f + frnd(3)}, Vec2{4, 9}}, inks[rnd(4)], Corners{1.5f});
                if (rnd(3) == 0) scratch.line(Vec2{2, 12.5f}, Vec2{60 + frnd(80), 12.5f}, 1.0f, rgb<0xFF0000>);
            } else if (kind == 3) {
                std::vector<DrawList::RectFill> bars(static_cast<std::size_t>(30 + rnd(60)));
                for (auto& bar : bars) bar = {Rect{Vec2{frnd(20), frnd(120)}, Vec2{1 + frnd(12), 2}}, inks[rnd(4)].fade(0.6f)};
                scratch.fill_rects(bars, Vec2{0, 0});
            } else if (kind == 4) {
                for (int i = 0; i < 30; ++i) scratch.fill_rect(Rect{Vec2{frnd(100), frnd(30)}, Vec2{6, 6}}, inks[rnd(4)]);
                scratch.backdrop(Rect{Vec2{10, 4}, Vec2{40, 20}}, 3.0f, 1.0f, 1.0f, {});
            } else if (kind == 5) {
                const int n = 1 + rnd(12);
                for (int i = 0; i < n; ++i) scratch.fill_rect(Rect{Vec2{frnd(100), frnd(30)}, Vec2{8, 5}}, inks[rnd(4)]);
            } else if (kind == 6) {
                scratch.push_clip(Rect{Vec2{10, 0}, Vec2{70, 12}});
                for (int i = 0; i < 30; ++i) scratch.fill_rect(Rect{Vec2{frnd(120), frnd(20)}, Vec2{9, 4}}, inks[rnd(4)]);
                scratch.pop_clip();
                for (int i = 0; i < 6; ++i) scratch.fill_rect(Rect{Vec2{frnd(120), 14 + frnd(6)}, Vec2{9, 4}}, inks[rnd(4)]);
            } else {
                for (int i = 0; i < 26; ++i) {
                    const Vec2 at{frnd(110), frnd(24)};
                    if (i % 3 == 0) scratch.line(at, Vec2{at.x + 9, at.y + 4}, 1.0f + 0.5f * frnd(3), inks[rnd(4)]);
                    else scratch.stroke_rect(Rect{at, Vec2{12, 8}}, 1.0f, inks[rnd(4)], Corners{2.0f});
                }
            }
            scratch.record_since(from, scratch.clip(), rec, ++rec_ids);
        };
        std::vector<std::shared_ptr<DrawList::Recording>> recs(14);
        for (auto& r : recs) { r = std::make_shared<DrawList::Recording>(); record(*r); }
        // one frame, by a script both lists follow
        struct Op { int what; int rec; Vec2 at; int ink; bool clip; Rect box; };
        const auto script = [&] {
            std::vector<Op> ops(static_cast<std::size_t>(6 + rnd(24)));
            for (Op& o : ops)
                o = {rnd(7), rnd(static_cast<int>(recs.size())), Vec2{frnd(200) - 20.0f, frnd(220) - 16.0f}, rnd(4), rnd(6) == 0,
                     Rect{Vec2{frnd(120), frnd(100)}, Vec2{60 + frnd(200), 40 + frnd(140)}}};
            return ops;
        };
        // what a memo subtree that changed does: painted into the list,
        // recorded there, and (where the list keeps recordings away) put away
        const auto paint_anew = [&](DrawList& dl, const Op& o) {
            std::uint32_t s = static_cast<std::uint32_t>(o.rec * 7919 + o.ink * 104729 + 17);
            const auto r = [&](int n) { s = s * 1664525u + 1013904223u; return static_cast<float>((s >> 8) % static_cast<std::uint32_t>(n)); };
            const std::size_t from = dl.size();
            const DrawList::Mark m = dl.mark();
            const int n = 10 + static_cast<int>(r(40));   // some worth keeping, some not
            for (int i = 0; i < n; ++i) {
                const Vec2 at{o.at.x + r(140), o.at.y + r(18)};
                if (i % 7 == 3) dl.line(at, Vec2{at.x + 9, at.y + 4}, 1.0f, inks[static_cast<int>(r(4))]);
                else dl.fill_rect(Rect{at, Vec2{5, 8}}, inks[static_cast<int>(r(4))], Corners{1.0f});
            }
            auto fresh = std::make_shared<DrawList::Recording>();
            dl.record_since(from, dl.clip(), *fresh, ++rec_ids);
            if (!dl.put_away(m, fresh)) dl.mark_recorded(from, *fresh);
        };
        const auto fill = [&](DrawList& dl, const std::vector<Op>& ops, bool shared) {
            dl.clear();
            dl.fill_rect(Rect{Vec2{0, 0}, Vec2{static_cast<float>(W), static_cast<float>(H)}}, rgb<0x1E1E2E>);
            for (const Op& o : ops) {
                if (o.clip) dl.push_clip(o.box);
                switch (o.what) {
                    case 0: dl.fill_rect(Rect{o.at, Vec2{30, 12}}, inks[o.ink].fade(0.7f)); break;
                    case 1: dl.line(o.at, Vec2{o.at.x + 30, o.at.y + 9}, 1.5f, inks[o.ink]); break;
                    case 2: paint_anew(dl, o); break;
                    default:
                        if (shared) dl.replay(recs[static_cast<std::size_t>(o.rec)], o.at);
                        else dl.replay(*recs[static_cast<std::size_t>(o.rec)], o.at);
                        break;
                }
                if (o.clip) dl.pop_clip();
            }
        };
        render::FramePlanner pa;
        DrawList away, plain, last_away;
        away.keep_away(true);
        last_away.keep_away(true);
        std::vector<std::uint8_t> ga, gb, glast, gp;
        backend::VulkanDevice in_part;   // draws of every frame what the boxes tell, over the one before
        in_part.set_partial(true);
        bool parts = in_part.init_offscreen();
        std::vector<DrawList::Range> changed;
        std::vector<render::DamageBox> boxes;
        bool settled = true, planned = true, pixels = true, told = true, bounded = true, still = true;
        std::size_t kept = 0, in_list = 0, boxed = 0, skipped = 0, retyped = 0;
        std::vector<Op> ops;
        for (int t = 0; t < 260 && settled && planned && pixels && told && bounded && still; ++t) {
            // most frames are the last one with a little changed: a row moved, one more, one less, another recording
            if (t == 0 || rnd(8) == 0) ops = script();
            else {
                const int edits = 1 + rnd(3);
                for (int e = 0; e < edits && !ops.empty(); ++e) {
                    Op& o = ops[static_cast<std::size_t>(rnd(static_cast<int>(ops.size())))];
                    switch (rnd(5)) {
                        case 0: o.at.y += frnd(5) - 2.0f; break;
                        case 1: o.rec = rnd(static_cast<int>(recs.size())); break;
                        case 2: o.what = rnd(7); break;
                        case 3: for (Op& x : ops) x.at.y -= 16.0f; break;   // the screen moved up a line
                        default: break;   // the very same frame
                    }
                }
                if (rnd(12) == 0) {   // a recording painted anew, as a typed key makes of its row
                    auto& r = recs[static_cast<std::size_t>(rnd(static_cast<int>(recs.size())))];
                    r = std::make_shared<DrawList::Recording>();
                    record(*r);
                } else if (rnd(6) == 0) {   // ...or the same row with one cell another colour: as long as it was
                    auto& r = recs[static_cast<std::size_t>(rnd(static_cast<int>(recs.size())))];
                    auto typed = std::make_shared<DrawList::Recording>(*r);
                    typed->id = ++rec_ids;
                    Instance& one = typed->instances[static_cast<std::size_t>(rnd(static_cast<int>(typed->instances.size())))];
                    one.color = {one.color.y, one.color.z, one.color.x, one.color.w};
                    r = std::move(typed);
                    ++retyped;
                }
            }
            fill(away, ops, true);
            fill(plain, ops, false);
            for (const auto& s : away.spans()) (s.away != 0 ? kept : in_list) += s.count;
            // the list it stands for
            DrawList whole;
            whole.assign_from(away);
            whole.settle();
            settled = whole.same_as(plain) && plain.same_as(whole) && !whole.any_away() && away.size() == plain.size() && away.same_batches(plain) &&
                      (whole.empty() || std::memcmp(whole.instances().data(), plain.instances().data(), whole.size() * sizeof(Instance)) == 0);
            for (std::size_t i = 0; i < plain.size() && settled; ++i) {
                const Instance v = away.at(i);
                settled = std::memcmp(&v, &plain.instances()[i], sizeof(Instance)) == 0;
            }
            // planned alike -- by a planner that has planned every frame so
            // far (and takes the last plan where the list places what the
            // last one did) as by one that sees this list first
            render::FramePlanner pb;
            const render::FramePlan& xa = pa.plan(away, W, H, true);
            const render::FramePlan& xb = pb.plan(plain, W, H, true);
            planned = xa.steps.size() == xb.steps.size() && xa.runs.size() == xb.runs.size();
            for (std::size_t i = 0; i < xa.runs.size() && planned; ++i)
                planned = xa.runs[i].first == xb.runs[i].first && xa.runs[i].count == xb.runs[i].count && xa.runs[i].batch == xb.runs[i].batch;
            for (std::size_t i = 0; i < xa.steps.size() && planned; ++i)
                planned = xa.steps[i].kind == xb.steps[i].kind && xa.steps[i].runs_begin == xb.steps[i].runs_begin && xa.steps[i].runs_end == xb.steps[i].runs_end;
            // drawn alike, to the bit
            pixels = dev.render_offscreen(away, W, H, clear, ga) && dev.render_offscreen(plain, W, H, clear, gb) && ga == gb;
            if (t > 0) {
                // what a window sends of it: every instance in the list that
                // the last list did not hold there is told
                away.diff(last_away, changed);
                std::vector<char> is(away.size(), 0);
                for (const auto& r : changed) for (std::uint32_t k = 0; k < r.count; ++k) is[r.first + k] = 1;
                for (std::size_t k = 0; k < away.size() && told; ++k) {
                    if (is[k] != 0 || away.away_at(k) != nullptr) continue;
                    told = k < last_away.size() && last_away.away_at(k) == nullptr &&
                           std::memcmp(&away.instances()[k], &last_away.instances()[k], sizeof(Instance)) == 0;
                }
                const bool same_list = away.same_as(last_away);
                still = !same_list || ga == glast;
                if (same_list) ++skipped;
                // and the boxes it tells the compositor hold every pixel that changed
                const bool some = render::damage(away, last_away, changed, W, H, boxes, t % 3 == 0 ? 8 : backend::VulkanDevice::kParts);
                parts = parts && in_part.render_offscreen(away, W, H, clear, gp, some ? &boxes : nullptr) && gp == ga;
                if (some) {
                    ++boxed;
                    for (int y = 0; y < H && bounded; ++y)
                        for (int x = 0; x < W && bounded; ++x) {
                            const std::size_t p = (static_cast<std::size_t>(y) * W + static_cast<std::size_t>(x)) * 4;
                            if (std::memcmp(&ga[p], &glast[p], 4) == 0) continue;
                            bool in = false;
                            for (const auto& bx : boxes) in = in || (x >= bx.x0 && x < bx.x1 && y >= bx.y0 && y < bx.y1);
                            bounded = in;
                        }
                }
            }
            else parts = parts && in_part.render_offscreen(away, W, H, clear, gp) && gp == ga;
            glast = ga;
            last_away.swap_commands(away);
        }
        check(kept > 20000 && in_list > 500, "recordings worth a draw stay away; small ones and glass go into the list");
        check(settled, "a list with recordings away, settled, is the list of the same replays byte for byte");
        check(planned, "...and is planned as that list is");
        check(pixels, "...and the GPU draws both to the same bits (260 frames: moved, re-clipped, lines, strokes)");
        check(told, "diff tells every instance in the list the last list did not hold there");
        check(still && skipped > 0, "lists that are the same draw the same picture");
        check(bounded && boxed > 20 && retyped > 10, "damage holds every pixel that differs from the frame before");
        check(parts, "a frame drawn in part, over the one before, is the frame drawn whole");

        // letters that rain: in every row one comes, one goes or one is another
        // colour, over a paper seen through, and the row is recorded anew
        backend::VulkanDevice rain;
        rain.set_partial(true);
        bool same_rain = rain.init_offscreen(), all_told = true;
        double most_drawn = 0.0;
        constexpr int kRows = H / 16, kCols = W / 16;
        std::vector<std::vector<int>> cells(kRows, std::vector<int>(kCols, 0));
        std::vector<std::shared_ptr<DrawList::Recording>> under(kRows), text(kRows);
        DrawList now, was;
        now.keep_away(true);
        was.keep_away(true);
        for (int t = 0; t < 60 && same_rain; ++t) {
            now.clear();
            now.fill_rect(Rect{Vec2{0, 0}, Vec2{static_cast<float>(W), static_cast<float>(H)}}, rgb<0x1E1E2E>);
            for (int r = 0; r < kRows; ++r) {
                auto& row = cells[static_cast<std::size_t>(r)];
                if (rnd(4) != 0) { int& c = row[static_cast<std::size_t>(rnd(kCols))]; c = c == 0 ? 1 + rnd(4) : rnd(5); }
                const auto paint = [&](std::shared_ptr<DrawList::Recording>& into, auto&& body) {
                    DrawList scratch;
                    body(scratch);
                    into = std::make_shared<DrawList::Recording>();
                    scratch.record_since(0, scratch.clip(), *into, ++rec_ids);
                };
                if (t == 0) paint(under[static_cast<std::size_t>(r)], [&](DrawList& dl) { dl.fill_rect(Rect{Vec2{0, 0}, Vec2{static_cast<float>(W), 16}}, rgb<0x45475A>.fade(0.5f)); });
                paint(text[static_cast<std::size_t>(r)], [&](DrawList& dl) {
                    for (int c = 0; c < kCols; ++c)
                        if (const int k = row[static_cast<std::size_t>(c)]; k != 0) dl.fill_rect(Rect{Vec2{static_cast<float>(c) * 16.0f + 2.25f, 3}, Vec2{6, 10}}, inks[k - 1].fade(0.8f), Corners{1.5f});
                });
            }
            for (auto* half : {&under, &text})
                for (int r = 0; r < kRows; ++r)
                    if (!(*half)[static_cast<std::size_t>(r)]->instances.empty()) now.replay((*half)[static_cast<std::size_t>(r)], Vec2{0, static_cast<float>(r) * 16.0f});
            now.diff(was, changed);
            const bool some = t > 0 && render::damage(now, was, changed, W, H, boxes, backend::VulkanDevice::kParts);
            if (t > 0) {
                all_told = all_told && some;
                double px = 0;
                for (const auto& bx : boxes) px += static_cast<double>(bx.x1 - bx.x0) * (bx.y1 - bx.y0);
                most_drawn = std::max(most_drawn, px / (static_cast<double>(W) * H));
            }
            same_rain = dev.render_offscreen(now, W, H, clear, ga) && rain.render_offscreen(now, W, H, clear, gp, some ? &boxes : nullptr) && gp == ga;
            was.swap_commands(now);
        }
        check(same_rain, "rain drawn letter by letter, over the frame before, is the frame drawn whole");
        std::printf("       at most %.3f of the target drawn in a frame of it\n", most_drawn);
        check(all_told && most_drawn < 0.12, "...and what is drawn of it is the letters that changed, not the screen");
    }

    std::printf("\n%s  %d checks, %d failures\n",
                failures == 0 ? "PASS" : "FAIL", checks, failures);
    return failures == 0 ? 0 : 1;
}
