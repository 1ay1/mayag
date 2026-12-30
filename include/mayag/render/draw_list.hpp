#pragma once
// mayag::DrawList — the GPU command buffer
//
// The whole renderer rests on one idea: **every UI primitive is a rounded-box
// signed distance field**. A button, a card, a divider, a circle, a pill, a
// ring, a shadow, even a glyph quad — all the same instance struct, all the
// same shader, all one draw call.
//
// That is why mayag has no path rasteriser, no tessellator, no stencil passes.
// A frame is: build an array of `Instance`, upload, draw N quads. The CPU work
// per widget is a struct write.
//
//     struct Instance { rect, radii, colors, params }   // 96 bytes
//
// Batching rule: consecutive instances sharing a clip rect and texture merge
// into one draw. A typical app frame is 1-3 draws.

#include "../core/color.hpp"
#include "../core/geometry.hpp"
#include "../style/style.hpp"
#include "kernel.hpp"   // KIND_* / FLAG_*: the one definition shader and CPU share

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace mayag {

/// Pixels an app hands to the renderer: photos, icons, decoded video frames.
///
/// Deliberately OUTSIDE Cmd<Msg>. Nested inside, every Msg type would get its
/// own incompatible ImageData, and lifting a child component's upload into a
/// parent would need a cast between two identical layouts. Images do not
/// depend on the message type, so they should not be parameterised by it.
///
/// Held by shared_ptr and moved by POINTER, never copied. A 1080p frame is
/// 8 MB; a player producing 60 a second would otherwise burn half a gigabyte
/// per second copying frames into messages that are themselves copied through
/// the queue. Sharing also lets a decoder hand over a buffer it already owns.
/// A texture the renderer can sample, whatever produced it.
///
/// Lives here rather than with Buffer because it is a TEXTURE identity, not a
/// buffer one: `DrawList` indexes textures by id and this is that id, so an
/// imported buffer and an uploaded image are the same currency at draw time.
/// Opaque so the backend can decide whether the slot means a VkImage, an
/// MTLTexture, or an index into a software array.
struct TextureHandle {
    std::uint32_t slot = 0;
    [[nodiscard]] bool valid() const noexcept { return slot != 0; }
    [[nodiscard]] friend constexpr bool operator==(TextureHandle,
                                                   TextureHandle) = default;
};

/// Decoded pixels the renderer can upload.
///
/// `rgba` is straight (not premultiplied), sRGB-encoded RGBA8 -- what every
/// decoder and image loader produces. The shading kernel decodes it.
struct ImageData {
    std::vector<std::uint8_t> rgba;
    int width = 0;
    int height = 0;

    [[nodiscard]] bool valid() const noexcept {
        return width > 0 && height > 0 &&
               rgba.size() == static_cast<std::size_t>(width) * height * 4;
    }
};


/// What the shader should compute for this instance. Kept in the instance data
/// rather than in pipeline state, so different shapes still batch together.
enum class ShapeKind : std::uint32_t {
    rounded_box   = kernel::KIND_ROUNDED_BOX,
    circle        = kernel::KIND_CIRCLE,
    ring          = kernel::KIND_RING,   ///< annulus; `param0` is the ring width
    line          = kernel::KIND_LINE,   ///< capsule between two points
    glyph         = kernel::KIND_GLYPH,   ///< samples the glyph atlas as coverage
    texture       = kernel::KIND_TEXTURE,   ///< samples an image
    shadow        = kernel::KIND_SHADOW,   ///< blurred box, analytic
    arc           = kernel::KIND_ARC,   ///< partial ring; param0/param1 are start/sweep radians
    color_glyph   = kernel::KIND_COLOR_GLYPH,   ///< samples an RGBA colour-glyph atlas (emoji), untinted
    backdrop      = kernel::KIND_BACKDROP,   ///< blurs the pixels already behind it (frosted glass)
    quad          = kernel::KIND_QUAD,   ///< any simple 4-gon; axis/radii = corners about the rect centre
};

/// One GPU instance. Layout is deliberately 16-byte-aligned vec4 groups so the
/// same struct maps 1:1 onto an HLSL/MSL/GLSL/WGSL instance buffer with no
/// padding surprises across backends.
struct alignas(16) Instance {
    // vec4 0: destination rect (x, y, w, h) in physical pixels
    Vec4 rect{};
    // vec4 1: corner radii (tl, tr, br, bl)
    Vec4 radii{};
    // vec4 2: primary colour, linear premultiplied
    Vec4 color{};
    // vec4 3: secondary colour (gradient end / border colour)
    Vec4 color2{};
    // vec4 4: gradient axis (from.xy, to.xy) in local normalised coords
    Vec4 axis{};
    // vec4 5: uv rect for atlas sampling (u0, v0, u1, v1)
    Vec4 uv{};
    // vec4 6: shape params — meaning depends on `kind`
    //   rounded_box : (border_width, softness, _, _)
    //   ring        : (thickness, _, _, _)
    //   shadow      : (blur, spread, _, _)
    //   line        : (thickness, _, _, _)
    //   arc         : (thickness, start_rad, sweep_rad, _)
    //   backdrop    : (blur_radius, saturation, brightness, _)
    Vec4 params{};
    // vec4 7: (kind, flags, blend, texture_slot)
    std::uint32_t kind = 0;
    std::uint32_t flags = 0;
    std::uint32_t blend = 0;
    std::uint32_t texture_slot = 0;
};

static_assert(sizeof(Instance) == 128, "Instance must stay a tidy multiple of 16 bytes");
static_assert(std::is_trivially_copyable_v<Instance>);

namespace instance_flags {
inline constexpr std::uint32_t none              = 0;
inline constexpr std::uint32_t gradient          = kernel::FLAG_GRADIENT;
inline constexpr std::uint32_t gradient_radial   = kernel::FLAG_RADIAL;
inline constexpr std::uint32_t gradient_angular  = kernel::FLAG_ANGULAR;
inline constexpr std::uint32_t gradient_srgb     = kernel::FLAG_SRGB;
inline constexpr std::uint32_t stroke_only       = kernel::FLAG_STROKE;   ///< hollow: border, no fill
inline constexpr std::uint32_t inset             = kernel::FLAG_INSET;   ///< inner shadow
inline constexpr std::uint32_t dashed            = kernel::FLAG_DASHED;
/// This glyph's atlas entry is a distance field, not coverage.
inline constexpr std::uint32_t glyph_sdf         = kernel::FLAG_GLYPH_SDF;
/// Subpixel coverage: three texels per pixel (kernel::FLAG_GLYPH_LCD).
inline constexpr std::uint32_t glyph_lcd         = kernel::FLAG_GLYPH_LCD;
/// Light text blended in linear light (kernel::FLAG_GLYPH_LINEAR).
inline constexpr std::uint32_t glyph_linear      = kernel::FLAG_GLYPH_LINEAR;
}  // namespace instance_flags

/// How far past its rect an instance can leave INK, in px: what decides
/// whether two instances share a pixel, and so whether the order they are
/// drawn in can be seen. (kernel::quad_pad is how far its QUAD reaches --
/// what a rasteriser must visit; every backend drops a fragment whose
/// coverage is under 0.001, so a quad's skirt with no coverage is nothing.)
///
///   * a coverage glyph has none: its bitmap holds its own antialiasing and
///     the skirt is empty by definition (kernel::glyph_coverage);
///   * a plain rectangle on whole pixels has none: the pixels of its skirt
///     have their centres half a pixel outside it, where the exact area
///     coverage (kernel::shape_edge_coverage) is zero;
///   * anything else may ramp across the skirt: the quad's own reach.
///
/// A frame planner that took the quad's reach for the ink's put each row of
/// a terminal above the row before -- its background's skirt on the text
/// over it, a pixel of nothing -- a layer and a render pass per row until
/// the layers ran out: a screen of coloured cells was seventeen passes
/// where two draw the same pixels.
[[nodiscard]] inline float ink_pad(const Instance& i) noexcept {
    const auto kind = static_cast<ShapeKind>(i.kind);
    if (kind == ShapeKind::glyph && (i.flags & instance_flags::glyph_sdf) == 0) return 0.0f;
    constexpr std::uint32_t only_ink = instance_flags::gradient | instance_flags::gradient_radial | instance_flags::gradient_angular |
                                       instance_flags::gradient_srgb;
    const auto whole = [](float v) { return v == std::floor(v); };
    if (kind == ShapeKind::rounded_box && (i.flags & ~only_ink) == 0 &&
        i.radii.x == 0.0f && i.radii.y == 0.0f && i.radii.z == 0.0f && i.radii.w == 0.0f && i.params.x == 0.0f && i.params.y == 0.0f &&
        whole(i.rect.x) && whole(i.rect.y) && whole(i.rect.z) && whole(i.rect.w))
        return 0.0f;
    return kernel::quad_pad(i.kind, i.flags, i.params.x);
}

/// A contiguous run of instances sharing render state.
struct Batch {
    std::uint32_t first = 0;
    std::uint32_t count = 0;
    Rect          clip{};
    std::uint32_t texture = 0;
    BlendMode     blend = BlendMode::normal;
};

namespace detail {
/// An allocator whose resize() leaves memory as it is: a DrawList's storage
/// keeps last frame's instances past its end, and a replay of what already
/// lies there takes them as they are (DrawList::replay).
template <class T>
struct KeepBytes {
    using value_type = T;
    KeepBytes() noexcept = default;
    template <class U> KeepBytes(const KeepBytes<U>&) noexcept {}
    [[nodiscard]] T* allocate(std::size_t n) { return std::allocator<T>{}.allocate(n); }
    void deallocate(T* p, std::size_t n) noexcept { std::allocator<T>{}.deallocate(p, n); }
    template <class U> void construct(U*) noexcept { static_assert(std::is_trivially_copyable_v<U>); }
    template <class U, class A0, class... A> void construct(U* p, A0&& a0, A&&... a) { ::new (static_cast<void*>(p)) U(std::forward<A0>(a0), std::forward<A>(a)...); }
    template <class U> friend bool operator==(const KeepBytes&, const KeepBytes<U>&) noexcept { return true; }
};
}  // namespace detail

/// The per-frame command buffer. Cleared and refilled each frame — the
/// allocation is amortised, so steady-state frames do zero heap work.
class DrawList {
  public:
    using Instances = std::vector<Instance, detail::KeepBytes<Instance>>;

    void clear() noexcept {
        // What the storage holds stays in it: a replay of the same recording
        // at the same place finds its instances lying there (replay()).
        if (!instances_.empty()) {
            held_.spans.swap(spans_);
            held_.data = instances_.data();
            held_.capacity = instances_.capacity();
        }
        held_.at = 0;
        instances_.clear();
        batches_.clear();
        spans_.clear();
        groups_.clear();
        kept_.clear();
        tail_backdrop_ = false;
        clip_stack_.clear();
        current_clip_ = Rect{Vec2{}, Vec2{num::inf, num::inf}};
        text_backdrop_ = Vec4{};
        backdrop_since_ = 0;
        covers_.clear();
        cover_refs_.clear();
        cover_from_ = 0;
        cover_bound_ = Rect{};
    }

    void reserve(std::size_t n) {
        instances_.reserve(n);
        batches_.reserve(n / 8 + 4);
    }

    [[nodiscard]] const Instances& instances() const noexcept { return instances_; }
    [[nodiscard]] const std::vector<Batch>& batches() const noexcept { return batches_; }
    [[nodiscard]] std::size_t size() const noexcept { return instances_.size(); }
    [[nodiscard]] bool empty() const noexcept { return instances_.empty(); }

    /// Where a stretch of the list came from: instances [first, first +
    /// count) are recording `id` moved by `d`, byte for byte. Two lists that
    /// hold the same span at the same place hold the same bytes there, and
    /// nobody has to read them to know: a screen of text is megabytes of
    /// instances, and comparing a frame with the last one (is it the same
    /// picture? which of it must be sent to the GPU?) was most of what a
    /// blinking cursor cost.
    ///
    /// `away`: the instances are NOT in the list. They are the recording's
    /// own (kept(span)), and whoever draws the list draws them from there,
    /// moved by `d` (a GPU keeps a recording in its memory and is told `d`
    /// with the draw). What lies at [first, first + count) in the list then
    /// is nothing anyone may read: at() and the box below answer for it. A
    /// screen of text that moved up a line is the same rows with another
    /// `d` each -- two megabytes that were copied into the list, moved one
    /// by one and copied to the GPU again, sixty times a second.
    /// `x0..y1`: all a span that is away can touch (each quad with its
    /// skirt), where it is drawn.
    struct Span {
        std::uint32_t first = 0, count = 0; std::uint64_t id = 0; Vec2 d{};
        std::uint32_t away = 0;   ///< 0: in the list; else 1 + its place among the list's kept recordings
        float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    };
    /// Instances that lie together in the list and belong together on the
    /// screen: [first, first + count) are of one batch and one kind -- a line
    /// of plain glyphs (`text`), or many shapes in a row (a minimap's bars, a
    /// chart's points) -- inside this box (each one's ink: ink_pad). A
    /// frame planner places the group, not each of its instances.
    struct Group { std::uint32_t first = 0, count = 0; float x0 = 0, y0 = 0, x1 = 0, y1 = 0; bool text = false; };
    /// Shapes are grouped from this many on: fewer are placed one by one,
    /// each by its own box.
    static constexpr std::uint32_t group_shapes_from = 64;
    [[nodiscard]] const std::vector<Span>& spans() const noexcept { return spans_; }
    [[nodiscard]] const std::vector<Group>& groups() const noexcept { return groups_; }

    struct Range { std::uint32_t first = 0, count = 0; };
    /// Where this list's instances may differ from `prev`'s at the same
    /// index (those past `prev`'s end included): every instance outside
    /// `out` is the same bytes in both. Stretches both lists replayed from
    /// one recording are not read; the rest is compared in blocks.
    void diff(const DrawList& prev, std::vector<Range>& out) const {
        out.clear();
        const auto add = [&](std::size_t a, std::size_t b) {
            if (!out.empty() && out.back().first + out.back().count == a) out.back().count += static_cast<std::uint32_t>(b - a);
            else out.push_back({static_cast<std::uint32_t>(a), static_cast<std::uint32_t>(b - a)});
        };
        const auto bytes = [&](std::size_t a, std::size_t b) {
            constexpr std::size_t block = 16;   // 2 kB
            for (; a < b; a += block) {
                const std::size_t e = std::min(a + block, b);
                if (std::memcmp(&instances_[a], &prev.instances_[a], (e - a) * sizeof(Instance)) != 0) add(a, e);
            }
        };
        const std::size_t common = unvouched(prev, [&](std::size_t a, std::size_t b) {
            // what is away in either has no bytes to compare: it differs
            parts(prev, a, b, [&](std::size_t x, std::size_t y, bool away) { if (away) add(x, y); else bytes(x, y); return true; });
            return true;
        }, /*for_bytes=*/true);
        if (instances_.size() > common) add(common, instances_.size());
    }
    [[nodiscard]] bool same_batches(const DrawList& o) const noexcept {
        if (batches_.size() != o.batches_.size()) return false;
        for (std::size_t i = 0; i < batches_.size(); ++i) {
            const Batch& a = batches_[i];
            const Batch& b = o.batches_[i];
            if (a.first != b.first || a.count != b.count || a.texture != b.texture || a.blend != b.blend ||
                a.clip.origin.x != b.clip.origin.x || a.clip.origin.y != b.clip.origin.y ||
                a.clip.size.x != b.clip.size.x || a.clip.size.y != b.clip.size.y)
                return false;
        }
        return true;
    }

    /// Byte-identical instances and batches: the frame would draw the same
    /// pixels (given the same textures). Instances and Batch are plain data.
    [[nodiscard]] bool same_as(const DrawList& o) const noexcept {
        static_assert(std::is_trivially_copyable_v<Instance>);
        if (instances_.size() != o.instances_.size() || !same_batches(o)) return false;
        // Instances are value-initialised (padding zeroed), so bytes compare.
        bool same = true;
        unvouched(o, [&](std::size_t a, std::size_t b) {
            return parts(o, a, b, [&](std::size_t x, std::size_t y, bool away) {
                return same = !away && std::memcmp(&instances_[x], &o.instances_[x], (y - x) * sizeof(Instance)) == 0;
            });
        });
        return same;
    }
    /// Copy `o`'s commands into this list, reusing its storage.
    void assign_from(const DrawList& o) {
        instances_.assign(o.instances_.begin(), o.instances_.end());
        batches_.assign(o.batches_.begin(), o.batches_.end());
        spans_.assign(o.spans_.begin(), o.spans_.end());
        groups_.assign(o.groups_.begin(), o.groups_.end());
        kept_ = o.kept_;
        tail_backdrop_ = o.tail_backdrop_;
        held_ = {};
    }

    /// Trade commands with `o`: how a window keeps a frame it was handed (to
    /// compare the next one with) without copying it -- the list gets last
    /// frame's storage back, to clear and fill again.
    void swap_commands(DrawList& o) noexcept {
        instances_.swap(o.instances_);
        batches_.swap(o.batches_);
        spans_.swap(o.spans_);
        groups_.swap(o.groups_);
        kept_.swap(o.kept_);
        std::swap(tail_backdrop_, o.tail_backdrop_);
        held_ = {};     // other storage now: what it holds is told by
        o.held_ = {};   // its spans, at the next clear()
    }

    /// What was pushed since some point: the instances as they lie in the
    /// list, and the runs of them that share a clip, texture and blend (a
    /// recording a PaintCache can replay). A replay is then an append per
    /// run, not a push per instance.
    struct Recording {
        struct Run { std::uint32_t count; Rect clip; std::uint32_t texture; BlendMode blend; bool outer; };
        std::vector<Instance> instances;
        std::vector<Run>      runs;
        std::vector<Rect>     covers;   ///< the rects of what isn't a glyph (note_cover)
        Rect                  bound{};  ///< of them all
        std::uint64_t         id = 0;   ///< the recorder's name for these instances (Span); 0: none
        std::vector<Group>    groups;   ///< its lines of glyphs and rows of shapes, `first` from its own start
        float                 x0 = 0, y0 = 0, x1 = 0, y1 = 0;   ///< all it can touch: each quad with its skirt
        /// A list may leave these instances with the recording (Span::away):
        /// enough of them to be worth a draw of their own, and none that
        /// reads what is under it.
        bool                  stays = false;
    };
    /// A recording stays out of the list from this many instances on: fewer
    /// are copied sooner than drawn apart.
    static constexpr std::size_t stays_from = 24;
    /// `outer`: runs drawn under this clip are marked, so a replay can put
    /// them under the clip current THEN.
    /// `id`: the caller's name for what is recorded, another for every
    /// recording it ever makes (0: none -- a replay of it is then just its
    /// instances, vouched for by nothing).
    void record_since(std::size_t first, const Rect& outer, Recording& out, std::uint64_t id = 0) const {
        out.instances.assign(instances_.begin() + static_cast<std::ptrdiff_t>(std::min(first, instances_.size())), instances_.end());
        out.runs.clear();
        std::size_t b = batches_.size();
        while (b > 0 && static_cast<std::size_t>(batches_[b - 1].first) + batches_[b - 1].count > first) --b;
        for (; b < batches_.size(); ++b) {
            const Batch& t = batches_[b];
            const std::size_t lo = std::max<std::size_t>(t.first, first);
            out.runs.push_back({static_cast<std::uint32_t>(t.first + t.count - lo), t.clip, t.texture, t.blend, t.clip == outer});
        }
        out.covers.clear();
        out.bound = {};
        for (const Instance& i : out.instances) {
            if (i.kind == static_cast<std::uint32_t>(ShapeKind::glyph)) continue;
            const Rect r{i.rect.x, i.rect.y, i.rect.z, i.rect.w};
            out.bound = out.covers.empty() ? r : out.bound.unite(r);
            out.covers.push_back(r);
        }
        out.id = id;
        out.groups.clear();
        out.x0 = out.y0 = out.x1 = out.y1 = 0;
        bool any = false, glass = false;
        std::size_t at = 0;
        // A strip of bars the list knows as one already (fill_rects: its
        // Group, with the box of them all) is taken as the list has it --
        // not found again bar by bar, thousands of them, each time a
        // minimap is drawn anew.
        auto known = std::lower_bound(groups_.begin(), groups_.end(), first,
                                      [](const Group& x, std::size_t f) { return x.first < f; });
        for (const auto& r : out.runs) {
            Group g{};
            float line0 = 0.0f, line1 = 0.0f;   // the group's rows, skirts included: what "on one line" is told by
            const auto flush = [&] { if (g.count >= (g.text ? 2u : group_shapes_from)) out.groups.push_back(g); g = {}; };
            for (std::size_t k = at; k < at + r.count; ++k) {
                while (known != groups_.end() && known->first < first + k) ++known;
                if (known != groups_.end() && known->first == first + k && !known->text && known->count >= group_shapes_from &&
                    k + known->count <= at + r.count && g.count == 0) {
                    out.groups.push_back({static_cast<std::uint32_t>(k), known->count, known->x0, known->y0, known->x1, known->y1, false});
                    if (!any) { out.x0 = known->x0; out.y0 = known->y0; out.x1 = known->x1; out.y1 = known->y1; any = true; }
                    else { out.x0 = std::min(out.x0, known->x0); out.y0 = std::min(out.y0, known->y0); out.x1 = std::max(out.x1, known->x1); out.y1 = std::max(out.y1, known->y1); }
                    k += known->count - 1;
                    continue;
                }
                const Instance& i = out.instances[k];
                if (is_backdrop(i)) { glass = true; flush(); continue; }   // reads what is under it: never one of a group
                // as a frame planner tells text from shapes (FramePlanner::is_text)
                const bool text = r.blend == BlendMode::normal && i.kind == static_cast<std::uint32_t>(ShapeKind::glyph) &&
                                  (i.flags & instance_flags::gradient) == 0;
                const float pad = kernel::quad_pad(i.kind, i.flags, i.params.x);
                const float x0 = i.rect.x - pad, y0 = i.rect.y - pad, x1 = i.rect.x + i.rect.z + pad, y1 = i.rect.y + i.rect.w + pad;
                if (!any) { out.x0 = x0; out.y0 = y0; out.x1 = x1; out.y1 = y1; any = true; }
                else { out.x0 = std::min(out.x0, x0); out.y0 = std::min(out.y0, y0); out.x1 = std::max(out.x1, x1); out.y1 = std::max(out.y1, y1); }
                // text: while it stays on the line so far; shapes: while they follow one another.
                // (A line's glyphs need not share a row of pixels -- a quote and an underscore --
                // so the line is told by their quads, as it always was; its box is their ink.)
                const float ink = ink_pad(i);
                const float ix0 = i.rect.x - ink, iy0 = i.rect.y - ink, ix1 = i.rect.x + i.rect.z + ink, iy1 = i.rect.y + i.rect.w + ink;
                if (g.count != 0 && g.text == text && (!text || (y0 < line1 && y1 > line0))) {
                    ++g.count;
                    g.x0 = std::min(g.x0, ix0); g.y0 = std::min(g.y0, iy0); g.x1 = std::max(g.x1, ix1); g.y1 = std::max(g.y1, iy1);
                    line0 = std::min(line0, y0); line1 = std::max(line1, y1);
                    continue;
                }
                flush();
                g = {static_cast<std::uint32_t>(k), 1, ix0, iy0, ix1, iy1, text};
                line0 = y0; line1 = y1;
            }
            flush();
            at += r.count;
        }
        out.stays = id != 0 && !glass && out.instances.size() >= stays_from;
    }
    /// The instances from `first` on are `rec`, just recorded from them: say
    /// so, as a replay of it would.
    void mark_recorded(std::size_t first, const Recording& rec) {
        // its groups are those of everything in it, found again: the ones
        // told while it was drawn go (groups stay in list order, none twice)
        while (!groups_.empty() && groups_.back().first >= first) groups_.pop_back();
        note_span(first, rec, Vec2{});
    }

  private:
    void note_span(std::size_t base, const Recording& rec, Vec2 d, std::uint32_t away = 0) {
        if (rec.instances.empty() || rec.id == 0) return;
        spans_.push_back({static_cast<std::uint32_t>(base), static_cast<std::uint32_t>(rec.instances.size()), rec.id, d, away,
                          rec.x0 + d.x, rec.y0 + d.y, rec.x1 + d.x, rec.y1 + d.y});
        for (const Group& g : rec.groups)
            groups_.push_back({static_cast<std::uint32_t>(base) + g.first, g.count, g.x0 + d.x, g.y0 + d.y, g.x1 + d.x, g.y1 + d.y, g.text});
    }
    /// The storage holds, from `base` on, this very recording moved by `d`:
    /// what clear() left there, and nothing has been written over it since.
    [[nodiscard]] bool lies_there(std::size_t base, const Recording& rec, Vec2 d) noexcept {
        // the very storage, not one that grew since (nor a later one at an address this one had)
        if (rec.id == 0 || held_.spans.empty() || held_.data != instances_.data() || held_.capacity != instances_.capacity()) return false;
        while (held_.at < held_.spans.size() && held_.spans[held_.at].first < base) ++held_.at;   // replays come in list order
        if (held_.at == held_.spans.size()) return false;
        const Span& h = held_.spans[held_.at];
        return h.away == 0 && h.first == base && h.count == rec.instances.size() && h.id == rec.id && h.d.x == d.x && h.d.y == d.y;
    }
    /// f(a, b) for each stretch [a, b) below both lists' ends that no span
    /// they share vouches for, in order, until one returns false. Returns
    /// how many instances both lists have.
    /// `for_bytes`: the caller asks which of this list's bytes `o` lacks (to
    /// send them), not only whether the pictures agree -- a span this list
    /// has in it and `o` kept away is then vouched for by nothing.
    template <class F>
    std::size_t unvouched(const DrawList& o, F&& f, bool for_bytes = false) const {
        const std::size_t common = std::min(instances_.size(), o.instances_.size());
        std::size_t at = 0, i = 0, j = 0;
        while (i < spans_.size() && j < o.spans_.size()) {
            const Span& a = spans_[i];
            const Span& b = o.spans_[j];
            if (a.first < b.first) { ++i; continue; }
            if (b.first < a.first) { ++j; continue; }
            ++i; ++j;
            if (a.count != b.count || a.id != b.id || a.d.x != b.d.x || a.d.y != b.d.y || a.first < at) continue;
            if (for_bytes && a.away == 0 && b.away != 0) continue;
            if (a.first > at && !f(at, static_cast<std::size_t>(a.first))) return common;
            at = static_cast<std::size_t>(a.first) + a.count;
        }
        if (at < common) (void)f(at, common);
        return common;
    }
    /// The first span that is away and ends past `i` (null: none).
    [[nodiscard]] const Span* away_from(std::size_t i) const noexcept {
        if (kept_.empty()) return nullptr;
        auto it = std::partition_point(spans_.begin(), spans_.end(),
                                       [i](const Span& s) { return static_cast<std::size_t>(s.first) + s.count <= i; });
        while (it != spans_.end() && it->away == 0) ++it;
        return it != spans_.end() ? &*it : nullptr;
    }
    /// f(x, y, away) for each stretch of [a, b) that is in both lists
    /// (away false) or away in either, in order, until one returns false.
    template <class F>
    bool parts(const DrawList& o, std::size_t a, std::size_t b, F&& f) const {
        if (kept_.empty() && o.kept_.empty()) return a >= b || f(a, b, false);
        while (a < b) {
            bool away = false;
            std::size_t e = b;
            for (const DrawList* l : {this, &o}) {
                const Span* s = l->away_from(a);
                if (s == nullptr) continue;
                if (s->first <= a) { away = true; e = std::min(e, static_cast<std::size_t>(s->first) + s->count); }
                else e = std::min(e, static_cast<std::size_t>(s->first));
            }
            if (!f(a, e, away)) return false;
            a = e;
        }
        return true;
    }
    /// The batches and covers a replay of `rec` at `base` adds: the batching
    /// rule of push(), a run at a time. `moved`: its instances lie in the
    /// list as recorded, and are moved by `d` here.
    void lay(const Recording& rec, Vec2 d, std::size_t base, bool moved, bool in_list,
             const std::shared_ptr<const Recording>* held = nullptr) {
        std::size_t at = base;
        for (const auto& r : rec.runs) {
            Rect clip = r.outer ? current_clip_ : r.clip;
            if (!r.outer && (d.x != 0.0f || d.y != 0.0f) && clip.size.x < 1e8f && clip.size.y < 1e8f) { clip.origin.x += d.x; clip.origin.y += d.y; }
            if (moved) for (std::size_t k = at; k < at + r.count; ++k) translate(instances_[k], d);
            const bool glass = in_list && is_backdrop(instances_[at]);   // (one that stays away has none)
            const bool joins = !batches_.empty() && !glass && !tail_backdrop_ &&
                               batches_.back().texture == r.texture && batches_.back().blend == r.blend && batches_.back().clip == clip;
            if (joins) batches_.back().count += r.count;
            else { batches_.push_back(Batch{static_cast<std::uint32_t>(at), r.count, clip, r.texture, r.blend}); tail_backdrop_ = glass; }
            at += r.count;
        }
        if (!rec.covers.empty()) {
            const auto by = [&](Rect r) { r.origin.x += d.x; r.origin.y += d.y; return r; };
            cover_bound_ = covers_.size() == cover_from_ ? by(rec.bound) : cover_bound_.unite(by(rec.bound));
            if (held != nullptr && rec.covers.size() > covers_copied) {
                // A strip of thousands of bars the list does not even hold
                // the instances of: its covers stay with it too, and the
                // one put here for them all is their bound -- a glyph that
                // meets it asks the recording (backdrop_for). They were
                // copied and moved one by one for every frame the strip was
                // drawn in, whether or not a glyph came near.
                cover_refs_.push_back({covers_.size(), *held, d});
                covers_.push_back(by(rec.bound));
                return;
            }
            const std::size_t c0 = covers_.size();
            covers_.insert(covers_.end(), rec.covers.begin(), rec.covers.end());
            if (d.x != 0.0f || d.y != 0.0f) for (std::size_t k = c0; k < covers_.size(); ++k) covers_[k] = by(covers_[k]);
        }
    }
  public:
    /// Replays of recordings that may stay (Recording::stays) leave their
    /// instances with the recording from now on (Span::away). Only for a
    /// list whose reader draws such spans from the recordings themselves;
    /// any other reads instances(), and must be given settle()d ones.
    void keep_away(bool on) noexcept { away_on_ = on; }
    [[nodiscard]] bool any_away() const noexcept { return !kept_.empty(); }
    /// The recording a span that is away draws.
    [[nodiscard]] const Recording& kept(const Span& s) const noexcept { return *kept_[s.away - 1]; }
    /// The span that is away and holds instance `i` (null: `i` is in the list).
    [[nodiscard]] const Span* away_at(std::size_t i) const noexcept {
        const Span* s = away_from(i);
        return s != nullptr && s->first <= i ? s : nullptr;
    }
    /// The span that is away and holds `i`, or the next one after it (null: none).
    [[nodiscard]] const Span* away_next(std::size_t i) const noexcept { return away_from(i); }
    /// Instance `i`, wherever its bytes are.
    [[nodiscard]] Instance at(std::size_t i) const noexcept {
        if (const Span* s = away_at(i)) {
            Instance v = kept(*s).instances[i - s->first];
            translate(v, s->d);
            return v;
        }
        return instances_[i];
    }
    [[nodiscard]] bool backdrop_at(std::size_t i) const noexcept { return away_at(i) == nullptr && is_backdrop(instances_[i]); }
    /// at(), for one who asks in rising order (a planner going down the
    /// list): the span an instance may be away in is the one the last was
    /// in or one after it, not searched for again each time.
    class Reader {
      public:
        explicit Reader(const DrawList& dl) noexcept : dl_{dl}, away_{!dl.kept_.empty()} {}
        [[nodiscard]] const Instance& at(std::size_t i) noexcept {
            if (!away_) return dl_.instances_[i];
            const auto& sp = dl_.spans_;
            if (i < last_) k_ = 0;   // (asked out of order: from the top again)
            last_ = i;
            while (k_ < sp.size() && (sp[k_].away == 0 || static_cast<std::size_t>(sp[k_].first) + sp[k_].count <= i)) ++k_;
            if (k_ == sp.size() || sp[k_].first > i) return dl_.instances_[i];
            held_ = dl_.kept(sp[k_]).instances[i - sp[k_].first];
            translate(held_, sp[k_].d);
            return held_;
        }
      private:
        const DrawList& dl_;
        bool            away_;
        std::size_t     k_ = 0, last_ = 0;
        Instance        held_;
    };
    /// Put every span that is away into the list: the list as it would be
    /// had none stayed away, for a reader of instances().
    void settle() {
        for (Span& s : spans_) {
            if (s.away == 0) continue;
            const Recording& rec = kept(s);
            std::copy(rec.instances.begin(), rec.instances.end(), instances_.begin() + s.first);
            if (s.d.x != 0.0f || s.d.y != 0.0f) for (std::size_t k = s.first; k < static_cast<std::size_t>(s.first) + s.count; ++k) translate(instances_[k], s.d);
            s.away = 0;
        }
        kept_.clear();
        held_ = {};
    }
    /// Where a list stands before a subtree is painted into it (put_away).
    struct Mark {
        std::size_t instances = 0, batches = 0, covers = 0, groups = 0, spans = 0, kept = 0;
        std::uint32_t tail_count = 0;
        bool tail_backdrop = false;
        Vec4 backdrop{};                                   // the text backdrop's window
        std::size_t backdrop_since = 0, cover_from = 0;
        Rect cover_bound{};
    };
    [[nodiscard]] Mark mark() const noexcept {
        return {instances_.size(), batches_.size(), covers_.size(), groups_.size(), spans_.size(), kept_.size(),
                batches_.empty() ? 0u : batches_.back().count, tail_backdrop_, text_backdrop_, backdrop_since_, cover_from_, cover_bound_};
    }
    /// The list as it stood at `m`: what was painted since is gone.
    void rewind(const Mark& m) {
        instances_.resize(m.instances);
        batches_.resize(m.batches);
        if (m.batches != 0) batches_.back().count = m.tail_count;
        tail_backdrop_ = m.tail_backdrop;
        covers_.resize(m.covers);
        while (!cover_refs_.empty() && cover_refs_.back().at >= m.covers) cover_refs_.pop_back();
        groups_.resize(m.groups);
        spans_.resize(m.spans);
        kept_.resize(m.kept);
        text_backdrop_ = m.backdrop;
        backdrop_since_ = m.backdrop_since;
        cover_from_ = m.cover_from;
        cover_bound_ = m.cover_bound;
    }
    /// What was painted since `m`, recorded as `rec` (record_since), leaves
    /// the list again and is drawn from the recording: the list a replay of
    /// it at no offset makes. A subtree painted anew is then sent to the GPU
    /// once, as what it will be replayed from, not once as the list's and
    /// again as the recording's. False: it stays as painted (this list
    /// keeps none away, or this recording may not stay).
    bool put_away(const Mark& m, const std::shared_ptr<Recording>& rec) {
        if (!away_on_ || !rec->stays || kept_.size() != m.kept || instances_.size() != m.instances + rec->instances.size()) return false;
        rewind(m);
        replay(rec, Vec2{});
        return true;
    }

    /// Append a recording moved by `d` (whole device pixels), its outer runs
    /// under the current clip: the same instances and batches as pushing
    /// each again would give.
    void replay(const Recording& rec, Vec2 d) {
        const std::size_t base = instances_.size();
        // A screen of text is megabytes of instances, and most of a frame is
        // the rows of the frame before, where they were: those are not copied
        // again, they are found.
        const bool there = lies_there(base, rec, d);
        if (there) instances_.resize(base + rec.instances.size());   // KeepBytes: as they lie
        else instances_.insert(instances_.end(), rec.instances.begin(), rec.instances.end());
        note_span(base, rec, d);
        lay(rec, d, base, !there && (d.x != 0.0f || d.y != 0.0f), true);
    }
    /// The same of a recording the caller shares: it stays out of the list
    /// where it may (keep_away), and is kept for as long as the list says so.
    void replay(const std::shared_ptr<Recording>& rec, Vec2 d) {
        if (!away_on_ || !rec->stays) { replay(*rec, d); return; }
        const std::size_t base = instances_.size();
        instances_.resize(base + rec->instances.size());   // KeepBytes: nothing is written there, and nothing reads it
        kept_.push_back(rec);
        note_span(base, *rec, d, static_cast<std::uint32_t>(kept_.size()));
        lay(*rec, d, base, false, false, &kept_.back());
    }
    /// Move an instance by whole device pixels: its rect and a line's
    /// endpoints (the only absolute coordinates it holds; gradient axes are
    /// local).
    static void translate(Instance& i, Vec2 d) noexcept {
        i.rect.x += d.x; i.rect.y += d.y;
        if (i.kind == static_cast<std::uint32_t>(ShapeKind::line)) {
            i.axis.x += d.x; i.axis.y += d.y; i.axis.z += d.x; i.axis.w += d.y;
        }
    }
    [[nodiscard]] static bool is_backdrop(const Instance& i) noexcept { return i.kind == static_cast<std::uint32_t>(ShapeKind::backdrop); }
    /// Any frosted glass? A backdrop is always a batch of its own (push), so
    /// the batches answer it.
    [[nodiscard]] bool has_backdrop() const noexcept {
        for (const Batch& b : batches_) if (b.count > 0 && backdrop_at(b.first)) return true;
        return false;
    }

    /// Push the instances a text renderer emitted for a run earlier, moved
    /// by `d` (whole device pixels), as push() would have taken them then.
    /// A glyph's backdrop is looked up again: it depends on what this frame
    /// drew under it before, not on the run.
    void push_text_run(const Instance* run, std::size_t n, Vec2 d) {
        for (std::size_t k = 0; k < n; ++k) {
            Instance i = run[k];
            i.rect.x += d.x; i.rect.y += d.y;
            if (i.kind == static_cast<std::uint32_t>(ShapeKind::line)) {
                i.axis.x += d.x; i.axis.y += d.y; i.axis.z += d.x; i.axis.w += d.y;
            } else if (i.kind == static_cast<std::uint32_t>(ShapeKind::glyph)) {
                i.color2 = backdrop_for(Rect{i.rect.x, i.rect.y, i.rect.z, i.rect.w});
            }
            push(i, 0);
        }
    }

    // ── clipping ────────────────────────────────────────────────────────

    /// Push an intersected clip rect. Intersecting (rather than replacing) is
    /// what makes nested scroll views behave.
    void push_clip(const Rect& r) {
        clip_stack_.push_back(current_clip_);
        current_clip_ = current_clip_.intersect(r);
    }

    void pop_clip() {
        if (clip_stack_.empty()) return;
        current_clip_ = clip_stack_.back();
        clip_stack_.pop_back();
    }

    [[nodiscard]] const Rect& clip() const noexcept { return current_clip_; }

    // ── what is painted at rest and shown on its way ────────────────────

    struct Moved { std::size_t instances = 0, batches = 0, groups = 0, covers = 0; Rect clip{}; float s = 1.0f; Vec2 t{}; };
    /// What is pushed until end_moved() is in its own coordinates: a point p of
    /// it is at p * s + t in the list's.
    [[nodiscard]] Moved begin_moved(float s, Vec2 t) {
        const Moved m{instances_.size(), batches_.size(), groups_.size(), covers_.size(), current_clip_, s, t};
        current_clip_ = Rect{{(m.clip.origin.x - t.x) / s, (m.clip.origin.y - t.y) / s}, {m.clip.size.x / s, m.clip.size.y / s}};
        tail_backdrop_ = true;   // (nothing of it joins the batch before)
        return m;
    }
    void end_moved(const Moved& m) {
        const float s = m.s;
        const auto by = [&](Rect r) { return Rect{{r.origin.x * s + m.t.x, r.origin.y * s + m.t.y}, {r.size.x * s, r.size.y * s}}; };
        const auto all = [&](Vec4 v) { return Vec4{v.x * s, v.y * s, v.z * s, v.w * s}; };
        for (std::size_t k = m.instances; k < instances_.size(); ++k) {
            Instance& i = instances_[k];
            i.rect = {i.rect.x * s + m.t.x, i.rect.y * s + m.t.y, i.rect.z * s, i.rect.w * s};
            i.radii = all(i.radii);
            switch (static_cast<ShapeKind>(i.kind)) {
                case ShapeKind::glyph: case ShapeKind::color_glyph:   // steps of a display pixel in the atlas: a pixel is more of it now, or less
                    if ((i.flags & instance_flags::glyph_sdf) != 0) { i.params.x /= s; i.params.z /= s; i.params.w /= s; }
                    else if ((i.flags & instance_flags::glyph_lcd) != 0) i.params.z /= s;
                    break;
                case ShapeKind::shadow: i.params = all(i.params); break;
                case ShapeKind::quad: i.axis = all(i.axis); break;   // (its corners, from its middle)
                case ShapeKind::line:   // (its ends, where they are)
                    i.axis = {i.axis.x * s + m.t.x, i.axis.y * s + m.t.y, i.axis.z * s + m.t.x, i.axis.w * s + m.t.y};
                    i.params.x *= s;
                    break;
                case ShapeKind::texture: break;
                default: i.params.x *= s; break;   // a line's width, a blur's radius
            }
        }
        for (std::size_t k = m.batches; k < batches_.size(); ++k) batches_[k].clip = by(batches_[k].clip).intersect(m.clip);
        for (std::size_t k = m.groups; k < groups_.size(); ++k) {
            Group& g = groups_[k];
            g.x0 = g.x0 * s + m.t.x; g.x1 = g.x1 * s + m.t.x;
            g.y0 = g.y0 * s + m.t.y; g.y1 = g.y1 * s + m.t.y;
        }
        for (std::size_t k = m.covers; k < covers_.size(); ++k) covers_[k] = by(covers_[k]);
        cover_bound_ = Rect{};
        for (std::size_t k = cover_from_; k < covers_.size(); ++k) cover_bound_ = k == cover_from_ ? covers_[k] : cover_bound_.unite(covers_[k]);
        current_clip_ = m.clip;
        tail_backdrop_ = true;
    }

    // ── text backdrop ───────────────────────────────────────────────────
    //
    // The opaque colour text is drawn on, when the painter knows it. GPU
    // backends without framebuffer fetch blend glyphs in linear light and
    // reshape coverage to imitate the encoded-space blend
    // (kernel::apply_text_gamma); against the real backdrop that is exact,
    // against the black/white design backdrops only close. Glyphs carry it
    // in their otherwise unused color2 (w = 1 known, 0 unknown).
    void set_text_backdrop(Color<Srgb> c) noexcept {
        const auto p = premultiplied(c);
        text_backdrop_ = c.a >= 0.999f ? Vec4{p.x, p.y, p.z, 1.0f} : Vec4{};
        // The fill that set it is the instance just pushed; anything drawn
        // after it that overlaps a glyph invalidates it for that glyph.
        backdrop_since_ = instances_.size();
        cover_from_ = covers_.size();   // this backdrop's covers: the ones pushed from now on
        cover_bound_ = Rect{};
    }
    void clear_text_backdrop() noexcept { text_backdrop_ = Vec4{}; }
    /// A saved backdrop window: its colour, where it began, and its covers so
    /// far (their start in the log, how many, their bound), so a restore adds
    /// only the covers pushed since the save -- never a rescan.
    struct BackdropState {
        Vec4 colour;
        std::size_t since;
        std::size_t cover_from = 0, cover_count = 0;
        Rect bound{};
    };
    [[nodiscard]] BackdropState text_backdrop() const noexcept {
        return {text_backdrop_, backdrop_since_, cover_from_, covers_.size(), cover_bound_};
    }
    void restore_text_backdrop(BackdropState s) noexcept {
        text_backdrop_ = s.colour;
        if (s.since != backdrop_since_) {   // back to the saved window: its bound + what came since
            backdrop_since_ = s.since;
            cover_from_ = s.cover_from;
            cover_bound_ = s.bound;
            for (std::size_t k = std::max(s.cover_count, s.cover_from); k < covers_.size(); ++k)
                cover_bound_ = cover_bound_.unite(covers_[k]);
        }
    }

    // ── the canvas being painted ───────────────────────────────────────

    /// What the painter knows while a canvas callback runs (render::
    /// CanvasContext: the glyph renderer, the inherited opacity, the frame's
    /// transform, the cascaded text style), so a canvas can draw text exactly
    /// as a text node there would. Opaque here: the painter owns the type.
    /// Null outside a canvas callback.
    void set_canvas_context(const void* c) noexcept { canvas_context_ = c; }
    [[nodiscard]] const void* canvas_context() const noexcept { return canvas_context_; }

    // ── emission ────────────────────────────────────────────────────────

    void push(const Instance& inst, std::uint32_t texture = 0,
              BlendMode blend = BlendMode::normal) {
        // Merge into the tail batch when render state matches; otherwise open
        // a new one. This is the entire batching algorithm.
        //
        // Backdrops are the exception: a frosted-glass panel must be drawn in
        // its own batch, because a GPU backend renders it in a SEPARATE pass
        // after snapshotting the framebuffer behind it. So a backdrop never
        // merges with a neighbour, and nothing merges onto a backdrop batch.
        const bool is_backdrop =
            static_cast<ShapeKind>(inst.kind) == ShapeKind::backdrop;
        if (!is_backdrop && !batches_.empty()) {
            Batch& tail = batches_.back();
            if (!tail_backdrop_ && tail.texture == texture &&
                tail.blend == blend && tail.clip == current_clip_) {
                note_cover(inst);
                instances_.push_back(inst);
                ++tail.count;
                return;
            }
        }
        batches_.push_back(Batch{static_cast<std::uint32_t>(instances_.size()), 1,
                                 current_clip_, texture, blend});
        tail_backdrop_ = is_backdrop;
        note_cover(inst);
        instances_.push_back(inst);
    }

    // ── convenience primitives ──────────────────────────────────────────
    //
    // These are what a `canvas()` callback uses, and what the painter builds
    // on. Everything funnels into `push`.

    void fill_rect(const Rect& r, Color<Srgb> c, Corners radii = {}) {
        fill_inked(r, premultiplied(c), radii);
    }
    /// What a shape of colour `c` is drawn with (Instance::color): linear,
    /// premultiplied. For a caller that draws a few colours thousands of
    /// times and keeps them so (RectInk).
    [[nodiscard]] static Vec4 ink(Color<Srgb> c) noexcept {
        return {linear(c.c0) * c.a, linear(c.c1) * c.a, linear(c.c2) * c.a, c.a};
    }

  private:
    void fill_inked(const Rect& r, Vec4 ink_, Corners radii = {}) {
        Instance i{};
        i.kind  = static_cast<std::uint32_t>(ShapeKind::rounded_box);
        i.rect  = {r.origin.x, r.origin.y, r.size.x, r.size.y};
        i.radii = radii.clamp_to(r.size).as_vec4();
        i.color = ink_;
        i.params = {0.0f, 1.0f, 0.0f, 0.0f};
        push(i);
    }

  public:
    /// Many square-cornered rects at once: the instances fill_rect() would
    /// push for each, laid out from `at` and scaled. A minimap's thousands of
    /// bars every frame: each push checked the batch and converted its colour.
    struct RectFill { Rect rect; Color<Srgb> color; };
    void fill_rects(std::span<const RectFill> rects, Vec2 at, Vec2 scale = {1.0f, 1.0f}) {
        fill_rects_as(rects, at, scale, [this](Color<Srgb> c) { return premultiplied(c); });
    }
    /// The same, each in the ink it is drawn with (ink()): the caller made
    /// the few inks of its thousands of bars once, when it made the bars.
    struct RectInk { Rect rect; Vec4 ink; };
    void fill_inked_rects(std::span<const RectInk> rects, Vec2 at, Vec2 scale = {1.0f, 1.0f}) {
        fill_rects_as(rects, at, scale, [](Vec4 v) { return v; });
    }

  private:
    template <class R, class InkOf>
    void fill_rects_as(std::span<const R> rects, Vec2 at, Vec2 scale, InkOf&& ink_of) {
        if (rects.empty()) return;
        const auto placed = [&](const Rect& r) {
            return Rect{at.x + r.left() * scale.x, at.y + r.top() * scale.y, r.width() * scale.x, r.height() * scale.y};
        };
        {
            const auto& [rect0, color0] = rects[0];
            fill_inked(placed(rect0), ink_of(color0));   // opens or joins the batch
        }
        const auto more = rects.subspan(1);
        const std::size_t base = instances_.size();
        const Instance proto = instances_.back();
        covers_.reserve(std::max(covers_.size() + more.size(), covers_.capacity()));
        Group g{static_cast<std::uint32_t>(base - 1), static_cast<std::uint32_t>(rects.size()),
                proto.rect.x, proto.rect.y, proto.rect.x + proto.rect.z, proto.rect.y + proto.rect.w, false};
        // Each is written where it lies, whole: the one before it with its
        // own rect and ink (KeepBytes: the resize writes nothing).
        instances_.resize(base + more.size());
        Instance* out = instances_.data() + base;
        for (const auto& [rect, color] : more) {
            const Rect r = placed(rect);
            Instance& i = *out++;
            i = proto;
            i.rect  = {r.origin.x, r.origin.y, r.size.x, r.size.y};
            i.color = ink_of(color);
            // (note_cover: none is a glyph, and the first is among the covers already)
            cover_bound_ = cover_bound_.unite(r);
            covers_.push_back(r);
            g.x0 = std::min(g.x0, i.rect.x); g.y0 = std::min(g.y0, i.rect.y);
            g.x1 = std::max(g.x1, i.rect.x + i.rect.z); g.y1 = std::max(g.y1, i.rect.y + i.rect.w);
        }
        batches_.back().count += static_cast<std::uint32_t>(more.size());
        // They are one thing to whoever orders the frame (Group): a strip of
        // thousands of bars that changes every frame was placed bar by bar.
        if (g.count >= group_shapes_from) {
            const float pad = kernel::quad_pad(proto.kind, proto.flags, proto.params.x);
            g.x0 -= pad; g.y0 -= pad; g.x1 += pad; g.y1 += pad;
            groups_.push_back(g);
        }
    }

  public:
    void stroke_rect(const Rect& r, float width, Color<Srgb> c, Corners radii = {},
                     StrokeAlign align = StrokeAlign::inside) {
        // Normalise every alignment to an inside stroke on an adjusted rect,
        // so the shader only ever implements one case.
        Rect  rr = r;
        Corners cr = radii;
        if (align == StrokeAlign::outside) {
            rr = r.expand(width);
            cr = Corners{radii.tl + width, radii.tr + width, radii.br + width, radii.bl + width};
        } else if (align == StrokeAlign::center) {
            const float half = width * 0.5f;
            rr = r.expand(half);
            cr = Corners{radii.tl + half, radii.tr + half, radii.br + half, radii.bl + half};
        }

        Instance i{};
        i.kind  = static_cast<std::uint32_t>(ShapeKind::rounded_box);
        i.rect  = {rr.origin.x, rr.origin.y, rr.size.x, rr.size.y};
        i.radii = cr.clamp_to(rr.size).as_vec4();
        i.color = premultiplied(c);
        i.params = {width, 1.0f, 0.0f, 0.0f};
        i.flags = instance_flags::stroke_only;
        push(i);
    }

    void fill_gradient(const Rect& r, const Fill& f, Corners radii = {}) {
        Instance i{};
        i.kind  = static_cast<std::uint32_t>(ShapeKind::rounded_box);
        i.rect  = {r.origin.x, r.origin.y, r.size.x, r.size.y};
        i.radii = radii.clamp_to(r.size).as_vec4();

        const auto first = f.stop_count ? f.stops[0].color : f.color;
        const auto last  = f.stop_count ? f.stops[f.stop_count - 1].color : f.color;
        i.color  = premultiplied(first);
        i.color2 = premultiplied(last);
        i.axis   = {f.from.x, f.from.y, f.to.x, f.to.y};
        i.params = {0.0f, 1.0f, f.radius, f.dither};

        i.flags = instance_flags::gradient;
        if (f.kind == FillKind::radial_gradient)  i.flags |= instance_flags::gradient_radial;
        if (f.kind == FillKind::angular_gradient) i.flags |= instance_flags::gradient_angular;
        if (f.interpolate_srgb)                   i.flags |= instance_flags::gradient_srgb;
        push(i);
    }

    void circle(Vec2 center, float r, Color<Srgb> c) {
        fill_rect(Rect::centered(center, Vec2{r * 2.0f}), c, Corners{r});
    }

    void ring(Vec2 center, float r, float thickness, Color<Srgb> c) {
        Instance i{};
        i.kind   = static_cast<std::uint32_t>(ShapeKind::ring);
        const Rect b = Rect::centered(center, Vec2{r * 2.0f});
        i.rect   = {b.origin.x, b.origin.y, b.size.x, b.size.y};
        i.radii  = Vec4{r, r, r, r};
        i.color  = premultiplied(c);
        i.params = {thickness, 1.0f, 0.0f, 0.0f};
        push(i);
    }

    void arc(Vec2 center, float r, float thickness, float start_rad, float sweep_rad,
             Color<Srgb> c) {
        Instance i{};
        i.kind   = static_cast<std::uint32_t>(ShapeKind::arc);
        const Rect b = Rect::centered(center, Vec2{r * 2.0f});
        i.rect   = {b.origin.x, b.origin.y, b.size.x, b.size.y};
        i.radii  = Vec4{r, r, r, r};
        i.color  = premultiplied(c);
        i.params = {thickness, start_rad, sweep_rad, 0.0f};
        push(i);
    }

    /// A filled quadrilateral a-b-c-d (any simple one: either winding, convex
    /// or briefly folded), antialiased with the exact SDF. The corners travel
    /// relative to the bounding rect's centre (axis = a, b; radii = c, d), so
    /// translating the instance (PaintCache) moves it whole.
    void quad(Vec2 a, Vec2 b, Vec2 c, Vec2 d, Color<Srgb> col) {
        const Rect bounds = Rect::from_bounds(mayag::min(mayag::min(a, b), mayag::min(c, d)),
                                              mayag::max(mayag::max(a, b), mayag::max(c, d)));
        if (bounds.size.x <= 0.0f && bounds.size.y <= 0.0f) return;
        const Vec2 o = bounds.center();
        Instance i{};
        i.kind   = static_cast<std::uint32_t>(ShapeKind::quad);
        i.rect   = {bounds.origin.x, bounds.origin.y, bounds.size.x, bounds.size.y};
        i.axis   = {a.x - o.x, a.y - o.y, b.x - o.x, b.y - o.y};
        i.radii  = {c.x - o.x, c.y - o.y, d.x - o.x, d.y - o.y};
        i.color  = premultiplied(col);
        push(i);
    }

    /// The quad a-b-c-d filled with a linear ramp, `col` at `from` to `col2` at
    /// `to` (same px space as the corners; Oklch, as every gradient). The ramp's
    /// ends ride in params (the corners have the axis), as normalised coords.
    void quad(Vec2 a, Vec2 b, Vec2 c, Vec2 d, Color<Srgb> col, Color<Srgb> col2, Vec2 from, Vec2 to) {
        const Rect bounds = Rect::from_bounds(mayag::min(mayag::min(a, b), mayag::min(c, d)),
                                              mayag::max(mayag::max(a, b), mayag::max(c, d)));
        if (bounds.size.x <= 0.0f && bounds.size.y <= 0.0f) return;
        const Vec2 o = bounds.center();
        const float w = std::max(bounds.size.x, 1e-3f), h = std::max(bounds.size.y, 1e-3f);
        Instance i{};
        i.kind   = static_cast<std::uint32_t>(ShapeKind::quad);
        i.rect   = {bounds.origin.x, bounds.origin.y, bounds.size.x, bounds.size.y};
        i.axis   = {a.x - o.x, a.y - o.y, b.x - o.x, b.y - o.y};
        i.radii  = {c.x - o.x, c.y - o.y, d.x - o.x, d.y - o.y};
        i.color  = premultiplied(col);
        i.color2 = premultiplied(col2);
        i.params = {(from.x - bounds.origin.x) / w, (from.y - bounds.origin.y) / h,
                    (to.x - bounds.origin.x) / w, (to.y - bounds.origin.y) / h};
        i.flags  = instance_flags::gradient;
        push(i);
    }

    /// A line is a capsule: a rect rotated to the segment with fully rounded
    /// caps. Encoded as endpoints so the shader can do the exact SDF.
    void line(Vec2 a, Vec2 b, float thickness, Color<Srgb> c) {
        Instance i{};
        i.kind   = static_cast<std::uint32_t>(ShapeKind::line);
        const Rect bounds = Rect::from_bounds(a, b).expand(thickness);
        i.rect   = {bounds.origin.x, bounds.origin.y, bounds.size.x, bounds.size.y};
        i.axis   = {a.x, a.y, b.x, b.y};
        i.color  = premultiplied(c);
        i.params = {thickness, 1.0f, 0.0f, 0.0f};
        push(i);
    }

    void shadow(const Rect& r, const Shadow& sh, Corners radii) {
        Instance i{};
        i.kind   = static_cast<std::uint32_t>(ShapeKind::shadow);
        i.color  = premultiplied(sh.color);
        if (sh.inset) {
            // Inner: the quad IS the shape (it is clipped to it); the
            // shadow box's offset and spread travel in params.
            i.rect   = {r.origin.x, r.origin.y, r.size.x, r.size.y};
            i.radii  = radii.clamp_to(r.size).as_vec4();
            i.params = {num::max(sh.blur, 0.01f), sh.spread, sh.offset.x, sh.offset.y};
            i.flags |= instance_flags::inset;
            push(i);
            return;
        }
        const Rect b = r.translate(sh.offset).expand(sh.spread);
        i.rect   = {b.origin.x, b.origin.y, b.size.x, b.size.y};
        i.radii  = radii.clamp_to(b.size).as_vec4();
        i.params = {num::max(sh.blur, 0.01f), sh.spread, 0.0f, 0.0f};
        push(i);
    }

    /// Frosted glass. Blurs the pixels ALREADY drawn behind `r` by `blur`
    /// pixels, optionally shifting saturation and brightness, clipped to the
    /// rounded rect. Unlike every other primitive this reads the framebuffer,
    /// so it must be emitted BEFORE the fill that sits on top of it — the
    /// painter does that. `radii` rounds the glass to match the panel.
    void backdrop(const Rect& r, float blur, float saturation, float brightness,
                  Corners radii = {}) {
        Instance i{};
        i.kind   = static_cast<std::uint32_t>(ShapeKind::backdrop);
        i.rect   = {r.origin.x, r.origin.y, r.size.x, r.size.y};
        i.radii  = radii.clamp_to(r.size).as_vec4();
        i.color  = {0.0f, 0.0f, 0.0f, 1.0f};
        i.params = {num::max(blur, 0.0f), saturation, brightness, 0.0f};
        push(i);
    }

    /// The glyph atlas occupies a RESERVED, permanently-bound texture slot.
    ///
    /// That is what lets text batch with everything else. If glyphs were
    /// treated like an ordinary texture, a UI that alternates labels and
    /// boxes (which is every UI) would break the batch on every switch and
    /// turn one draw call into dozens. Instead the atlas is always bound to
    /// its own sampler, the shader reads it when `kind == glyph`, and the
    /// batch key never changes.
    static constexpr std::uint32_t atlas_slot = 0xFFFF'FFFFu;

    /// The colour-glyph atlas rides in a distinct slot so the sampler knows to
    /// return RGBA rather than coverage.
    static constexpr std::uint32_t color_atlas_slot = 0xFFFF'FFFEu;

    /// `sdf` selects how the sampler decodes the atlas texel: a bitmap entry
    /// IS coverage and must be used as-is, while a distance-field entry has
    /// to be thresholded back into coverage.
    ///
    /// This has to travel per INSTANCE, not per batch or per font: in hybrid
    /// mode a single frame mixes both kinds (small text rasterised per size,
    /// large text sharing one scale-free field), and decoding a bitmap entry
    /// as if it were a distance field snaps every partial pixel to 0 or 1 —
    /// which throws away the antialiasing and makes small text look eroded
    /// and ragged. That was a real bug.
    void glyph(const Rect& dst, const Rect& atlas_uv, Color<Srgb> c, bool sdf = false,
               float sdf_edge = 0.0f, float sdf_grow = 0.0f, std::uint32_t extra_flags = 0u) {
        Instance i{};
        i.kind  = static_cast<std::uint32_t>(ShapeKind::glyph);
        i.rect  = {dst.origin.x, dst.origin.y, dst.size.x, dst.size.y};
        i.uv    = {atlas_uv.left(), atlas_uv.top(), atlas_uv.right(), atlas_uv.bottom()};
        i.color = premultiplied(c);
        i.color2 = backdrop_for(dst);
        i.texture_slot = atlas_slot;
        // params.x carries the SDF antialiasing half-band in normalised field
        // units. 0 => the renderer falls back to its constant default. The
        // caller sets it so the band tracks ~1 display pixel no matter how far
        // the glyph is scaled from its raster size (otherwise magnified SDF
        // text blurs and shrunk text aliases). params.y moves the threshold
        // outward by that many field units: font smoothing grows the glyph
        // by a fixed number of DISPLAY pixels, and one shared field serves
        // every size, so the growth can only be applied per draw.
        // params.zw: the atlas uv step of one display pixel (x, y), so the
        // kernel can sample the field's gradient one pixel away.
        const float uv_dx = dst.size.x > 0.0f ? atlas_uv.width() / dst.size.x : 0.0f;
        const float uv_dy = dst.size.y > 0.0f ? atlas_uv.height() / dst.size.y : 0.0f;
        i.params = {sdf_edge, sdf_grow, sdf ? uv_dx : 0.0f, sdf ? uv_dy : 0.0f};
        if (sdf) i.flags |= instance_flags::glyph_sdf;
        i.flags |= extra_flags;
        // Texture 0 for batching purposes: the atlas is already bound.
        push(i, 0);
    }

    /// A subpixel glyph (FontStack LcdMode): `atlas_uv` spans three texels per
    /// pixel of `dst` (R, G, B coverage), and the quad must sit on whole
    /// pixels, as a coverage bitmap always does.
    void glyph_lcd(const Rect& dst, const Rect& atlas_uv, Color<Srgb> c, std::uint32_t extra_flags = 0u) {
        Instance i{};
        i.kind  = static_cast<std::uint32_t>(ShapeKind::glyph);
        i.rect  = {dst.origin.x, dst.origin.y, dst.size.x, dst.size.y};
        i.uv    = {atlas_uv.left(), atlas_uv.top(), atlas_uv.right(), atlas_uv.bottom()};
        i.color = premultiplied(c);
        i.color2 = backdrop_for(dst);
        i.texture_slot = atlas_slot;
        // params.z: one texel's width in uv (a pixel is three of them), so the
        // kernel can read the neighbouring subpixels (kernel::lcd_coverage).
        i.params = {0.0f, 0.0f, dst.size.x > 0.0f ? atlas_uv.width() / (3.0f * dst.size.x) : 0.0f, 0.0f};
        i.flags |= kernel::FLAG_GLYPH_LCD | extra_flags;
        push(i, 0);
    }

    /// A glyph whose coverage came from the OS rasteriser (DirectWrite):
    /// composited with the OS's own grayscale alpha correction
    /// (kernel::dwrite_text_alpha) so it matches native text exactly.
    /// `gamma_ratios` and `contrast` are the user's DirectWrite parameters.
    void glyph_native(const Rect& dst, const Rect& atlas_uv, Color<Srgb> c, Vec4 gamma_ratios, float contrast) {
        Instance i{};
        i.kind  = static_cast<std::uint32_t>(ShapeKind::glyph);
        i.rect  = {dst.origin.x, dst.origin.y, dst.size.x, dst.size.y};
        i.uv    = {atlas_uv.left(), atlas_uv.top(), atlas_uv.right(), atlas_uv.bottom()};
        i.color = premultiplied(c);
        i.color2 = backdrop_for(dst);
        i.texture_slot = atlas_slot;
        i.params = gamma_ratios;
        i.axis = {contrast, 0.0f, 0.0f, 0.0f};
        i.flags |= kernel::FLAG_GLYPH_DWRITE;
        push(i, 0);
    }

    void textured(const Rect& dst, const Rect& src_uv, std::uint32_t texture,
                  Color<Srgb> tint = colors::white) {
        Instance i{};
        i.kind  = static_cast<std::uint32_t>(ShapeKind::texture);
        i.rect  = {dst.origin.x, dst.origin.y, dst.size.x, dst.size.y};
        i.uv    = {src_uv.left(), src_uv.top(), src_uv.right(), src_uv.bottom()};
        i.color = premultiplied(tint);
        push(i, texture);
    }

    /// Draw a buffer imported with `Device::import`.
    ///
    /// A compositor needs this for the path that must ALWAYS work. A layer
    /// that wins a hardware plane never reaches the GPU at all, but planes
    /// are few and most layers lose: they have to be composited, and
    /// compositing an imported buffer was impossible without this. Import
    /// returns a TextureHandle, DrawList indexes textures by id, and nothing
    /// joined the two -- so zero-copy import could feed direct scanout and
    /// nothing else, which is exactly backwards. The fallback is the case
    /// that must never be missing.
    ///
    /// A TextureHandle's slot IS a texture id; they were always the same
    /// currency. Taking the handle rather than the raw slot keeps that an
    /// implementation detail and stops a caller inventing an id by hand.
    void imported(const Rect& dst, TextureHandle handle,
                  const Rect& src_uv = Rect{{0, 0}, {1, 1}},
                  Color<Srgb> tint = colors::white) {
        if (!handle.valid()) return;
        textured(dst, src_uv, handle.slot, tint);
    }

    /// A colour glyph (emoji). Unlike `glyph`, which samples a coverage atlas
    /// and is tinted by the text colour, this samples an RGBA colour-glyph
    /// atlas and takes its pixels VERBATIM — a 😀 is yellow no matter the
    /// text colour. `opacity` still multiplies through, so it fades with the
    /// run's opacity like everything else.
    void color_glyph(const Rect& dst, const Rect& atlas_uv, float opacity = 1.0f) {
        Instance i{};
        i.kind  = static_cast<std::uint32_t>(ShapeKind::color_glyph);
        i.rect  = {dst.origin.x, dst.origin.y, dst.size.x, dst.size.y};
        i.uv    = {atlas_uv.left(), atlas_uv.top(), atlas_uv.right(), atlas_uv.bottom()};
        // color.w carries opacity; rgb is unused (the atlas supplies colour).
        i.color = {1.0f, 1.0f, 1.0f, num::saturate(opacity)};
        i.texture_slot = color_atlas_slot;
        push(i, 0);
    }

  private:
    /// Convert to linear premultiplied — the only correct form to blend in.
    /// Doing this once on the CPU means the shader never has to, and means an
    /// sRGB value can never reach the blender un-linearised.
    [[nodiscard]] Vec4 premultiplied(Color<Srgb> c) noexcept {
        // Every glyph of a text run converts the same colour; skip the
        // conversion when it repeats.
        if (c == last_srgb_) return last_premul_;
        last_srgb_ = c;
        // And a frame draws few colours, many times over, in turn (a
        // minimap's bars: a palette, shaded -- no bytes over 255, so three
        // pow() each): the last of each of 64 kinds is kept.
        std::uint32_t bits[4];
        const float f[4] = {c.c0, c.c1, c.c2, c.a};
        std::memcpy(bits, f, sizeof bits);
        const std::uint32_t h = (bits[0] * 0x9E3779B1u) ^ (bits[1] * 0x85EBCA77u) ^ (bits[2] * 0xC2B2AE3Du) ^ (bits[3] * 0x27D4EB2Fu);
        Premul& slot = premul_[(h ^ (h >> 15)) & (premul_.size() - 1)];
        if (!slot.used || std::memcmp(slot.srgb, f, sizeof f) != 0) {
            slot.used = true;
            std::memcpy(slot.srgb, f, sizeof f);
            slot.premul = {linear(c.c0) * c.a, linear(c.c1) * c.a, linear(c.c2) * c.a, c.a};
        }
        last_premul_ = slot.premul;
        return last_premul_;
    }

    /// to<Linear>() of one channel. Most colours a frame draws are bytes over
    /// 255 (a theme's hex, a terminal's palette): those come from a table of
    /// the very same values, not a pow() each.
    [[nodiscard]] static float linear(float c) noexcept {
        static const auto table = byte_table();
        if (c >= 0.0f && c <= 1.0f) {
            const auto& [v, l] = table[static_cast<std::size_t>(c * 255.0f + 0.5f)];
            if (v == c) return l;
        }
        return detail::srgb_to_linear(c);
    }
    /// A function, not a lambda in place: that would be evaluated by the
    /// compiler, whose pow() is another one (num::pow), a bit off this one.
    [[nodiscard]] static std::array<std::pair<float, float>, 256> byte_table() noexcept {
        std::array<std::pair<float, float>, 256> t{};
        for (int n = 0; n < 256; ++n) {
            const float v = static_cast<float>(n) / 255.0f;
            t[static_cast<std::size_t>(n)] = {v, detail::srgb_to_linear(v)};
        }
        return t;
    }

    Instances             instances_;
    std::vector<Span>     spans_;        // what replay() appended, in order
    std::vector<Group>    groups_;       // their lines of glyphs and rows of shapes, in order
    std::vector<std::shared_ptr<const Recording>> kept_;   // the recordings of the spans that are away (Span::away - 1)
    bool                  away_on_ = false;       // keep_away()
    bool                  tail_backdrop_ = false; // the last batch is a backdrop's (nothing joins it)
    /// What the storage held at clear(): it lies past the list's end until
    /// written over. True of one storage only, so a copy of the list starts
    /// without it.
    struct Held {
        std::vector<Span> spans;
        std::size_t       at = 0;
        const Instance*   data = nullptr;
        std::size_t       capacity = 0;
        Held() noexcept = default;
        Held(const Held&) noexcept {}
        Held& operator=(const Held&) noexcept { spans.clear(); at = 0; data = nullptr; capacity = 0; return *this; }
    };
    Held                  held_;
    const void*           canvas_context_ = nullptr;   // see set_canvas_context
    Color<Srgb>           last_srgb_{0.0f, 0.0f, 0.0f, 0.0f};
    Vec4                  last_premul_{0.0f, 0.0f, 0.0f, 0.0f};
    struct Premul { float srgb[4]; Vec4 premul; bool used = false; };
    std::array<Premul, 64> premul_{};
    std::vector<Batch>    batches_;
    std::vector<Rect>     clip_stack_;
    Rect                  current_clip_{Vec2{}, Vec2{num::inf, num::inf}};
    Vec4                  text_backdrop_{};   // see set_text_backdrop
    std::size_t           backdrop_since_ = 0;
    // The non-glyph rects pushed since backdrop_since_ (what can hide the
    // backdrop from a glyph), and their bounding box. backdrop_for asks these
    // instead of rescanning every instance since the backdrop for every glyph:
    // that scan was O(glyphs x instances), the single largest cost of
    // painting a screen of text (a terminal under a flood: 8 ms a frame).
    // Append-only for the frame: each non-glyph rect,
    // so any backdrop's covers are the suffix from cover_from_ -- set and
    // restore never rescan (a list of cards, each its own backdrop, stays
    // linear).
    std::vector<Rect>     covers_;
    std::size_t           cover_from_ = 0;
    Rect                  cover_bound_{};   ///< of covers_[cover_from_ ..]
    /// A recording's covers from this many on are not copied into covers_
    /// when the recording stays away: see lay().
    static constexpr std::size_t covers_copied = 16;
    /// covers_[at] stands for all of `rec`'s covers moved by `d` (it is
    /// their bound). In rising `at`.
    struct CoverRef { std::size_t at; std::shared_ptr<const Recording> rec; Vec2 d; };
    std::vector<CoverRef> cover_refs_;

    void note_cover(const Instance& o) {
        // Always kept, even while no backdrop is known: the painter clears
        // the backdrop inside a subtree and restores it after, and skipping
        // here made every restore rescan the list (paint went quadratic:
        // 0.07 -> 6 ms a terminal frame). A push_back is cheaper than any
        // rescan.
        if (o.kind == static_cast<std::uint32_t>(ShapeKind::glyph)) return;
        const Rect r{o.rect.x, o.rect.y, o.rect.z, o.rect.w};
        cover_bound_ = covers_.size() == cover_from_ ? r : cover_bound_.unite(r);
        covers_.push_back(r);
    }

    /// The backdrop under a glyph at `dst`, or unknown if any non-glyph
    /// instance drawn after the backdrop's fill overlaps it (a sibling card,
    /// an overlay in a z-stack). Glyph-on-glyph overlap is ignored: text
    /// never sits on other text's ink.
    [[nodiscard]] Vec4 backdrop_for(const Rect& dst) const noexcept {
        if (text_backdrop_.w < 0.5f) return Vec4{};
        if (covers_.size() == cover_from_ || !cover_bound_.intersects(dst)) return text_backdrop_;   // the common case: O(1)
        for (std::size_t k = cover_from_; k < covers_.size(); ++k) {
            if (!covers_[k].intersects(dst)) continue;
            if (!cover_refs_.empty()) {
                const auto it = std::lower_bound(cover_refs_.begin(), cover_refs_.end(), k,
                                                 [](const CoverRef& r, std::size_t at) { return r.at < at; });
                if (it != cover_refs_.end() && it->at == k) {   // the bound of many: any of them?
                    bool hit = false;
                    for (Rect r : it->rec->covers) {
                        r.origin.x += it->d.x; r.origin.y += it->d.y;
                        if (r.intersects(dst)) { hit = true; break; }
                    }
                    if (!hit) continue;
                }
            }
            return Vec4{};
        }
        return text_backdrop_;
    }
};

}  // namespace mayag
