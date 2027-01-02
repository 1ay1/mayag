#pragma once
// mayag::backend::Software — the reference rasteriser
//
// Every mayag backend must produce the same pixels. This one is the standard
// they are measured against: it evaluates the exact same `sdf::` functions the
// shaders do, in linear light, on the CPU.
//
// It exists for three reasons, all load-bearing:
//   1. mayag runs with NO GPU at all — CI, servers, containers, SSH sessions.
//   2. Golden-image tests compare GPU output against this, so a shader bug in
//      one backend is caught mechanically instead of by eye.
//   3. It is the executable specification of the shading model. If the prose
//      and this file disagree, this file is right.
//
// It is scalar and single-threaded by default but tiles trivially; a 1080p
// frame of typical UI runs in a few milliseconds because the per-instance
// bounding box means most pixels are never visited.

#include "../core/color.hpp"
#include "../render/draw_list.hpp"
#include "../render/kernel.hpp"
#include "../render/sdf.hpp"

#include <algorithm>
#include <cmath>
#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <span>
#include <vector>

namespace mayag::backend {

namespace detail {

/// Linear -> sRGB 8-bit, as a table.
///
/// The exact conversion needs a `pow(x, 1/2.4)` per channel, which is ~2.7
/// MILLION calls for one 1020x880 frame and measured at 70 ms — nine times
/// the cost of actually rendering that frame. Since the output is only 8
/// bits, the whole function has at most 256 distinguishable results, so a
/// 4096-entry table is both exact to the last bit and ~200x faster.
///
/// 4096 entries (12-bit input) keeps the darkest steps accurate, where sRGB's
/// curve is steepest and banding would otherwise be visible.
struct SrgbEncodeTable {
    static constexpr std::size_t size = 4096;
    std::array<std::uint8_t, size> lut{};

    constexpr SrgbEncodeTable() {
        for (std::size_t i = 0; i < size; ++i) {
            const float linear = static_cast<float>(i) / static_cast<float>(size - 1);
            const float encoded = ::mayag::detail::linear_to_srgb(linear);   // core/color.hpp: the C++ OETF
            lut[i] = static_cast<std::uint8_t>(num::saturate(encoded) * 255.0f + 0.5f);
        }
    }

    [[nodiscard]] constexpr std::uint8_t operator()(float linear) const noexcept {
        const float c = num::saturate(linear);
        return lut[static_cast<std::size_t>(c * static_cast<float>(size - 1) + 0.5f)];
    }
};

/// Built once at namespace scope. `constinit` guarantees it is computed at
/// compile time rather than during static initialisation.
constinit inline const SrgbEncodeTable srgb_encode{};

/// The sRGB transfer both ways in float, as linearly interpolated tables:
/// the text blend needs nine pows per pixel (decode three, encode six), the
/// single biggest cost of a text-heavy software frame. 1024 intervals keep
/// the error under 1e-4 everywhere -- forty times finer than an 8-bit step,
/// so the pixels are identical -- and the dark toe is linear, so the
/// interpolation is exact there.
struct SrgbFloatTables {
    static constexpr std::size_t n = 1024;
    std::array<float, n + 2> to_enc{}, to_lin{};
    SrgbFloatTables() {
        for (std::size_t i = 0; i <= n + 1; ++i) {
            const float x = std::min(static_cast<float>(i) / static_cast<float>(n), 1.0f);
            to_enc[i] = ::mayag::detail::linear_to_srgb(x);
            to_lin[i] = ::mayag::detail::srgb_to_linear(x);
        }
    }
    [[nodiscard]] static float lerp(const std::array<float, n + 2>& t, float v) noexcept {
        const float x = num::saturate(v) * static_cast<float>(n);
        const auto i = static_cast<std::size_t>(x);
        const float f = x - static_cast<float>(i);
        return t[i] + (t[i + 1] - t[i]) * f;
    }
    [[nodiscard]] float enc(float v) const noexcept { return lerp(to_enc, v); }
    [[nodiscard]] float dec(float v) const noexcept { return lerp(to_lin, v); }
};

}  // namespace detail

[[nodiscard]] inline const detail::SrgbFloatTables& srgb_lut() noexcept {
    static const detail::SrgbFloatTables t;
    return t;
}

/// kernel::encoded_text_source with the table encode: the same formula.
[[nodiscard]] inline Vec4 fast_text_source(float cov, Vec4 c) noexcept {
    const float a = c.w;
    if (a <= 1e-6f) return Vec4{0.0f, 0.0f, 0.0f, 0.0f};
    const float t = num::saturate(cov * a);
    const auto& l = srgb_lut();
    return Vec4{l.enc(c.x / a) * t, l.enc(c.y / a) * t, l.enc(c.z / a) * t, t};
}

/// The part of the text blend that depends only on the ink: its colour,
/// encoded, and its alpha. One glyph instance has one ink, so the loop over
/// its pixels computes this once instead of three divides and three
/// table encodes per pixel.
struct TextInk {
    float r{}, g{}, b{}, a{};
};

[[nodiscard]] inline TextInk text_ink(Vec4 c) noexcept {
    const float a = c.w;
    if (a <= 1e-6f) return TextInk{};
    const auto& l = srgb_lut();
    return TextInk{l.enc(c.x / a), l.enc(c.y / a), l.enc(c.z / a), a};
}

/// kernel::linear_light_coverage with its per-ink part hoisted out of the
/// pixel loop and the sRGB encode from the table (1e-4 of the exact curve):
/// the same coverage the GPU computes, without a pow per pixel.
struct LinearLight {
    float lum = 0.0f, inv_enc = 0.0f, t = 0.0f;   ///< t = 0: off
    [[nodiscard]] float operator()(float cov, const detail::SrgbFloatTables& l) const noexcept {
        if (t <= 0.0f || cov <= 0.0f || cov >= 1.0f) return cov;
        return num::saturate(cov + (l.enc(cov * lum) * inv_enc - cov) * t);
    }
};
[[nodiscard]] inline LinearLight linear_light_of(const Instance& inst) noexcept {
    if ((inst.flags & kernel::FLAG_GLYPH_LINEAR) == 0u) return {};
    const Vec4 c = inst.color;
    const float a = c.w > 1e-4f ? c.w : 1.0f;
    const float lum = num::saturate((0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z) / a);
    const float enc = ::mayag::detail::linear_to_srgb(lum);
    if (enc <= 0.35f) return {};
    const float s = num::saturate((enc - 0.35f) / 0.3f);
    return LinearLight{lum, 1.0f / enc, s * s * (3.0f - 2.0f * s)};
}

/// A linear-light RGBA framebuffer. Compositing happens here, in linear space,
/// premultiplied — the encode to sRGB is a single final pass.
class Framebuffer {
  public:
    Framebuffer(int w, int h) : width_{w}, height_{h}, pixels_(static_cast<std::size_t>(w) * h) {}

    [[nodiscard]] int width() const noexcept { return width_; }
    [[nodiscard]] int height() const noexcept { return height_; }

    void clear(Color<Srgb> c) {
        const auto l = c.to<Linear>();
        const Vec4 pre{l.c0 * l.a, l.c1 * l.a, l.c2 * l.a, l.a};
        for (auto& p : pixels_) p = pre;
        invalidate_tiles();
    }

    /// Damage memory for the tiled rasteriser: per tile, a key of everything
    /// that decided its pixels last frame (0 = unknown), and whether this
    /// frame changed it. A frame whose tile has the same key keeps the
    /// pixels it already has. Anything that writes pixels OUTSIDE
    /// Tiled::render must call invalidate_tiles().
    struct TileMemory {
        std::vector<std::uint64_t> keys;
        std::vector<std::uint8_t>  dirty;   ///< 1 = re-shaded by the last render
        int tiles_x = 0, tiles_y = 0;
        bool valid = false;                 ///< `dirty` describes the last render
    };
    [[nodiscard]] TileMemory& tile_memory() noexcept { return tiles_; }
    [[nodiscard]] const TileMemory& tile_memory() const noexcept { return tiles_; }
    void invalidate_tiles() noexcept {
        std::fill(tiles_.keys.begin(), tiles_.keys.end(), 0);
        tiles_.valid = false;
    }

    /// Change size in place, keeping what can still be reused: pixels stay
    /// at their coordinates, and a tile of `tile` px that exists at both
    /// sizes with the same extent keeps its damage key, so the next tiled
    /// render re-shades only what moved or was exposed. A window dragged
    /// larger or smaller then repaints its edges, not every pixel.
    void resize(int w, int h, int tile) {
        if (w == width_ && h == height_) return;
        std::vector<Vec4> px(static_cast<std::size_t>(w) * h);
        const int cw = std::min(w, width_), ch = std::min(h, height_);
        for (int y = 0; y < ch; ++y)
            std::copy_n(pixels_.begin() + static_cast<std::ptrdiff_t>(y) * width_, cw,
                        px.begin() + static_cast<std::ptrdiff_t>(y) * w);
        TileMemory& m = tiles_;
        const int ntx = (w + tile - 1) / tile, nty = (h + tile - 1) / tile;
        std::vector<std::uint64_t> keys(static_cast<std::size_t>(ntx) * nty, 0);
        if (tile > 0 && m.keys.size() == static_cast<std::size_t>(m.tiles_x) * m.tiles_y) {
            const auto extent = [tile](int i, int size) { return std::min(tile, size - i * tile); };
            for (int ty = 0; ty < std::min(nty, m.tiles_y); ++ty)
                for (int tx = 0; tx < std::min(ntx, m.tiles_x); ++tx)
                    if (extent(tx, w) == extent(tx, width_) && extent(ty, h) == extent(ty, height_))
                        keys[static_cast<std::size_t>(ty) * ntx + tx] = m.keys[static_cast<std::size_t>(ty) * m.tiles_x + tx];
        }
        m.keys = std::move(keys);
        m.tiles_x = ntx;
        m.tiles_y = nty;
        m.dirty.assign(m.keys.size(), 1);
        m.valid = false;
        pixels_ = std::move(px);
        width_ = w;
        height_ = h;
    }

    /// The same move for an encoded RGBA8 copy of these pixels (a window's
    /// upload buffer), so encode_damaged can stay incremental across it.
    static void resize_encoded(std::vector<std::uint8_t>& px, int ow, int oh, int w, int h) {
        std::vector<std::uint8_t> out(static_cast<std::size_t>(w) * h * 4, 0);
        if (px.size() == static_cast<std::size_t>(ow) * oh * 4) {
            const int cw = std::min(w, ow), ch = std::min(h, oh);
            for (int y = 0; y < ch; ++y)
                std::copy_n(px.begin() + static_cast<std::ptrdiff_t>(y) * ow * 4, cw * 4,
                            out.begin() + static_cast<std::ptrdiff_t>(y) * w * 4);
        }
        px = std::move(out);
    }

    [[nodiscard]] Vec4& at(int x, int y) noexcept {
        return pixels_[static_cast<std::size_t>(y) * width_ + x];
    }
    [[nodiscard]] const Vec4& at(int x, int y) const noexcept {
        return pixels_[static_cast<std::size_t>(y) * width_ + x];
    }

    /// Source-over with premultiplied operands — one multiply-add per channel.
    void blend(int x, int y, Vec4 src_premul, float cov) noexcept {
        if (cov <= 0.0f) return;
        Vec4& dst = at(x, y);
        const Vec4 s = src_premul * cov;
        // Opaque source replaces the destination outright; that is the common
        // case for backgrounds and panels, and it skips three multiplies.
        if (s.w >= 1.0f) { dst = s; return; }
        const float ia = 1.0f - s.w;
        dst = Vec4{s.x + dst.x * ia, s.y + dst.y * ia, s.z + dst.z * ia, s.w + dst.w * ia};
    }

    /// Text blending exactly as CoreGraphics draws glyphs into an sRGB
    /// context: per channel, a linear interpolation in ENCODED values,
    /// enc(dst) + (enc(src) - enc(dst)) * coverage * alpha, stored back as
    /// linear light (verified against CoreText within 1/255 for every text
    /// and background colour tried, including coloured text, where blending
    /// in linear light is off by up to 30/255 at glyph edges).
    void blend_text(int x, int y, Vec4 src_premul, float cov) noexcept {
        if (cov <= 0.0f || src_premul.w <= 0.0f) return;
        blend_text(x, y, text_ink(src_premul), cov, srgb_lut());
    }

    /// The same blend with the ink's encode already done (see TextInk).
    void blend_text(int x, int y, const TextInk& ink, float cov,
                    const detail::SrgbFloatTables& l) noexcept {
        if (cov <= 0.0f || ink.a <= 0.0f) return;
        Vec4& dst = at(x, y);
        // THE formula is kernel::encoded_text_source: the encoded source of a
        // premultiplied "over" in encoded space, which is what the GPU's
        // fixed-function blend applies on a UNORM view. Here the same "over"
        // is done in software on the encoded destination, so CPU and GPU
        // cannot disagree on the blend.
        const float t = num::saturate(cov * ink.a);
        const float k = 1.0f - t;
        const float sr = ink.r * t, sg = ink.g * t, sb = ink.b * t;
        if (dst.w == 1.0f) {
            // Opaque backdrop, the usual case: the un-premultiply divides by
            // one and the output alpha stays one, so both drop out exactly.
            dst = Vec4{l.dec(sr + l.enc(dst.x) * k), l.dec(sg + l.enc(dst.y) * k),
                       l.dec(sb + l.enc(dst.z) * k), 1.0f};
            return;
        }
        // Otherwise un-premultiply defensively so a translucent layer still
        // blends its colour, then keep its alpha moving toward the source's.
        const float da = dst.w > 1e-6f ? dst.w : 1.0f;
        const float r = l.dec(sr + l.enc(dst.x / da) * k);
        const float g = l.dec(sg + l.enc(dst.y / da) * k);
        const float b = l.dec(sb + l.enc(dst.z / da) * k);
        const float oa = dst.w + (1.0f - dst.w) * t;
        dst = Vec4{r * oa, g * oa, b * oa, oa};
    }

    /// Subpixel text: blend_text with a coverage per colour channel, the
    /// stripe's three subpixels (a glyph rasterised by rasterize_lcd). Each
    /// channel is the same encoded-space lerp as blend_text's, with its own
    /// coverage; the destination's alpha moves by the three's mean.
    void blend_text_lcd(int x, int y, const TextInk& ink, float cr, float cg, float cb,
                        const detail::SrgbFloatTables& l) noexcept {
        if (ink.a <= 0.0f) return;
        Vec4& dst = at(x, y);
        const float tr = num::saturate(cr * ink.a), tg = num::saturate(cg * ink.a), tb = num::saturate(cb * ink.a);
        if (dst.w == 1.0f) {
            dst = Vec4{l.dec(ink.r * tr + l.enc(dst.x) * (1.0f - tr)), l.dec(ink.g * tg + l.enc(dst.y) * (1.0f - tg)),
                       l.dec(ink.b * tb + l.enc(dst.z) * (1.0f - tb)), 1.0f};
            return;
        }
        const float da = dst.w > 1e-6f ? dst.w : 1.0f;
        const float r = l.dec(ink.r * tr + l.enc(dst.x / da) * (1.0f - tr));
        const float g = l.dec(ink.g * tg + l.enc(dst.y / da) * (1.0f - tg));
        const float b = l.dec(ink.b * tb + l.enc(dst.z / da) * (1.0f - tb));
        const float oa = dst.w + (1.0f - dst.w) * ((tr + tg + tb) * (1.0f / 3.0f));
        dst = Vec4{r * oa, g * oa, b * oa, oa};
    }

    /// Un-premultiply, encode to sRGB, pack to 8-bit RGBA.
    [[nodiscard]] std::vector<std::uint8_t> to_rgba8() const {
        std::vector<std::uint8_t> out(pixels_.size() * 4);
        write_rgba8(out);
        return out;
    }

    /// Same conversion, straight into caller-owned storage.
    ///
    /// The windowed path calls this every frame into the buffer its cached
    /// CGBitmapContext already points at — returning a fresh vector instead
    /// would allocate and free several megabytes per frame.
    void write_rgba8(std::vector<std::uint8_t>& out) const {
        out.resize(pixels_.size() * 4);
        encode_span(pixels_.data(), out.data(), pixels_.size());
    }

    /// Encode a run of pixels. Public and static so the tiled renderer can
    /// encode
    /// tiles in parallel, on the thread that just rendered them and still has
    /// them in cache.
    static void encode_span(const Vec4* src, std::uint8_t* dst, std::size_t count) {
        for (std::size_t i = 0; i < count; ++i) {
            const Vec4& p = src[i];
            const float a = num::saturate(p.w);

            // Fully opaque is the overwhelmingly common case in a UI (the
            // background covers everything), and it skips the reciprocal.
            if (a >= 1.0f) {
                dst[0] = detail::srgb_encode(p.x);
                dst[1] = detail::srgb_encode(p.y);
                dst[2] = detail::srgb_encode(p.z);
                dst[3] = 255;
            } else if (a <= 0.0f) {
                dst[0] = dst[1] = dst[2] = dst[3] = 0;
            } else {
                const float inv = 1.0f / a;
                dst[0] = detail::srgb_encode(p.x * inv);
                dst[1] = detail::srgb_encode(p.y * inv);
                dst[2] = detail::srgb_encode(p.z * inv);
                dst[3] = static_cast<std::uint8_t>(a * 255.0f + 0.5f);
            }
            dst += 4;
        }
    }

    /// The same conversion in B,G,R,A byte order: what GDI DIB sections and
    /// DXGI/Win32 surfaces store natively, so a Windows window can encode
    /// straight into the memory it blits from, with no swizzle pass after.
    static void encode_span_bgra(const Vec4* src, std::uint8_t* dst, std::size_t count) {
        for (std::size_t i = 0; i < count; ++i) {
            const Vec4& p = src[i];
            const float a = num::saturate(p.w);
            if (a >= 1.0f) {
                dst[0] = detail::srgb_encode(p.z);
                dst[1] = detail::srgb_encode(p.y);
                dst[2] = detail::srgb_encode(p.x);
                dst[3] = 255;
            } else if (a <= 0.0f) {
                dst[0] = dst[1] = dst[2] = dst[3] = 0;
            } else {
                const float inv = 1.0f / a;
                dst[0] = detail::srgb_encode(p.z * inv);
                dst[1] = detail::srgb_encode(p.y * inv);
                dst[2] = detail::srgb_encode(p.x * inv);
                dst[3] = static_cast<std::uint8_t>(a * 255.0f + 0.5f);
            }
            dst += 4;
        }
    }

  private:
    int width_, height_;
    std::vector<Vec4> pixels_;
    TileMemory tiles_;
};

/// Coverage source for glyph instances — the software path's tiny font hook.
class CoverageSampler {
  public:
    virtual ~CoverageSampler() = default;
    /// Coverage of texture `slot` at normalised (u,v).
    [[nodiscard]] virtual float sample(std::uint32_t slot, float u, float v) const = 0;

    /// The R8 coverage plane behind `sample`, when it is a plain byte bitmap
    /// read with the bilinear filter in `bilinear_coverage`. A sampler that
    /// returns one lets the glyph loop do that filter itself, hoisting
    /// everything that is constant along a row; the default (no plane) keeps
    /// the per-pixel virtual `sample`.
    struct Plane {
        const std::uint8_t* px = nullptr;
        int w = 0, h = 0;
    };
    [[nodiscard]] virtual Plane coverage_plane(std::uint32_t /*slot*/) const { return {}; }

    /// RGBA of a COLOUR-glyph atlas at normalised (u,v), straight (not
    /// premultiplied). Only `color_glyph` instances call this; the default
    /// returns opaque white so a sampler that has no colour atlas degrades to
    /// a blank quad rather than misbehaving.
    [[nodiscard]] virtual Vec4 sample_rgba(std::uint32_t /*slot*/, float /*u*/,
                                           float /*v*/) const {
        return Vec4{1.0f, 1.0f, 1.0f, 0.0f};
    }

    /// RGBA of a USER IMAGE at normalised (u,v), straight (not premultiplied),
    /// sRGB-encoded. Only `texture` instances call this. The default returns
    /// opaque white, which multiplies through as "no image" rather than
    /// drawing a black rectangle when nothing is bound.
    /// Sample user texture `id` (an image() node's id; 0 = none bound).
    [[nodiscard]] virtual Vec4 sample_texture(std::uint32_t /*id*/, float u, float v) const {
        return sample_texture(u, v);
    }
    [[nodiscard]] virtual Vec4 sample_texture(float /*u*/, float /*v*/) const {
        return Vec4{1.0f, 1.0f, 1.0f, 1.0f};
    }

    /// Changes whenever what the sampler returns for some (slot, u, v) may
    /// have changed (an atlas repacked, an image re-uploaded). The tiled
    /// rasteriser keys its reuse of unchanged tiles on it, so a sampler
    /// whose texels can change in place MUST bump it. 0 = unknown: the
    /// rasteriser then re-shades every tile, every frame (always correct).
    [[nodiscard]] virtual std::uint64_t version() const noexcept { return 0; }
};

/// A user image the software path can sample for KIND_TEXTURE instances.
///
/// The GPU keeps this as a bound sampler; the CPU keeps it as a span. Both
/// exist so `image()` renders identically on either backend rather than being
/// a GPU-only feature -- a DSL element that works on one renderer and silently
/// draws nothing on the other is worse than no element at all.
struct TextureSource {
    const std::uint8_t* rgba = nullptr;   ///< straight, sRGB-encoded RGBA8
    int width = 0, height = 0;

    [[nodiscard]] bool valid() const noexcept {
        return rgba != nullptr && width > 0 && height > 0;
    }

    /// Bilinear sample, matching what a GPU sampler does. Nearest-neighbour
    /// here would make the two backends disagree along every image edge.
    [[nodiscard]] Vec4 sample(float u, float v) const noexcept {
        if (!valid()) return Vec4{1, 1, 1, 1};
        const float fx = num::clamp(u * static_cast<float>(width)  - 0.5f, 0.0f,
                                    static_cast<float>(width  - 1));
        const float fy = num::clamp(v * static_cast<float>(height) - 0.5f, 0.0f,
                                    static_cast<float>(height - 1));
        const int x0 = static_cast<int>(fx), y0 = static_cast<int>(fy);
        const int x1 = std::min(x0 + 1, width  - 1);
        const int y1 = std::min(y0 + 1, height - 1);
        const float tx = fx - static_cast<float>(x0), ty = fy - static_cast<float>(y0);
        const auto tap = [&](int x, int y, int c) {
            return static_cast<float>(
                rgba[(static_cast<std::size_t>(y) * width + x) * 4 + c]) / 255.0f;
        };
        Vec4 out{};
        float* o = &out.x;
        for (int c = 0; c < 4; ++c) {
            o[c] = num::lerp(num::lerp(tap(x0, y0, c), tap(x1, y0, c), tx),
                             num::lerp(tap(x0, y1, c), tap(x1, y1, c), tx), ty);
        }
        return out;
    }
};

/// Uploaded user images, and the CoverageSampler wrapper that lets the
/// software rasteriser see them.
///
/// A software window already has a CoverageSampler for glyphs (the font
/// stack). Images are a SECOND source, so rather than make every window
/// juggle two samplers this decorates the font one: glyph calls pass straight
/// through, `sample_texture` reads whichever image is bound. That keeps the
/// rasteriser's interface at one sampler and means a window gains image
/// support by owning this instead of by growing a code path.
class ImageStore final : public CoverageSampler {
  public:
    void set_glyphs(const CoverageSampler* s) noexcept { glyphs_ = s; }

    /// Take SHARED OWNERSHIP of the pixels. Never copies them.
    ///
    /// This used to do `slot.rgba = img.rgba`, which copied the whole buffer
    /// on every upload. For a video player that is 8 MB per frame at 1080p --
    /// about 500 MB/s of memcpy at 60fps, moving bytes that already existed
    /// and had not changed. The Cmd carries a shared_ptr precisely so the
    /// pixels can travel from decoder to renderer without being duplicated;
    /// copying here silently threw that away.
    void upload(std::uint32_t id, std::shared_ptr<const ImageData> img) {
        if (!img) return;
        images_[id] = std::move(img);
        bound_ = id;
        ++version_;
    }

    void release(std::uint32_t id) {
        images_.erase(id);
        if (bound_ == id) bound_ = 0;
        ++version_;
    }

    /// Which image `sample_texture` reads. mayag binds ONE image at a time
    /// (see VulkanDevice::upload_texture for why), so the most recent upload
    /// wins -- exactly the video case, where one id is refreshed per frame.
    void bind(std::uint32_t id) noexcept { if (bound_ != id) ++version_; bound_ = id; }

    [[nodiscard]] bool empty() const noexcept { return images_.empty(); }
    /// Every image, by id: what a GPU that comes up late re-uploads.
    [[nodiscard]] const auto& all() const noexcept { return images_; }
    /// The image texture slot samples now, or null.
    [[nodiscard]] std::shared_ptr<const ImageData> bound_image() const {
        const auto it = images_.find(bound_);
        return it != images_.end() ? it->second : nullptr;
    }

    // ── CoverageSampler ─────────────────────────────────────────────
    [[nodiscard]] float sample(std::uint32_t slot, float u, float v) const override {
        return glyphs_ != nullptr ? glyphs_->sample(slot, u, v) : 0.0f;
    }
    [[nodiscard]] Plane coverage_plane(std::uint32_t slot) const override {
        return glyphs_ != nullptr ? glyphs_->coverage_plane(slot) : Plane{};
    }
    [[nodiscard]] Vec4 sample_rgba(std::uint32_t slot, float u, float v) const override {
        return glyphs_ != nullptr ? glyphs_->sample_rgba(slot, u, v)
                                  : Vec4{1.0f, 1.0f, 1.0f, 0.0f};
    }
    /// Each image() samples its own id; the bound one is only the fallback
    /// for callers that do not say which.
    [[nodiscard]] Vec4 sample_texture(std::uint32_t id, float u, float v) const override {
        auto it = images_.find(id);
        if (it == images_.end()) it = images_.find(bound_);
        if (it == images_.end() || !it->second) return Vec4{1.0f, 1.0f, 1.0f, 1.0f};
        TextureSource src{it->second->rgba.data(), it->second->width, it->second->height};
        return src.sample(u, v);
    }
    [[nodiscard]] Vec4 sample_texture(float u, float v) const override {
        const auto it = images_.find(bound_);
        if (it == images_.end() || !it->second) return Vec4{1.0f, 1.0f, 1.0f, 1.0f};
        const ImageData& img = *it->second;
        TextureSource src{img.rgba.data(), img.width, img.height};
        return src.sample(u, v);
    }
    [[nodiscard]] std::uint64_t version() const noexcept override {
        if (glyphs_ != nullptr && glyphs_->version() == 0) return 0;   // the glyphs can't tell: no reuse
        return ((version_ + 1) << 32) ^ (glyphs_ != nullptr ? glyphs_->version() : 0) ^
               (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(glyphs_)) * 0x9E3779B97F4A7C15ull);
    }

  private:
    std::unordered_map<std::uint32_t, std::shared_ptr<const ImageData>> images_;
    std::uint32_t bound_ = 0;
    std::uint64_t version_ = 0;
    const CoverageSampler* glyphs_ = nullptr;
};

class Software {
  public:
    /// Execute a draw list into `fb`. Instances are processed in submission
    /// order (back to front); each is clipped to its batch's scissor rect.
    static void render(const DrawList& dl, Framebuffer& fb,
                       const CoverageSampler* sampler = nullptr) {
        fb.invalidate_tiles();   // pixels written outside the tiled path
        for (const Batch& batch : dl.batches()) {
            const Rect scissor = clamp_scissor(batch.clip, fb);
            if (scissor.empty()) continue;

            for (std::uint32_t i = 0; i < batch.count; ++i) {
                draw_instance(dl.instances()[batch.first + i], fb, scissor,
                              batch.texture, batch.blend, sampler);
            }
        }
    }

    /// Render one instance into `fb`, clipped to `scissor`.
    ///
    /// Public so `Tiled` can drive the SAME shading kernel per tile. Sharing
    /// this rather than duplicating it is what keeps the tiled output
    /// bit-identical to the reference path.
    static void draw_instance_public(const Instance& inst, Framebuffer& fb,
                                     const Rect& scissor, std::uint32_t texture,
                                     BlendMode blend, const CoverageSampler* sampler) {
        draw_instance(inst, fb, scissor, texture, blend, sampler);
    }

  private:
    // Perceptual glyph correction (stem darkening) and the SDF threshold band
    // both live in render/kernel.hpp, the single source of truth every backend
    // shares. They used to live HERE, which is exactly why GPU text could never
    // match this rasteriser: no shader had them.

    [[nodiscard]] static Rect clamp_scissor(const Rect& clip, const Framebuffer& fb) {
        const Rect screen{0.0f, 0.0f, static_cast<float>(fb.width()),
                          static_cast<float>(fb.height())};
        return clip.intersect(screen).pixel_snap_out().intersect(screen);
    }

    static void draw_instance(const Instance& inst, Framebuffer& fb, const Rect& scissor,
                              std::uint32_t texture, BlendMode blend,
                              const CoverageSampler* sampler) {
        // A fully transparent instance cannot change any pixel, so skip it
        // before touching its bounding box. UI trees are full of these:
        // hover overlays at rest, faded-out panels, `opacity(0)` branches
        // that a view returns rather than conditionally omitting.
        if (inst.color.w <= 0.001f && inst.color2.w <= 0.001f) return;

        const auto kind = static_cast<ShapeKind>(inst.kind);
        const Rect shape{inst.rect.x, inst.rect.y, inst.rect.z, inst.rect.w};

        // Grow the iteration bounds for blurred shapes so the falloff is not
        // cut off at the geometric edge.
        const float pad = kernel::quad_pad(inst.kind, inst.flags, inst.params.x);

        // Snap THEN clip: the scissor is integer and inside the framebuffer,
        // so the pixel bounds can never leave it (clipping first and snapping
        // the result is what once turned an empty intersection into a pixel).
        const Rect bounds = shape.expand(pad).pixel_snap_out().intersect(scissor);
        if (bounds.empty()) return;

        const int x0 = static_cast<int>(bounds.left());
        const int y0 = static_cast<int>(bounds.top());
        const int x1 = static_cast<int>(bounds.right());
        const int y1 = static_cast<int>(bounds.bottom());

        const Vec2 center = shape.center();
        const Vec2 half   = shape.half();

        // Hoist the solid-colour case out of the pixel loop: most instances
        // are a flat fill, and re-deciding that per pixel is pure overhead.
        const bool is_gradient = (inst.flags & instance_flags::gradient) != 0;
        const bool simple_blend = (blend == BlendMode::normal);

        // ── interior fast path ──────────────────────────────────────────
        //
        // A page background or a panel is mostly INTERIOR: thousands of
        // pixels where coverage is exactly 1 and the SDF tells us nothing we
        // did not already know. Evaluating `rounded_box` for each of them
        // costs a length(), a few selects, and a smoothstep — and measured at
        // 15 ms for a single full-viewport fill.
        //
        // So compute the largest axis-aligned rect strictly inside the shape
        // (shrunk by the corner radius, which is where the boundary can
        // curve) and blit it directly. Only the thin border region actually
        // needs the distance field.
        const bool plain_fill =
            kind == ShapeKind::rounded_box &&
            (inst.flags & (instance_flags::stroke_only | instance_flags::gradient)) == 0 &&
            simple_blend;
        // A drop shadow is fully covered wherever its distance <= -blur, so
        // its middle is a flat fill too (and usually sits under a card).
        const bool plain_shadow =
            kind == ShapeKind::shadow && (inst.flags & instance_flags::inset) == 0u &&
            (inst.flags & instance_flags::gradient) == 0 && simple_blend;

        // A gradient's inside is as covered as a flat fill's; only its colour
        // changes from pixel to pixel.
        const bool covered_inside = plain_fill || plain_shadow ||
            (kind == ShapeKind::rounded_box && (inst.flags & instance_flags::stroke_only) == 0);

        Rect interior{};
        if (covered_inside) {
            const float r = num::max(num::max(inst.radii.x, inst.radii.y),
                                     num::max(inst.radii.z, inst.radii.w));
            // 1 px inset keeps the antialiased edge on the slow path.
            const float inset = r + 1.0f + (plain_shadow ? num::max(inst.params.x, 0.01f) : 0.0f);
            if (shape.width() > inset * 2.0f && shape.height() > inset * 2.0f) {
                interior = shape.inset(inset).intersect(bounds);
            }
        }

        const bool has_interior = !interior.empty() && interior.width() >= 2.0f &&
                                  interior.height() >= 2.0f;
        const int ix0 = has_interior ? static_cast<int>(std::ceil(interior.left()))   : 0;
        const int iy0 = has_interior ? static_cast<int>(std::ceil(interior.top()))    : 0;
        const int ix1 = has_interior ? static_cast<int>(interior.right())  : 0;
        const int iy1 = has_interior ? static_cast<int>(interior.bottom()) : 0;

        // ── inset shadow: its middle is empty ───────────────────────────
        //
        // An inner shadow darkens only a band along the shape's inside edge;
        // deeper than blur + corner radius past the shadow box's edge, the
        // kernel's 1 - shadow_coverage is exactly 0. A panel-sized inner
        // shadow evaluated two rounded-box fields for every pixel of that
        // nothing (a third of a pane drag's raster time), so skip it whole.
        int hx0 = 0, hy0 = 0, hx1 = 0, hy1 = 0;
        if (kind == ShapeKind::shadow && (inst.flags & instance_flags::inset) != 0u) {
            const float r = num::max(num::max(inst.radii.x, inst.radii.y), num::max(inst.radii.z, inst.radii.w));
            const float m = num::max(inst.params.x, 0.01f) + r + 1.0f;   // blur, the corner, a pixel to spare
            const float bx = num::max(half.x - inst.params.y, 0.0f) - m, by = num::max(half.y - inst.params.y, 0.0f) - m;
            const float cx = center.x + inst.params.z, cy = center.y + inst.params.w;
            if (bx > 1.0f && by > 1.0f) {
                const Rect h = Rect::from_bounds({cx - bx, cy - by}, {cx + bx, cy + by}).intersect(bounds);
                if (!h.empty()) {
                    hx0 = static_cast<int>(std::ceil(h.left()));
                    hy0 = static_cast<int>(std::ceil(h.top()));
                    hx1 = static_cast<int>(std::floor(h.right()));
                    hy1 = static_cast<int>(std::floor(h.bottom()));
                }
            }
        }

        // ── a border: its middle is empty too ───────────────────────────
        //
        // A stroke paints nothing deeper inside than it is wide, past where
        // its corners curve. An outlined pane asked the field about every
        // pixel it holds, to be told 0 (most of a full frame's raster time).
        if (kind == ShapeKind::rounded_box && (inst.flags & instance_flags::stroke_only) != 0u) {
            const float r = num::max(num::max(inst.radii.x, inst.radii.y), num::max(inst.radii.z, inst.radii.w));
            const float m = num::max(r, 0.0f) + num::max(inst.params.x, 0.0f) + 1.0f;   // the corner, the stroke, a pixel to spare
            if (shape.width() > m * 2.0f + 2.0f && shape.height() > m * 2.0f + 2.0f) {
                const Rect h = shape.inset(m).intersect(bounds);
                if (!h.empty()) {
                    hx0 = static_cast<int>(std::ceil(h.left()));
                    hy0 = static_cast<int>(std::ceil(h.top()));
                    hx1 = static_cast<int>(std::floor(h.right()));
                    hy1 = static_cast<int>(std::floor(h.bottom()));
                }
            }
        }

        // ── colour glyph (emoji) ────────────────────────────────────────
        //
        // Sample the RGBA colour-glyph atlas per pixel and blend it verbatim:
        // the atlas supplies the colour, the instance supplies only opacity
        // (in color.w). No SDF, no tint — a 😀 keeps its own colours.
        if (kind == ShapeKind::color_glyph && sampler != nullptr) {
            const float op = inst.color.w;
            for (int y = y0; y < y1; ++y) {
                for (int x = x0; x < x1; ++x) {
                    const Vec2 p{static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f};
                    const float u = (p.x - shape.left()) / shape.width();
                    const float v = (p.y - shape.top())  / shape.height();
                    const float su = inst.uv.x + u * (inst.uv.z - inst.uv.x);
                    const float sv = inst.uv.y + v * (inst.uv.w - inst.uv.y);
                    const Vec4 texel = sampler->sample_rgba(inst.texture_slot, su, sv);
                    const float a = texel.w * op;
                    if (a <= 0.001f) continue;
                    // Emoji are sRGB images, and CoreText composites them in
                    // ENCODED space (an image over an sRGB bitmap context is
                    // blended without linearising): an orange edge pixel over
                    // white keeps blue 113, where a linear-light blend gives
                    // 160 and a pale halo. The rasteriser has the backdrop, so
                    // reproduce that exactly: encode it, blend, decode.
                    Vec4& dst = fb.at(x, y);
                    const auto enc = [](float c) { return kernel::linear_to_srgb(c); };
                    const float da = dst.w;
                    const float out_a = a + da * (1.0f - a);
                    if (out_a <= 0.0f) continue;
                    const auto ch = [&](float s, float d_pre) {
                        const float d_enc = da > 1e-6f ? enc(d_pre / da) : 0.0f;
                        const float o = (s * a + d_enc * da * (1.0f - a)) / out_a;   // straight, encoded
                        return kernel::srgb_to_linear(o) * out_a;
                    };
                    dst = Vec4{ch(texel.x, dst.x), ch(texel.y, dst.y), ch(texel.z, dst.z), out_a};
                }
            }
            return;
        }

        // ── user image ───────────────────────────────────────────
        //
        // Same shading the GPU does for KIND_TEXTURE, kept in step with
        // render/kernel.hpp: sample straight sRGB RGBA, DECODE to linear, then
        // modulate by the instance colour (so `image(id) | fg(c)` tints and
        // `| opacity(a)` fades) and premultiply. Skipping the decode is a
        // gamma error that makes every tinted image too bright.
        if (kind == ShapeKind::texture && sampler != nullptr) {
            for (int y = y0; y < y1; ++y) {
                for (int x = x0; x < x1; ++x) {
                    const Vec2 p{static_cast<float>(x) + 0.5f,
                                 static_cast<float>(y) + 0.5f};
                    const float cov = coverage_at(inst, kind, p, center, half,
                                                  texture, sampler);
                    if (cov <= 0.001f) continue;
                    const float u = (p.x - shape.left()) / shape.width();
                    const float v = (p.y - shape.top())  / shape.height();
                    const Vec4 t = sampler->sample_texture(texture, num::saturate(u),
                                                           num::saturate(v));
                    // straight texels: decode, then premultiply (a clear texel adds nothing)
                    const Vec4 lin{kernel::srgb_to_linear(t.x) * t.w,
                                   kernel::srgb_to_linear(t.y) * t.w,
                                   kernel::srgb_to_linear(t.z) * t.w, t.w};
                    const Vec4 c{inst.color.x * lin.x, inst.color.y * lin.y,
                                 inst.color.z * lin.z, inst.color.w * lin.w};
                    fb.blend(x, y, c, cov);
                }
            }
            return;
        }

        // ── backdrop (frosted glass) ──────────────────────────────────
        //
        // Read the pixels ALREADY on the framebuffer under this rect, blur
        // them (separable box blur, a couple of passes approximating a
        // Gaussian), tweak saturation/brightness, and write the result back
        // inside the rounded-rect coverage. Because instances render in emit
        // order and the painter emits this before the panel's fill, the input
        // is the fully-composited background — the vibrancy look, no offscreen
        // pass.
        if (kind == ShapeKind::backdrop) {
            blur_backdrop(inst, fb, x0, y0, x1, y1, center, half);
            return;
        }

        // ── subpixel glyph ─────────────────────────────────────────────
        //
        // The entry is three texels per pixel (rasterize_lcd: R, G, B
        // coverage already filtered) and the quad sits on whole pixels, so
        // pixel (i, j) of the quad is texels 3i..3i+2 of row j: no sampling.
        if (kind == ShapeKind::glyph && sampler != nullptr && (inst.flags & kernel::FLAG_GLYPH_LCD) != 0u) {
            const CoverageSampler::Plane pl = sampler->coverage_plane(inst.texture_slot);
            const TextInk ink = text_ink(inst.color);
            if (pl.px == nullptr || pl.w <= 0 || pl.h <= 0 || ink.a <= 0.0f) return;
            const detail::SrgbFloatTables& lut = srgb_lut();
            const LinearLight lin = linear_light_of(inst);
            const int qx = static_cast<int>(std::lround(shape.left())), qy = static_cast<int>(std::lround(shape.top()));
            const int qw = static_cast<int>(std::lround(shape.width())), qh = static_cast<int>(std::lround(shape.height()));
            const int tx = static_cast<int>(std::lround(inst.uv.x * static_cast<float>(pl.w)));
            const int ty = static_cast<int>(std::lround(inst.uv.y * static_cast<float>(pl.h)));
            for (int y = std::max(y0, qy); y < std::min(y1, qy + qh); ++y) {
                const int row = ty + (y - qy);
                if (row < 0 || row >= pl.h) continue;
                const std::uint8_t* src = pl.px + static_cast<std::size_t>(row) * pl.w;
                for (int x = std::max(x0, qx); x < std::min(x1, qx + qw); ++x) {
                    const int c = tx + 3 * (x - qx);
                    if (c < 0 || c + 2 >= pl.w) continue;
                    if ((src[c] | src[c + 1] | src[c + 2]) == 0) continue;
                    fb.blend_text_lcd(x, y, ink, lin(num::byte_unit[src[c]], lut), lin(num::byte_unit[src[c + 1]], lut),
                                      lin(num::byte_unit[src[c + 2]], lut), lut);
                }
            }
            return;
        }

        // ── bitmap glyph: the hot path of every text-heavy frame ────────
        //
        // The same maths as coverage_at's glyph case and kernel::glyph_coverage
        // for a plain coverage bitmap (no distance field, no DirectWrite
        // contrast), with what is constant per row or per instance hoisted
        // out of the pixel loop: the row's v, the ink's encoded colour, the
        // table handle, and a skip of the quad's empty skirt.
        if (kind == ShapeKind::glyph && sampler != nullptr && !is_gradient && simple_blend &&
            (inst.flags & (kernel::FLAG_GLYPH_SDF | kernel::FLAG_GLYPH_DWRITE)) == 0u) {
            const TextInk ink = text_ink(inst.color);
            if (ink.a <= 0.0f) return;
            const detail::SrgbFloatTables& lut = srgb_lut();
            const LinearLight lin = linear_light_of(inst);
            const float left = center.x - half.x, top = center.y - half.y;
            const float w2 = half.x * 2.0f, h2 = half.y * 2.0f;
            // `sample` is a bilinear read of a byte plane. When the sampler
            // exposes the plane, do the same read here: the row's two source
            // rows and weight are computed once, an all-empty 2x2 (most of a
            // glyph's quad) is skipped before any arithmetic, and the rest is
            // the identical float maths, so the pixels do not change.
            const CoverageSampler::Plane pl = sampler->coverage_plane(inst.texture_slot);
            const bool plane = pl.px != nullptr && pl.w > 0 && pl.h > 0;
            for (int y = y0; y < y1; ++y) {
                const float py = static_cast<float>(y) + 0.5f;
                const float ny = (py - top) / h2;
                if (ny < 0.0f || ny > 1.0f) continue;
                const float v = num::lerp(inst.uv.y, inst.uv.w, num::saturate(ny));
                if (plane) {
                    const float fy = num::clamp(v * static_cast<float>(pl.h) - 0.5f, 0.0f,
                                                static_cast<float>(pl.h - 1));
                    const int py0 = static_cast<int>(fy);
                    const int py1 = std::min(py0 + 1, pl.h - 1);
                    const float ty = fy - static_cast<float>(py0);
                    const std::uint8_t* r0 = pl.px + static_cast<std::size_t>(py0) * pl.w;
                    const std::uint8_t* r1 = pl.px + static_cast<std::size_t>(py1) * pl.w;
                    for (int x = x0; x < x1; ++x) {
                        const float nx = (static_cast<float>(x) + 0.5f - left) / w2;
                        if (nx < 0.0f || nx > 1.0f) continue;
                        const float u = num::lerp(inst.uv.x, inst.uv.z, num::saturate(nx));
                        const float fx = num::clamp(u * static_cast<float>(pl.w) - 0.5f, 0.0f,
                                                    static_cast<float>(pl.w - 1));
                        const int px0 = static_cast<int>(fx);
                        const int px1 = std::min(px0 + 1, pl.w - 1);
                        if ((r0[px0] | r0[px1] | r1[px0] | r1[px1]) == 0) continue;
                        const float tx = fx - static_cast<float>(px0);
                        const float cov = num::lerp(num::lerp(num::byte_unit[r0[px0]], num::byte_unit[r0[px1]], tx),
                                                    num::lerp(num::byte_unit[r1[px0]], num::byte_unit[r1[px1]], tx), ty);
                        if (cov <= 0.001f) continue;
                        fb.blend_text(x, y, ink, lin(cov, lut), lut);
                    }
                    continue;
                }
                for (int x = x0; x < x1; ++x) {
                    const float nx = (static_cast<float>(x) + 0.5f - left) / w2;
                    if (nx < 0.0f || nx > 1.0f) continue;
                    const float u = num::lerp(inst.uv.x, inst.uv.z, num::saturate(nx));
                    const float cov = sampler->sample(inst.texture_slot, u, v);
                    if (cov <= 0.001f) continue;
                    fb.blend_text(x, y, ink, lin(cov, lut), lut);
                }
            }
            return;
        }

        // ── a linear gradient along one axis ────────────────────────────
        //
        // Its colour is the same all along a row (a vertical ramp) or down a
        // column (a horizontal one), and an Oklch mix is the dearest thing in
        // this loop: work it out once per row or column. Every other pixel of
        // the row had the identical t, so the pixels do not change.
        const bool linear_ramp = is_gradient && (inst.flags & (instance_flags::gradient_radial | instance_flags::gradient_angular)) == 0;
        const Vec4& ramp = kind == ShapeKind::quad ? inst.params : inst.axis;
        const bool by_row = linear_ramp && ramp.x == ramp.z;
        const bool by_col = linear_ramp && !by_row && ramp.y == ramp.w;
        std::vector<Vec4> col_colour;
        if (by_col) {
            col_colour.reserve(static_cast<std::size_t>(x1 - x0));
            for (int x = x0; x < x1; ++x)
                col_colour.push_back(shade(inst, kind, Vec2{static_cast<float>(x) + 0.5f, static_cast<float>(y0) + 0.5f}, shape));
        }

        const bool flat_inside = plain_fill || plain_shadow;   // one colour, blended as it is
        for (int y = y0; y < y1; ++y) {
            const bool interior_row = has_interior && y >= iy0 && y < iy1;
            const bool hollow_row = y >= hy0 && y < hy1 && hx1 > hx0;
            const Vec4 row_colour = by_row ? shade(inst, kind, Vec2{static_cast<float>(x0) + 0.5f, static_cast<float>(y) + 0.5f}, shape) : Vec4{};

            for (int x = x0; x < x1; ++x) {
                if (hollow_row && x == hx0) {   // nothing to draw in there
                    x = hx1 - 1;
                    continue;
                }
                const bool inside = interior_row && x >= ix0 && x < ix1;
                if (inside && flat_inside) {
                    // Fully covered: blend once, then skip the whole span.
                    if (inst.color.w >= 1.0f) std::fill_n(&fb.at(x, y), ix1 - x, inst.color), x = ix1;
                    else for (; x < ix1; ++x) fb.blend(x, y, inst.color, 1.0f);
                    --x;
                    continue;
                }

                // Sample at the pixel centre — the half-pixel offset that
                // makes a 1px line land ON a pixel instead of straddling two.
                const Vec2 p{static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f};

                const float cov = inside ? 1.0f : coverage_at(inst, kind, p, center, half, texture, sampler);
                if (cov <= 0.001f) continue;

                if (!is_gradient && simple_blend) {
                    if (kind == ShapeKind::glyph) fb.blend_text(x, y, inst.color, cov);
                    else fb.blend(x, y, inst.color, cov);
                    continue;
                }

                Vec4 color = by_row ? row_colour : by_col ? col_colour[static_cast<std::size_t>(x - x0)] : shade(inst, kind, p, shape);
                if (is_gradient && kind == ShapeKind::rounded_box) color = kernel::dithered(color, inst.params.w, p);
                if (!simple_blend) color = apply_blend(color, fb.at(x, y), blend);
                fb.blend(x, y, color, cov);
            }
        }
    }

    [[nodiscard]] static float coverage_at(const Instance& inst, ShapeKind kind, Vec2 p,
                                           Vec2 center, Vec2 half, std::uint32_t texture,
                                           const CoverageSampler* sampler) {
        const Vec2 local = p - center;

        // Geometric kinds are decided by the shared kernel, so this rasteriser
        // and every shader evaluate byte-identical maths. Only the kinds that
        // need a CPU-side resource (the glyph atlas via CoverageSampler) are
        // handled here; the rest fall through to kernel::shape_coverage.
        switch (kind) {
            case ShapeKind::rounded_box:
            case ShapeKind::circle:
            case ShapeKind::ring:
            case ShapeKind::arc:
            case ShapeKind::line:
            case ShapeKind::quad:
            case ShapeKind::shadow:
            case ShapeKind::texture: {
                kernel::Fragment f;
                f.local  = local;
                f.frag   = p;
                f.half   = half;
                f.radii  = inst.radii;
                f.axis   = inst.axis;
                f.params = inst.params;
                f.px     = 1.0f;
                f.kind   = inst.kind;
                f.flags  = inst.flags;
                return kernel::shape_coverage(f);
            }

            case ShapeKind::glyph: {
                if (sampler == nullptr) return 0.0f;
                // Normalised position in the glyph rect, NOT clamped: the
                // kernel needs to see the antialiasing skirt as outside
                // (norm < 0 or > 1), exactly as the GPU's interpolated v_norm.
                const float nx = (p.x - (center.x - half.x)) / (half.x * 2.0f);
                const float ny = (p.y - (center.y - half.y)) / (half.y * 2.0f);
                const float u = num::lerp(inst.uv.x, inst.uv.z, num::saturate(nx));
                const float v = num::lerp(inst.uv.y, inst.uv.w, num::saturate(ny));
                // The atlas slot rides in the INSTANCE, not the batch, so
                // glyphs and shapes share one batch. See DrawList::glyph.
                (void)texture;

                // THE glyph coverage is kernel::glyph_coverage, the same
                // function the GPU shader is transpiled from: bitmap entries
                // are coverage, distance-field entries become box coverage
                // from the field and its taps. Only the texture fetch is ours.
                struct Ctx { const CoverageSampler* s; std::uint32_t slot; } ctx{sampler, inst.texture_slot};
                kernel::Env env{};
                env.ctx = &ctx;
                env.atlas_r = [](const void* c, kernel::vec2 uv) {
                    const auto* k = static_cast<const Ctx*>(c);
                    return k->s->sample(k->slot, uv.x, uv.y);
                };
                kernel::Fragment f{};
                f.uv = kernel::vec2{u, v};
                f.norm = kernel::vec2{nx, ny};
                f.flags = inst.flags;
                f.params = inst.params;
                f.color = inst.color;   // DirectWrite correction depends on it
                f.axis = inst.axis;     // .x = grayscale enhanced contrast
                const float cov = kernel::glyph_coverage(f, env);

                // ── text coverage ─────────────────────────────────────
                //
                // Returned as is: the draw loop blends glyphs with
                // Framebuffer::blend_text, CoreGraphics' encoded-space
                // interpolation, which needs no coverage reshaping.
                return cov;
            }

            case ShapeKind::color_glyph:
                // Colour glyphs are blended per-pixel from the RGBA atlas in
                // draw_instance before this coverage path runs, so control
                // never reaches here; the case exists for switch exhaustivity.
                return 0.0f;

            case ShapeKind::backdrop:
                // Backdrops read + blur the framebuffer in draw_instance before
                // this path; never reached here.
                return 0.0f;
        }
        return 0.0f;
    }

  public:
    /// Interpolate two LINEAR premultiplied colours through Ok**LCH**.
    ///
    /// The implementation lives in render/kernel.hpp so the shader and this
    /// rasteriser cannot diverge — the shader is transpiled from that file.
    /// Kept here as a named entry point because tests and the gradient path
    /// call it directly.
    ///
    /// Why Oklch and not Oklab: Oklab is CARTESIAN, so a straight line between
    /// two roughly-opposite hues passes close to the neutral axis and the ramp
    /// desaturates in the middle almost as badly as an RGB one. Oklch is POLAR,
    /// so chroma is interpolated directly and the ramp stays vivid end to end.
    /// Hue takes the shorter way around the wheel.
    [[nodiscard]] static Vec4 lerp_oklch(Vec4 a, Vec4 b, float t) noexcept {
        return kernel::mix_oklch(a, b, t);
    }

  private:
    [[nodiscard]] static Vec4 shade(const Instance& inst, ShapeKind kind, Vec2 p,
                                    const Rect& shape) {
        if ((inst.flags & instance_flags::gradient) == 0) return inst.color;

        // Normalised position inside the shape, so gradients follow resizes.
        const Vec2 n{shape.size.x > 0.0f ? (p.x - shape.left()) / shape.size.x : 0.0f,
                     shape.size.y > 0.0f ? (p.y - shape.top()) / shape.size.y : 0.0f};

        float t;
        if (inst.flags & instance_flags::gradient_radial) {
            const Vec2 c{inst.axis.x, inst.axis.y};
            t = num::saturate((n - c).length() / num::max(inst.params.z, 1e-4f));
        } else if (inst.flags & instance_flags::gradient_angular) {
            const Vec2 c{inst.axis.x, inst.axis.y};
            const Vec2 d = n - c;
            t = num::saturate((num::atan2(d.y, d.x) + num::pi) / num::tau);
        } else {
            // Linear: project onto the gradient axis (a quad's corners fill
            // its axis: its gradient's ends are in params).
            const Vec4& ax = kind == ShapeKind::quad ? inst.params : inst.axis;
            const Vec2  a{ax.x, ax.y};
            const Vec2  b{ax.z, ax.w};
            const Vec2  ab = b - a;
            const float len2 = dot(ab, ab);
            t = len2 <= 0.0f ? 0.0f : num::saturate(dot(n - a, ab) / len2);
        }

        (void)kind;
        // Perceptual by default; `srgb_interpolation` opts into the naive ramp
        // for designs that were authored against a CSS gradient.
        return (inst.flags & instance_flags::gradient_srgb)
             ? lerp(inst.color, inst.color2, t)
             : lerp_oklch(inst.color, inst.color2, t);
    }

    /// Frosted glass: separable box blur of the framebuffer region under a
    /// backdrop instance, with saturation/brightness, written back inside the
    /// rounded-rect coverage. Operates on the premultiplied-linear buffer.
    static void blur_backdrop(const Instance& inst, Framebuffer& fb,
                              int x0, int y0, int x1, int y1,
                              Vec2 center, Vec2 half) {
        if (x1 <= x0 || y1 <= y0) return;
        const int rw = x1 - x0, rh = y1 - y0;
        const int radius = static_cast<int>(num::clamp(inst.params.x, 0.0f, 64.0f));
        const float saturation = inst.params.y;
        const float brightness = inst.params.z;

        // Copy the region out (straight, un-premultiplied, so blur/sat/bright
        // are correct on colour rather than on premultiplied values).
        std::vector<Vec4> buf(static_cast<std::size_t>(rw) * rh);
        for (int y = 0; y < rh; ++y) {
            for (int x = 0; x < rw; ++x) {
                const Vec4& p = fb.at(x0 + x, y0 + y);
                const float a = p.w;
                const float inv = a > 1e-4f ? 1.0f / a : 0.0f;
                buf[static_cast<std::size_t>(y) * rw + x] =
                    Vec4{p.x * inv, p.y * inv, p.z * inv, a};
            }
        }

        // Separable box blur, run twice — two box passes approximate a Gaussian
        // closely and cheaply. Clamped at the region edge (the panel is small
        // relative to the frame, so edge bias is invisible under the fill).
        // Each pass is a running sum, O(1) per pixel instead of O(radius).
        if (radius > 0) {
            std::vector<Vec4> tmp(buf.size());
            const float norm = 1.0f / static_cast<float>(2 * radius + 1);
            // One clamped box pass over `n` samples at stride `step`.
            const auto box = [radius, norm](const Vec4* src, Vec4* dst, int n, std::size_t step) {
                Vec4 s{};
                for (int k = -radius; k <= radius; ++k)
                    s = s + src[static_cast<std::size_t>(num::clamp(k, 0, n - 1)) * step];
                for (int i = 0; i < n; ++i) {
                    dst[static_cast<std::size_t>(i) * step] = s * norm;
                    const int out = num::clamp(i - radius, 0, n - 1);
                    const int in  = num::clamp(i + radius + 1, 0, n - 1);
                    s = s + src[static_cast<std::size_t>(in) * step] - src[static_cast<std::size_t>(out) * step];
                }
            };
            for (int pass = 0; pass < 2; ++pass) {
                for (int y = 0; y < rh; ++y) {
                    const std::size_t row = static_cast<std::size_t>(y) * rw;
                    box(&buf[row], &tmp[row], rw, 1);
                }
                for (int x = 0; x < rw; ++x) box(&tmp[x], &buf[x], rh, static_cast<std::size_t>(rw));
            }
        }

        // Write back inside the rounded-rect coverage, applying sat/brightness.
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ++x) {
                const Vec2 local{static_cast<float>(x) + 0.5f - center.x,
                                 static_cast<float>(y) + 0.5f - center.y};
                const float d = sdf::rounded_box(local, half, inst.radii);
                const float cov = sdf::coverage(d);
                if (cov <= 0.0f) continue;
                Vec4 c = buf[static_cast<std::size_t>(y - y0) * rw + (x - x0)];
                // Saturation: mix toward Rec.709 luma. Brightness: scale.
                if (saturation != 1.0f) {
                    const float luma = 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z;
                    c.x = luma + (c.x - luma) * saturation;
                    c.y = luma + (c.y - luma) * saturation;
                    c.z = luma + (c.z - luma) * saturation;
                }
                c.x *= brightness; c.y *= brightness; c.z *= brightness;
                c.x = num::max(c.x, 0.0f); c.y = num::max(c.y, 0.0f); c.z = num::max(c.z, 0.0f);
                // Re-premultiply and replace the pixel by coverage.
                Vec4& dst = fb.at(x, y);
                const Vec4 blurred{c.x * c.w, c.y * c.w, c.z * c.w, c.w};
                dst = Vec4{dst.x * (1 - cov) + blurred.x * cov,
                           dst.y * (1 - cov) + blurred.y * cov,
                           dst.z * (1 - cov) + blurred.z * cov,
                           dst.w * (1 - cov) + blurred.w * cov};
            }
        }
    }

    [[nodiscard]] static Vec4 apply_blend(Vec4 src, Vec4 dst, BlendMode mode) {
        switch (mode) {
            case BlendMode::normal:     return src;
            case BlendMode::multiply:   return Vec4{src.x * dst.x, src.y * dst.y, src.z * dst.z, src.w};
            case BlendMode::screen:     return Vec4{1 - (1 - src.x) * (1 - dst.x),
                                                    1 - (1 - src.y) * (1 - dst.y),
                                                    1 - (1 - src.z) * (1 - dst.z), src.w};
            case BlendMode::additive:   return Vec4{src.x + dst.x, src.y + dst.y, src.z + dst.z, src.w};
            case BlendMode::subtract:   return Vec4{num::max(dst.x - src.x, 0.0f),
                                                    num::max(dst.y - src.y, 0.0f),
                                                    num::max(dst.z - src.z, 0.0f), src.w};
            case BlendMode::difference: return Vec4{num::abs(dst.x - src.x),
                                                    num::abs(dst.y - src.y),
                                                    num::abs(dst.z - src.z), src.w};
            case BlendMode::overlay: {
                const auto ov = [](float s, float d) {
                    return d < 0.5f ? 2 * s * d : 1 - 2 * (1 - s) * (1 - d);
                };
                return Vec4{ov(src.x, dst.x), ov(src.y, dst.y), ov(src.z, dst.z), src.w};
            }
        }
        return src;
    }
};

}  // namespace mayag::backend
