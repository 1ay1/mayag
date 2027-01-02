// tests/test_backend_api.cpp — the backend boundary is real, and it is small.
//
// The claim under test is not "Vulkan works". It is:
//
//     Adding a backend requires touching NOTHING outside the backend.
//
// That is easy to believe and easy to lose. It is lost the moment some core
// file grows an `#ifdef MAYAG_WITH_<API>`, or the app runtime learns a device's
// concrete type, or the interface quietly grows a method only GPUs can answer.
// mayag had exactly that decay once: `backend::Device` and the registry existed
// but nothing implemented or called them, while the platform layer drove
// `VulkanDevice` through a dozen `#ifdef`s. The abstraction was decoration.
//
// So this file defines a COMPLETE, WORKING BACKEND FOR AN API THAT DOES NOT
// EXIST, using only the public interface, and asserts the core picks it up and
// drives it. If a future change makes backends special again, this stops
// compiling or stops passing.

#include <mayag/core/target.hpp>
#include <mayag/mayag.hpp>
#include <mayag/backend/tiled.hpp>     // the software backend registers here
#if MAYAG_GPU_VULKAN
#include <mayag/backend/vulkan.hpp>
#endif

#include <mayag/render/shader_source.hpp>
#include <mayag/platform/gpu_bringup.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <string_view>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

using namespace mayag;

namespace {

int checks = 0, failures = 0;
void check(bool ok, const std::string& what) {
    ++checks;
    if (!ok) { ++failures; std::printf("  FAIL  %s\n", what.c_str()); }
    else       std::printf("  ok    %s\n", what.c_str());
}
void section(const std::string& s) { std::printf("\n%s\n", s.c_str()); }

// ── a backend for an API that does not exist ────────────────────────────
//
// "Chalk" renders every instance as a flat rectangle of its own colour. It is
// deliberately dumb: the point is not that it draws well, it is that a backend
// needs NOTHING but this to participate. Note what it does not do: it does not
// include a shader, does not know what a glyph is, does not name a colour
// space, and does not appear anywhere in the core.
class ChalkBackend final : public backend::Device {
  public:
    static inline int instances_seen = 0;

    [[nodiscard]] static std::unique_ptr<Device> create(const backend::SurfaceHandle&,
                                                        Vec2 logical, float dpi) {
        auto self = std::make_unique<ChalkBackend>();
        self->resize(logical, dpi);
        return self;
    }
    [[nodiscard]] static std::unique_ptr<Device> create_offscreen() {
        return std::make_unique<ChalkBackend>();
    }

    [[nodiscard]] backend::DeviceInfo info() const override {
        backend::DeviceInfo i;
        // Chalk has no Api enumerator of its own — an out-of-tree backend would
        // not be able to add one. It reports `software`, which is exactly the
        // honest answer for a CPU renderer and proves the interface does not
        // require the enum to be extended.
        i.api = backend::Api::software;
        i.adapter = "chalk";
        return i;
    }

    void resize(Vec2 logical, float dpi) override {
        w_ = static_cast<int>(logical.x * dpi);
        h_ = static_cast<int>(logical.y * dpi);
    }

    backend::FrameStats submit(const DrawList& list, Color<Srgb>) override {
        ++frames_;
        backend::FrameStats st;
        st.instances = static_cast<std::uint32_t>(list.instances().size());
        return st;
    }

    void sync_atlas(const backend::AtlasView& v) override {
        atlas_w_ = v.width;
        atlas_h_ = v.height;
    }

    [[nodiscard]] bool render_offscreen(const DrawList& list, int w, int h,
                                        Color<Srgb> clear,
                                        std::vector<std::uint8_t>& out) override {
        if (w <= 0 || h <= 0) return false;
        out.assign(static_cast<std::size_t>(w) * h * 4, 0);
        const auto c = clear;
        for (std::size_t i = 0; i < out.size(); i += 4) {
            out[i + 0] = static_cast<std::uint8_t>(num::saturate(c.c0) * 255.0f);
            out[i + 1] = static_cast<std::uint8_t>(num::saturate(c.c1) * 255.0f);
            out[i + 2] = static_cast<std::uint8_t>(num::saturate(c.c2) * 255.0f);
            out[i + 3] = 255;
        }
        for (const auto& in : list.instances()) {
            ++instances_seen;
            const int x0 = std::max(0, static_cast<int>(in.rect.x));
            const int y0 = std::max(0, static_cast<int>(in.rect.y));
            const int x1 = std::min(w, static_cast<int>(in.rect.x + in.rect.z));
            const int y1 = std::min(h, static_cast<int>(in.rect.y + in.rect.w));
            for (int y = y0; y < y1; ++y) {
                for (int x = x0; x < x1; ++x) {
                    const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 4;
                    out[i + 0] = static_cast<std::uint8_t>(num::saturate(in.color.x) * 255.0f);
                    out[i + 1] = static_cast<std::uint8_t>(num::saturate(in.color.y) * 255.0f);
                    out[i + 2] = static_cast<std::uint8_t>(num::saturate(in.color.z) * 255.0f);
                }
            }
        }
        return true;
    }

    [[nodiscard]] std::uint64_t frames_presented() const noexcept override { return frames_; }

    int atlas_w_ = 0, atlas_h_ = 0;

  private:
    int w_ = 0, h_ = 0;
    std::uint64_t frames_ = 0;
};

}  // namespace

// ── GpuBringUp, with a fake device: the state machine every window uses ──
namespace bringup {
struct FakeGpu { int prepared = 0; };
struct Fast { static std::unique_ptr<FakeGpu> run(std::unique_ptr<FakeGpu> d) { d->prepared = 1; return d; } };
struct Fails { static std::unique_ptr<FakeGpu> run(std::unique_ptr<FakeGpu>) { return nullptr; } };
struct Slow {
    static std::unique_ptr<FakeGpu> run(std::unique_ptr<FakeGpu> d) {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        d->prepared = 2;
        return d;
    }
};
/// Slower than the 2 s a jaal pool gives its workers before leaving them.
struct Glacial {
    static inline std::atomic<bool> done{false};
    static std::unique_ptr<FakeGpu> run(std::unique_ptr<FakeGpu> d) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2300));
        done = true;
        return d;
    }
};
}  // namespace bringup

// ── capabilities as types (platform/concepts.hpp), on fake windows ──
namespace capfake {
struct Bare {};
struct Imagey {
    void upload_image(std::uint32_t, std::shared_ptr<const ImageData>) {}
    void release_image(std::uint32_t) {}
    [[nodiscard]] double seconds_until_repeat() const { return 0.0; }
};
struct WrongShape {   // a method of the right NAME but the wrong signature
    void upload_image(int) {}
    void release_image(std::uint32_t) {}
};
}  // namespace capfake
static void check_capability_types() {
    namespace p = platform;
    using namespace capfake;
    section("capabilities as types (platform/concepts.hpp)");
    check(std::is_same_v<p::capabilities_of<Bare>, p::caps<>>, "a type with no methods has no capabilities");
    check(std::is_same_v<p::capabilities_of<Imagey>, p::caps<p::cap::repeats_keys, p::cap::uploads_images>>,
          "the set is COMPUTED from the methods, in cap::all's order");
    check(p::capabilities_of<Imagey>::names[1] == "uploads_images", "...and each capability knows its name");
    check(!p::has<WrongShape, p::cap::uploads_images>, "a method with the right name but the wrong shape is not the capability");
    check(p::offers_exactly<Imagey, p::caps<p::cap::uploads_images, p::cap::repeats_keys>>,
          "a stated set matches in any order");
    check(!p::offers_exactly<Imagey, p::caps<p::cap::uploads_images>> &&
              !p::offers_exactly<Imagey, p::caps<p::cap::uploads_images, p::cap::repeats_keys, p::cap::fullscreens>>,
          "an unstated capability and an overclaimed one both fail the statement");
    check(p::has<p::Headless, p::cap::uploads_images> && !p::has<p::Headless, p::cap::event_fd>,
          "Headless: images, no event fd");
}
static void check_gpu_bringup() {
    using namespace std::chrono_literals;
    using namespace bringup;
    section("GPU bring-up (platform/gpu_bringup.hpp)");
    {
        platform::GpuBringUp<FakeGpu, Fast> b;
        check(!b.pending() && !b.first_frame(1s).has_value(), "never started: nothing to take, nothing pending");
        b.start(std::make_unique<FakeGpu>());
        auto t = b.first_frame(2s);
        check(t && *t && (*t)->prepared == 1 && !b.pending(), "frame one waits for a device that comes up in time, and takes it");
    }
    {
        platform::GpuBringUp<FakeGpu, Fails> b;
        b.start(std::make_unique<FakeGpu>());
        auto t = b.first_frame(2s);
        check(t && !*t && !b.pending(), "a device that cannot run answers null: the window stays on the CPU");
    }
    {
        platform::GpuBringUp<FakeGpu, Slow> b;
        b.start(std::make_unique<FakeGpu>());
        const auto t0 = std::chrono::steady_clock::now();
        const bool missed = !b.first_frame(0ms).has_value() && b.pending();
        const bool quick = std::chrono::steady_clock::now() - t0 < 50ms;
        platform::GpuBringUp<FakeGpu, Slow>::Taken late;
        for (int i = 0; i < 200 && !late; ++i) {
            late = b.poll();
            if (!late) std::this_thread::sleep_for(5ms);
        }
        check(missed && quick && late && *late && (*late)->prepared == 2 && !b.pending(),
              "a zero budget never blocks; a later frame takes the device the moment it is ready");
    }
    {
        platform::GpuBringUp<FakeGpu, Slow> b;
        b.start(std::make_unique<FakeGpu>());
        auto d = b.finish();
        check(d && d->prepared == 2 && !b.pending(), "teardown waits for a job still running and hands its device back");
    }
    {
        platform::GpuBringUp<FakeGpu, Fast> a;
        a.start(std::make_unique<FakeGpu>());
        platform::GpuBringUp<FakeGpu, Fast> b = std::move(a);   // Win32: a prestart adopted by the window
        auto t = b.first_frame(2s);
        check(t && *t && (*t)->prepared == 1, "a bring-up begun elsewhere moves to its window intact");
    }
    {
        {
            platform::GpuBringUp<FakeGpu, Glacial> b;
            b.start(std::make_unique<FakeGpu>());
        }
        check(Glacial::done, "one dropped while its driver is still starting waits for it (exit never runs under a driver)");
    }
}

// ── one source of truth: the hand-written Metal shader ────────────────────────
//
// Vulkan's shader is transpiled from render/kernel.hpp; the MSL in
// shader_source.hpp is still hand-written (it cannot be built or tested off
// Apple). Every constant it spells out must equal the kernel's, checked here
// on EVERY platform, so a kind/flag renumbered in the kernel fails CI on
// Linux instead of silently mis-shading on a Mac.
static int check_metal_mirrors() {
    namespace k = mayag::kernel;
    const std::string_view msl = mayag::render::shaders::msl_shaders;
    struct C { const char* name; unsigned v; };
    const C want[] = {
        {"KIND_ROUNDED_BOX", k::KIND_ROUNDED_BOX}, {"KIND_RING", k::KIND_RING}, {"KIND_LINE", k::KIND_LINE},
        {"KIND_GLYPH", k::KIND_GLYPH}, {"KIND_TEXTURE", k::KIND_TEXTURE}, {"KIND_SHADOW", k::KIND_SHADOW},
        {"KIND_ARC", k::KIND_ARC}, {"KIND_COLOR_GLYPH", k::KIND_COLOR_GLYPH}, {"KIND_QUAD", k::KIND_QUAD},
        {"FLAG_GRADIENT", k::FLAG_GRADIENT}, {"FLAG_RADIAL", k::FLAG_RADIAL}, {"FLAG_ANGULAR", k::FLAG_ANGULAR},
        {"FLAG_SRGB", k::FLAG_SRGB}, {"FLAG_STROKE", k::FLAG_STROKE}, {"FLAG_INSET", k::FLAG_INSET},
        {"FLAG_GLYPH_SDF", k::FLAG_GLYPH_SDF},
    };
    int bad = 0;
    for (const C& c : want) {
        const std::string needle = std::string{c.name} + " = " + std::to_string(c.v) + "u";
        if (msl.find(needle) == std::string_view::npos) {
            std::printf("  FAIL  Metal shader's %s is not the kernel's %u\n", c.name, c.v);
            ++bad;
        }
    }
    // The vertex quad pad: kernel::quad_pad, spelled with the same numbers.
    const std::string pad = "(I.kind == " + std::to_string(k::KIND_SHADOW) + "u && (I.flags & " +
                            std::to_string(k::FLAG_INSET) + "u) == 0u) ? I.params.x + 1.0 : 1.0";
    if (msl.find(pad) == std::string_view::npos || k::quad_pad(k::KIND_SHADOW, 0u, 4.0f) != 5.0f ||
        k::shadow_coverage(k::quad_pad(k::KIND_SHADOW, 0u, 4.0f) - 1.0f, 4.0f) != 0.0f ||   // (nothing of it is past its quad)
        k::quad_pad(k::KIND_GLYPH, 0u, 4.0f) != 1.0f) {
        std::printf("  FAIL  Metal shader's quad pad differs from kernel::quad_pad\n");
        ++bad;
    }
    std::printf("metal shader mirrors kernel.hpp: %s\n", bad == 0 ? "ok" : "DRIFT");
    return bad;
}

// The kernel must stay in its transpilable subset, so it carries its own
// sRGB transfer functions; they must equal core/color.hpp's (which the
// framebuffer encode and the font engine use) everywhere, or text and
// colours would decode differently on CPU and GPU.
static int check_transfer_functions() {
    int bad = 0;
    float worst = 0.0f;
    for (int i = 0; i <= 4096; ++i) {
        const float x = static_cast<float>(i) / 4096.0f;
        worst = std::max(worst, std::abs(mayag::kernel::srgb_to_linear(x) - mayag::detail::srgb_to_linear(x)));
        worst = std::max(worst, std::abs(mayag::kernel::linear_to_srgb(x) - mayag::detail::linear_to_srgb(x)));
    }
    if (worst > 1e-6f) { std::printf("  FAIL  kernel sRGB curves differ from core/color.hpp by %g\n", static_cast<double>(worst)); ++bad; }
    // Metal's SDF band fallback is the kernel's sdf_edge_fallback.
    char band[64];
    std::snprintf(band, sizeof band, "params.x : %g;", static_cast<double>(mayag::kernel::sdf_edge_fallback));
    if (std::string_view{mayag::render::shaders::msl_kernel}.find(band) == std::string_view::npos) {
        std::printf("  FAIL  Metal SDF band fallback is not kernel::sdf_edge_fallback\n"); ++bad;
    }
    std::printf("transfer functions + SDF band single-sourced: %s\n", bad == 0 ? "ok" : "DRIFT");
    return bad;
}

// The software rasteriser skips an inner shadow's hollow middle (where the
// kernel's coverage is exactly 0). Pixel for pixel, it must draw what the
// kernel evaluated everywhere draws -- offsets, spreads, blurs, corners,
// fractional rects.
static int check_inset_shadow_skip() {
    namespace k = mayag::kernel;
    using namespace mayag;
    int bad = 0, cases = 0;
    for (const float blur : {0.0f, 1.5f, 6.0f, 20.0f})
        for (const float spread : {0.0f, 3.0f})
            for (const float r : {0.0f, 4.5f, 12.0f})
                for (const Vec2 off : {Vec2{0.0f, 0.0f}, Vec2{3.0f, -7.5f}})
                    for (const Rect rc : {Rect{10.0f, 12.0f, 200.0f, 120.0f}, Rect{7.3f, 5.6f, 151.4f, 97.9f}, Rect{-30.0f, -20.0f, 300.0f, 200.0f}}) {
                        ++cases;
                        DrawList dl;
                        dl.shadow(rc, Shadow{.offset = off, .blur = blur, .spread = spread, .color = rgba<0x102030c0>, .inset = true}, Corners{r});
                        backend::Framebuffer got{240, 160}, want{240, 160};
                        got.clear(rgba<0xf0e0d0ff>);
                        want.clear(rgba<0xf0e0d0ff>);
                        backend::Software::render(dl, got);
                        const Instance& in = dl.instances().front();
                        const Rect s{in.rect.x, in.rect.y, in.rect.z, in.rect.w};
                        for (int y = 0; y < 160; ++y)
                            for (int x = 0; x < 240; ++x) {
                                const Vec2 p{static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f};
                                k::Fragment f;
                                f.local = p - s.center();
                                f.frag = p;
                                f.half = s.half();
                                f.radii = in.radii;
                                f.axis = in.axis;
                                f.params = in.params;
                                f.px = 1.0f;
                                f.kind = in.kind;
                                f.flags = in.flags;
                                const float cov = k::shape_coverage(f);
                                if (cov > 0.001f) want.blend(x, y, in.color, cov);
                            }
                        if (got.to_rgba8() != want.to_rgba8()) {
                            const auto d = [](float v) { return static_cast<double>(v); };
                            std::printf("  FAIL  inset shadow skip differs: blur %g spread %g r %g off %g,%g rect %g,%g %gx%g\n", d(blur), d(spread), d(r),
                                        d(off.x), d(off.y), d(rc.origin.x), d(rc.origin.y), d(rc.size.x), d(rc.size.y));
                            ++bad;
                        }
                    }
    std::printf("inset shadow: the skipped middle draws what the kernel draws (%d cases): %s\n", cases, bad == 0 ? "ok" : "DIFFERS");
    return bad;
}

// The bitmap-glyph loop reads the coverage plane itself when the sampler
// exposes one; that must draw exactly what the per-pixel virtual `sample`
// draws, for any plane, any uv window, fractional placement and ink.
namespace {
struct PlaneSampler final : mayag::backend::CoverageSampler {
    std::vector<std::uint8_t> px; int w = 0, h = 0; bool expose = true;
    float sample(std::uint32_t, float u, float v) const override {
        const float fx = mayag::num::clamp(u * static_cast<float>(w) - 0.5f, 0.0f, static_cast<float>(w - 1));
        const float fy = mayag::num::clamp(v * static_cast<float>(h) - 0.5f, 0.0f, static_cast<float>(h - 1));
        const int x0 = static_cast<int>(fx), y0 = static_cast<int>(fy);
        const int x1 = std::min(x0 + 1, w - 1), y1 = std::min(y0 + 1, h - 1);
        const float tx = fx - static_cast<float>(x0), ty = fy - static_cast<float>(y0);
        const auto at = [&](int x, int y) { return static_cast<float>(px[static_cast<std::size_t>(y) * w + x]) / 255.0f; };
        return mayag::num::lerp(mayag::num::lerp(at(x0, y0), at(x1, y0), tx), mayag::num::lerp(at(x0, y1), at(x1, y1), tx), ty);
    }
    Plane coverage_plane(std::uint32_t) const override { return expose ? Plane{px.data(), w, h} : Plane{}; }
};
// 0xRRGGBBAA as a colour.
mayag::Color<mayag::Srgb> ink_color(std::uint32_t ink) {
    const auto byte = [ink](int sh) { return static_cast<std::uint8_t>((ink >> sh) & 255u); };
    return mayag::rgb8(byte(24), byte(16), byte(8), byte(0));
}
}  // namespace

static int check_glyph_plane_loop() {
    using namespace mayag;
    PlaneSampler s;
    s.w = 64; s.h = 48;
    s.px.resize(64 * 48);
    std::uint32_t seed = 12345;
    for (std::size_t i = 0; i < s.px.size(); ++i) {
        seed = seed * 1664525u + 1013904223u;
        s.px[i] = (seed >> 24) % 3 == 0 ? static_cast<std::uint8_t>(seed >> 16) : 0;   // sparse, like a glyph's quad
    }
    int bad = 0, cases = 0;
    for (const Rect dst : {Rect{10.0f, 12.0f, 9.0f, 17.0f}, Rect{20.3f, 5.6f, 8.7f, 15.2f}, Rect{-3.0f, -2.0f, 30.0f, 20.0f}, Rect{50.5f, 40.5f, 40.0f, 30.0f}})
        for (const Rect uv : {Rect{0.0f, 0.0f, 1.0f, 1.0f}, Rect{0.1f, 0.2f, 0.3f, 0.4f}, Rect{0.5f, 0.5f, 0.125f, 0.25f}})
            for (const std::uint32_t ink : {0xffffffffu, 0x336699ffu, 0xc08040a0u, 0x00000040u}) {
                ++cases;
                DrawList dl;
                dl.glyph(dst, uv, ink_color(ink));
                backend::Framebuffer a{96, 80}, b{96, 80};
                a.clear(rgba<0x20304fff>);
                b.clear(rgba<0x20304fff>);
                s.expose = true;  backend::Software::render(dl, a, &s);
                s.expose = false; backend::Software::render(dl, b, &s);
                if (a.to_rgba8() != b.to_rgba8()) { std::printf("  FAIL  glyph plane loop differs (case %d)\n", cases); ++bad; }
            }
    std::printf("glyph loop: the plane read draws what the virtual sample draws (%d cases): %s\n", cases, bad == 0 ? "ok" : "DIFFERS");
    return bad;
}

// Subpixel glyphs: three texels per pixel, blended per channel. With equal
// coverage in all three it is exactly the greyscale blend, and a coverage in
// one channel moves only that channel.
static int check_lcd_glyph() {
    using namespace mayag;
    int bad = 0;
    PlaneSampler lcd, grey;
    lcd.w = 24; lcd.h = 4; lcd.px.assign(24 * 4, 0);
    grey.w = 8; grey.h = 4; grey.px.assign(8 * 4, 0);
    std::uint32_t seed = 99;
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 8; ++x) {
            seed = seed * 1664525u + 1013904223u;
            const auto c = static_cast<std::uint8_t>(seed >> 24);
            grey.px[static_cast<std::size_t>(y) * 8 + x] = c;
            for (int k = 0; k < 3; ++k) lcd.px[static_cast<std::size_t>(y) * 24 + 3 * x + k] = c;
        }
    const Rect dst{3.0f, 2.0f, 8.0f, 4.0f};
    for (const std::uint32_t ink : {0xffffffffu, 0x336699ffu, 0xc08040a0u}) {
        DrawList a, b;
        const Color<Srgb> col = ink_color(ink);
        a.glyph_lcd(dst, Rect{0, 0, 1, 1}, col);
        b.glyph(dst, Rect{0, 0, 1, 1}, col);
        backend::Framebuffer fa{16, 10}, fb{16, 10};
        fa.clear(rgba<0x20304fff>); fb.clear(rgba<0x20304fff>);
        backend::Software::render(a, fa, &lcd);
        backend::Software::render(b, fb, &grey);
        if (fa.to_rgba8() != fb.to_rgba8()) { std::printf("  FAIL  lcd with equal channels differs from greyscale (ink %08x)\n", ink); ++bad; }
    }
    // One channel only: red coverage lights red alone.
    std::fill(lcd.px.begin(), lcd.px.end(), std::uint8_t{0});
    for (int y = 0; y < 4; ++y) for (int x = 0; x < 8; ++x) lcd.px[static_cast<std::size_t>(y) * 24 + 3 * x] = 255;
    DrawList d;
    d.glyph_lcd(dst, Rect{0, 0, 1, 1}, rgb8(255, 255, 255, 255));
    backend::Framebuffer f{16, 10};
    f.clear(rgba<0x000000ff>);
    backend::Software::render(d, f, &lcd);
    const auto px = f.to_rgba8();
    const std::size_t at = (static_cast<std::size_t>(3) * 16 + 5) * 4;
    if (!(px[at] == 255 && px[at + 1] == 0 && px[at + 2] == 0)) { std::printf("  FAIL  red coverage moved other channels (%d %d %d)\n", px[at], px[at + 1], px[at + 2]); ++bad; }
    const std::size_t outside = (static_cast<std::size_t>(3) * 16 + 12) * 4;
    if (px[outside] != 0) { std::printf("  FAIL  lcd quad painted outside its rect\n"); ++bad; }
    std::printf("lcd glyph: per-channel blend, equal channels = greyscale: %s\n", bad == 0 ? "ok" : "DIFFERS");
    return bad;
}

// Linear-light text (FLAG_GLYPH_LINEAR, the FreeType look): white text over
// black is EXACTLY a linear blend of the raw coverage, black text is
// untouched, the plane loop agrees with the virtual sample, and the
// software's table curve agrees with the kernel's (the shader's) exact one.
static int check_linear_glyph() {
    using namespace mayag;
    int bad = 0;
    PlaneSampler s;
    s.w = 16; s.h = 1; s.px.resize(16);
    for (int i = 0; i < 16; ++i) s.px[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(i * 17);
    const Rect dst{0.0f, 0.0f, 16.0f, 1.0f};
    {   // white on black: the encoded result is enc(c)
        DrawList dl;
        dl.glyph(dst, Rect{0, 0, 1, 1}, rgb8(255, 255, 255, 255), false, 0.0f, 0.0f, instance_flags::glyph_linear);
        backend::Framebuffer f{16, 1};
        f.clear(rgba<0x000000ff>);
        backend::Software::render(dl, f, &s);
        const auto px = f.to_rgba8();
        for (int i = 0; i < 16; ++i) {
            const float c = static_cast<float>(i * 17) / 255.0f;
            const int want = static_cast<int>(std::lround(::mayag::detail::linear_to_srgb(c) * 255.0f));
            if (std::abs(px[static_cast<std::size_t>(i) * 4] - want) > 1) {
                std::printf("  FAIL  white on black at coverage %.3f: %d, a linear blend gives %d\n", static_cast<double>(c), px[static_cast<std::size_t>(i) * 4], want);
                ++bad;
            }
        }
    }
    {   // black on white: the flag changes nothing
        DrawList a, b;
        a.glyph(dst, Rect{0, 0, 1, 1}, rgb8(0, 0, 0, 255), false, 0.0f, 0.0f, instance_flags::glyph_linear);
        b.glyph(dst, Rect{0, 0, 1, 1}, rgb8(0, 0, 0, 255));
        backend::Framebuffer fa{16, 1}, fb{16, 1};
        fa.clear(rgba<0xffffffff>); fb.clear(rgba<0xffffffff>);
        backend::Software::render(a, fa, &s);
        backend::Software::render(b, fb, &s);
        if (fa.to_rgba8() != fb.to_rgba8()) { std::printf("  FAIL  dark text changed by the linear-light flag\n"); ++bad; }
    }
    for (const std::uint32_t ink : {0xffe6c7ffu, 0xcba6f7ffu, 0x808080ffu, 0x40ff40c0u}) {   // plane = virtual
        DrawList dl;
        dl.glyph(Rect{1.3f, 0.0f, 16.0f, 1.0f}, Rect{0, 0, 1, 1}, ink_color(ink),
                 false, 0.0f, 0.0f, instance_flags::glyph_linear);
        backend::Framebuffer a{20, 1}, b{20, 1};
        a.clear(rgba<0x1b0c18ff>); b.clear(rgba<0x1b0c18ff>);
        s.expose = true;  backend::Software::render(dl, a, &s);
        s.expose = false; backend::Software::render(dl, b, &s);
        s.expose = true;
        if (a.to_rgba8() != b.to_rgba8()) { std::printf("  FAIL  linear glyph: plane loop differs (ink %08x)\n", ink); ++bad; }
        // the software curve against the kernel's exact one
        Instance inst{};
        inst.flags = kernel::FLAG_GLYPH_LINEAR;
        {
            const float alpha = static_cast<float>(ink & 255) / 255.0f;
            const auto ch = [&](int sh) { return ::mayag::detail::srgb_to_linear(static_cast<float>((ink >> sh) & 255) / 255.0f) * alpha; };
            inst.color = Vec4{ch(24), ch(16), ch(8), alpha};
        }
        const backend::LinearLight lin = backend::linear_light_of(inst);
        const kernel::vec4 kc{inst.color.x, inst.color.y, inst.color.z, inst.color.w};
        for (int i = 0; i <= 64; ++i) {
            const float c = static_cast<float>(i) / 64.0f;
            const float d = std::fabs(lin(c, backend::srgb_lut()) - kernel::linear_light_coverage(c, kc));
            if (d > 2e-3f) {
                std::printf("  FAIL  software curve off the kernel's by %.4f (ink %08x, c %.3f)\n", static_cast<double>(d), ink, static_cast<double>(c));
                ++bad;
                break;
            }
        }
    }
    std::printf("linear-light glyph: white on black is a linear blend, dark text untouched, CPU curve = kernel: %s\n",
                bad == 0 ? "ok" : "DIFFERS");
    return bad;
}

int main() {
    if (check_glyph_plane_loop() != 0) return 1;
    if (check_lcd_glyph() != 0) return 1;
    if (check_linear_glyph() != 0) return 1;
    if (check_metal_mirrors() != 0) return 1;
    if (check_transfer_functions() != 0) return 1;
    if (check_inset_shadow_skip() != 0) return 1;
    check_gpu_bringup();
    check_capability_types();
    std::printf("mayag backend boundary\n======================\n");

    // ── the GPU knobs mean ONE thing (backend/gpu_policy.hpp) ──
    section("the GPU knobs: one meaning");
    {
        namespace gp = backend::gpu_policy;
        using C = gp::Choice;
        static const char* backend_v = nullptr;
        static const char* wait_v = nullptr;
        static const char* async_v = nullptr;
        static const char* present_v = nullptr;
        const gp::EnvLookup env = [](const char* k) -> const char* {
            const std::string_view s{k};
            return s == "MAYAG_BACKEND" ? backend_v : s == "MAYAG_GPU_WAIT_MS" ? wait_v
                 : s == "MAYAG_GPU_ASYNC" ? async_v : s == "MAYAG_PRESENT" ? present_v : nullptr;
        };
        backend_v = nullptr;
        const bool unset_all = gp::allows(C::vulkan, env) && gp::allows(C::metal, env) && !gp::software_only(env);
        backend_v = "gpu";
        const bool gpu_all = gp::allows(C::vulkan, env) && gp::allows(C::d3d11, env) && !gp::prefers(C::vulkan, env);
        backend_v = "software";
        const bool soft = gp::software_only(env) && !gp::allows(C::metal, env) && !gp::allows(C::vulkan, env);
        backend_v = "vulkan";
        const bool vk = gp::allows(C::vulkan, env) && gp::prefers(C::vulkan, env) && !gp::allows(C::metal, env);
        backend_v = "nonsense";
        const bool junk = gp::allows(C::metal, env) && !gp::software_only(env);
        backend_v = nullptr;
        check(unset_all && gpu_all && soft && vk && junk,
              "MAYAG_BACKEND: unset or gpu = any GPU, a name = that one, software = none, unknown = ignored");
        const bool waits = gp::first_frame_wait(C::vulkan, env).count() == 3000 &&
                           gp::first_frame_wait(C::d3d11, env).count() == 1000 &&
                           gp::first_frame_wait(C::vulkan, true, env).count() == 0;
        wait_v = "0";
        const bool zero = gp::first_frame_wait(C::vulkan, env).count() == 0;
        wait_v = "500";
        const bool said = gp::first_frame_wait(C::vulkan, true, env).count() == 500;
        wait_v = nullptr; async_v = "0";
        const bool forever = gp::first_frame_wait(C::d3d11, env).count() > 1'000'000;
        async_v = nullptr;
        check(waits && zero && said && forever, "first frame waits 3 s for Vulkan, 1 s for D3D11/Metal, 0 for cpu_first; WAIT_MS and ASYNC=0 override all");
        present_v = "fifo";
        const bool fifo = gp::present_mode(env) == gp::Present::fifo;
        present_v = "immediate";
        const bool imm = gp::present_mode(env) == gp::Present::immediate;
        present_v = nullptr;
        check(fifo && imm && gp::present_mode(env) == gp::Present::device_default, "MAYAG_PRESENT: fifo / immediate / the device's");
    }

    // ── each OS's preference, checked from ANY machine (it is a table) ──
    section("backend preference per OS");
    {
        using backend::Api;
        using K = target::os_kind;
        const auto first = [](K os) { return backend::preferred_order(os).front(); };
        bool soft_last = true;
        for (K os : {K::windows, K::apple, K::gnu_linux, K::android, K::freebsd, K::openbsd, K::netbsd, K::emscripten,
                     K::other_unix})
            soft_last = soft_last && backend::preferred_order(os).back() == Api::software;
        check(first(K::apple) == Api::metal && first(K::windows) == Api::d3d12 && first(K::gnu_linux) == Api::vulkan &&
                  first(K::android) == Api::vulkan && first(K::emscripten) == Api::webgpu,
              "Metal on Apple, D3D12 on Windows, Vulkan on Linux and Android, WebGPU on the web");
        check(soft_last, "every OS ends in the software rasteriser, which cannot fail");
        check(backend::preferred_order() == backend::preferred_order(target::os), "this build reads its own OS's row");
    }

    // ── what the core knows ─────────────────────────────────────────
    section("the registry");
    {
        const auto before = backend::registry().size();
        check(before >= 1, "at least one backend registered itself statically");

        // Registering a brand-new backend is one call. No core file changes.
        backend::register_backend({backend::Api::software,
                                   &ChalkBackend::create,
                                   &ChalkBackend::create_offscreen});
        check(backend::registry().size() == before + 1,
              "a new backend joins with a single register_backend() call");
    }

    // ── a backend the core has never heard of can render a real UI ──
    section("an unknown backend renders a real scene");
    {
        using namespace mayag::dsl;
        const int W = 80, H = 40;

        auto ui = box() | size(80, 40) | bg(rgb<0xFF0000>);
        Node n = ui.build();
        layout::layout_tree(n, {static_cast<float>(W), static_cast<float>(H)},
                            layout::default_measurer());
        DrawList dl;
        render::paint(n, dl, {});

        ChalkBackend chalk;
        std::vector<std::uint8_t> px;
        const bool ok = chalk.render_offscreen(dl, W, H, colors::black, px);

        check(ok, "the unknown backend rendered a frame");
        check(px.size() == static_cast<std::size_t>(W) * H * 4,
              "it produced a correctly sized RGBA8 buffer");
        check(ChalkBackend::instances_seen > 0,
              "the core handed it the draw list without knowing what it is");

        // It really drew: the centre pixel is the box's red, not the clear.
        const std::size_t mid = (static_cast<std::size_t>(H / 2) * W + W / 2) * 4;
        check(px[mid] > 200 && px[mid + 1] < 60,
              "its output reached the caller unmodified");
    }

    // ── the interface does not leak GPU assumptions ─────────────────
    section("the interface fits a non-GPU backend");
    {
        // The software rasteriser implements the SAME interface as Vulkan. If
        // `Device` had grown a swapchain, a command buffer or a descriptor set,
        // this would be impossible and every caller would need a special case.
        auto sw = backend::create_offscreen_device(backend::Api::software);
        check(sw != nullptr, "the software rasteriser is an ordinary Device");
        if (sw) {
            check(sw->info().api == backend::Api::software,
                  "it reports itself through the same DeviceInfo");
            std::vector<std::uint8_t> px;
            DrawList empty;
            check(sw->render_offscreen(empty, 4, 4, colors::black, px),
                  "it satisfies the required offscreen path");
        }
    }

    // ── selection is policy, not plumbing ───────────────────────────
    section("runtime selection");
    {
        // Every backend is reachable by name, so a user can force one without a
        // rebuild and a test can compare two directly.
        auto sw = backend::create_offscreen_device(backend::Api::software);
        check(sw && sw->info().api == backend::Api::software,
              "a specific backend can be requested by api");

        auto best = backend::create_offscreen_device();
        check(best != nullptr,
              "the registry always yields a device (software cannot fail)");
    }

    // ── the atlas crosses the boundary without the font engine ──────
    section("the glyph atlas is type-erased");
    {
        auto stack = typo::system::default_stack();
        // view_of() adapts ANY atlas to the plain struct a backend sees, so the
        // font engine's types never appear in a backend's signature.
        const auto view = backend::view_of(stack->atlas());
        check(view.width > 0 && view.height > 0,
              "an atlas becomes a plain AtlasView");

        ChalkBackend chalk;
        chalk.sync_atlas(view);
        check(chalk.atlas_w_ == view.width,
              "a backend consumes it without naming a font type");
    }

    std::printf("\n%s  %d checks, %d failures\n",
                failures == 0 ? "PASS" : "FAIL", checks, failures);
    return failures == 0 ? 0 : 1;
}
