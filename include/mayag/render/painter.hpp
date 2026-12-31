#pragma once
// mayag::render::paint — scene tree to draw list
//
// The traversal that turns a laid-out `Node` tree into GPU instances. Painting
// order per node is fixed and matches every design tool:
//
//     shadows (outer) -> fill -> children -> inner shadows -> border -> text
//
// Borders paint AFTER children so a clipped child never covers its parent's
// border; inner shadows paint after children for the same reason.

#include "../core/diag.hpp"
#include "../layout/text_metrics.hpp"
#include "../scene/cascade.hpp"
#include "../scene/node.hpp"
#include "draw_list.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace mayag::render {

/// How glyphs get to the screen. The painter never knows about fonts; it asks
/// this for quads. A null renderer draws nothing, which is exactly right for
/// layout-only tests.
class GlyphRenderer {
  public:
    virtual ~GlyphRenderer() = default;
    virtual void draw_text(DrawList& dl, std::string_view s, const Rect& box,
                           const TextStyle& st) const = 0;
};

struct PaintOptions {
    float                dpi_scale = 1.0f;
    const GlyphRenderer* glyphs    = nullptr;
    /// Replays memo() subtrees that come back unchanged (see PaintCache).
    class PaintCache*    cache     = nullptr;
    const layout::TextMeasurer* measurer = nullptr;
    bool                 debug_bounds = false;   ///< overlay every node's rect
    /// The opaque colour the frame is cleared to, which text drawn on no fill
    /// of its own sits on (alpha 0 = unknown). See DrawList::set_text_backdrop.
    Color<Srgb>          clear_color{0.0f, 0.0f, 0.0f, 0.0f};
    /// While a PaintCache records a subtree: the clip it is painted under,
    /// and set true when that clip cost the recording anything.
    const Rect*          outer_clip = nullptr;
    bool*                cut        = nullptr;
    /// The node that is painted as it stands: its transform comes after (Style::moves).
    const Node*          at_rest    = nullptr;
};

namespace detail {

/// Multiply an alpha through a subtree without a second pass: opacity
/// accumulates down the traversal.
inline Color<Srgb> apply_opacity(Color<Srgb> c, float a) noexcept {
    return c.fade(a);
}

/// The painter's coordinate frame: physical pixels, with every ancestor's
/// `transform` folded in. Kept AXIS-ALIGNED (scale + translate): that is the
/// part of an affine the SDF instance format can express exactly, and it
/// covers the transforms UI state wants (press-to-shrink, slide-in, hover
/// lift). A rotation or skew contributes its scale magnitude and translation
/// and is otherwise not drawn rotated -- documented, not silent.
struct Frame2 {
    float sx = 1.0f, sy = 1.0f, tx = 0.0f, ty = 0.0f;

    [[nodiscard]] bool identity() const noexcept {
        return sx == 1.0f && sy == 1.0f && tx == 0.0f && ty == 0.0f;
    }
    [[nodiscard]] Rect map(const Rect& r) const noexcept {
        if (identity()) return r;
        return Rect{Vec2{r.origin.x * sx + tx, r.origin.y * sy + ty}, Vec2{r.size.x * sx, r.size.y * sy}};
    }
    [[nodiscard]] float len() const noexcept { return num::min(num::abs(sx), num::abs(sy)); }
    /// Radii are LOGICAL lengths, like every other length in a Style, so
    /// they scale with DPI and with the node's transform. (They used to
    /// skip DPI: on a 2x display every literal radius drew at half size and
    /// `radius(h / 2)` gave a rounded square instead of a circle.)
    [[nodiscard]] Corners radii(Corners c, float dpi) const noexcept {
        const float k = dpi * len();
        if (k == 1.0f) return c;
        return Corners{c.tl * k, c.tr * k, c.br * k, c.bl * k};
    }
    /// Compose a node's transform about its (physical, already mapped)
    /// centre: this * T(c) * M * T(-c).
    [[nodiscard]] Frame2 then(const Affine& m, Vec2 pivot, float dpi) const noexcept {
        const float msx = num::sqrt(m.a * m.a + m.b * m.b);
        const float msy = num::sqrt(m.c * m.c + m.d * m.d);
        // Pivot and translation in this frame's (physical) units.
        const float px = pivot.x, py = pivot.y;
        const float ltx = m.tx * dpi, lty = m.ty * dpi;
        // Local map: p -> pivot + S(p - pivot) + t
        Frame2 local{msx, msy, px - msx * px + ltx, py - msy * py + lty};
        return Frame2{sx * local.sx, sy * local.sy, sx * local.tx + tx, sy * local.ty + ty};
    }
};

inline void paint_node(const Node& node, DrawList& dl, const PaintOptions& opts,
                       float inherited_opacity, Frame2 xf);

}  // namespace detail

/// What a canvas callback can ask of the painter (DrawList::canvas_context()
/// during the call): enough to draw text exactly as a text node in its place
/// would -- the same glyph renderer, opacity, transform and inherited text
/// style. A widget with thousands of styled runs (a terminal's dense row)
/// draws them from one canvas instead of a node each.
struct CanvasContext {
    const GlyphRenderer* glyphs  = nullptr;
    float                opacity = 1.0f;   ///< inherited, times the canvas's own
    float                dpi     = 1.0f;
    detail::Frame2       xf{};             ///< the canvas's accumulated transform
    const TextStyle*     text    = nullptr;   ///< the canvas node's cascaded text style
    Rect                 frame{};          ///< the canvas's own frame, logical px (as laid out)
};

[[nodiscard]] inline const CanvasContext* canvas_context(const DrawList& dl) noexcept {
    return static_cast<const CanvasContext*>(dl.canvas_context());
}

/// From a canvas: draw `s` as a text node with style `own` (its explicit
/// fields, as the DSL sets them) and frame `box` would be drawn. `box` is in
/// logical px from the canvas's own top-left. The rest of the style is
/// inherited from the canvas's, then sized, gridded and faded as paint_node
/// does. Draws nothing outside a canvas callback.
inline void canvas_text(DrawList& dl, std::string_view s, const Rect& box, TextStyle own) {
    const CanvasContext* cx = canvas_context(dl);
    if (cx == nullptr || cx->glyphs == nullptr || s.empty()) return;
    if (cx->text != nullptr) cascade_detail::inherit_text(own, *cx->text);
    TextStyle ts = own;
    ts.variations.auto_optical_size(own.size);   // logical, before DPI scaling
    ts.size = own.size * cx->dpi * cx->xf.sy;
    ts.cell_px = own.cell_px * cx->dpi * cx->xf.sx;
    ts.letter_spacing = own.letter_spacing * cx->dpi * cx->xf.sx;
    ts.color = detail::apply_opacity(own.color, cx->opacity);
    const Rect at{Vec2{cx->frame.origin.x + box.origin.x, cx->frame.origin.y + box.origin.y}, box.size};
    cx->glyphs->draw_text(dl, s, cx->xf.map(at.scale(cx->dpi)), ts);
}

/// Reuse what a memo() subtree painted last frame.
///
/// A memo hit hands the painter the same laid-out subtree as last frame. Its
/// instances are then the same too -- PROVIDED everything they are computed
/// from outside the subtree is the same: where it is (its frame and the
/// accumulated transform), its opacity, the clip it is painted under, the
/// text backdrop baked into its glyphs, the DPI scale and the glyph atlas's
/// layout (glyph quads carry atlas uvs). That is the key; a hit replays the
/// recorded instances instead of walking the subtree and placing every glyph
/// again. A typed character repaints one terminal row, not all of them.
class PaintCache {
  public:
    /// Set once per frame by the host: the atlas layout the glyphs come from.
    void begin_frame(std::uint64_t frame, std::uint64_t atlas_epoch) noexcept {
        frame_ = frame;
        if (atlas_epoch != atlas_epoch_) { entries_.clear(); atlas_epoch_ = atlas_epoch; }
    }
    void end_frame() {
        std::erase_if(entries_, [this](const auto& kv) { return kv.second.frame + 2 < frame_; });
    }
    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
    [[nodiscard]] std::uint64_t epoch() const noexcept { return atlas_epoch_; }
    struct Stats { std::uint64_t hits = 0, misses = 0, wrong = 0; } stats;
    /// Check every replay against the subtree painted anew where it is
    /// replayed (MAYAG_VERIFY_PAINT=1): a recording that is not what the
    /// subtree paints now is told (diag) and counted in stats.wrong. What
    /// is drawn is the replay either way.
    void set_verify(bool on) noexcept { verify_ = on; }

    /// Paint `n` (a reused memo root) into `dl`, replaying or recording.
    ///
    /// The key is what the instances depend on EXCEPT where the subtree is
    /// and the clip around it: its size, opacity, scale, text backdrop and
    /// the sub-pixel phase of its origin (glyphs snap to device pixels).
    /// Position: a whole-pixel move replays translated. The clip: instances
    /// drawn under the clip that was current at the subtree's root (rather
    /// than one of its own) take the CURRENT clip on replay -- valid while
    /// the recorded content still lies wholly inside it, checked per hit. So
    /// a terminal row beside a pane being dragged, under a terminal clip that
    /// changes every frame, still replays.
    ///
    /// `reused`: the subtree came back from last frame as it was, and what
    /// was recorded of it then is what it paints now. One that was built
    /// or resolved anew this frame (its key may be one that was painted
    /// before, under another hover) is painted and recorded, never
    /// replayed -- recorded now, not when it first comes back: a row of
    /// output was painted the frame it appeared and again the frame
    /// after, to be recorded, and sent to the GPU both times. (And a frame
    /// drew it as loose instances, the next as its groups: where a frame
    /// planner runs out of text layers those are not the same pixels, and
    /// nothing said the second frame changed any -- see FramePlan::fell_back.)
    void paint(const Node& n, DrawList& dl, const PaintOptions& opts, float opacity, detail::Frame2 xf, bool reused = true) {
        const Rect at = xf.map(n.frame().scale(opts.dpi_scale));
        const Vec2 o = at.origin;
        const Vec2 whole{std::floor(o.x), std::floor(o.y)};
        std::uint64_t k = n.memo_key();
        const auto mix = [&](float f) { std::uint32_t u; std::memcpy(&u, &f, 4); k = (k ^ u) * 0x100000001B3ull + 0x9E3779B97F4A7C15ull; };
        mix(at.size.x); mix(at.size.y); mix(o.x - whole.x); mix(o.y - whole.y);
        mix(opacity); mix(xf.sx); mix(xf.sy); mix(opts.dpi_scale);
        const auto bd = dl.text_backdrop().colour;
        mix(bd.x); mix(bd.y); mix(bd.z); mix(bd.w);
        const Rect cur = dl.clip();
        const bool bounded = cur.size.x < 1e8f && cur.size.y < 1e8f;
        if (auto it = reused ? entries_.find(k) : entries_.end(); it != entries_.end()) {
            Entry& e = it->second;
            const Vec2 d{whole.x - e.origin.x, whole.y - e.origin.y};
            const Rect moved{Vec2{e.bounds.origin.x + d.x, e.bounds.origin.y + d.y}, e.bounds.size};
            // Painted partly (or wholly) outside its clip, a recording lacks
            // what was culled: a row that has scrolled into view since must
            // not replay the nothing it painted below the edge. (Unless the
            // clip went with it, a card's own on a page: that cuts the same,
            // and a line wider than its card is no reason to paint it again.)
            const auto near = [](float a, float b) { return num::abs(a - b) < 0.01f; };
            const bool with_it = near(cur.origin.x, e.clip.origin.x + d.x) && near(cur.origin.y, e.clip.origin.y + d.y) &&
                                 near(cur.size.x, e.clip.size.x) && near(cur.size.y, e.clip.size.y);
            const bool usable = with_it || (!e.cut && (!bounded || e.bounds.size.x <= 0.0f || cur.intersect(moved) == moved));
            if (usable) {
                e.frame = frame_;
                if (verify_) verify(n, dl, opts, opacity, xf, *e.rec, d);
                dl.replay(e.rec, d);
                ++stats.hits;
                return;
            }
        }
        ++stats.misses;
        const std::size_t first = dl.size();
        const DrawList::Mark before = dl.mark();
        PaintOptions inner = opts;
        inner.cache = nullptr;   // nested memo roots are part of this recording
        bool cut = false;
        inner.outer_clip = &cur;
        inner.cut = &cut;
        detail::paint_node(n, dl, inner, opacity, xf);
        Entry& e = entries_[k];
        e.frame = frame_;
        e.origin = whole;
        e.cut = cut;
        e.clip = cur;
        // (a list that drew the last one may still hold it: Span::away)
        if (e.rec == nullptr || e.rec.use_count() > 1) e.rec = std::make_shared<DrawList::Recording>();
        dl.record_since(first, cur, *e.rec, ++last_id_);
        // drawn from the recording from now on, or (in a list that keeps
        // none away) next frame's replay of it is these bytes
        if (!dl.put_away(before, e.rec)) dl.mark_recorded(first, *e.rec);
        e.bounds = Rect{};
        bool any = false;
        for (const Instance& i : e.rec->instances) {
            const Rect ir{Vec2{i.rect.x, i.rect.y}, Vec2{i.rect.z, i.rect.w}};
            e.bounds = any ? e.bounds.unite(ir) : ir;
            any = true;
        }
    }

  private:
    void verify(const Node& n, DrawList& dl, const PaintOptions& opts, float opacity, detail::Frame2 xf,
                const DrawList::Recording& rec, Vec2 d) {
        const DrawList::Mark m = dl.mark();
        const std::size_t first = dl.size();
        PaintOptions inner = opts;
        inner.cache = nullptr;
        detail::paint_node(n, dl, inner, opacity, xf);
        const std::size_t now = dl.size() - first;
        const auto f4 = [](const Vec4& v) { return std::array<double, 4>{v.x, v.y, v.z, v.w}; };
        if (now != rec.instances.size()) {
            ++stats.wrong;
            ::mayag::diag::say("paint: a recording of %zu instances replayed for a subtree that paints %zu\n", rec.instances.size(), now);
        } else {
            for (std::size_t k = 0; k < now; ++k) {
                Instance was = rec.instances[k];
                DrawList::translate(was, d);
                const Instance& is = dl.instances()[first + k];
                // (a height worked out from two edges a thousand pixels down the
                // window is not, to the last bit, the one worked out at the top)
                const auto near = [](Vec4& a, const Vec4& b) {
                    const float e = 1.0f / 128.0f;
                    if (std::abs(a.x - b.x) <= e && std::abs(a.y - b.y) <= e && std::abs(a.z - b.z) <= e && std::abs(a.w - b.w) <= e) a = b;
                };
                near(was.rect, is.rect); near(was.axis, is.axis); near(was.radii, is.radii); near(was.params, is.params);
                if (std::memcmp(&was, &is, sizeof(Instance)) == 0) continue;
                ++stats.wrong;
                const auto wr = f4(was.rect), ir = f4(is.rect), wc = f4(was.color), ic = f4(is.color), w2 = f4(was.color2), i2 = f4(is.color2);
                ::mayag::diag::say("paint: instance %zu of %zu replayed is not what is painted now (moved by %g, %g): kind %u/%u  rect %g %g %g %g / %g %g %g %g  "
                                   "colour %g %g %g %g / %g %g %g %g  colour2 %g %g %g %g / %g %g %g %g  flags %x/%x\n",
                                   k, now, static_cast<double>(d.x), static_cast<double>(d.y), was.kind, is.kind,
                                   wr[0], wr[1], wr[2], wr[3], ir[0], ir[1], ir[2], ir[3], wc[0], wc[1], wc[2], wc[3], ic[0], ic[1], ic[2], ic[3],
                                   w2[0], w2[1], w2[2], w2[3], i2[0], i2[1], i2[2], i2[3], was.flags, is.flags);
                break;
            }
        }
        dl.rewind(m);
    }
    bool verify_ = false;
    struct Entry { std::shared_ptr<DrawList::Recording> rec; Vec2 origin{}; Rect bounds{}; Rect clip{}; bool cut = false; std::uint64_t frame = 0; };
    std::unordered_map<std::uint64_t, Entry> entries_;
    std::uint64_t frame_ = 0, atlas_epoch_ = ~0ull;
    /// The names of what this cache recorded (DrawList::Recording::id): each
    /// its own, and no other cache's -- they start from when it was made.
    std::uint64_t last_id_ = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) << 20;
};


namespace detail {

inline void paint_node(const Node& node, DrawList& dl, const PaintOptions& opts,
                       float inherited_opacity, Frame2 xf) {
    // A memo subtree reused from last frame paints what it painted then;
    // one that is new is recorded as it is painted.
    if (opts.cache != nullptr && node.memo_key() != 0) {
        opts.cache->paint(node, dl, opts, inherited_opacity, xf, node.memo_reused());
        return;
    }
    const Style& st = node.style();
    const float alpha = inherited_opacity * st.opacity;
    if (alpha <= 0.001f) return;

    const Rect unmapped = node.frame().scale(opts.dpi_scale);
    if (!(st.transform == Affine::identity()) && opts.at_rest != &node) {
        const Frame2 to = xf.then(st.transform, unmapped.center(), opts.dpi_scale);
        if (st.moves && xf.sx > 0.0f && xf.sy > 0.0f && opts.cut == nullptr) {
            const float s = to.sx / xf.sx;
            if (std::abs(s - 1.0f) > 1e-4f && s > 0.0f) {
                PaintOptions o = opts;
                o.at_rest = &node;
                o.cache = nullptr;   // (a recording is of what is on the glass)
                const auto m = dl.begin_moved(s, {to.tx - s * xf.tx, to.ty - s * xf.ty});
                paint_node(node, dl, o, inherited_opacity, xf);
                dl.end_moved(m);
                return;
            }
        }
        xf = to;
        // on whole pixels, so that all that is in it can be what was painted before
        if (st.moves) { xf.tx = std::round(xf.tx); xf.ty = std::round(xf.ty); }
    }
    const Rect    frame = xf.map(unmapped);
    const Corners radii = xf.radii(st.corners, opts.dpi_scale).clamp_to(frame.size);
    const float   k = opts.dpi_scale * xf.len();   // logical px -> painted px

    // Cull against the clip (a scroll viewport, usually). The node's own
    // marks reach at most its frame plus shadow reach; children can sit
    // outside it, so they're still visited unless this node clips them.
    const Rect& clip = dl.clip();
    const bool clip_bounded = clip.size.x < 1e8f && clip.size.y < 1e8f;
    bool own_visible = true;   // only the leaf early-out above uses it
    if (clip_bounded) {
        float reach = 0.0f;
        for (std::uint8_t i = 0; i < st.shadow_count; ++i) {
            const Shadow& sh = st.shadows[i];
            if (!sh.inset)
                reach = num::max(reach, (num::abs(sh.offset.x) + num::abs(sh.offset.y) + sh.spread + sh.blur * 3.0f) * k + 2.0f);
        }
        own_visible = !frame.expand(reach + 1.0f).intersect(clip).empty();
        // Off-screen and nothing below that could be elsewhere: done. (A
        // clipping node hides its subtree; a leaf has none.) Text, the bulk
        // of any list, is always a leaf.
        if (!own_visible && (st.clip || node.children().empty())) {
            // (inside the outer clip, it was one of the subtree's own that
            // hid it, and that moves with it)
            if (opts.cut != nullptr && opts.outer_clip->intersect(frame) != frame) *opts.cut = true;
            return;
        }
    }

    // ── outer shadows ───────────────────────────────────────────────────
    for (std::uint8_t i = 0; i < st.shadow_count; ++i) {
        const Shadow& sh = st.shadows[i];
        if (!sh.inset && sh.visible()) {
            Shadow scaled = sh;
            scaled.offset = sh.offset * k;
            scaled.blur   = sh.blur * k;
            scaled.spread = sh.spread * k;
            scaled.color  = apply_opacity(sh.color, alpha);
            dl.shadow(frame, scaled, radii);
        }
    }

    // ── backdrop (frosted glass) ────────────────────────────────────────
    //
    // Emitted after the outer shadows and BEFORE the fill: it blurs whatever
    // is already on the framebuffer behind this node, then the (usually
    // translucent) fill composites over the blurred result -- the vibrancy
    // look. Blur is a pixel radius, so it scales with DPI like shadow blur.
    if (st.backdrop.active()) {
        dl.backdrop(frame, st.backdrop.blur * k,
                    st.backdrop.saturation, st.backdrop.brightness, radii);
    }

    // ── fill ────────────────────────────────────────────────────────────────────────────────
    const auto outer_backdrop = dl.text_backdrop();
    if (st.fill.visible()) {
        if (st.fill.kind == FillKind::solid) {
            const Color<Srgb> c = apply_opacity(st.fill.color, alpha);
            dl.fill_rect(frame, c, radii);
            // An opaque solid fill is what this node's text (and its
            // descendants' text, until one paints its own) sits on. Rounded
            // corners only matter at the corners, where text never is.
            dl.set_text_backdrop(c);
        } else {
            Fill f = st.fill;
            for (std::uint8_t i = 0; i < f.stop_count; ++i)
                f.stops[i].color = apply_opacity(f.stops[i].color, alpha);
            dl.fill_gradient(frame, f, radii);
            dl.clear_text_backdrop();
        }
    } else if (st.backdrop.active()) {
        dl.clear_text_backdrop();
    }

    // ── children ─────────────────────────────────────────────────────────────────────
    const bool clipping = st.clip && !node.children().empty();
    if (clipping) {
        if (opts.cut != nullptr && opts.outer_clip->intersect(frame) != frame) *opts.cut = true;
        dl.push_clip(frame);
    }

    // A scroll viewport's content lands on whole device pixels. Trackpads
    // scroll by fractional pixels; painting at the fractional offset would
    // put every glyph at a new sub-pixel phase each frame, so nothing below
    // a scroll view could replay from the paint cache (and text would
    // shimmer as its antialiasing shifted). The content moves by the
    // offset rounded to the device grid; the residue (< 1 device px) is
    // carried in the offset itself, so motion stays exact over time.
    Frame2 kid_xf = xf;
    if (const ScrollState* sc = st.layout.scroll; sc != nullptr && opts.dpi_scale > 0.0f) {
        const float dx = sc->offset.x * opts.dpi_scale * xf.sx, dy = sc->offset.y * opts.dpi_scale * xf.sy;
        kid_xf.tx += dx - std::round(dx);
        kid_xf.ty += dy - std::round(dy);
    }

    for (const auto& kid : node.children()) {
        paint_node(kid, dl, opts, alpha, kid_xf);
    }

    if (clipping) dl.pop_clip();

    // ── inner shadows ───────────────────────────────────────────────────
    for (std::uint8_t i = 0; i < st.shadow_count; ++i) {
        const Shadow& sh = st.shadows[i];
        if (sh.inset && sh.visible()) {
            Shadow scaled = sh;
            scaled.offset = sh.offset * k;
            scaled.blur   = sh.blur * k;
            scaled.color  = apply_opacity(sh.color, alpha);
            dl.shadow(frame, scaled, radii);
        }
    }

    // ── border ──────────────────────────────────────────────────────────────────────
    if (st.stroke.visible()) {
        dl.stroke_rect(frame, st.stroke.width * k,
                       apply_opacity(st.stroke.color, alpha), radii, st.stroke.align);
    }

    // ── text ────────────────────────────────────────────────────────────────────────
    if (node.kind() == NodeKind::text && opts.glyphs != nullptr && !node.text().empty()) {
        TextStyle ts = st.text;
        ts.variations.auto_optical_size(st.text.size);   // logical, before DPI scaling
        ts.size  = st.text.size * opts.dpi_scale * xf.sy;
        ts.cell_px = st.text.cell_px * opts.dpi_scale * xf.sx;   // the grid is in the same pixels as the glyphs
        // ...and so is tracking: left in logical pixels it was half as strong at
        // 2x, so a tightened title drew wider than layout measured and was cut
        // short with an ellipsis ("Settin...")
        ts.letter_spacing = st.text.letter_spacing * opts.dpi_scale * xf.sx;
        ts.color = apply_opacity(st.text.color, alpha);
        opts.glyphs->draw_text(dl, node.text(), xf.map(deflate(unmapped, st.layout.padding)), ts);
    }

    // ── image ───────────────────────────────────────────────────────────────────────
    if (node.kind() == NodeKind::image && node.texture() != 0) {
        dl.textured(frame, Rect{0, 0, 1, 1}, node.texture(),
                    colors::white.fade(alpha));
    }

    // ── canvas escape hatch ─────────────────────────────────────────────
    if (node.kind() == NodeKind::canvas && node.canvas() != nullptr) {
        // No user data: the callback gets the node's own Style, so a stateless
        // function can still be parameterised (and nothing can dangle when
        // the tree is copied).
        const CanvasContext cx{opts.glyphs, alpha, opts.dpi_scale, xf, &st.text, node.frame()};
        const void* outer = dl.canvas_context();
        dl.set_canvas_context(&cx);
        node.canvas()(dl, frame, node.canvas_user() != nullptr ? node.canvas_user() : static_cast<const void*>(&st));
        dl.set_canvas_context(outer);
    }

    if (opts.debug_bounds) {
        dl.stroke_rect(frame, 1.0f, rgba<0xFF00FF60>, {}, StrokeAlign::inside);
    }
    // Siblings and the parent's later text sit on the parent's backdrop.
    dl.restore_text_backdrop(outer_backdrop);
}

}  // namespace detail

/// Paint a laid-out tree into `dl`. Does not clear the list, so multiple roots
/// (an app plus an overlay layer) can share one frame.
inline void paint(const Node& root, DrawList& dl, const PaintOptions& opts = {}) {
    // (a list that has held a frame has room for the next: counting every
    // node of the tree to reserve what is there already was a walk of it)
    if (dl.instances().capacity() == 0) dl.reserve(root.count() * 3);
    const auto before = dl.text_backdrop();
    if (opts.clear_color.a >= 0.999f && dl.size() == 0) dl.set_text_backdrop(opts.clear_color);
    detail::paint_node(root, dl, opts, 1.0f, detail::Frame2{});
    dl.restore_text_backdrop(before);
}

}  // namespace mayag::render
