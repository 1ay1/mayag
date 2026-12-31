// tests/test_metal.cpp — does the GPU draw the same picture as the CPU?
//
// The Metal backend's headline number is that it costs 0.04 ms of CPU where
// the software rasteriser costs 4.88 ms. That is a 122x claim, and it has an
// obvious failure mode: a backend that renders NOTHING is also very fast.
// Timing alone cannot tell a working GPU path from a broken one.
//
// So this test renders the same draw list through both backends and compares
// the pixels. It is the check that turns the benchmark from an assertion into
// evidence, and it is the one that will catch the regression when somebody
// changes the instance layout, the blend state, or the colour space.
//
// Exact equality is the WRONG bar and asserting it would make this test
// useless: the two rasterisers legitimately differ. The GPU computes coverage
// from hardware derivatives and the CPU from an analytic footprint, so edge
// pixels land a value or two apart. What must match is the geometry — where
// shapes are, how big they are, what colour their interiors are, and that
// clipping happened. Those are checked exactly; edges are given tolerance.

#include <mayag/core/target.hpp>
#include <mayag/mayag.hpp>

#if MAYAG_GPU_METAL
#include <mayag/backend/metal.hpp>
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace mayag;

namespace {

int checks = 0;
int failures = 0;

void check(bool ok, const char* what) {
    ++checks;
    if (!ok) {
        ++failures;
        std::printf("  FAIL  %s\n", what);
    }
}

void section(const char* name) { std::printf("\n%s\n", name); }

/// A scene with everything that can silently break: a clip (proves scissor
/// rects work), a rounded rect (proves the SDF kernel runs), a circle (proves
/// `kind` dispatch works), and flat colour fills (proves the colour space
/// round-trip is right).
DrawList build_scene(float w, float h) {
    DrawList dl;
    dl.fill_rect(Rect{0, 0, w, h}, rgb<0x101418>);
    dl.fill_rect(Rect{40, 40, 160, 100}, rgb<0x3B82F6>, Corners{16, 16, 16, 16});
    dl.circle(Vec2{300, 90}, 40.0f, rgb<0xEF4444>);

    // A shape that EXTENDS past its clip. If the backend ignores the batch's
    // scissor rect, the overflow shows up outside the box and the test fails
    // — which is exactly the bug the first version of `submit` had.
    dl.push_clip(Rect{40, 180, 120, 80});
    dl.fill_rect(Rect{40, 180, 400, 80}, rgb<0x22C55E>);
    dl.pop_clip();
    return dl;
}

struct Rgba { int r, g, b, a; };

Rgba pixel_at(const std::vector<std::uint8_t>& px, int w, int x, int y) {
    const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 4;
    if (i + 3 >= px.size()) return {-1, -1, -1, -1};
    return {px[i], px[i + 1], px[i + 2], px[i + 3]};
}

bool near(const Rgba& a, const Rgba& b, int tol) {
    return std::abs(a.r - b.r) <= tol && std::abs(a.g - b.g) <= tol &&
           std::abs(a.b - b.b) <= tol && std::abs(a.a - b.a) <= tol;
}

}  // namespace

int main() {
    std::printf("mayag Metal backend test\n========================");

#if !MAYAG_GPU_METAL
    std::printf("\n\nSKIP  built without MAYAG_WITH_METAL\n");
    return 0;
#else
    constexpr int w = 400, h = 300;

    backend::MetalDevice gpu;
    if (!gpu.init_offscreen()) {
        // No GPU here (a VM, a CI box with no Metal). Skipping is correct:
        // failing would make the suite red for a machine limitation rather
        // than a mayag bug.
        std::printf("\n\nSKIP  no Metal device available on this machine\n");
        return 0;
    }
    std::printf("\ndevice: %s\n", gpu.adapter_name().c_str());

    const DrawList scene = build_scene(w, h);
    const Color<Srgb> clear = rgb<0x101418>;

    // ---- render both ways --------------------------------------------
    const auto gpu_px = gpu.render_offscreen(scene, clear, w, h);

    backend::Framebuffer fb{w, h};
    backend::Tiled::render(scene, fb, nullptr, &backend::shared_pool(), clear);
    const auto cpu_px = fb.to_rgba8();

    section("the GPU produced a frame at all");
    check(gpu_px.size() == static_cast<std::size_t>(w) * h * 4,
          "readback is the expected size");
    check(!gpu_px.empty(), "readback is not empty");

    // The cheapest way to catch "renders nothing": a frame that is entirely
    // one colour drew no shapes, however fast it was.
    {
        bool uniform = true;
        const Rgba first = pixel_at(gpu_px, w, 0, 0);
        for (int y = 0; y < h && uniform; y += 7) {
            for (int x = 0; x < w; x += 7) {
                if (!near(pixel_at(gpu_px, w, x, y), first, 0)) { uniform = false; break; }
            }
        }
        check(!uniform, "the frame is NOT a single flat colour (shapes were drawn)");
    }

    section("shape interiors match the software rasteriser");
    // Sample well inside each shape, where antialiasing cannot reach, so any
    // difference is a real one: wrong colour space, wrong blend, wrong kind.
    struct Probe { int x, y; const char* what; };
    const Probe probes[] = {
        {120,  90, "rounded rect interior"},
        {300,  90, "circle centre"},
        { 80, 220, "clipped rect, inside the clip"},
        {370,  30, "background, top right"},
        { 20, 280, "background, bottom left"},
    };

    for (const auto& p : probes) {
        const Rgba g = pixel_at(gpu_px, w, p.x, p.y);
        const Rgba c = pixel_at(cpu_px, w, p.x, p.y);
        const bool ok = near(g, c, 2);
        if (!ok) {
            std::printf("       gpu(%d,%d,%d,%d) vs cpu(%d,%d,%d,%d) at %s\n",
                        g.r, g.g, g.b, g.a, c.r, c.g, c.b, c.a, p.what);
        }
        check(ok, p.what);
    }

    section("clipping is honoured");
    // The green rect was pushed 400px wide inside a 120px clip. Past the clip
    // edge the pixel must still be background. This is the regression test
    // for a `submit` that ignores per-batch scissor rects.
    {
        const Rgba outside = pixel_at(gpu_px, w, 250, 220);
        const Rgba bg      = pixel_at(gpu_px, w, 370, 30);
        check(near(outside, bg, 2),
              "content past the clip edge did NOT paint");

        const Rgba inside = pixel_at(gpu_px, w, 80, 220);
        check(!near(inside, bg, 8),
              "content inside the clip DID paint");
    }

    // ── text ────────────────────────────────────────────────────────
    //
    // Every example is mostly text, and text is the ONE primitive that needs
    // state the GPU does not get for free: the glyph atlas has to be
    // uploaded to a texture and sampled, where the CPU path just calls back
    // into the rasteriser. So a GPU backend can be perfect on boxes and
    // circles and still render every app blank. That failure would be
    // invisible to the shape checks above, which is exactly why it gets its
    // own section.
    section("text renders through the atlas texture");
    {
        auto fonts = typo::system::default_stack(typo::FontConfig{
            .mode = typo::RenderMode::hybrid,
            .sdf_threshold = 26.0f,
            .atlas_size = 1024,
        });

        if (fonts == nullptr || fonts->empty()) {
            std::printf("       (no system fonts; skipping)\n");
        } else {
            typo::StackGlyphRenderer glyphs{*fonts};
            typo::StackSampler       cpu_sampler{*fonts};

            DrawList tdl;
            TextStyle ts{};
            ts.size = 48.0f;
            ts.color = rgb<0xFFFFFF>;
            glyphs.draw_text(tdl, "Hamburgefonstiv", Rect{20, 100, 360, 60}, ts);

            check(tdl.size() > 0, "the text produced glyph instances");

            // Upload whatever the shaping just rasterised, then render.
            gpu.sync_atlas(fonts->atlas());
            const auto tg = gpu.render_offscreen(tdl, clear, w, h);

            backend::Framebuffer tfb{w, h};
            backend::Tiled::render(tdl, tfb, &cpu_sampler, &backend::shared_pool(), clear);
            const auto tc = tfb.to_rgba8();

            // "Did text draw at all" is the question that matters most: a
            // missing atlas upload gives a perfectly clean, perfectly empty
            // frame. Count lit pixels on both sides and compare.
            const auto lit = [&](const std::vector<std::uint8_t>& px) {
                std::size_t n = 0;
                for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
                    if (px[i] > 90 && px[i + 1] > 90 && px[i + 2] > 90) ++n;
                }
                return n;
            };
            const std::size_t gpu_lit = lit(tg), cpu_lit = lit(tc);
            std::printf("       lit pixels: gpu %zu, cpu %zu\n", gpu_lit, cpu_lit);

            check(gpu_lit > 500, "the GPU drew visible glyph coverage");

            // Both rasterise the same glyphs from the same atlas, so the
            // amount of ink must agree closely. A large gap means the
            // texture, the uv rects, or the SDF threshold is wrong.
            if (cpu_lit > 0) {
                const double ratio = static_cast<double>(gpu_lit) /
                                     static_cast<double>(cpu_lit);
                std::printf("       gpu/cpu ink ratio %.3f\n", ratio);
                check(ratio > 0.75 && ratio < 1.35,
                      "GPU and CPU agree on how much ink the text has");
            }
        }
    }

    // ── text pixels, not just ink counts ────────────────────────────────────
    //
    // The section above counts lit pixels with a generous ratio, which is
    // the right test for "did the atlas upload" and the wrong one for "is
    // the GPU drawing the same text": the MSL kernel went without the text
    // coverage correction AND the SDF smoothing growth, every window drew
    // text lighter and bolder than the CPU reference, and the ratio passed.
    // Compare actual edge pixels, for bitmap and SDF glyphs, light-on-dark
    // and dark-on-light (the correction depends on the text's luminance).
    section("GPU text matches the CPU reference pixel for pixel");
    {
        auto fonts = typo::system::default_stack(typo::FontConfig{
            .mode = typo::RenderMode::hybrid,
            .sdf_threshold = 40.0f,
            .atlas_size = 1024,
        });
        if (fonts == nullptr || fonts->empty()) {
            std::printf("       (no system fonts; skipping)\n");
        } else {
            typo::StackGlyphRenderer glyphs{*fonts};
            typo::StackSampler       cpu_sampler{*fonts};
            struct Pol { const char* name; Color<Srgb> fg, bg; };
            for (const Pol& p : {Pol{"light on dark", rgb<0xE6E8EB>, rgb<0x15181E>},
                                 Pol{"dark on light", rgb<0x1C1F24>, rgb<0xFAFAFA>}}) {
                DrawList tdl;
                tdl.fill_rect(Rect{0, 0, static_cast<float>(w), static_cast<float>(h)}, p.bg);
                tdl.set_text_backdrop(p.bg);   // as the painter does over an opaque fill
                TextStyle ts{};
                ts.color = p.fg;
                ts.size = 14.0f;   // bitmap glyphs at subpixel phases
                glyphs.draw_text(tdl, "Hamburgefonstiv wavy 0123", Rect{12, 20, 380, 30}, ts);
                ts.size = 64.0f;   // distance-field glyphs with smoothing growth
                glyphs.draw_text(tdl, "Rag &", Rect{12, 80, 380, 90}, ts);

                gpu.sync_atlas(fonts->atlas());
                const auto g = gpu.render_offscreen(tdl, p.bg, w, h);
                backend::Framebuffer tfb{w, h};
                backend::Tiled::render(tdl, tfb, &cpu_sampler, &backend::shared_pool(), p.bg);
                const auto c = tfb.to_rgba8();
                if (const char* dump = std::getenv("MAYAG_DUMP")) {
                    const std::string tag = p.fg.c1 > 0.5f ? "light" : "dark";
                    (void)imageio::write_png(std::string{dump} + "/gpu_" + tag + ".png", g, w, h);
                    (void)imageio::write_png(std::string{dump} + "/cpu_" + tag + ".png", c, w, h);
                }
                const int bgv = static_cast<int>(p.bg.c1 * 255.0f + 0.5f);
                double sum = 0.0, abs_sum = 0.0;
                std::size_t n = 0;
                for (std::size_t i = 0; i + 3 < g.size() && i + 3 < c.size(); i += 4) {
                    if (std::abs(g[i + 1] - bgv) < 3 && std::abs(c[i + 1] - bgv) < 3) continue;
                    const double d = static_cast<double>(g[i + 1]) - static_cast<double>(c[i + 1]);
                    sum += d; abs_sum += std::abs(d); ++n;
                }
                const double mean = n ? sum / static_cast<double>(n) : 0.0;
                const double mad  = n ? abs_sum / static_cast<double>(n) : 0.0;
                std::printf("       %s: %zu edge px, mean %+.2f, mean |d| %.2f (of 255)\n",
                            p.name, n, mean, mad);
                check(n > 500, "the text inked pixels");
                // Bilinear vs analytic sampling of the SDF legitimately moves
                // edge values a little; a missing correction moves them ~20.
                // Holds for both blends: framebuffer fetch (exact) and the
                // coverage reshaping non-Apple GPUs get, which is exact too
                // against a known backdrop (kernel::apply_text_gamma).
                check(std::abs(mean) < 2.5 && mad < 6.0,
                      "GPU and CPU text agree per pixel (no missing coverage correction)");
            }

            // Colour glyphs (emoji) sample the RGBA plane. The MSL used to
            // have no case for them: every emoji drew as a white box.
            DrawList edl;
            edl.fill_rect(Rect{0, 0, static_cast<float>(w), static_cast<float>(h)}, rgb<0x101418>);
            TextStyle es{};
            es.size = 48.0f;
            es.color = rgb<0xFFFFFF>;
            glyphs.draw_text(edl, "\xF0\x9F\x98\x80", Rect{20, 10, 160, 80}, es);   // grinning face
            if (fonts->atlas().has_color()) {
                gpu.sync_atlas(fonts->atlas());
                const auto eg = gpu.render_offscreen(edl, rgb<0x101418>, w, h);
                backend::Framebuffer efb{w, h};
                backend::Tiled::render(edl, efb, &cpu_sampler, &backend::shared_pool(), rgb<0x101418>);
                const auto ec = efb.to_rgba8();
                const auto yellow = [](const std::vector<std::uint8_t>& p) {
                    long n = 0;
                    for (std::size_t i = 0; i + 3 < p.size(); i += 4)
                        n += (p[i] > 200 && p[i + 1] > 150 && p[i + 2] < 120);
                    return n;
                };
                const long gy = yellow(eg), cy = yellow(ec);
                std::printf("       emoji yellow px: gpu %ld, cpu %ld\n", gy, cy);
                check(cy > 100 && std::labs(gy - cy) <= cy / 50, "GPU draws colour emoji like the CPU (not a white box)");
            } else {
                std::printf("       (no colour emoji font; skipping)\n");
            }
        }
    }

    // ── the rest of the primitive set ────────────────────────────────
    //
    // Boxes, circles and text cover most of a UI but not the parts most
    // likely to diverge. Gradients interpolate through Oklch in BOTH the
    // C++ kernel and the MSL one, and those are separate translations of the
    // same maths — a transcription slip shows up as a subtly wrong ramp that
    // no shape check would notice. Shadows grow their quad in the vertex
    // stage. Rings and strokes take different branches of the SDF.
    //
    // Each of these is a place the two backends could disagree silently, so
    // each gets rendered both ways and compared.
    section("gradients, shadows, rings and strokes agree");
    {
        struct Case {
            const char* name;
            void (*build)(DrawList&);
            int probe_x, probe_y;
        };

        const Case cases[] = {
            {"linear gradient (Oklch)", [](DrawList& d) {
                d.fill_rect(Rect{0, 0, 400, 300}, rgb<0x101418>);
                Fill f{};
                f.kind = FillKind::linear_gradient;
                f.stops[0] = GradientStop{0.0f, rgb<0xEF4444>};
                f.stops[1] = GradientStop{1.0f, rgb<0x3B82F6>};
                f.stop_count = 2;
                f.from = {0.0f, 0.0f};
                f.to   = {1.0f, 0.0f};
                d.fill_gradient(Rect{50, 50, 300, 200}, f);
            }, 200, 150},
            {"linear gradient (sRGB)", [](DrawList& d) {
                d.fill_rect(Rect{0, 0, 400, 300}, rgb<0x101418>);
                Fill f{};
                f.kind = FillKind::linear_gradient;
                f.stops[0] = GradientStop{0.0f, rgb<0xEF4444>};
                f.stops[1] = GradientStop{1.0f, rgb<0x3B82F6>};
                f.stop_count = 2;
                f.from = {0.0f, 0.0f};
                f.to   = {1.0f, 0.0f};
                f.interpolate_srgb = true;
                d.fill_gradient(Rect{50, 50, 300, 200}, f);
            }, 200, 150},
            {"radial gradient", [](DrawList& d) {
                d.fill_rect(Rect{0, 0, 400, 300}, rgb<0x101418>);
                Fill f{};
                f.kind = FillKind::radial_gradient;
                f.stops[0] = GradientStop{0.0f, rgb<0x22C55E>};
                f.stops[1] = GradientStop{1.0f, rgb<0x1E1B4B>};
                f.stop_count = 2;
                f.from = {0.5f, 0.5f};
                f.radius = 0.5f;
                d.fill_gradient(Rect{50, 50, 300, 200}, f);
            }, 200, 150},
            {"drop shadow", [](DrawList& d) {
                d.fill_rect(Rect{0, 0, 400, 300}, rgb<0x101418>);
                Shadow sh{};
                sh.offset = {0.0f, 0.0f};
                sh.blur   = 18.0f;
                sh.color  = Color<Srgb>{0.0f, 0.0f, 0.0f, 0.8f};
                d.shadow(Rect{140, 100, 120, 100}, sh, Corners{12, 12, 12, 12});
            }, 200, 150},
            {"ring", [](DrawList& d) {
                d.fill_rect(Rect{0, 0, 400, 300}, rgb<0x101418>);
                d.ring(Vec2{200, 150}, 60.0f, 12.0f, rgb<0x22C55E>);
            // Mid-BAND, not the edge: the ring spans y=89..96 at this x, and
            // sampling its boundary compares two different antialiasing
            // models rather than the shape they agree on. Verified by
            // scanning the column — both backends put the band in exactly the
            // same place with exactly the same colour, and differ by one
            // step on the final edge pixel.
            }, 200, 92},
            // An open arc (the icons' eye, refresh, link, bell, power). Probed
            // at the arc's CENTRE, which must stay background: an arc drawn
            // as a filled disc there is the bug that hid icons on the Mac.
            {"arc (centre empty)", [](DrawList& d) {
                d.fill_rect(Rect{0, 0, 400, 300}, rgb<0x101418>);
                d.arc(Vec2{200, 150}, 60.0f, 12.0f, 0.635f * 6.2831853f, 0.23f * 6.2831853f, rgb<0xE5E7EB>);
            }, 200, 150},
            {"arc (band)", [](DrawList& d) {
                d.fill_rect(Rect{0, 0, 400, 300}, rgb<0x101418>);
                d.arc(Vec2{200, 150}, 60.0f, 12.0f, 0.0f, 3.14159265f, rgb<0xE5E7EB>);
            }, 200, 210},
            {"stroked rounded rect", [](DrawList& d) {
                d.fill_rect(Rect{0, 0, 400, 300}, rgb<0x101418>);
                d.stroke_rect(Rect{100, 80, 200, 140}, 6.0f, rgb<0xF59E0B>,
                              Corners{20, 20, 20, 20});
            }, 100, 150},
            // The cursor trail's shape: a slanted quad. Probed inside, and in
            // its bounding box but outside the shape (a branch that fell
            // through to the rounded box would fill that corner).
            {"quad (inside)", [](DrawList& d) {
                d.fill_rect(Rect{0, 0, 400, 300}, rgb<0x101418>);
                d.quad(Vec2{200, 50}, Vec2{300, 50}, Vec2{150, 250}, Vec2{50, 250}, rgb<0xE5E7EB>);
            }, 175, 150},
            {"quad (outside, in its box)", [](DrawList& d) {
                d.fill_rect(Rect{0, 0, 400, 300}, rgb<0x101418>);
                d.quad(Vec2{200, 50}, Vec2{300, 50}, Vec2{150, 250}, Vec2{50, 250}, rgb<0xE5E7EB>);
            }, 70, 70},
        };

        for (const auto& cs : cases) {
            DrawList d;
            cs.build(d);

            const auto g = gpu.render_offscreen(d, clear, w, h);
            backend::Framebuffer f{w, h};
            backend::Tiled::render(d, f, nullptr, &backend::shared_pool(), clear);
            const auto c = f.to_rgba8();

            const Rgba gp = pixel_at(g, w, cs.probe_x, cs.probe_y);
            const Rgba cp = pixel_at(c, w, cs.probe_x, cs.probe_y);

            // Gradients and shadows are smooth fields, so a couple of levels
            // of difference is honest rounding rather than a bug. What must
            // not happen is a different colour.
            const bool ok = near(gp, cp, 6);
            if (!ok) {
                std::printf("       gpu(%d,%d,%d) vs cpu(%d,%d,%d) at %s\n",
                            gp.r, gp.g, gp.b, cp.r, cp.g, cp.b, cs.name);
            }
            check(ok, cs.name);
        }
    }

    // Big plain boxes and outlines are drawn in parts (MetalDevice::hollow_of):
    // no part may miss a pixel, take one twice, or end within a corner.
    section("a big box in parts is the box");
    {
        DrawList dl;
        dl.fill_rect(Rect{0, 0, w, h}, rgb<0x101418>);
        dl.fill_rect(Rect{10.4f, 12.6f, 200.3f, 120.7f}, rgb<0xE0D0C0>, Corners{40, 3, 22.5f, 0});
        dl.fill_rect(Rect{150, 60, 220, 200}, Color<Srgb>{0.2f, 0.5f, 0.9f, 0.4f}, Corners{12, 12, 12, 12});      // seen through: a pixel twice shows
        dl.stroke_rect(Rect{20.5f, 150.25f, 180, 130}, 3.5f, Color<Srgb>{0.9f, 0.3f, 0.2f, 0.6f}, Corners{30, 0, 30, 8});
        dl.stroke_rect(Rect{230, 20, 150, 90}, 12.0f, rgb<0x22C55E>, Corners{4, 4, 4, 4});                         // thicker than its corners are round
        dl.fill_rect(Rect{60, 255, 300, 34}, rgb<0xA855F7>, Corners{17, 17, 17, 17});                             // a pill: no inside to its ends
        dl.fill_rect(Rect{-30, 200, 90, 400}, Color<Srgb>{1.0f, 1.0f, 1.0f, 0.3f}, Corners{20, 20, 20, 20});       // past the edges
        const auto g = gpu.render_offscreen(dl, clear, w, h);
        backend::Framebuffer f{w, h};
        backend::Tiled::render(dl, f, nullptr, &backend::shared_pool(), clear);
        const auto c = f.to_rgba8();
        int worst = 0;
        for (std::size_t i = 0; i < std::min(g.size(), c.size()); ++i) worst = std::max(worst, std::abs(int{g[i]} - int{c[i]}));
        std::printf("       worst channel %d of 255\n", worst);
        check(g.size() == c.size() && worst <= 3, "every pixel is the software's");
    }

    section("whole-frame agreement");
    // A global measure, so a difference the fixed probes miss still shows up.
    // Edge pixels are expected to differ slightly; large areas must not.
    {
        std::size_t differing = 0, total = 0;
        double sum_err = 0.0;
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const Rgba g = pixel_at(gpu_px, w, x, y);
                const Rgba c = pixel_at(cpu_px, w, x, y);
                const int err = std::max({std::abs(g.r - c.r), std::abs(g.g - c.g),
                                          std::abs(g.b - c.b)});
                sum_err += err;
                ++total;
                if (err > 8) ++differing;
            }
        }
        const double pct = 100.0 * static_cast<double>(differing) /
                           static_cast<double>(total);
        const double mean_err = sum_err / static_cast<double>(total);
        std::printf("       %.2f%% of pixels differ by more than 8/255"
                    " (mean error %.2f)\n", pct, mean_err);

        // Antialiased edges are a small fraction of any UI frame. If more
        // than a few percent of pixels disagree, the backends have genuinely
        // diverged rather than merely rounding differently.
        check(pct < 4.0, "fewer than 4% of pixels differ materially");
        check(mean_err < 3.0, "mean per-pixel error is under 3/255");
    }

    // The window keeps last frame's pixels and re-shades only the tiles
    // whose inputs changed (MetalDevice::submit's damage path). Its frames
    // must be EXACTLY a full draw's: a stale tile is a bug no tolerance
    // hides. A sequence that moves, recolours, adds and removes things,
    // under a translucent clear, each frame drawn over the last.
    section("the damage path draws exactly what a full draw does");
    {
        backend::MetalDevice kept;
        check(kept.init_offscreen(), "a second device for the kept canvas");
        const auto frame = [&](int k) {
            DrawList dl = build_scene(w, h);
            dl.fill_rect(Rect{static_cast<float>(20 + 37 * k), 150, 30, 30}, rgb<0xF59E0B>, Corners{6, 6, 6, 6});   // moves
            if (k % 2 == 1) dl.circle(Vec2{350, 250}, 20.0f, rgb<0xA855F7>);                                       // comes and goes
            dl.fill_rect(Rect{0, 0, w, 40}, Color<Srgb>{1.0f, 1.0f, 1.0f, 0.05f});                                 // a wash that stays
            dl.fill_rect(Rect{60, 200, 50, 20}, Color<Srgb>{0.9f, 0.9f, 1.0f, 0.1f * static_cast<float>(k % 3)});   // one that changes
            return dl;
        };
        bool exact = true, partial = false, none_after_same = false;
        const Color<Srgb> clear{0.06f, 0.08f, 0.1f, 0.7f};
        for (int k = 0; k < 6; ++k) {
            const DrawList dl = frame(k);
            Rect drawn{};
            const auto d = kept.render_offscreen_damaged(dl, clear, w, h, &drawn);
            const auto f = gpu.render_offscreen(dl, clear, w, h);
            exact = exact && d == f && !d.empty();
            partial = partial || (k > 0 && !drawn.empty() && drawn.size.x * drawn.size.y < static_cast<float>(w * h));
        }
        {   // the same frame again: nothing to draw, and still the same pixels
            Rect drawn{};
            const auto d = kept.render_offscreen_damaged(frame(5), clear, w, h, &drawn);
            none_after_same = drawn.empty() && d == gpu.render_offscreen(frame(5), clear, w, h);
        }
        check(exact, "six frames, each drawn over the last: every pixel equals a full draw");
        check(partial, "...and they re-shaded only part of the frame");
        check(none_after_same, "...and a frame identical to the last re-shades nothing");
    }

    // A partial redraw uploads only the instances that reach the damage.
    // Leaving one out that does is a hole in the picture, so: a crowded
    // random screen (text-sized boxes, shadows that reach past their rects,
    // lines, clips), a little of it changed each frame, against a full draw.
    section("a partial redraw uploads what it needs, and all of it");
    {
        std::uint32_t seed = 4242;
        const auto rnd = [&](int n) { seed = seed * 1664525u + 1013904223u; return static_cast<float>((seed >> 8) % static_cast<std::uint32_t>(n)); };
        backend::MetalDevice kept;
        check(kept.init_offscreen(), "a device for the kept canvas");
        const auto screen = [&](std::uint32_t s, int changed) {
            DrawList dl;
            seed = s;
            dl.fill_rect(Rect{0, 0, w, h}, rgb<0x101418>);
            for (int i = 0; i < 900; ++i) {
                const Vec2 at{rnd(w), rnd(h)};
                const bool lit = i == changed;
                switch (static_cast<int>(rnd(8))) {
                    case 0: dl.shadow(Rect{at, Vec2{24, 12}}, Shadow{.blur = 2.0f + rnd(6), .color = Color<Srgb>{0, 0, 0, lit ? 0.9f : 0.4f}}, Corners{3, 3, 3, 3}); break;
                    case 1: dl.line(at, Vec2{at.x + rnd(40), at.y + rnd(40)}, 1.0f + rnd(3), lit ? rgb<0xFFFFFF> : rgb<0x7C3AED>); break;
                    case 2:
                        dl.push_clip(Rect{at, Vec2{20, 20}});
                        dl.fill_rect(Rect{at, Vec2{60, 9}}, lit ? rgb<0xFFFFFF> : rgb<0x22C55E>);
                        dl.pop_clip();
                        break;
                    default: dl.fill_rect(Rect{at, Vec2{7, 13}}, lit ? rgb<0xFFFFFF> : rgb<0x3B82F6>, Corners{2, 2, 2, 2}); break;
                }
            }
            return dl;
        };
        bool exact = true;
        int partials = 0;
        std::uint64_t sent = 0, had = 0;
        for (std::uint32_t round = 0; round < 8; ++round) {
            (void)kept.render_offscreen_damaged(screen(round + 1, -1), clear, w, h);
            for (int k = 0; k < 12; ++k) {
                const DrawList dl = screen(round + 1, k * 71);
                Rect drawn{};
                const auto d = kept.render_offscreen_damaged(dl, clear, w, h, &drawn);
                if (!drawn.empty() && drawn.size.x * drawn.size.y < static_cast<float>(w * h)) {
                    ++partials;
                    sent += kept.last_uploaded();
                    had += dl.size();
                }
                exact = exact && !d.empty() && d == gpu.render_offscreen(dl, clear, w, h);
            }
        }
        std::printf("       %d partial redraws sent %.0f%% of their instances\n", partials,
                    had > 0 ? 100.0 * static_cast<double>(sent) / static_cast<double>(had) : 0.0);
        check(exact, "96 changed frames: every pixel equals a full draw");
        check(partials > 40 && sent < had, "...and the partial ones sent fewer instances than the frame has");
        // the same full frame again: one pixel is redrawn to copy it out
        const DrawList still = screen(3, -1);
        (void)kept.render_offscreen_damaged(still, clear, w, h);
        (void)kept.render_offscreen_damaged(still, clear, w, h);
        check(kept.last_uploaded() < 40, "a one-pixel redraw of a crowded frame sends a handful of instances");
    }

    // The window hands submit() the frame before, and the damage is worked
    // out from what differs. The keys must be the ones hashing the whole
    // frame gives, whatever changed: a colour, a thing added or taken away
    // at any depth, a clip moved, nothing at all.
    section("damage stepped from the last frame is the damage hashed whole");
    {
        std::uint32_t seed = 99;
        const auto rnd = [&](int n) { seed = seed * 1664525u + 1013904223u; return static_cast<int>((seed >> 8) % static_cast<std::uint32_t>(n)); };
        struct Item { float x, y; int kind; std::uint32_t tint; };
        const auto draw = [&](const std::vector<Item>& items) {
            DrawList dl;
            dl.fill_rect(Rect{0, 0, 1600, 1000}, rgb<0x101418>);
            for (const Item& it : items) {
                const Color<Srgb> c{static_cast<float>(it.tint % 7) / 7.0f, static_cast<float>(it.tint % 5) / 5.0f, 0.5f, it.tint % 3 == 0 ? 0.5f : 1.0f};
                if (it.kind == 0) { dl.push_clip(Rect{it.x, it.y, 30, 30}); dl.fill_rect(Rect{it.x, it.y, 90, 12}, c); dl.pop_clip(); }
                else if (it.kind == 1) dl.shadow(Rect{it.x, it.y, 20, 20}, Shadow{.blur = 5.0f, .color = c}, Corners{4});
                else dl.fill_rect(Rect{it.x, it.y, 8, 15}, c);
            }
            return dl;
        };
        const auto none = [](std::uint32_t) { return std::uint64_t{0}; };
        bool same = true, bounded = true;
        int stepped = 0, frames = 0;
        for (int round = 0; round < 20; ++round) {
            std::vector<Item> items;
            for (int i = 0; i < 1500; ++i)
                items.push_back({static_cast<float>(rnd(1600)), static_cast<float>(rnd(1000)), rnd(12), static_cast<std::uint32_t>(rnd(1000))});
            DrawList prev = draw(items);
            std::vector<std::uint64_t> keys, want;
            backend::Tiled::DamageScratch scratch;
            backend::Tiled::damage_keys(prev, 1600, 1000, clear, 1, none, keys, scratch);
            for (int k = 0; k < 40; ++k) {
                for (int edits = rnd(4); edits > 0 && !items.empty(); --edits) {
                    const auto at = static_cast<std::size_t>(rnd(static_cast<int>(items.size())));
                    switch (rnd(5)) {
                        case 0: items.erase(items.begin() + static_cast<std::ptrdiff_t>(at)); break;
                        case 1: items.insert(items.begin() + static_cast<std::ptrdiff_t>(at), Item{static_cast<float>(rnd(1600)), static_cast<float>(rnd(1000)), rnd(4), 5}); break;
                        case 2: items[at].x += 3; break;
                        case 3: items.push_back({static_cast<float>(rnd(1600)), 990, 3, static_cast<std::uint32_t>(k)}); break;
                        default: ++items[at].tint; break;
                    }
                }
                DrawList next = draw(items);
                backend::Tiled::damage_keys(next, 1600, 1000, clear, 1, none, want, scratch);
                ++frames;
                const auto diff = backend::Tiled::damage_diff(next, prev, 1600, 1000, scratch);
                {   // no tile the hashes tell apart lies outside the lists' own bounds
                    const int across = (1600 + backend::tile_size - 1) / backend::tile_size;
                    for (std::size_t i = 0; i < want.size(); ++i)
                        if (const int tx = static_cast<int>(i) % across, ty = static_cast<int>(i) / across; want[i] != keys[i])
                            bounded = bounded && diff.known && tx >= diff.x0 && tx <= diff.x1 && ty >= diff.y0 && ty <= diff.y1;
                }
                if (diff.known && diff.few) {
                    backend::Tiled::damage_step(diff, next, 1600, 1000, clear, 1, none, keys, scratch);
                    ++stepped;
                    same = same && keys == want;
                } else keys = want;
                prev = std::move(next);
            }
        }
        std::printf("       %d of %d frames stepped\n", stepped, frames);
        check(same, "800 random edits: every tile's key equals the whole frame's hash");
        check(bounded, "...and no changed tile lies outside what the lists differ in");
        check(stepped > frames / 3, "...and a good part of them were stepped, not hashed whole");

        // and the pixels, through the device
        backend::MetalDevice kept;
        check(kept.init_offscreen(), "a device for the stepped canvas");
        DrawList prev = build_scene(w, h);
        (void)kept.render_offscreen_damaged(prev, clear, w, h);
        bool exact = true, used = false;
        for (int k = 0; k < 10; ++k) {
            DrawList dl = build_scene(w, h);
            if (k % 3 != 0) dl.fill_rect(Rect{static_cast<float>(20 + 30 * k), 150, 9, 18}, rgb<0xF59E0B>);
            const auto d = kept.render_offscreen_damaged(dl, clear, w, h, nullptr, &prev);
            used = used || kept.last_stepped();
            exact = exact && !d.empty() && d == gpu.render_offscreen(dl, clear, w, h);
            prev = std::move(dl);
        }
        check(exact && used, "a small box coming, moving and going: stepped, and every pixel equals a full draw");

        // a terminal's life: rows scrolling by, then a cursor blinking, a
        // status line, nothing, another scroll. While every tile moves the
        // tiles are hardly ever hashed; the pixels are a full draw's always.
        // (on a ground that is dear to shade: a plain one is not worth a canvas)
        const auto page = [&](int top, int cursor, int status, bool plain = false) {
            DrawList dl;
            dl.fill_rect(Rect{0, 0, static_cast<float>(w), static_cast<float>(h)}, rgb<0x101418>);
            Fill ground{};
            ground.kind = FillKind::linear_gradient;
            ground.stops[0] = GradientStop{0.0f, rgb<0x101418>};
            ground.stops[1] = GradientStop{1.0f, rgb<0x1E1B4B>};
            ground.stop_count = 2;
            ground.to = {1.0f, 1.0f};
            if (!plain) dl.fill_gradient(Rect{0, 0, static_cast<float>(w), static_cast<float>(h)}, ground);
            for (int r = 0; r * 14 < h - 20; ++r)
                for (int c = 0; c < 6 + (top + r) * 7 % 9; ++c)
                    dl.fill_rect(Rect{static_cast<float>(6 + c * 22), static_cast<float>(4 + r * 14), static_cast<float>(8 + (top + r + c) * 5 % 11), 9},
                                 rgb8(static_cast<std::uint8_t>((top + r) * 37), static_cast<std::uint8_t>(c * 29), 180));
            if (cursor >= 0) dl.fill_rect(Rect{static_cast<float>(30 + cursor), 60, 8, 14}, rgb<0xF59E0B>.fade(0.6f));
            dl.fill_rect(Rect{0, static_cast<float>(h - 16), static_cast<float>(20 + status * 9 % w), 16}, rgb<0x22C55E>);
            return dl;
        };
        backend::MetalDevice term;
        check(term.init_offscreen(), "a device for the scrolling canvas");
        DrawList was = page(0, -1, 0);
        (void)term.render_offscreen_damaged(was, clear, w, h);
        bool scrolled = true;
        int moves = 0, hashed = 0, direct = 0, small_direct = 0, top = 0;
        for (int k = 0; k < 400; ++k) {
            const int phase = k % 100;   // 60 of scroll, 20 of blinking, 10 of a status line, 10 of nothing or a line at a time
            if (phase < 60) ++top;
            else if (phase >= 90 && k % 2 == 0) ++top;
            DrawList dl = page(top, phase >= 60 && phase < 80 && k % 2 == 0 ? 0 : -1, phase >= 80 && phase < 90 ? k : 0);
            const auto d = term.render_offscreen_damaged(dl, clear, w, h, nullptr, &was);
            if (phase < 60) { ++moves; hashed += term.last_hashed() ? 1 : 0; direct += term.last_direct() ? 1 : 0; }
            else if (phase < 90) small_direct += term.last_direct() ? 1 : 0;
            if (k % 3 == 0 || phase >= 60) scrolled = scrolled && !d.empty() && d == gpu.render_offscreen(dl, clear, w, h);
            was = std::move(dl);
        }
        std::printf("       %d of %d scrolling frames hashed their tiles\n", hashed, moves);
        check(scrolled, "scrolling, blinking and still by turns: every pixel equals a full draw");
        check(hashed * 5 < moves, "...and a scrolling frame seldom hashes its tiles");
        check(direct * 10 > moves * 9 && small_direct == 0, "...and goes past the kept canvas, as a small change does not");

        backend::MetalDevice plain;
        check(plain.init_offscreen(), "a device for a plain page");
        bool whole = true, past = true;
        was = page(0, -1, 0, true);
        (void)plain.render_offscreen_damaged(was, clear, w, h);
        for (int k = 0; k < 6; ++k) {
            DrawList dl = page(0, k % 2 == 0 ? 0 : -1, 0, true);
            const auto d = plain.render_offscreen_damaged(dl, clear, w, h, nullptr, &was);
            past = past && plain.last_direct();
            whole = whole && !d.empty() && d == gpu.render_offscreen(dl, clear, w, h);
            was = std::move(dl);
        }
        check(past && whole, "a cursor blinking on a plain page: drawn whole, for less than a canvas");
    }

    std::printf("\n%s  %d checks, %d failures\n",
                failures == 0 ? "PASS" : "FAIL", checks, failures);
    return failures == 0 ? 0 : 1;
#endif
}
