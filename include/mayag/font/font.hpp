#pragma once
#include "../core/target.hpp"
#include "../core/diag.hpp"
// mayag::typo::Face / FontStack — the public font API
//
// `Face`      one font file, one style. Owns its bytes, its outline source,
//             its kerning table, and a glyph cache.
// `FontStack` an ordered chain of faces plus a shared atlas. Shapes text by
//             asking each face in turn, so a string mixing Latin, CJK, and
//             emoji renders correctly from three different files.
//
// This is also where the engine meets the rest of mayag: `FontStack` supplies
// a `layout::TextMeasurer` (so flexbox can size text), a
// `render::GlyphRenderer` (so the painter can emit glyph quads), and a
// `backend::CoverageSampler` (so the software rasteriser can read the atlas).
// Those three interfaces already existed; the font engine just implements them.

#include "apple_stems.hpp"
#include "atlas.hpp"
#include "bidi.hpp"
#include "cg_autohint.hpp"
#include "color_bitmap.hpp"
#include "colr.hpp"
#include "features.hpp"
#include "dwrite_raster.hpp"   // Windows: native glyph coverage
#include "mapped_file.hpp"
#include "opentype.hpp"
#include "ot_shapers.hpp"
#include "outline.hpp"
#include "raster.hpp"
#include "segment.hpp"
#include "shape.hpp"

#include "../layout/text_metrics.hpp"
#include "../render/painter.hpp"
#include "../backend/software.hpp"

#include "../core/sync.hpp"

#include <atomic>
#include <algorithm>
#include <chrono>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <array>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mayag::typo {

// ════════════════════════════════════════════════════════════════════════
// Metrics
// ════════════════════════════════════════════════════════════════════════

/// Vertical metrics in pixels at a given size.
struct FaceMetrics {
    float ascent      = 0.0f;   ///< above the baseline, positive
    float descent     = 0.0f;   ///< below the baseline, positive
    float line_gap    = 0.0f;
    float line_height = 0.0f;   ///< ascent + descent + gap
    float x_height    = 0.0f;
    float cap_height  = 0.0f;
    float underline_position  = 0.0f;
    float underline_thickness = 0.0f;
    /// The font's OWN decoration metrics (post, OS/2), y-up from the
    /// baseline to the stroke's TOP edge, with a fallback derived from the
    /// other metrics when the font has none. What a terminal draws its
    /// underline / strikethrough from, so they sit where the type designer
    /// put them and weigh what the stems weigh.
    float underline_top  = 0.0f, underline_size = 0.0f;
    float strike_top     = 0.0f, strike_size    = 0.0f;
};

/// Where the first baseline sits below the top of a text box `line_h` tall:
/// the font's ascent plus HALF the leading (the line height beyond
/// ascent + descent) -- CSS's half-leading model. With all the leading put
/// below instead (baseline at top + ascent) every label in a chip, tab or
/// button rode high: at the default 1.4 line height, measured 1-2 px above
/// centre in every box it was centred in.
[[nodiscard]] inline float text_first_baseline(const FaceMetrics& fm, float line_h) noexcept {
    return fm.ascent + (line_h - (fm.ascent + fm.descent)) * 0.5f;
}

// ════════════════════════════════════════════════════════════════════════
// Face
// ════════════════════════════════════════════════════════════════════════

/// One font file at one style. Immutable after construction except for its
/// glyph cache, which is guarded so a face can be shared across threads.
class Face {
  public:
    /// Load from memory. The bytes are COPIED, because a face outlives the
    /// caller's buffer more often than not and a dangling span here would be
    /// a use-after-free inside the rasteriser.
    [[nodiscard]] static std::shared_ptr<Face> from_memory(std::vector<std::uint8_t> data,
                                                           std::uint32_t face_index = 0,
                                                           ot::Error* err = nullptr) {
        auto face = std::shared_ptr<Face>(new Face);
        face->source_index_ = face_index;
        face->bytes_ = Frozen<Bytes>::make(std::move(data));
        return face->init((*face->bytes_)->span(), face_index, err) ? face : nullptr;
    }

    /// Load from a file, mapped: pages fault in only where the parser and
    /// rasteriser read, and the kernel shares them across processes.
    [[nodiscard]] static std::shared_ptr<Face> from_file(const std::string& path,
                                                         std::uint32_t face_index = 0,
                                                         ot::Error* err = nullptr) {
        auto face = std::shared_ptr<Face>(new Face);
        MappedFile mapped{path};
        if (mapped.empty()) {
            if (err != nullptr) *err = ot::Error::too_small;
            return nullptr;
        }
        face->bytes_ = Frozen<Bytes>::make(std::move(mapped));
        face->source_path_ = path;
        face->source_index_ = face_index;
        return face->init((*face->bytes_)->span(), face_index, err) ? face : nullptr;
    }

    /// `base` at another point of its design space (USER units per axis, e.g.
    /// {{tag_wght, 700}}; axes not listed keep base's value). The new face
    /// shares base's bytes and is complete when constructed: build it with
    /// `Frozen<Face>::make(base, vals)` and it is frozen from birth, so
    /// any number of threads may use it. This is how a FontStack draws one
    /// variable face at several weights at once -- an instance per position,
    /// never one face moved back and forth.
    Face(const Face& base, std::span<const std::pair<std::uint32_t, float>> vals)
        : bytes_(base.bytes_), source_path_(base.source_path_), source_index_(base.source_index_) {
        [[maybe_unused]] const bool ok = init((*bytes_)->span(), base.source_index_, nullptr);
        assert(ok && "a parsed face re-parses");
        base_id_ = base.base_id_;
        user_ = base.user_;
        if (!axes_.empty()) apply_user_coords(vals);
    }

    /// This face as the OS rasteriser sees it (os_raster, dwrite_raster.hpp:
    /// DirectWrite on Windows), for native coverage. Null when this build has
    /// none, when the face did not come from a file the OS can open, or when
    /// it is variable (instances away from the default would need the OS's
    /// axis values; such faces keep mayag's own raster). Opened once, cached
    /// like every other lazy fill: in a Cell, a pure function of the face.
    [[nodiscard]] os_raster::FaceRef os_face() const {
        if constexpr (!os_raster::available) return {};
        if (source_path_.empty() || is_variable()) return {};
        if (auto hit = caches_->os_face.read([](const std::optional<os_raster::FaceRef>& v) { return v; })) return *hit;
        os_raster::FaceRef f = os_raster::open_face(source_path_, source_index_);   // outside the lock
        return caches_->os_face.with([](std::optional<os_raster::FaceRef>& v, os_raster::FaceRef x) {
            if (!v) v = std::move(x);   // the first one in wins
            return *v;
        }, std::move(f));
    }

  private:
    bool init(std::span<const std::uint8_t> bytes, std::uint32_t face_index, ot::Error* err) {
        Face* face = this;
        auto parsed = ot::FontFile::parse(bytes, face_index, err);
        if (!parsed) return false;

        face->file_    = std::move(*parsed);
        face->glyphs_  = GlyphSource{face->file_};
        face->kerning_ = KernTable{face->file_};
        face->legacy_kern_ = KernTable::legacy(face->file_);
        face->tracking_ = TrackTable{face->file_};
        face->coretext_emoji_ = face->file_.family().find("Apple Color Emoji") != std::string::npos && face->file_.has_color();
        face->ligatures_ = LigatureTable{face->file_};
        face->layout_ = std::make_unique<ot::Layout>(face->file_);
        face->id_      = next_id();
        face->base_id_ = face->id_;

        // ── variable-font setup ──────────────────────────────────────────
        // Parse the fvar axis table and start the face at every axis's
        // default, so an untouched variable font renders exactly like its
        // default instance. set_variation() later moves along the axes.
        face->axes_ = var::parse_fvar(face->file_.table(ot::tags::fvar));
        face->build_weight_map();
        face->avar_ = face->file_.table(ot::tags::avar);
        if (!face->axes_.empty()) {
            // Empty user list => every axis normalises to its default (0.0).
            face->coords_ = var::normalize_all(face->axes_, face->avar_, {});
            face->user_.reserve(face->axes_.size());
            for (const auto& ax : face->axes_) face->user_.push_back(ax.def);
            face->hvar_ = var::parse_hvar(face->file_.table(ot::tags::hvar));
            face->glyphs_.set_coords(face->coords_);
        }

        // ── vector colour glyphs (COLR/CPAL) ─────────────────────────────
        face->colr_ = colr::parse_colr(face->file_.table(ot::tags::colr));
        face->cpal_ = colr::parse_cpal(face->file_.table(ot::tags::cpal));

        // A face is usable if it can place glyphs at all. Vector faces need a
        // working glyph source; colour/bitmap faces (emoji, icons) have none
        // and render blank-but-spaced here — but they still carry a real cmap,
        // so they belong in the fallback chain for coverage detection rather
        // than being dropped, which is exactly what turned emoji into tofu.
        if (!face->glyphs_.valid() && !face->file_.has_color()) {
            if (err != nullptr) *err = ot::Error::unsupported_format;
            return false;
        }
        return true;
    }

  public:

    // ── identity ────────────────────────────────────────────────────────

    [[nodiscard]] std::uint32_t id() const noexcept { return id_; }
    [[nodiscard]] const std::string& family() const noexcept { return file_.family(); }
    [[nodiscard]] const std::string& subfamily() const noexcept { return file_.subfamily(); }
    [[nodiscard]] std::uint16_t weight() const noexcept { return file_.weight(); }
    [[nodiscard]] std::uint16_t width() const noexcept { return file_.width(); }
    [[nodiscard]] bool is_italic() const noexcept { return file_.is_italic(); }
    [[nodiscard]] bool is_bold() const noexcept { return file_.is_bold(); }

    /// True when the face has vector outlines that this engine can rasterise.
    /// A colour/bitmap-only face (emoji) is false here: it is measurable and
    /// keeps text from collapsing, but its glyphs draw blank.
    [[nodiscard]] bool has_outlines() const noexcept { return file_.has_outlines(); }
    /// True when the face carries colour or bitmap glyphs.
    [[nodiscard]] bool is_color() const noexcept { return file_.has_color(); }
    /// Its glyphs are `sbix` pictures and nothing else: the outlines beside them only say where each stands
    /// (their box's lower left) and are not drawn, unless the table's flag 1 asks for it. Android's Noto Color
    /// Emoji is one; its space is a filled rectangle.
    [[nodiscard]] bool pictures_only() const noexcept {
        const auto t = file_.table(ot::tag("sbix"));
        return t.size() >= 8 && has_outlines() && (static_cast<unsigned>(t[3]) & 2u) == 0;
    }

    /// How CoreText sets Apple Color Emoji's sbix images, measured against
    /// CTFontGetBoundingRectsForGlyphs at every size (nothing in the font says
    /// this; HarfBuzz/FreeType would put a 1 em image on the baseline, which
    /// draws emoji high and small). Fractions of the em at LOGICAL `point_size`:
    ///   <= 16 pt  the image is 1.25 em, bottom at -0.25 em (top at 1 em)
    ///   16..24    the image shrinks linearly from 20 to 24 units at 16/24 pt
    ///   >= 24 pt  1 em, bottom at -0.125 em
    struct BitmapBox { float scale = 1.0f, bottom = 0.0f; };
    [[nodiscard]] BitmapBox bitmap_box(float point_size) const noexcept {
        if (!coretext_emoji_) return {};
        const float s = std::max(point_size, 1.0f);
        if (s <= 16.0f) return {1.25f, -0.25f};
        if (s >= 24.0f) return {1.0f, -0.125f};
        const float d = s - 16.0f;
        return {(20.0f + d * 0.5f) / s, (-4.0f + d * 0.125f) / s};
    }
    [[nodiscard]] std::uint16_t num_glyphs() const noexcept { return file_.num_glyphs(); }
    [[nodiscard]] std::uint16_t units_per_em() const noexcept { return file_.units_per_em(); }
    /// CFF faces: the Private DICT's StdHW (font units), else 0.
    [[nodiscard]] float cff_std_hw() const noexcept { return glyphs_.cff_std_hw(); }
    [[nodiscard]] const ot::FontFile& file() const noexcept { return file_; }

    /// Pixels per font unit at `size_px`.
    [[nodiscard]] float scale_for(float size_px) const noexcept {
        return size_px / static_cast<float>(file_.units_per_em());
    }

    [[nodiscard]] bool has_glyph(std::uint32_t codepoint) const noexcept {
        return file_.glyph_for(codepoint) != 0;
    }
    [[nodiscard]] std::uint16_t glyph_for(std::uint32_t codepoint) const noexcept {
        return file_.glyph_for(codepoint);
    }

    // ── metrics ─────────────────────────────────────────────────────────

    /// Vertical metrics at `size_px`. ONE rule on every platform, so a font
    /// sits on the same baseline on Linux, macOS and Windows:
    ///
    ///   OS/2.sTypo*  when the font sets USE_TYPO_METRICS (the spec's rule)
    ///   hhea         otherwise (what CoreText and every browser use)
    ///   OS/2.usWin*  only when hhea is empty
    ///
    /// Windows used to read usWin* first, as DirectWrite does. usWin* is a
    /// clipping box (it covers the tallest accent), not a line, so the same
    /// face had a different ascent / descent split -- and so a different
    /// baseline -- there than anywhere else. Placement is half-leading
    /// (text_first_baseline: the extra space split above and below), so the
    /// gap does not decide where text sits; only this split does.
    [[nodiscard]] FaceMetrics metrics(float size_px) const noexcept {
        const float s = scale_for(size_px);
        const auto& os2 = file_.os2();
        const auto& hhea = file_.hhea();

        FaceMetrics m;
        if (os2.present && os2.use_typo_metrics() && os2.typo_ascender != 0) {
            m.ascent   =  static_cast<float>(os2.typo_ascender)  * s;
            m.descent  = -static_cast<float>(os2.typo_descender) * s;
            m.line_gap =  static_cast<float>(os2.typo_line_gap)  * s;
        }
        else if (hhea.ascender != 0) {
            m.ascent   =  static_cast<float>(hhea.ascender)  * s;
            m.descent  = -static_cast<float>(hhea.descender) * s;
            m.line_gap =  static_cast<float>(hhea.line_gap)  * s;
        } else if (os2.present) {
            m.ascent  = static_cast<float>(os2.win_ascent)  * s;
            m.descent = static_cast<float>(os2.win_descent) * s;
        }

        // A font with zero metrics would collapse every line onto the same
        // baseline; fall back to a conventional 80/20 split of the em.
        if (m.ascent + m.descent <= 0.0f) {
            m.ascent  = size_px * 0.8f;
            m.descent = size_px * 0.2f;
        }

        m.line_height = m.ascent + m.descent + m.line_gap;
        // OS/2 before version 2 (DejaVu) has neither height: the letter's own
        // top, as the spec defines them. A share of the ascent was half a
        // pixel off at 18 px.
        const auto top_of = [&](char32_t c, float otherwise) {
            int xb = 0, top = 0, w = 0, h = 0;
            const std::uint16_t g = glyph_for(c);
            return g != 0 && extents(g, xb, top, w, h) && top > 0 ? static_cast<float>(top) * s : otherwise;
        };
        m.x_height    = os2.x_height   != 0 ? static_cast<float>(os2.x_height)   * s : top_of(U'x', m.ascent * 0.52f);
        m.cap_height  = os2.cap_height != 0 ? static_cast<float>(os2.cap_height) * s : top_of(U'H', m.ascent * 0.72f);
        m.underline_position  = -m.descent * 0.5f;
        m.underline_thickness = num::max(size_px * 0.06f, 1.0f);
        if (const auto& post = file_.post(); post.present) {
            m.underline_size = static_cast<float>(post.underline_thickness) * s;
            m.underline_top  = static_cast<float>(post.underline_position) * s;
        } else {
            m.underline_size = size_px * 0.06f;
            m.underline_top  = -m.descent * 0.35f;
        }
        if (os2.present && os2.y_strikeout_size > 0) {
            m.strike_size = static_cast<float>(os2.y_strikeout_size) * s;
            m.strike_top  = static_cast<float>(os2.y_strikeout_position) * s;
        } else {
            m.strike_size = m.underline_size;
            m.strike_top  = m.x_height * 0.5f + m.strike_size * 0.5f;
        }
        return m;
    }

    /// Advance width of a glyph in pixels. For a variable font this includes
    /// the HVAR advance-width delta at the current axis position, so heavy and
    /// light instances space text correctly rather than reusing the default.
    [[nodiscard]] float advance(std::uint16_t gid, float size_px) const noexcept {
        return advance_units(gid) * scale_for(size_px);
    }

    /// Advance in font units at the current instance (hmtx + HVAR). The HVAR
    /// delta walks the whole item variation store (~300 ns), and shaping asks
    /// for every glyph of every run, so variable faces cache per glyph; the
    /// cache is dropped whenever the instance moves.
    [[nodiscard]] float advance_units(std::uint16_t gid) const noexcept {
        const float base = static_cast<float>(file_.advance(gid));
        if (!hvar_.ok || gid >= file_.num_glyphs()) return base;
        const float hit = caches_->advance.read([](const std::vector<float>& c, std::uint16_t g) {
            return g < c.size() ? c[g] : std::numeric_limits<float>::quiet_NaN();
        }, gid);
        if (hit == hit) return hit;   // NaN = not yet
        const float v = base + var::hvar_advance_delta(hvar_, gid, coords_);   // pure; outside the lock
        caches_->advance.with([](std::vector<float>& c, std::uint16_t g, float x, std::size_t n) {
            if (c.empty()) c.assign(n, std::numeric_limits<float>::quiet_NaN());
            c[g] = x;
        }, gid, v, std::size_t{file_.num_glyphs()});
        return v;
    }

    /// Kerning between two glyphs in pixels, at the face's current
    /// variation instance (weight, optical size, ...).
    [[nodiscard]] float kern(std::uint16_t left, std::uint16_t right, float size_px) const noexcept {
        return kerning_.lookup(left, right, coords_) * scale_for(size_px);
    }

    [[nodiscard]] bool has_kerning() const noexcept { return !kerning_.empty(); }

    /// The OpenType layout tables (GSUB/GPOS/GDEF) of this face.
    [[nodiscard]] const ot::Layout& layout() const noexcept { return *layout_; }
    [[nodiscard]] const KernTable& legacy_kern() const noexcept { return legacy_kern_; }
    [[nodiscard]] const TrackTable& track_table() const noexcept { return tracking_; }

    /// Extra advance per glyph, in pixels at `size_px`, that the font's
    /// `trak` table asks for at `point_size` (the LOGICAL size: 13 pt type on
    /// a 2x display is spaced as 13 pt, not 26 pt). 0 for fonts without one.
    [[nodiscard]] float tracking(float point_size, float size_px) const noexcept {
        return tracking_.at(point_size) * scale_for(size_px);
    }

    /// Whether this face carries GSUB ligatures we can apply.
    [[nodiscard]] bool has_ligatures() const noexcept { return !ligatures_.empty(); }

    /// Longest ligature substitution starting at gids[i]; 0 if none. On a hit
    /// `consumed` is how many glyphs the returned ligature glyph replaces.
    [[nodiscard]] std::uint16_t ligature_at(const std::vector<std::uint16_t>& gids,
                                            std::size_t i, std::size_t& consumed) const {
        return ligatures_.match(gids, i, consumed);
    }

    // ── outlines ────────────────────────────────────────────────────────

    /// How CoreText groups this face's glyphs when it draws a run
    /// (EnumerateOverlappingGlyphs, read from CoreText): a face with a MERG
    /// table merges per that table; one without merges the WHOLE run when
    /// it "supports a connected language" (design languages in `meta`
    /// dlng, else OS/2 Unicode ranges, for Arabic, NKo, Devanagari, Bengali,
    /// Gurmukhi, Phags-pa, Syriac or Mongolian; SF and PingFang excluded by
    /// name). Merged glyphs are drawn as one bitmap run, overlapping
    /// coverage combined with max() instead of composited one over another,
    /// which is what keeps cursive joins from darkening.
    enum class MergeMode : std::uint8_t { none, all, table };
    [[nodiscard]] MergeMode merge_mode() const {
        if (auto m = caches_->merge_mode.read([](const std::optional<MergeMode>& v) { return v; })) return *m;
        const MergeMode m = compute_merge_mode();   // pure: a racing thread computes the same
        caches_->merge_mode.with([](std::optional<MergeMode>& v, MergeMode x) { v = x; }, m);
        return m;
    }
    /// MERG: whether the pair (prev, next) in LOGICAL order must be merged.
    [[nodiscard]] bool merg_pair(std::uint16_t prev, std::uint16_t next, bool rtl) const {
        const auto t = file_.table(ot::tag("MERG"));
        if (t.size() < 10) return false;
        const auto u16 = [&](std::size_t o) { return o + 2 <= t.size() ? static_cast<std::uint16_t>(t[o] << 8 | t[o + 1]) : std::uint16_t{0}; };
        const std::uint16_t ncls = u16(2), data = u16(4), ncd = u16(6), cdo = u16(8);
        const auto cls = [&](std::uint16_t g) -> std::uint16_t {
            for (std::uint16_t i = 0; i < ncd; ++i) {
                const std::size_t o = static_cast<std::size_t>(u16(static_cast<std::size_t>(cdo) + 2u * i));
                if (o == 0) continue;
                const std::uint16_t fmt = u16(o);
                if (fmt == 1) {
                    const std::uint16_t start = u16(o + 2), cnt = u16(o + 4);
                    if (g >= start && g < start + cnt) return u16(o + 6 + 2u * (g - start));
                } else if (fmt == 2) {
                    const std::uint16_t n = u16(o + 2);
                    for (std::uint16_t r = 0; r < n; ++r) {
                        const std::size_t ro = o + 4 + 6u * r;
                        if (g >= u16(ro) && g <= u16(ro + 2)) return u16(ro + 4);
                    }
                }
            }
            return 0;
        };
        const std::uint16_t a = cls(prev), b = cls(next);
        if (a >= ncls || b >= ncls) return false;
        const std::size_t e = static_cast<std::size_t>(data) + static_cast<std::size_t>(a) * ncls + b;
        if (e >= t.size()) return false;
        const std::uint8_t flags = t[e];
        return (flags & (rtl ? 0x10 : 0x01)) != 0;
    }

    /// The metrics CoreGraphics' autohinter reads (font units): the top of
    /// 'o' (x-height with overshoot) and of 'X' (cap height) at the CURRENT
    /// variation instance, rounded OUTWARD (ceil) to whole units as
    /// CGFontGetGlyphBBoxes reports them (PingFang's 'X' tops out at 714.01
    /// and CoreGraphics hints with 715), and the font bbox top (head.yMax). nullopt when the
    /// face lacks either glyph (CoreGraphics then does not hint).
    struct CgHintMetrics { float xh = 0, cap = 0, asc = 0; };
    [[nodiscard]] std::optional<CgHintMetrics> cg_hint_metrics() const {
        if (auto c = caches_->cg_metrics.read([](const std::optional<std::optional<CgHintMetrics>>& v) { return v; })) return *c;
        std::optional<CgHintMetrics> m;
        const std::uint16_t go = glyph_for('o'), gx = glyph_for('X');
        if (go != 0 && gx != 0) {
            const auto top = [&](std::uint16_t g) {
                const Outline o = outline(g);
                float t = -1e30f;
                for (const auto& c : o.contours) {
                    t = std::max(t, c.start.y);
                    for (const auto& s : c.segments) t = std::max(t, s.to.y);
                }
                return std::ceil(t - 1e-4f);
            };
            m = CgHintMetrics{top(go), top(gx), static_cast<float>(file_.head().y_max)};
        }
        caches_->cg_metrics.with([](std::optional<std::optional<CgHintMetrics>>& v, std::optional<CgHintMetrics> x) { v = x; }, m);
        return m;
    }
    [[nodiscard]] Outline outline(std::uint16_t gid) const {
        if (auto hit = caches_->outline.read([](const auto& c, std::uint16_t g) -> std::optional<Outline> {
                if (auto it = c.find(g); it != c.end()) return it->second;
                return std::nullopt;
            }, gid))
            return std::move(*hit);
        Outline o = glyphs_.load(gid);   // outside the lock: loading can be slow, and is pure
        // Bound the cache: a CJK face has 20k glyphs and caching every
        // outline forever would dwarf the atlas it feeds.
        caches_->outline.with([](auto& c, std::uint16_t g, Outline x) { if (c.size() < 2048) c.emplace(g, std::move(x)); }, gid, o);
        return o;
    }

    // VARIATION_API_ANCHOR

    /// The wght axis value CoreText draws `css_weight` at. CoreText resolves a
    /// weight to the face's NAMED instance of that weight class, so a
    /// fallback face whose "Regular" sits at wght 542 (CJK Symbols Fallback)
    /// or 400 (PingFang UI) is drawn there, not at axis value 400. Between
    /// named weights the axis value is interpolated; faces without named
    /// weights use the CSS value directly.
    [[nodiscard]] float wght_for(float css_weight) const {
        if (weight_map_.empty()) return css_weight;
        const auto& m = weight_map_;
        if (css_weight <= m.front().first) return m.front().second;
        if (css_weight >= m.back().first) return m.back().second;
        for (std::size_t i = 1; i < m.size(); ++i)
            if (css_weight <= m[i].first) {
                const float t = (css_weight - m[i - 1].first) / (m[i].first - m[i - 1].first);
                return m[i - 1].second + t * (m[i].second - m[i - 1].second);
            }
        return css_weight;
    }

    /// The other axes a named weight instance moves besides wght, at
    /// `css_weight`: SF Italic's Bold Italic sits at YAXS 430, its Medium
    /// Italic at 436, and CoreText draws them there. Interpolated between
    /// named weights like wght_for. Calls emit(tag, value) per axis.
    template <typename F>
    void weight_axes_for(float css_weight, F&& emit) const {
        if (weight_axis_tags_.empty() || weight_map_.empty()) return;
        const auto& m = weight_map_;
        std::size_t lo = 0, hi = 0;
        float t = 0.0f;
        if (css_weight <= m.front().first) lo = hi = 0;
        else if (css_weight >= m.back().first) lo = hi = m.size() - 1;
        else
            for (std::size_t i = 1; i < m.size(); ++i)
                if (css_weight <= m[i].first) {
                    lo = i - 1; hi = i;
                    t = (css_weight - m[lo].first) / (m[hi].first - m[lo].first);
                    break;
                }
        const std::size_t k = weight_axis_tags_.size();
        for (std::size_t a = 0; a < k; ++a) {
            const float v0 = weight_axis_vals_[lo * k + a], v1 = weight_axis_vals_[hi * k + a];
            emit(weight_axis_tags_[a], v0 + t * (v1 - v0));
        }
    }

    /// Ink extents in font units, y-up: {x_bearing, y_bearing (top), width,
    /// height (negative)}, exactly as hb_font_get_glyph_extents reports them
    /// for hb-ot-font: a static TrueType glyph's STORED glyf bounding box
    /// (x from hmtx's lsb), otherwise the outline's bounds. False if blank.
    [[nodiscard]] bool extents(std::uint16_t gid, int& x_bearing, int& y_bearing, int& width, int& height) const {
        std::int16_t box[4];
        const bool default_instance = std::all_of(coords_.begin(), coords_.end(), [](float c) { return c == 0.0f; });
        if (default_instance && glyphs_.header_box(gid, box)) {
            x_bearing = file_.lsb(gid);
            y_bearing = std::max(box[1], box[3]);
            width = std::max(box[0], box[2]) - std::min(box[0], box[2]);
            height = std::min(box[1], box[3]) - std::max(box[1], box[3]);
            return true;
        }
        const Outline o = outline(gid);
        if (o.empty()) { x_bearing = y_bearing = width = height = 0; return false; }
        const Rect r = o.control_bounds();
        x_bearing = static_cast<int>(std::lround(r.origin.x));
        width = static_cast<int>(std::lround(r.origin.x + r.size.x)) - x_bearing;
        y_bearing = static_cast<int>(std::lround(r.origin.y + r.size.y));
        height = static_cast<int>(std::lround(r.origin.y)) - y_bearing;
        return true;
    }

    // == vector colour glyphs (COLR) ==
    /// True when `gid` has a COLR (layered/vector) colour representation.
    [[nodiscard]] bool has_colr(std::uint16_t gid) const noexcept {
        return colr::has_color_glyph(colr_, gid);
    }

    /// Render a COLR colour glyph to a straight-RGBA bitmap at `size_px`. The
    /// `text_color` fills palette index 0xFFFF ("use foreground"). Returns an
    /// invalid ColorBitmap if `gid` has no usable COLR glyph.
    [[nodiscard]] ColorBitmap render_colr(std::uint16_t gid, float size_px,
                                          colr::Rgba text_color) const {
        colr::RenderContext ctx;
        ctx.palette = cpal_.ok() ? &cpal_ : nullptr;
        ctx.text_color = text_color;
        ctx.upem = units_per_em();
        ctx.outline_of = [this](std::uint16_t g) { return glyphs_.load(g); };
        return colr::render_glyph(colr_, gid, size_px, ctx);
    }

    /// True when this face carries fvar axes we can drive.
    [[nodiscard]] bool is_variable() const noexcept { return !axes_.empty(); }

    /// The design axes (tag + min/def/max in user units); empty if static.
    [[nodiscard]] const std::vector<var::Axis>& axes() const noexcept { return axes_; }
    /// The current normalised variation coordinates (empty for static faces).
    [[nodiscard]] const var::Coords& coords() const noexcept { return coords_; }

    /// Opened from the same file, with the same bytes in it: a family loaded
    /// twice is two Face objects of one font (FontStack::face_index).
    [[nodiscard]] bool same_source(const Face& o) const noexcept {
        if (this == &o) return true;
        if (source_path_.empty() || source_index_ != o.source_index_ || source_path_ != o.source_path_ || !bytes_ || !o.bytes_) return false;
        const auto a = (*bytes_)->span();
        const auto b = (*o.bytes_)->span();
        return a.size() == b.size() && (a.data() == b.data() || std::memcmp(a.data(), b.data(), a.size()) == 0);
    }

    /// True when this face can express italic through its OWN design space (a
    /// slnt or ital axis). If false, `italic` must be synthesised by shearing.
    [[nodiscard]] bool has_slant_axis() const noexcept {
        for (const auto& a : axes_)
            if (a.tag == var::tag_slnt || a.tag == var::tag_ital) return true;
        return false;
    }

    /// True when the face can actually reach USER weight `w` on its own wght
    /// axis. A static font (no wght axis) never can; a variable font can only
    /// up to its axis max. When false, heavier text must be synthesised by
    /// emboldening the coverage.
    [[nodiscard]] bool can_reach_weight(float w) const noexcept {
        for (const auto& a : axes_)
            if (a.tag == var::tag_wght) return w <= a.max + 1.0f;
        // A static face reaches its own weight (Menlo Bold IS weight 700):
        // emboldening a real Bold again is what produced smeared headings.
        return w <= static_cast<float>(weight()) + 150.0f;
    }

    /// Current value of one axis in USER units, or NaN if the tag is unknown.
    [[nodiscard]] float variation(std::uint32_t tag) const noexcept {
        for (std::size_t i = 0; i < axes_.size(); ++i)
            if (axes_[i].tag == tag)
                return i < user_.size() ? user_[i] : axes_[i].def;
        return std::numeric_limits<float>::quiet_NaN();
    }

    // ── moving a face you own ───────────────────────────────────────────
    // Non-const, so only a face's single owner calls these -- before it is
    // shared. Inside a FontStack faces are shared, and a run at another
    // position gets an INSTANCE (FontStack::instance_for), never a move.

    /// Move several axes at once (USER units, e.g. {{tag_wght, 700}}). Axes
    /// not listed keep their current value; unknown tags are ignored.
    void set_variations(std::span<const std::pair<std::uint32_t, float>> vals) {
        if (axes_.empty()) return;
        apply_user_coords(vals);
    }

    /// Move one axis to `value` (USER units), leaving the others put.
    void set_variation(std::uint32_t tag, float value) {
        const std::pair<std::uint32_t, float> one{tag, value};
        set_variations({&one, 1});
    }

    /// Snap back to the default instance (every axis at its fvar default).
    void reset_variations() {
        std::vector<std::pair<std::uint32_t, float>> defs;
        defs.reserve(axes_.size());
        for (const auto& a : axes_) defs.emplace_back(a.tag, a.def);
        set_variations(defs);
    }


  private:
    Face() = default;

    // CSS weight of a named instance's subfamily ("Regular", "Bold", ...);
    // 0 for anything else ("Condensed Bold", "Regular G1").
    static float css_weight_of(std::string_view s) noexcept {
        // An italic face names its weights "Bold Italic", "Italic" (Regular).
        for (const std::string_view suffix : {std::string_view{" Italic"}, std::string_view{" Oblique"}})
            if (s.size() > suffix.size() && s.substr(s.size() - suffix.size()) == suffix) s.remove_suffix(suffix.size());
        if (s == "Italic" || s == "Oblique" || s == "Regular Italic") return 400;
        static constexpr std::pair<std::string_view, int> names[] = {
            {"Thin", 100}, {"Ultralight", 200}, {"ExtraLight", 200}, {"Extra Light", 200},
            {"Light", 300}, {"Regular", 400}, {"Medium", 500}, {"Semibold", 600},
            {"SemiBold", 600}, {"Semi Bold", 600}, {"Bold", 700}, {"ExtraBold", 800},
            {"Extra Bold", 800}, {"Heavy", 800}, {"Black", 900}};
        for (const auto& [n, w] : names) if (s == n) return static_cast<float>(w);
        return 0.0f;
    }

    // Map CSS weight -> wght from the face's named weight instances (other
    // axes at their defaults), the way CoreText resolves a weight: a bold
    // request lands on each face's own "Bold" instance. That matters for
    // fallback: SF Arabic's Bold sits at wght 711.1 and its Semibold at
    // 622.2, SF's Semibold at 590, so bold Arabic beside bold SF used to set
    // 0.3% narrow (and visibly lighter). Kept empty when every named
    // instance already sits at its CSS value, so the requested value is used
    // verbatim.
    void build_weight_map() {
        weight_map_.clear();
        weight_axis_tags_.clear();
        weight_axis_vals_.clear();
        std::size_t wi = axes_.size();
        for (std::size_t a = 0; a < axes_.size(); ++a) if (axes_[a].tag == var::tag_wght) wi = a;
        if (wi == axes_.size()) return;
        // Axes a weight instance must leave at their default: the ones that
        // mean something else (a Condensed Bold is not a Bold). Any other
        // axis it moves (SF Italic's YAXS) is part of that weight.
        const auto fixed = [](std::uint32_t tag) {
            return tag == var::tag_opsz || tag == var::tag_wdth || tag == var::tag_slnt || tag == var::tag_ital;
        };
        struct Inst { float css; std::vector<float> coords; };
        std::vector<Inst> m;
        for (const auto& in : var::parse_fvar_instances(file_.table(ot::tags::fvar))) {
            if (in.coords.size() != axes_.size()) continue;
            bool others_default = true;
            for (std::size_t a = 0; a < axes_.size(); ++a)
                if (a != wi && fixed(axes_[a].tag) && std::abs(in.coords[a] - axes_[a].def) > 1e-3f) others_default = false;
            if (!others_default) continue;
            const float css = css_weight_of(file_.name(in.name_id));
            if (css <= 0.0f) continue;
            if (std::none_of(m.begin(), m.end(), [&](const Inst& p) { return p.css == css; }))
                m.push_back(Inst{css, in.coords});
        }
        // Apple names its lightest weight Ultralight and the next Thin
        // (NSFontWeightUltraLight < NSFontWeightThin), the reverse of CSS's
        // Thin 100 / Extra Light 200. Order the two by where they actually sit.
        const auto at = [&](float css) {
            return std::find_if(m.begin(), m.end(), [&](const Inst& p) { return p.css == css; });
        };
        if (const auto t = at(100.0f), u = at(200.0f); t != m.end() && u != m.end() && u->coords[wi] < t->coords[wi])
            std::swap(t->coords, u->coords);
        for (std::size_t i = 1; i < m.size(); ++i)   // insertion sort: <= ~10 entries
            for (std::size_t j = i; j > 0 && m[j].css < m[j - 1].css; --j) std::swap(m[j], m[j - 1]);
        if (at(400.0f) == m.end() || m.size() < 2) return;
        for (std::size_t i = 1; i < m.size(); ++i) if (m[i].coords[wi] <= m[i - 1].coords[wi]) return;  // not monotone
        // Free axes some weight instance moves off its default.
        for (std::size_t a = 0; a < axes_.size(); ++a) {
            if (a == wi || fixed(axes_[a].tag)) continue;
            if (std::any_of(m.begin(), m.end(), [&](const Inst& p) { return std::abs(p.coords[a] - axes_[a].def) > 1e-3f; }))
                weight_axis_tags_.push_back(axes_[a].tag);
        }
        const bool identity = std::all_of(m.begin(), m.end(), [&](const Inst& p) { return std::abs(p.coords[wi] - p.css) < 0.5f; });
        if (identity && weight_axis_tags_.empty()) return;
        for (const auto& p : m) {
            weight_map_.emplace_back(p.css, p.coords[wi]);
            for (const auto tag : weight_axis_tags_)
                for (std::size_t a = 0; a < axes_.size(); ++a)
                    if (axes_[a].tag == tag) weight_axis_vals_.push_back(p.coords[a]);
        }
    }

    // Re-derive the normalised coords from a set of user-unit axis values,
    // then invalidate everything downstream that baked in the old instance.
    void apply_user_coords(std::span<const std::pair<std::uint32_t, float>> vals) {
        // Seed from the current per-axis user values (defaults on first call)
        // so axes the caller doesn't mention keep exactly where they were.
        std::vector<float> next_user(axes_.size());
        std::vector<std::pair<std::uint32_t, float>> user;
        user.reserve(axes_.size());
        for (std::size_t i = 0; i < axes_.size(); ++i) {
            const var::Axis& ax = axes_[i];
            float u = (i < user_.size()) ? user_[i] : ax.def;
            for (const auto& [tag, v] : vals)
                if (tag == ax.tag) u = v;
            u = std::clamp(u, ax.min, ax.max);
            next_user[i] = u;
            user.emplace_back(ax.tag, u);
        }
        var::Coords next = var::normalize_all(axes_, avar_, user);

        // Non-const: only the face's single owner gets here (before sharing
        // it, or building an instance), so nothing reads concurrently.
        user_ = std::move(next_user);
        if (next == coords_) return;   // no-op move: geometry unchanged
        coords_ = std::move(next);
        glyphs_.set_coords(coords_);
        caches_->outline.with([](auto& c) { c.clear(); });
        caches_->cg_metrics.with([](auto& c) { c.reset(); });
        // Derive the id from the position, not a running counter, so the same
        // weight drawn again reuses its atlas entries instead of re-rasterising.
        id_ = variation_id(base_id_, coords_);
        caches_->advance.with([](std::vector<float>& c) { c.clear(); });
    }

    // Stable id for a base face at a given normalised position. FNV-1a over
    // the coords, mixed with the base id; collisions across different faces
    // are astronomically unlikely and only cost a redundant re-raster.
    [[nodiscard]] static std::uint32_t variation_id(std::uint32_t base,
                                                    const var::Coords& c) noexcept {
        std::uint32_t h = 2166136261u ^ base;
        for (float v : c) {
            std::uint32_t bits = 0;
            static_assert(sizeof(bits) == sizeof(v));
            std::memcpy(&bits, &v, sizeof(bits));
            h = (h ^ bits) * 16777619u;
        }
        // Keep it out of the low range next_id() hands out for base faces so a
        // varied instance never aliases a different base face's id.
        return h | 0x80000000u;
    }

    [[nodiscard]] static std::uint32_t next_id() {
        static Cell<std::uint32_t> counter{std::in_place, 1u};
        return counter.with([](std::uint32_t& n) { return n++; });
    }

    /// The font's bytes, owned or mapped, shared by every instance of it.
    struct Bytes {
        std::vector<std::uint8_t> owned;
        MappedFile                mapped;
        explicit Bytes(std::vector<std::uint8_t> v) : owned(std::move(v)) {}
        explicit Bytes(MappedFile m) : mapped(std::move(m)) {}
        [[nodiscard]] std::span<const std::uint8_t> span() const noexcept {
            return owned.empty() ? mapped.data() : std::span<const std::uint8_t>{owned};
        }
    };
    std::optional<Frozen<Bytes>> bytes_;   ///< every span in file_ and the sources points in here (set by the factories)
    std::string               source_path_;        ///< the file, when from_file
    std::uint32_t             source_index_ = 0;   ///< its index in a collection
    ot::FontFile              file_;
    GlyphSource               glyphs_;
    KernTable                 kerning_;
    KernTable                 legacy_kern_;   // `kern` only, for the OpenType pipeline
    TrackTable                tracking_;
    bool                      coretext_emoji_ = false;   ///< Apple Color Emoji: bitmap_box applies
    LigatureTable             ligatures_;
    std::unique_ptr<const ot::Layout> layout_;   // GSUB/GPOS/GDEF, read in place (its lazy tables are jaal::lazy)
    std::uint32_t             id_ = 0;
    std::uint32_t             base_id_ = 0;   // stable id ignoring variation

    // ── variable-font state ─────────────────────────────────────────────
    std::vector<var::Axis>        axes_;      // fvar axes (empty ⇒ static font)
    std::vector<std::pair<float, float>> weight_map_;   ///< css weight -> wght, from named instances
    std::vector<std::uint32_t>    weight_axis_tags_;   ///< other axes the weight instances move (YAXS)
    std::vector<float>            weight_axis_vals_;   ///< [instance][axis] values for weight_axis_tags_
    std::span<const std::uint8_t> avar_{};    // optional axis remap table
    var::Coords                   coords_;    // current normalised position
    std::vector<float>            user_;      // current value per axis, USER units
    var::HvarTable                hvar_;      // advance-width variations (optional)

    colr::ColrTable               colr_;      // vector colour glyphs (optional)
    colr::Palette                 cpal_;      // colour palette for COLR

    // Caches filled lazily by const methods, from any thread. Each is a
    // mayag::Cell: a leaf lock whose body can reach nothing else, so it can
    // neither race nor deadlock. Every entry is a pure function of the face,
    // so whichever thread fills one, every reader sees the same value.
    // They live in one heap block the face owns, so the face itself can move
    // (into a jaal::shared, between threads) while its locks stay put.
    struct Caches {
        Cell<std::unordered_map<std::uint16_t, Outline>>  outline;
        Cell<std::vector<float>>                          advance;      // per gid, NaN = unknown
        Cell<std::optional<std::optional<CgHintMetrics>>> cg_metrics;   // outer: computed yet?
        Cell<std::optional<MergeMode>>                    merge_mode;
        Cell<std::optional<os_raster::FaceRef>>           os_face;      // outer: opened yet?
    };
    std::unique_ptr<Caches> caches_ = std::make_unique<Caches>();

    [[nodiscard]] MergeMode compute_merge_mode() const {
        if (file_.has_table(ot::tag("MERG"))) return MergeMode::table;
        const std::string& ps = file_.postscript_name();
        const std::string& fam = file_.family();
        if (fam == ".SFNS" || ps.rfind(".SFNS", 0) == 0 || ps.find("PingFang") != std::string::npos) return MergeMode::none;
        // meta dlng: comma-separated ISO 15924 tags (maybe with -region).
        const auto meta = file_.table(ot::tag("meta"));
        if (meta.size() >= 16) {
            const auto u32 = [&](std::size_t o) {
                return o + 4 <= meta.size() ? static_cast<std::uint32_t>(meta[o] << 24 | meta[o + 1] << 16 | meta[o + 2] << 8 | meta[o + 3]) : 0u;
            };
            const std::uint32_t n = u32(12);
            for (std::uint32_t i = 0; i < n && i < 64; ++i) {
                const std::size_t r = 16 + 12u * i;
                if (u32(r) != ot::tag("dlng")) continue;
                const std::uint32_t off = u32(r + 4), len = u32(r + 8);
                if (static_cast<std::size_t>(off) + len > meta.size()) break;
                std::string_view s{reinterpret_cast<const char*>(meta.data() + off), len};
                static constexpr std::string_view connected[] = {"Arab", "Beng", "Deva", "Guru", "Mong", "Syrc", "Nkoo",
                                                                "Phag", "Mand", "Mani", "Rohg", "Adlm", "Sogd", "Hmnp"};
                for (const auto c : connected) if (s.find(c) != std::string_view::npos) return MergeMode::all;
                // Apple's Indic faces list LANGUAGES, not scripts (SF Bangla
                // "bn", SF Gurmukhi "pa"); a language written in a connected
                // script counts as that script.
                static constexpr std::string_view connected_langs[] = {"bn", "as", "pa", "hi", "mr", "ne", "sa", "ar",
                                                                      "fa", "ur", "ps", "sd", "ug", "ku", "syr", "mn", "nqo"};
                std::size_t at = 0;
                while (at < s.size()) {
                    std::size_t comma = s.find(',', at);
                    if (comma == std::string_view::npos) comma = s.size();
                    std::string_view item = s.substr(at, comma - at);
                    while (!item.empty() && item.front() == ' ') item.remove_prefix(1);
                    item = item.substr(0, item.find('-'));
                    for (const auto l : connected_langs) if (item == l) return MergeMode::all;
                    at = comma + 1;
                }
                return MergeMode::none;
            }
        }
        // OS/2 ulUnicodeRange bits CoreText checks: Arabic 13, NKo 14,
        // Devanagari 15, Bengali 16, Gurmukhi 17, Phags-pa 53, Syriac 71,
        // Mongolian 81.
        const auto os2 = file_.table(ot::tag("OS/2"));
        if (os2.size() >= 58) {
            std::uint32_t r[4];
            for (int k = 0; k < 4; ++k) {
                const std::size_t o = 42 + 4u * static_cast<std::size_t>(k);
                r[k] = static_cast<std::uint32_t>(os2[o] << 24 | os2[o + 1] << 16 | os2[o + 2] << 8 | os2[o + 3]);
            }
            for (const int bit : {13, 14, 15, 16, 17, 53, 71, 81})
                if ((r[bit / 32] >> (bit % 32)) & 1u) return MergeMode::all;
        }
        return MergeMode::none;
    }
};

}  // namespace mayag::typo

// A Face may be frozen and shared by threads (Frozen<Face>), and an
// instance may be built on one thread and handed to another:
//   * every field is set while one owner builds it (from_file / from_memory,
//     or the instance constructor) and never changes once it is shared --
//     the mutators (set_variation*) are non-const, and FontStack only ever
//     hands out const access to shared faces;
//   * what const methods DO fill lazily (outlines, advances, hint metrics,
//     the merge mode) sits in Cell leaf locks, each entry a pure
//     function of the face, so concurrent fills agree;
//   * the bytes are a shared_ptr<const> to immutable data (owned or mapped).
// The OS rasteriser's handle (os_face, DirectWrite on Windows) is one more
// Cell-cached lazy fill, on every platform.
template <> inline constexpr bool jaal::frozen_opt_in<mayag::typo::Face>   = true;
template <> inline constexpr bool jaal::sendable_opt_in<mayag::typo::Face> = true;

namespace mayag::typo {

// ════════════════════════════════════════════════════════════════════════
// Rendering mode
// ════════════════════════════════════════════════════════════════════════

enum class RenderMode : std::uint8_t {
    /// Rasterise per size. Sharpest possible small text, one atlas entry per
    /// (glyph, size). The right choice for body copy.
    bitmap,
    /// One scale-free distance field per glyph, shaded by the same SDF kernel
    /// as every other mayag primitive. Slightly softer at tiny sizes, but a
    /// heading and a caption share one entry and text batches with everything
    /// else into a single draw call.
    sdf,
    /// SDF above a threshold, bitmap below it. The default: crisp where
    /// crispness is visible, scale-free where it pays.
    hybrid,
};

/// Text looks the same on every platform: ONE default look (TextLook::
/// standard()), drawn by mayag's own rasteriser from the same metrics, so a
/// frame is the same pixels on Linux, macOS and Windows. The weighted stems
/// of macOS text (font smoothing, its curve flattening, glyph merging) with
/// glyphs CENTRED in their line: hinted heights on the nearest pixel and
/// the smoothing growth split evenly above and below.
///
/// MAYAG_COREGRAPHICS_TEXT=0 makes the default the thin FreeType look
/// (TextLook::portable()) instead -- still the same on every platform. The
/// per-platform looks (coregraphics(): CoreText's pixels exactly, quirks
/// included; native(): DirectWrite's coverage) are opt-ins, never defaults.
#if !defined(MAYAG_COREGRAPHICS_TEXT)
#  define MAYAG_COREGRAPHICS_TEXT 1
#endif
inline constexpr bool coregraphics_text_default = MAYAG_COREGRAPHICS_TEXT != 0;

/// A text look: the settings that make text read as macOS or as
/// FreeType/DirectWrite, defined ONCE here. FontConfig's defaults and its
/// presets all come from these values.
struct TextLook {
    float smoothing;          ///< outline growth, device px per side (CoreGraphics: 0.30)
    bool  cg_flattening;      ///< under-flatten curves as CoreGraphics does
    bool  cg_autohint;        ///< vertical autohint at small ppem
    bool  oblique_fallback;   ///< shear fallback faces inside italic runs
    bool  merge_glyphs;       ///< dlng-driven glyph merging (CoreText)
    bool  native_raster = false;   ///< glyph coverage from the OS rasteriser (Windows: DirectWrite)
    /// Glyphs centred in their line: the autohinter's pixel targets are the
    /// font's own heights rounded to the nearest pixel, and smoothing grows
    /// the outline equally up and down. False is CoreGraphics exactly: it
    /// rounds the GROWN heights (a 13 px cap of 9.49 px becomes 10, the extra
    /// pixel on top) and grows only upwards, so every glyph sits ~1 px high
    /// in its row -- measured against alacritty / kitty with the same face.
    bool  centred = true;
    /// Light text blends in linear light, as kitty and ghostty draw it on
    /// Linux: a light glyph's antialiased edge on a dark background is as
    /// bright as the light it really covers, so thin (unsmoothed) stems keep
    /// their weight instead of fading into the paper. Dark text keeps the
    /// encoded-space blend it was designed for (kernel::
    /// linear_light_coverage), so a light theme does not thin out.
    bool  linear_light = false;
    /// The default everywhere: macOS's stem weight, centred.
    [[nodiscard]] static constexpr TextLook standard() noexcept {
        return {static_cast<float>(cg_autohint::kSmoothingMax), true, true, false, true, false, true};
    }
    /// CoreText's pixels exactly, vertical quirks included (an opt-in).
    [[nodiscard]] static constexpr TextLook coregraphics() noexcept {
        TextLook l = standard();
        l.centred = false;
        return l;
    }
    [[nodiscard]] static constexpr TextLook portable() noexcept { return {0.0f, false, true, true, false, false, true, true}; }
    /// The platform's own text (an opt-in): DirectWrite coverage on Windows
    /// (natural symmetric, the font's hinting, the user's contrast setting),
    /// the portable look wherever the native rasteriser cannot serve a glyph
    /// (and on other platforms).
    [[nodiscard]] static constexpr TextLook native() noexcept {
        TextLook l = portable();
        l.native_raster = os_raster::available;
        return l;
    }
    /// What FontConfig{} uses: the same on every platform.
    [[nodiscard]] static constexpr TextLook platform() noexcept {
        return coregraphics_text_default ? standard() : portable();
    }
};

/// How glyph coverage is antialiased: one value per pixel (greyscale), or one
/// per colour channel for a display with an RGB / BGR stripe (LCD).
enum class LcdMode : std::uint8_t { off, rgb, bgr };

struct FontConfig {
    /// The default look (every platform): macOS weight, glyphs centred.
    [[nodiscard]] static constexpr FontConfig standard() noexcept { return with_look(TextLook::standard()); }
    /// CoreText's pixels exactly: smoothing, flattening and the vertical
    /// autohinter with CoreGraphics' rounding (glyphs ~1 px high).
    [[nodiscard]] static constexpr FontConfig coregraphics() noexcept { return with_look(TextLook::coregraphics()); }
    /// The FreeType/DirectWrite look regardless of platform: exact outlines
    /// (no smoothing growth, accurate flattening) with light vertical
    /// hinting, i.e. FreeType's default "light" mode: x-height and cap
    /// height on whole pixels at small sizes, no horizontal distortion.
    [[nodiscard]] static constexpr FontConfig portable() noexcept { return with_look(TextLook::portable()); }
    /// The operating system's own text look (Windows: DirectWrite).
    [[nodiscard]] static constexpr FontConfig native() noexcept { return with_look(TextLook::native()); }
    [[nodiscard]] static constexpr FontConfig with_look(TextLook l) noexcept {
        FontConfig c;
        c.smoothing = l.smoothing; c.cg_flattening = l.cg_flattening; c.cg_autohint = l.cg_autohint;
        c.oblique_fallback = l.oblique_fallback; c.merge_glyphs = l.merge_glyphs;
        c.native_raster = l.native_raster;
        c.centred = l.centred;
        c.linear_light = l.linear_light;
        return c;
    }

    RenderMode mode = RenderMode::hybrid;

    /// DEVICE pixel size at or above which hybrid mode switches to SDF.
    ///
    /// Set high on purpose. A distance field is resampled by construction,
    /// so it is never as sharp as a bitmap rasterised at the exact size it
    /// is drawn at — it wins only when one entry has to serve many sizes,
    /// i.e. large display type. At UI sizes the sharper bitmap is worth the
    /// extra atlas entries.
    ///
    /// This is compared against DEVICE pixels (logical size x DPI), so a
    /// 12 pt label is a 24 px bitmap on Retina rather than being pushed
    /// into SDF purely because the display is dense. Making the mode depend
    /// on the monitor was a real bug: the same UI rendered differently on
    /// different screens.
    float      sdf_threshold = 56.0f;
    /// Base SDF raster size in pixels. Text up to this size shares one field;
    /// larger text uses sqrt(2)-spaced tiers up to 4x this (48..192 px), so
    /// fields are minified rather than magnified (FontStack::sdf_raster_px).
    float      sdf_raster_size = 48.0f;
    /// SDF spread at the base tier, in pixels; scaled with each tier.
    float      sdf_spread      = 6.0f;
    int        atlas_size      = 1024;
    /// Font smoothing: grow every glyph outline by up to this many DEVICE
    /// pixels per side, as CoreGraphics does. The growth depends on the
    /// size and on the text colour's luminance level (FontStack::
    /// smoothing_px / smoothing_level).
    ///
    /// This is the "weight" macOS text has and FreeType-style text lacks.
    /// CoreGraphics font smoothing (on by default, Retina included) offsets
    /// glyph edges outward; measured gamma-independently on SF with straight
    /// stems at 64 subpixel offsets each, the growth is 0.30 px per side,
    /// CoreGraphics' own values (read from CGGlyphBuilder under lldb):
    /// min(0.3, (0.0058 + 0.0025 * level) px per px) with level = round(4 *
    /// luminance of the text colour), 0 (black) to 4 (white). Without it,
    /// mayag's stems came out 0.6 px thinner than every native Mac app's and
    /// body text read thin and grey beside them. 0 turns it off; other
    /// values scale it.
    float      smoothing              = TextLook::platform().smoothing;
    /// CoreGraphics' vertical autohinter (cg_autohint.hpp): at integer device
    /// ppem 7-18, x-height and cap height snap to whole pixels, as every
    /// macOS app draws them.
    bool       cg_autohint = TextLook::platform().cg_autohint;
    /// Flatten glyph curves exactly as CoreGraphics does (raster.hpp,
    /// cg_glyph_flattening): macOS under-flattens, and its glyphs carry
    /// that ink deficit (~4% on an SF 'o' at 24 px).
    bool       cg_flattening = TextLook::platform().cg_flattening;
    /// Shear fallback faces when an italic run falls back to a face with no
    /// italic of its own (SF Arabic or PingFang inside italic SF text).
    /// Browsers and Pango do; CoreText leaves them upright, so the macOS
    /// look does too.
    bool       oblique_fallback = TextLook::platform().oblique_fallback;
    /// Draw runs of "connected language" faces (Arabic, Indic; MERG tables)
    /// as one max()-combined bitmap where glyphs overlap, as CoreText does
    /// (EnumerateOverlappingGlyphs). FreeType and DirectWrite composite each
    /// glyph on its own, so the portable look does too.
    bool       merge_glyphs = TextLook::platform().merge_glyphs;
    /// Rasterise outline glyphs with the OS's own rasteriser where it can
    /// (Windows: DirectWrite). Shaping, metrics and layout stay mayag's; only
    /// each glyph's coverage changes. Faces the OS cannot open, variable
    /// faces, and synthetic bold/italic fall back to mayag's rasteriser.
    bool       native_raster = TextLook::platform().native_raster;
    /// Glyphs centred in their line (TextLook::centred).
    bool       centred = TextLook::platform().centred;
    /// Light text blended in linear light (TextLook::linear_light).
    bool       linear_light = TextLook::platform().linear_light;
    /// Subpixel antialiasing (see LcdMode). Only outline coverage glyphs use
    /// it (not SDF tiers, colour glyphs, synthetic bold or OS-rasterised
    /// ones); the backend must be able to blend per channel.
    LcdMode    lcd = LcdMode::off;
    /// Glyphs untouched for this many frames become eviction candidates.
    std::uint64_t glyph_ttl_frames = 600;
};

// ════════════════════════════════════════════════════════════════════════
// FontStack
// ════════════════════════════════════════════════════════════════════════

/// An ordered chain of faces sharing one atlas.
///
/// Fallback is per-CODEPOINT, not per-string: a label reading "CPU 温度 🔥"
/// resolves the Latin from the UI font, the CJK from a Han face, and the
/// emoji from the colour font, and they all land in one atlas and one draw
/// call. That is the behaviour users expect and the thing naive font stacks
/// get wrong by picking one face for the whole run.
namespace detail {
/// A compiled shaping plan, as FontStack's cache holds it. Its ShapePlan
/// points into the face's layout tables and its shaper's static tables, and
/// owns an opaque shared_ptr<void> of per-plan data -- shapes jaal can't see
/// into, so the claim that it is frozen is made below, once, with why.
struct FrozenPlan { std::shared_ptr<const ot::ShapePlan> plan; };
}  // namespace detail

}  // namespace mayag::typo

// A FrozenPlan may be shared by threads and moved between them:
//   * the plan is built whole by ot::compile_plan and never written again
//     (shared_ptr<const>); every reader takes const access only;
//   * what it points at -- the face's GSUB/GPOS/morx tables, the shaper's
//     static tables -- is immutable and outlives every plan (the face's bytes
//     are owned by the FontStack's faces; shaper tables are static);
//   * its private shaper data is built with the plan and only read after.
template <> inline constexpr bool jaal::frozen_opt_in<mayag::typo::detail::FrozenPlan>   = true;
template <> inline constexpr bool jaal::sendable_opt_in<mayag::typo::detail::FrozenPlan> = true;

namespace mayag::typo {

class FontStack : public Shaper {
  public:
    explicit FontStack(FontConfig cfg = {})
        : config_{cfg}, atlas_{cfg.atlas_size} {}

    // ── threads ─────────────────────────────────────────────────────────
    //
    // Two halves, two rules:
    //
    //   * SHAPING AND MEASURING (shape, shaped, metrics, resolve, ...) may run
    //     on any number of threads at once. Faces are immutable once added
    //     (a variable face at another weight is its own frozen instance), and
    //     every lazily filled cache is a Cell (a leaf lock).
    //   * DRAWING (begin_frame, glyph, merged_run: the atlas) has ONE user at a
    //     time. The atlas hands out pointers into itself and moves glyphs
    //     between frames, so it cannot be shared. A renderer takes a
    //     DrawLease for as long as it draws; a second lease while one is held
    //     aborts AT ONCE with the reason -- it never corrupts quietly. Two
    //     renderers on two threads each fork() a stack: the forks share every
    //     face (cheap) and own their atlases.

    /// The right to draw through this stack (see above). Held by a renderer.
    class DrawLease {
      public:
        explicit DrawLease(const FontStack& s) : s_(&s) {
            const bool free = s.drawing_.with([](bool& busy) { return !std::exchange(busy, true); });
            if (!free) {
                ::mayag::diag::fatal("mayag: a FontStack is being drawn by two renderers at once. Its atlas has one "
                                   "user at a time; give the second renderer its own: stack.fork().\n");
                std::abort();
            }
        }
        ~DrawLease() { if (s_ != nullptr) s_->drawing_.with([](bool& busy) { busy = false; }); }
        DrawLease(DrawLease&& o) noexcept : s_(std::exchange(o.s_, nullptr)) {}
        DrawLease(const DrawLease&) = delete;
        DrawLease& operator=(const DrawLease&) = delete;
        DrawLease& operator=(DrawLease&&) = delete;

      private:
        const FontStack* s_;
    };

    /// A stack with the same faces, families and fallbacks, and an atlas and
    /// caches of its own: for a second renderer on another thread.
    [[nodiscard]] std::shared_ptr<FontStack> fork() const {
        auto f = std::make_shared<FontStack>(config_);
        f->faces_ = faces_;
        f->limits_ = limits_;
        f->preferred_ = preferred_;
        f->siblings_ = siblings_;
        f->exclusive_ = exclusive_;
        f->family_face_ = family_face_;
        f->family_names_ = family_names_;
        f->family_features_ = family_features_;
        f->family_fallbacks_ = family_fallbacks_;
        return f;
    }

    /// Append a face. The first added is primary; later ones are fallbacks.
    void add(std::shared_ptr<Face> face) {
        if (face != nullptr) faces_.push_back(std::move(face));
        clear_shape_cache();
    }

    /// Append a fallback face that may serve ONLY codepoints in `only`
    /// (sorted, inclusive [lo, hi] ranges) -- a stand-in for a face mayag
    /// cannot read, limited to what that face covered.
    void add_limited(std::shared_ptr<Face> face, std::span<const std::array<char32_t, 2>> only) {
        if (face == nullptr) return;
        if (limits_.size() < faces_.size()) limits_.resize(faces_.size());
        faces_.push_back(std::move(face));
        limits_.emplace_back(only.begin(), only.end());
        clear_shape_cache();
    }

    /// Route codepoints [lo, hi] to face `face` first (when it serves them),
    /// ahead of the normal first-covering order: the per-range exceptions of
    /// a measured platform cascade. Ranges must not overlap.
    void prefer_range(char32_t lo, char32_t hi, std::size_t face) {
        auto it = std::lower_bound(preferred_.begin(), preferred_.end(), lo,
                                   [](const Preferred& p, char32_t c) { return p.lo < c; });
        preferred_.insert(it, Preferred{lo, hi, face});
        clear_shape_cache();
    }

    /// True when face `i` serves only a limited set of codepoints (add_limited).
    [[nodiscard]] bool limited(std::size_t i) const noexcept {
        return i < limits_.size() && !limits_[i].empty();
    }

    /// True when face `i` maps `cp` and is allowed to serve it.
    [[nodiscard]] bool serves(std::size_t i, char32_t cp) const noexcept {
        if (i < limits_.size() && !limits_[i].empty()) {
            const auto& r = limits_[i];
            auto it = std::upper_bound(r.begin(), r.end(), cp,
                                       [](char32_t c, const std::array<char32_t, 2>& x) { return c < x[0]; });
            if (it == r.begin() || cp > (it - 1)->at(1)) return false;
        }
        return faces_[i]->glyph_for(cp) != 0;
    }

    /// Give a family ROLE its own face (FontFamily::mono -> JetBrains Mono).
    /// The face is EXCLUSIVE to the role: text in that role tries it first,
    /// and no other text ever falls back to it -- a monospace face must not
    /// quietly start rendering the UI's missing glyphs. Returns its index,
    /// so the role's other weights can join it with add_sibling().
    std::size_t add_family(FontFamily role, std::shared_ptr<Face> face) {
        if (face == nullptr) return static_cast<std::size_t>(-1);
        faces_.push_back(std::move(face));
        const std::size_t at = faces_.size() - 1;
        exclusive_.push_back(at);
        family_face_[index_of(role)] = at;
        clear_shape_cache();
        return at;
    }
    /// Let `role` be played by a face already added with add_family() --
    /// switching typefaces live is choosing among preloaded candidates, so
    /// no file is read on the UI thread. No-op when nothing changes; returns
    /// false when `face` is not a role face.
    bool select_family(FontFamily role, std::size_t face) {
        bool ok = false;
        for (const std::size_t e : exclusive_) ok = ok || e == face;
        if (!ok) return false;
        if (family_face_[index_of(role)] == face) return true;
        family_face_[index_of(role)] = face;
        clear_shape_cache();
        return true;
    }
    /// Bumped whenever which glyphs a style resolves to may have changed
    /// (a face added, a role reassigned): text measured before is stale.
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_.read([](const std::uint64_t& g) { return g; }); }
    /// The face playing `role`, if one was assigned.
    /// The family name a role was attached as ("JetBrains Mono"); "" when
    /// the role has no family of its own. Set by system::attach_family.
    [[nodiscard]] const std::string& family_name(FontFamily role) const noexcept {
        return family_names_[index_of(role)];
    }
    void name_family(FontFamily role, std::string name) { family_names_[index_of(role)] = std::move(name); }
    /// Give `role` no face of its own again: its text falls back to the UI
    /// chain until a face is attached (a role being reloaded with another
    /// family must not show the old one meanwhile).
    void unset_family(FontFamily role) {
        if (family_face_[index_of(role)] == static_cast<std::size_t>(-1)) return;
        family_face_[index_of(role)] = static_cast<std::size_t>(-1);
        family_names_[index_of(role)].clear();
        clear_shape_cache();
    }

    [[nodiscard]] const Face* family_face(FontFamily role) const noexcept {
        const std::size_t i = family_face_[index_of(role)];
        return i < faces_.size() ? faces_[i].get() : nullptr;
    }

    /// OpenType features every run in `role` is shaped with, on top of the
    /// defaults: a terminal's `ss01`, `cv05=2`, `zero`, `-calt` (kitty's
    /// font_features, Ghostty's font-feature). The text's own ligature
    /// switch still wins: no_ligatures turns liga/clig/calt off whatever
    /// this asks for. Changing them re-shapes everything.
    void set_features(FontFamily role, std::vector<FeatureSetting> feats) {
        auto& cur = family_features_[index_of(role)];
        if (cur == feats) return;
        cur = std::move(feats);
        clear_shape_cache();
    }
    /// Change the text look (TextLook::standard() / portable() / ...) of a
    /// stack that is already drawing: stem weight, curve flattening, the
    /// vertical autohint, centring, glyph merging. Every glyph is rasterised
    /// again and every run re-shaped, so call it between frames. A no-op when
    /// the look is the current one.
    void set_look(const TextLook& l) {
        FontConfig& c = config_;
        if (c.smoothing == l.smoothing && c.cg_flattening == l.cg_flattening && c.cg_autohint == l.cg_autohint &&
            c.oblique_fallback == l.oblique_fallback && c.merge_glyphs == l.merge_glyphs && c.centred == l.centred &&
            c.linear_light == l.linear_light)
            return;
        c.smoothing = l.smoothing; c.cg_flattening = l.cg_flattening; c.cg_autohint = l.cg_autohint;
        c.oblique_fallback = l.oblique_fallback; c.merge_glyphs = l.merge_glyphs; c.centred = l.centred;
        c.linear_light = l.linear_light;
        atlas_.drop_all();
        clear_shape_cache();
    }
    /// Switch subpixel antialiasing on or off live (LcdMode): glyphs are
    /// rasterised again, so call it between frames. A no-op when unchanged.
    void set_lcd(LcdMode m) {
        if (config_.lcd == m) return;
        config_.lcd = m;
        atlas_.drop_all();
        clear_shape_cache();
    }
    [[nodiscard]] const std::vector<FeatureSetting>& features(FontFamily role) const noexcept {
        return family_features_[index_of(role)];
    }

    /// Add a face that serves only the roles that name it as a fallback
    /// (set_family_fallbacks): a terminal's "Symbols Nerd Font" or its CJK
    /// face must not start drawing the interface's glyphs. Returns its index.
    std::size_t add_exclusive(std::shared_ptr<Face> face) {
        if (face == nullptr) return static_cast<std::size_t>(-1);
        faces_.push_back(std::move(face));
        exclusive_.push_back(faces_.size() - 1);
        clear_shape_cache();
        return faces_.size() - 1;
    }
    /// The faces `role`'s text tries, in order, when its own face lacks a
    /// glyph -- before the generic fallback chain (kitty's symbol_map,
    /// Ghostty's repeated font-family, WezTerm's font_with_fallback). Each
    /// must have been added (add_exclusive / add_family); others are dropped.
    void set_family_fallbacks(FontFamily role, std::vector<std::size_t> faces) {
        std::erase_if(faces, [&](std::size_t f) { return f >= faces_.size(); });
        auto& cur = family_fallbacks_[index_of(role)];
        if (cur == faces) return;
        cur = std::move(faces);
        clear_shape_cache();
    }
    [[nodiscard]] const std::vector<std::size_t>& family_fallbacks(FontFamily role) const noexcept {
        return family_fallbacks_[index_of(role)];
    }
    /// Where `face`, or another Face of the same file, already sits in the
    /// stack as a role's face (add_family, add_exclusive): re-attaching a
    /// family reuses it instead of adding it again (a typeface menu browsed
    /// back and forth; a web font every page of a site asks for).
    [[nodiscard]] std::optional<std::size_t> face_index(const Face* face) const noexcept {
        if (face == nullptr) return std::nullopt;
        for (const std::size_t i : exclusive_)
            if (faces_[i]->same_source(*face)) return i;
        return std::nullopt;
    }
    /// Whether `of` has `face` (or another Face of its file) as a sibling.
    [[nodiscard]] bool has_sibling(std::size_t of, const Face* face) const noexcept {
        if (face == nullptr) return false;
        for (const auto& s : siblings_)
            if (s.of == of && faces_[s.at]->same_source(*face)) return true;
        return false;
    }

    /// Register another weight/style of an already-added face (Menlo Bold for
    /// Menlo Regular). It never takes part in fallback: shaping swaps it in
    /// for `of` when a run asks for a weight closer to its own, which is what
    /// a real typesetter does before it ever reaches for synthetic bold.
    void add_sibling(std::size_t of, std::shared_ptr<Face> face, std::uint16_t weight,
                     bool italic) {
        if (face == nullptr || of >= faces_.size()) return;
        const std::size_t at = faces_.size();
        faces_.push_back(std::move(face));
        siblings_.push_back(Sibling{of, at, weight, italic});
        clear_shape_cache();
    }

    /// True when face `i` is a weight/style sibling (or size variant) of `of`.
    [[nodiscard]] bool is_sibling_of(std::size_t of, std::size_t i) const noexcept {
        return std::any_of(siblings_.begin(), siblings_.end(),
                           [&](const Sibling& s) { return s.of == of && s.at == i; });
    }

    /// Register `face` as the design `base` switches to from `min_pt` (logical
    /// points) up -- CoreText's PingFang UI Text/Display split at 20 pt. It
    /// inherits the base's coverage limits and never takes part in fallback.
    void add_size_variant(std::size_t base, std::shared_ptr<Face> face, float min_pt) {
        if (face == nullptr || base >= faces_.size()) return;
        const std::size_t at = faces_.size();
        faces_.push_back(std::move(face));
        if (base < limits_.size() && !limits_[base].empty()) {
            limits_.resize(faces_.size());
            limits_[at] = limits_[base];
        }
        siblings_.push_back(Sibling{base, at, 0, false, min_pt});
        clear_shape_cache();
    }

    /// The face (`base` or one of its siblings) to draw `base`'s glyphs at
    /// `weight`: the nearest real weight with the right slant, if it beats the
    /// base face. Variable faces reach any weight themselves, so stay put.
    [[nodiscard]] std::size_t face_for_size(std::size_t base, float pt) const noexcept {
        std::size_t best = base;
        float best_min = 0.0f;
        for (const auto& s : siblings_)
            if (s.of == base && s.min_pt > 0.0f && pt >= s.min_pt && s.min_pt > best_min) { best = s.at; best_min = s.min_pt; }
        return best;
    }

    [[nodiscard]] std::size_t face_for_weight(std::size_t base, float weight, bool italic) const noexcept {
        if (siblings_.empty() || base >= faces_.size()) return base;
        // A variable face reaches every weight on its own axis, so between
        // two variable faces only the slant decides (SF -> SF Italic).
        const bool var_base = faces_[base]->is_variable();
        const auto dist = [&](const Face& f, float w, bool it) {
            return (var_base && f.is_variable() ? 0.0f : num::abs(w - weight)) + (it != italic ? 1000.0f : 0.0f);
        };
        std::size_t best = base;
        float best_d = dist(*faces_[base], static_cast<float>(faces_[base]->weight()), faces_[base]->is_italic());
        for (const auto& s : siblings_) {
            if (s.of != base || s.min_pt > 0.0f) continue;
            const float d = dist(*faces_[s.at], static_cast<float>(s.weight), s.italic);
            if (d < best_d) { best_d = d; best = s.at; }
        }
        return best;
    }

    [[nodiscard]] bool empty() const noexcept { return faces_.empty(); }
    [[nodiscard]] std::size_t face_count() const noexcept { return faces_.size(); }
    [[nodiscard]] const Face* primary() const noexcept {
        return faces_.empty() ? nullptr : faces_.front().get();
    }
    /// The axis values a run asks of a variable face: the wght axis plus any
    /// extra overrides (opsz, wdth, custom) and, when `italic` is requested,
    /// the font's own slant -- slnt (degrees, its min = most slanted) or ital
    /// (0..1, use 1). Empty for a static face.
    struct AxisValues {
        std::array<std::pair<std::uint32_t, float>, ShapeParams::max_axes + 4> vals{};
        std::size_t n = 0;
        [[nodiscard]] std::span<const std::pair<std::uint32_t, float>> span() const noexcept { return {vals.data(), n}; }
    };
    [[nodiscard]] static AxisValues axis_values(const Face* face, float weight,
                                                std::span<const ShapeParams::Axis> axes, bool italic) {
        AxisValues out;
        if (face == nullptr || !face->is_variable()) return out;
        auto& vals = out.vals;
        std::size_t& n = out.n;
        vals[n++] = {var::tag_wght, face->wght_for(weight)};
        face->weight_axes_for(weight, [&](std::uint32_t tag, float v) {
            if (n < vals.size()) vals[n++] = {tag, v};
        });

        // Real oblique from the font when italic is asked for and the face has
        // a slant/italic axis (true masters beat any synthetic shear).
        if (italic) {
            for (const auto& ax : face->axes()) {
                if (ax.tag == var::tag_slnt && n < vals.size()) {
                    vals[n++] = {var::tag_slnt, ax.min};   // most-slanted extreme
                    break;
                }
                if (ax.tag == var::tag_ital && n < vals.size()) {
                    vals[n++] = {var::tag_ital, ax.max};   // fully italic
                    break;
                }
            }
        }

        for (const auto& a : axes) {
            if (n >= vals.size()) break;
            // CoreText's automatic optical sizing skips variable faces that
            // live in a collection: SF India and CJK Symbols Fallback draw at
            // their default opsz at every size (CTFontCopyVariation reports no
            // opsz; SF Devanagari's advances match opsz 28 at 12 pt), while
            // standalone SF Arabic/Hebrew/Armenian follow the size.
            if (a.tag == var::tag_opsz && face->file().in_collection()) continue;
            bool merged = false;
            for (std::size_t j = 0; j < n; ++j)
                if (vals[j].first == a.tag) { vals[j].second = a.value; merged = true; break; }
            if (!merged) vals[n++] = {a.tag, a.value};
        }
        return out;
    }

    /// Face i at the position a run asks for. A static face is itself. A
    /// variable face is an INSTANCE: built once per position, frozen, shared
    /// by every thread that draws at that position, and kept for the stack's
    /// life (a UI uses a handful of weights). Nothing is ever moved under
    /// another thread's feet, so two runtimes drawing at weights 300 and 800
    /// through one stack each get exactly their own glyphs.
    [[nodiscard]] Frozen<Face> instance_for(std::size_t i, float weight, std::span<const ShapeParams::Axis> axes,
                                                 bool italic) const {
        const std::shared_ptr<Face>& base = faces_[i];
        const AxisValues want = axis_values(base.get(), weight, axes, italic);
        InstanceKey key{i, {}};
        for (std::size_t k = 0; k < want.n; ++k) key.vals.emplace_back(want.vals[k].first, want.vals[k].second);
        if (auto hit = instances_.read([](const InstanceMap& m, const InstanceKey& k) -> std::optional<Frozen<Face>> {
                if (auto it = m.find(k); it != m.end()) return it->second;
                return std::nullopt;
            }, key))
            return *hit;
        // Built outside the lock (it parses the font's tables); a racing
        // thread may build the same instance too, and the first one in wins.
        auto made = Frozen<Face>::make(*base, want.span());
        return instances_.with([](InstanceMap& m, InstanceKey k, Frozen<Face> f) {
            return m.try_emplace(std::move(k), std::move(f)).first->second;
        }, std::move(key), std::move(made));
    }

    [[nodiscard]] const Face* face_at(std::size_t i) const noexcept {
        return i < faces_.size() ? faces_[i].get() : nullptr;
    }

    [[nodiscard]] Atlas& atlas() noexcept { return atlas_; }
    [[nodiscard]] const Atlas& atlas() const noexcept { return atlas_; }
    /// True once if the atlas moved glyphs since the last call (see
    /// Atlas::take_moved): a frame painted across the move must be redone.
    [[nodiscard]] bool atlas_moved() noexcept { return atlas_.take_moved(); }
    [[nodiscard]] const FontConfig& config() const noexcept { return config_; }

    void begin_frame(std::uint64_t frame) {
        atlas_.set_frame(frame);
        raster_spent_ = 0.0;
        if (frame % 120 == 0) atlas_.collect(config_.glyph_ttl_frames);
        atlas_.maintain();   // move glyphs only here, before anything paints
        shapes_.with([](ShapeCache& c, std::uint64_t f, std::uint64_t ttl) {
            c.frame = f;
            if (f % 120 == 0) c.evict(f, ttl);
        }, frame, std::uint64_t{config_.glyph_ttl_frames});
    }

    /// A frame's rasterising budget, ms (0: none, the default). Once a frame
    /// has spent it, a glyph not yet in the atlas is skipped -- glyph()
    /// returns nullptr -- and counted in deferred(); the host draws again and
    /// the glyph comes in a later frame. For floods only (mayag SetBacklog):
    /// a screen of glyphs never seen before (CJK pouring past) took 100-230
    /// ms to rasterise in one frame, and everything waited behind it.
    void set_raster_budget(double ms) noexcept { raster_budget_ = ms; }
    /// How many glyphs were skipped for the budget so far (it only grows).
    [[nodiscard]] std::uint64_t deferred() const noexcept { return deferred_; }

    /// Which face can render `codepoint`, and its glyph id.
    [[nodiscard]] std::pair<std::size_t, std::uint16_t>
    resolve(std::uint32_t codepoint, FontFamily role = FontFamily::ui) const noexcept {
        if (const std::size_t r = family_face_[index_of(role)]; r < faces_.size() && serves(r, codepoint))
            return {r, faces_[r]->glyph_for(codepoint)};
        for (const std::size_t f : family_fallbacks_[index_of(role)])
            if (serves(f, codepoint)) return {f, faces_[f]->glyph_for(codepoint)};
        if (const std::size_t p = preferred_face(codepoint); p < faces_.size() && serves(p, codepoint))
            return {p, faces_[p]->glyph_for(codepoint)};
        for (std::size_t i = 0; i < faces_.size(); ++i) {
            if (stands_in(i)) continue;   // siblings and role faces never fall back
            if (!serves(i, codepoint)) continue;
            return {i, faces_[i]->glyph_for(codepoint)};
        }
        return {std::size_t{0}, std::uint16_t{0}};
    }

    /// The face index that leads `role`: its own face, else the primary.
    [[nodiscard]] std::size_t lead_face(FontFamily role = FontFamily::ui) const noexcept {
        const std::size_t r = family_face_[index_of(role)];
        return r < faces_.size() ? r : 0;
    }

    /// Glyph id for the ellipsis (…) in the face leading `role` (see
    /// lead_face), or '.' as a fallback when the font has no U+2026. Used by
    /// ellipsis text truncation.
    [[nodiscard]] std::uint16_t ellipsis_glyph(FontFamily role = FontFamily::ui) const noexcept {
        if (faces_.empty()) return 0;
        const Face& f = *faces_[lead_face(role)];
        if (const std::uint16_t g = f.glyph_for(0x2026); g != 0) return g;
        return f.glyph_for('.');
    }

    [[nodiscard]] FaceMetrics metrics(float size_px, FontFamily role = FontFamily::ui) const {
        if (const Face* f = family_face(role)) return f->metrics(size_px);
        return faces_.empty() ? FaceMetrics{} : faces_.front()->metrics(size_px);
    }

    // ── shaping ─────────────────────────────────────────────────────────────────

    using ShapedRun = Frozen<ShapeResult>;   ///< frozen: any thread may read it

    /// Shape through the cache. Layout and paint shape the same strings every
    /// frame, so a hit skips cmap, advance, kerning and ligature work. The
    /// result is immutable and shared, so a hit doesn't copy glyphs.
    [[nodiscard]] ShapedRun shaped(std::string_view text, const ShapeParams& params) const {
        const std::uint64_t h = shape_hash(text, params);
        if (auto hit = shapes_.with([](ShapeCache& c, std::uint64_t hh, std::string t, ShapeParams p) -> std::optional<ShapedRun> {
                if (auto it = c.map.find(ShapeProbe{hh, t, &p}); it != c.map.end()) {
                    it->second.last_used = c.frame;
                    return it->second.run;
                }
                return std::nullopt;
            }, h, std::string{text}, params))
            return *hit;
        auto fresh = shape_uncached(text, params);
        // The unwrapped extent, computed once here instead of per measure.
        {
            float widest = 0.0f, cur = 0.0f;
            int lines = 1;
            for (const auto& g : fresh.glyphs) {
                if (g.cluster < text.size() && (text[g.cluster] == '\n' || text[g.cluster] == '\r')) { widest = num::max(widest, cur); cur = 0.0f; ++lines; }
                else cur += g.advance;
            }
            fresh.widest_line = num::max(widest, cur);
            fresh.line_count = lines;
        }
        auto run = ShapedRun::make(std::move(fresh));
        shapes_.with([](ShapeCache& c, ShapeKey k, ShapedRun r, std::uint64_t ttl) {
            if (c.map.size() >= kMaxShapes) c.evict(c.frame + 1, ttl);
            c.map.try_emplace(std::move(k), ShapeEntry{std::move(r), c.frame});
        }, ShapeKey{h, std::string{text}, params}, run, std::uint64_t{config_.glyph_ttl_frames});
        return run;
    }

    [[nodiscard]] ShapeResult shape(std::string_view text,
                                    const ShapeParams& params) const override {
        if (faces_.empty() || text.empty()) return {};
        return *shaped(text, params);
    }

    void clear_shape_cache() {
        generation_.with([](std::uint64_t& g) { ++g; });
        shapes_.with([](ShapeCache& c) { c.map.clear(); });
    }
    [[nodiscard]] std::size_t shape_cache_size() const {
        return shapes_.read([](const ShapeCache& c) { return c.map.size(); });
    }

    [[nodiscard]] ShapeResult shape_uncached(std::string_view text,
                                             const ShapeParams& params) const {
        ShapeResult out;
        if (faces_.empty() || text.empty()) return out;
        out.glyphs.reserve(text.size());

        // ── decode ──
        std::vector<char32_t> cps;
        std::vector<std::uint32_t> at;   // byte offset of each codepoint
        cps.reserve(text.size());
        at.reserve(text.size());
        for (std::size_t i = 0; i < text.size();) {
            at.push_back(static_cast<std::uint32_t>(i));
            cps.push_back(utf8::decode(text, i));
        }
        const std::size_t n = cps.size();
        for (char32_t c : cps) {
            if (uni::is_rtl(c)) out.has_rtl = true;
            if (uni::needs_complex_shaping(c)) out.needs_complex = true;
        }

        // ── bidi levels, per paragraph (UAX #9 up to I2) ──
        // Shaping needs the resolved embedding levels; rule L1 (trailing
        // whitespace) depends on where LINES end, which is not known yet, so
        // it runs per line when the line is painted (visual_glyph_order).
        // A character grid (cell_px: a terminal row) takes no bidi: every
        // cluster stays in the cell the program wrote it to, as in kitty,
        // Ghostty and Alacritty -- the cursor, selection and a TUI's columns
        // all address cells in logical order. Arabic still joins (a level-0
        // run of an RTL script is shaped natively and set back in logical
        // order, ensure_native_direction). Auto-detected paragraphs flipped a
        // row whose first strong letter was Arabic end to end.
        std::vector<std::uint8_t> levels(n, 0), paras(n, 0);
        if (params.cell_px <= 0.0f && !bidi::is_trivially_ltr(cps)) {
            std::size_t p0 = 0;
            for (std::size_t i = 0; i <= n; ++i) {
                const bool end = i == n || ucd::bidi_class(cps[i]) == ucd::BidiClass::B;
                if (!end) continue;
                const std::size_t p1 = std::min(n, i + 1);
                const std::span<const char32_t> para{cps.data() + p0, p1 - p0};
                const bidi::Paragraph p = bidi::resolve(para, bidi::Direction::auto_detect);
                for (std::size_t k = 0; k < p.levels.size() && p0 + k < n; ++k) {
                    levels[p0 + k] = p.levels[k];
                    paras[p0 + k] = p.base_level;
                }
                p0 = p1;
            }
        }

        // ── scripts: Common/Inherited take their neighbour's script ──
        std::vector<ucd::Script> scripts(n, ucd::Script::Common);
        {
            ucd::Script last = ucd::Script::Common;
            // Paired brackets take the script of their opening partner.
            std::vector<std::pair<char32_t, ucd::Script>> open;
            for (std::size_t i = 0; i < n; ++i) {
                ucd::Script s = ucd::script(cps[i]);
                const bool weak = s == ucd::Script::Common || s == ucd::Script::Inherited || s == ucd::Script::Unknown;
                if (weak) {
                    const ucd::Bracket br = ucd::bidi_bracket(cps[i]);
                    if (br.type == ucd::BracketType::open) {
                        open.push_back({br.pair, last});
                        if (open.size() > 64) open.erase(open.begin());
                    } else if (br.type == ucd::BracketType::close) {
                        for (std::size_t k = open.size(); k > 0; --k)
                            if (open[k - 1].first == cps[i]) { last = open[k - 1].second; open.resize(k - 1); break; }
                    }
                    s = last;
                } else {
                    last = s;
                }
                scripts[i] = s;
            }
            // Leading weak characters take the first strong script.
            std::size_t first = 0;
            while (first < n && (ucd::script(cps[first]) == ucd::Script::Common ||
                                 ucd::script(cps[first]) == ucd::Script::Inherited ||
                                 ucd::script(cps[first]) == ucd::Script::Unknown)) ++first;
            if (first < n) for (std::size_t i = 0; i < first; ++i) scripts[i] = scripts[first];
        }

        // ── faces: per grapheme, so a base and its marks stay in one font ──
        std::vector<std::uint16_t> face_of(n, 0);
        {
            const auto is_ri = [](char32_t c) { return c >= 0x1F1E6 && c <= 0x1F1FF; };
            std::size_t i = 0;
            while (i < n) {
                std::size_t j = i + 1;
                while (j < n && (ucd::is_mark(cps[j]) || cps[j] == 0x200D || ucd::is_default_ignorable(cps[j]) ||
                                 (cps[j - 1] == 0x200D && ucd::is_extended_pictographic(cps[j])) ||
                                 (cps[j] >= 0x1F3FB && cps[j] <= 0x1F3FF) ||
                                 // a flag: two regional indicators, one picture
                                 (j == i + 1 && is_ri(cps[i]) && is_ri(cps[j]))))
                    ++j;
                // The face that covers the whole grapheme, else the base's face.
                std::size_t fi = resolve(cps[i], params.family).first;
                // Presentation (UTS #51): VS16, a flag, a keycap, a ZWJ
                // sequence or a default-emoji base want the colour picture;
                // VS15 the text glyph. The role's monospace face often draws
                // ☁ ❤ ☺ as outlines, and a terminal then showed the text
                // form of a ❤\uFE0F a program asked to be red.
                enum class Pres : std::uint8_t { any, emoji, glyph_text } pres = Pres::any;
                for (std::size_t k = i + 1; k < j; ++k) {
                    if (cps[k] == 0xFE0F || cps[k] == 0x20E3 || cps[k] == 0x200D || (cps[k] >= 0x1F3FB && cps[k] <= 0x1F3FF)) pres = Pres::emoji;
                    if (cps[k] == 0xFE0E) { pres = Pres::glyph_text; break; }
                }
                if (pres == Pres::any && (is_ri(cps[i]) || (ucd::is_extended_pictographic(cps[i]) &&
                                                             ucd::east_asian_width(cps[i]) == ucd::EastAsianWidth::W)))
                    pres = Pres::emoji;
                // On a grid (a terminal row) a text-default pictograph -- ☃ ✔
                // ✂ ❤ ☀ with no VS16, one cell wide -- takes its TEXT glyph
                // when a face has one (UTS #51; kitty, Ghostty, WezTerm): the
                // colour picture is two cells of art squeezed into one.
                // Without a text face the colour one still draws (the loops
                // below find nothing and `fi` stands).
                if (pres == Pres::any && params.cell_px > 0.0f && j == i + 1 && ucd::is_extended_pictographic(cps[i]))
                    pres = Pres::glyph_text;
                const auto covers_all = [&](std::size_t f) {
                    for (std::size_t k = i; k < j; ++k)
                        if (!ucd::is_default_ignorable(cps[k]) && cps[k] != 0x20E3 && !serves(f, cps[k])) return false;
                    return serves(f, cps[i]);
                };
                const auto fits = [&](std::size_t f) {
                    return pres == Pres::any || faces_[f]->is_color() == (pres == Pres::emoji);
                };
                if (fi >= faces_.size() || !fits(fi) || (j > i + 1 && !covers_all(fi))) {
                    std::size_t best = faces_.size();
                    for (const std::size_t f : family_fallbacks_[index_of(params.family)])   // the role's own first
                        if (best == faces_.size() && fits(f) && covers_all(f)) best = f;
                    for (std::size_t f = 0; f < faces_.size() && best == faces_.size(); ++f)
                        if (!stands_in(f) && fits(f) && covers_all(f)) best = f;
                    for (std::size_t f = 0; f < faces_.size() && best == faces_.size() && j > i + 1; ++f)
                        if (!stands_in(f) && covers_all(f)) best = f;   // the sequence in one face, any presentation
                    if (best < faces_.size()) fi = best;
                }
                if (cps[i] == '\n' || cps[i] == '\r') fi = 0;
                for (std::size_t k = i; k < j; ++k) face_of[k] = static_cast<std::uint16_t>(fi);
                i = j;
            }
        }

        // ── runs: maximal (face, script, level) spans, newlines alone ──
        std::uint16_t run_id = 0;
        for (std::size_t i = 0; i < n;) {
            if (cps[i] == '\n' || cps[i] == '\r') {
                // Layout's business, not the shaper's: a zero-width marker so
                // cluster indices stay aligned with the source string.
                ShapedGlyph g{0, at[i], 0.0f, {}, 0, false};
                g.level = levels[i];
                g.para_level = paras[i];
                g.run = run_id++;
                out.glyphs.push_back(g);
                ++i;
                continue;
            }
            std::size_t j = i + 1;
            while (j < n && cps[j] != '\n' && cps[j] != '\r' && face_of[j] == face_of[i] &&
                   scripts[j] == scripts[i] && levels[j] == levels[i])
                ++j;
            shape_run(text, cps, at, i, j, face_of[i], scripts[i], levels[i], params, run_id++, out);
            for (std::size_t k = out.glyphs.size(); k-- > 0 && out.glyphs[k].run == run_id - 1;)
                out.glyphs[k].para_level = paras[i];
            i = j;
        }
        if (params.cell_px > 0.0f) snap_to_cells(text, params.cell_px, out);
        return out;
    }

    /// The cells a cluster starting with `cp` takes on a terminal grid: 2 for
    /// East Asian Wide / Fullwidth, else 1 (the widths terminals agree on).
    [[nodiscard]] static int cells_of(char32_t cp) noexcept {
        const auto w = ucd::east_asian_width(cp);
        return w == ucd::EastAsianWidth::W || w == ucd::EastAsianWidth::F ? 2 : 1;
    }

    /// Grid mode (ShapeParams::cell_px): a terminal row is a grid, so each
    /// cluster advances exactly its cells and its glyphs are centred in them.
    /// The chosen font's own glyphs are already a cell wide (nothing moves);
    /// a FALLBACK glyph -- a symbol, CJK, an arrow from another design --
    /// has its own width, and without this every glyph after it in the row
    /// drifted off its column (Inter's arrow is 0.7 of a cell, Noto's star 1.2).
    ///
    /// A cluster takes the cells of every grapheme in its text (seg::
    /// grid_cells): one letter 1, a CJK ideograph or an emoji 2, a mark that
    /// shaped on its own 0 -- and a LIGATURE the cells of all the characters
    /// it joined, so a font whose `liga` turns "=>" into one wide glyph keeps
    /// the grid (the coding fonts' `calt` keeps one glyph per cell anyway).
    static void snap_to_cells(std::string_view text, float cell, ShapeResult& out) {
        std::vector<std::uint8_t> cells(text.size() + 1, 0);
        (void)seg::grid_cells(text, std::span<std::uint8_t>{cells.data(), text.size()});
        float width = 0.0f;
        for (std::size_t a = 0; a < out.glyphs.size();) {
            std::size_t b = a + 1;
            while (b < out.glyphs.size() && out.glyphs[b].cluster == out.glyphs[a].cluster) ++b;
            float natural = 0.0f;
            for (std::size_t k = a; k < b; ++k) natural += out.glyphs[k].advance;
            const std::size_t at = std::min<std::size_t>(out.glyphs[a].cluster, text.size());
            // the cluster's bytes: to where the next one starts (logical order)
            std::size_t end = b < out.glyphs.size() ? out.glyphs[b].cluster : text.size();
            if (end <= at || end > text.size()) end = std::min(text.size(), at + 1);
            int n = 0;
            for (std::size_t k = at; k < end; ++k) n += cells[k];
            const float target = cell * static_cast<float>(n);
            const float delta = target - natural;
            if (std::fabs(delta) > 0.01f) {
                for (std::size_t k = a; k < b; ++k) out.glyphs[k].offset.x += delta * 0.5f;   // centred in its cells
                out.glyphs[b - 1].advance += delta;                                             // the pen lands on the next cell
            }
            width += target;
            a = b;
        }
        out.width = width;
    }

  private:
    /// Shape cps[begin, end) with one face through the OpenType pipeline and
    /// append the glyphs in LOGICAL order.
    void shape_run(std::string_view text, const std::vector<char32_t>& cps, const std::vector<std::uint32_t>& at,
                   std::size_t begin, std::size_t end, std::size_t face_idx0, ucd::Script script,
                   std::uint8_t level, const ShapeParams& params, std::uint16_t run_id, ShapeResult& out) const {
        (void)text;
        // A real Bold beats an emboldened Regular, if it covers the run.
        std::size_t face_idx = face_idx0;
        if (const std::size_t w = face_for_weight(face_idx, params.weight, params.italic); w != face_idx) {
            bool covers = true;
            for (std::size_t k = begin; k < end && covers; ++k)
                covers = ucd::is_default_ignorable(cps[k]) || serves(w, cps[k]);
            if (covers) face_idx = w;
        }
        {   // optical-size design switch (logical points: the opsz pin, else size)
            float pt = params.size_px;
            for (std::uint8_t a = 0; a < params.axis_count; ++a)
                if (params.axes[a].tag == ot::tag("opsz")) pt = params.axes[a].value;
            face_idx = face_for_size(face_idx, pt);
        }
        const Frozen<Face> inst = instance_for(face_idx, params.weight, {params.axes.data(), params.axis_count}, params.italic);
        const Face& face = *inst;   // this run's instance: immutable, shared, no other thread moves it

        const ot::Layout& layout = face.layout();
        const ot::FontFile& file = face.file();
        ot::FontFuncs ff;
        ff.nominal = [&](char32_t c, std::uint16_t& g) { g = file.glyph_for(c); return g != 0; };
    ff.num_glyphs = file.num_glyphs();
        ff.advance = [&](std::uint16_t g) { return face.advance_units(g); };
        ff.upem = file.units_per_em();
        ff.coords = face.coords();
        const KernTable& legacy = face.legacy_kern();
        if (params.kerning && legacy.has_legacy())
            ff.legacy_kern = [&](std::uint16_t a, std::uint16_t b) { return int(legacy.legacy_lookup(a, b)); };
        if (params.kerning)
            if (const auto kt = file.table(ot::tag("kern")); aat::has_kern(kt)) { ff.kern_table = kt; ff.num_glyphs = file.num_glyphs(); }
        ff.kerx_table = file.table(ot::tag("kerx"));   // kern=0 masks its pair kerning, as in HarfBuzz
        ff.ankr_table = file.table(ot::tag("ankr"));
        ff.num_glyphs = file.num_glyphs();
        ff.x_height = file.os2().x_height;
        ff.cap_height = file.os2().cap_height;
        ff.extents = [&](std::uint16_t g, ot::FontFuncs::Extents& e) {
            if (!face.extents(g, e.x_bearing, e.y_bearing, e.width, e.height)) e = {};
            return true;
        };
        // `trak` tracking and letter spacing go INTO the positioning pass,
        // on every advancing glyph as CoreText applies them, before mark
        // attachment: GPOS mark offsets are relative to the pen after the
        // base's advance, so adding the tracking to the base afterwards
        // pushed every attached mark right by it (SF Devanagari's u-sign
        // sat 38 units off its anchor).
        const float scale = face.scale_for(params.size_px);
        const float track = tracking_px(face, params);
        if (scale > 0.0f) ff.tracking = (track + params.letter_spacing) / scale;
        ff.track_every_glyph = true;

        const ot::Direction dir = (level & 1) ? ot::Direction::rtl : ot::Direction::ltr;
        std::vector<ot::Feature> feats;
        if (!params.kerning) feats.push_back({ot::make_tag('k', 'e', 'r', 'n'), 0});
        {
            for (const FeatureSetting& f : family_features_[index_of(params.family)]) feats.push_back({f.tag, f.value});
        }
        if (!params.ligatures) {
            feats.push_back({ot::make_tag('l', 'i', 'g', 'a'), 0});
            feats.push_back({ot::make_tag('c', 'l', 'i', 'g'), 0});
            // coding fonts (Fira Code, JetBrains Mono, Lilex, ...) draw != as
            // a sign through contextual alternates, not `liga`: off too, or
            // "no ligatures" still turns code into maths
            feats.push_back({ot::make_tag('c', 'a', 'l', 't'), 0});
        }
        const auto plan_lang = std::span<const std::uint32_t>{params.languages.data(),
            static_cast<std::size_t>(std::count_if(params.languages.begin(), params.languages.end(),
                                                   [](std::uint32_t t) { return t != 0; }))};
        const auto& plan = plan_for(face, layout, script, dir, feats, ff, legacy.has_legacy() || !ff.kern_table.empty(), plan_lang);

        ot::Buffer b;
        b.info.reserve((end - begin) + 8);
        b.direction = dir;
        for (std::size_t k = begin; k < end; ++k) {
            ot::GlyphInfo gi;
            gi.codepoint = cps[k];
            gi.cluster = at[k];
            b.info.push_back(gi);
        }
        ot::shape(*plan, layout, ff, b, feats, begin == 0);

        // Shaped output is visual; store logically (reverse RTL runs back).
        if (dir == ot::Direction::rtl) b.reverse();
        // CoreText's emoji box widens the advance with the image: the pen
        // moves ceil(box * em + tracking) (measured, every size).
        float emoji_pt = params.size_px;
        for (std::uint8_t a = 0; a < params.axis_count; ++a)
            if (params.axes[a].tag == ot::tag("opsz")) emoji_pt = params.axes[a].value;
        const Face::BitmapBox ebox = face.bitmap_box(emoji_pt);
        const bool emoji_box = ebox.scale != 1.0f || ebox.bottom != 0.0f;
        const auto fi = static_cast<std::uint16_t>(num::min<std::size_t>(face_idx, 65535));
        // The tofu face (last_resort.hpp) draws a labelled box for what no font
        // has; the glyph is visible, but it is still a missing character.
        const bool tofu = face.family() == "mayag Tofu";
        for (std::size_t k = 0; k < b.len(); ++k) {
            const auto& gi = b.info[k];
            const auto& gp = b.pos[k];
            ShapedGlyph g;
            g.glyph_id = gi.gid;
            g.cluster = gi.cluster;
            g.face_index = fi;
            g.missing = (gi.gid == 0 || tofu) && !ot::is_default_ignorable(gi);
            g.advance = gp.x_advance * scale;
            g.offset = Vec2{gp.x_offset * scale, -gp.y_offset * scale};   // y-up font units -> y-down px
            if (emoji_box && gp.x_advance != 0.0f) {
                // CoreText's emoji advance: the image width plus tracking,
                // rounded to whole pixels with a bias that fades out between
                // 21 and 25 pt (fitted to CTRunGetAdvances, 8..160 pt).
                const float bias = 0.37f * std::clamp((25.0f - emoji_pt) / 4.0f, 0.0f, 1.0f);
                const float untracked = gp.x_advance - ff.tracking;
                g.advance = std::round(untracked * scale * ebox.scale + track + bias) + params.letter_spacing;
            }
            g.level = level;
            g.run = run_id;
            out.width += g.advance;
            out.glyphs.push_back(g);
        }
    }

    /// Plans are cached per (face instance, script, direction, features).
    std::shared_ptr<const ot::ShapePlan> plan_for(const Face& face, const ot::Layout& layout, ucd::Script script,
                                                  ot::Direction dir, const std::vector<ot::Feature>& feats,
                                                  const ot::FontFuncs& ff, bool has_kern,
                                                  std::span<const std::uint32_t> languages = {}) const {
        std::uint64_t key = face.id();
        key = key * 1000003u + static_cast<std::uint64_t>(script);
        key = key * 31u + static_cast<std::uint64_t>(dir);
        for (std::uint32_t l : languages) key = key * 1000003u + l;
        for (const auto& f : feats) key = key * 1000003u + (std::uint64_t{f.tag} << 8 | f.value);
        if (auto hit = plans_.read([](const PlanMap& m, std::uint64_t k) -> std::optional<PlanRef> {
                if (auto it = m.find(k); it != m.end()) return it->second;
                return std::nullopt;
            }, key))
            return hit->plan;
        auto plan = std::make_shared<const ot::ShapePlan>(
            ot::compile_plan(layout, script, dir, languages, feats, ff, has_kern, face.file().has_table(ot::tag("kerx")),
                             face.file().table(ot::tag("morx"))));
        return plans_.with([](PlanMap& m, std::uint64_t k, PlanRef p) {
            if (m.size() > 512) m.clear();
            return m.emplace(k, std::move(p)).first->second;
        }, key, PlanRef{std::move(plan)}).plan;
    }
    using PlanRef = detail::FrozenPlan;
    using PlanMap = std::unordered_map<std::uint64_t, PlanRef>;
    mutable Cell<PlanMap> plans_;

  public:

    // ── glyph rasterisation and caching ─────────────────────────────────

    /// Fetch (rasterising on demand) the atlas entry for a glyph. `weight`
    /// drives the wght axis; `axes` carries any further variable-font axis
    /// overrides (opsz, wdth, ...) so the raster matches the shaped run.
    /// Horizontal positions a coverage glyph is rasterised at, per pixel.
    /// A bitmap glyph must land on the integer grid to stay sharp (a
    /// fractional destination makes every texel straddle two pixels and the
    /// bilinear fetch blurs it), but snapping the PEN to whole pixels moves
    /// each glyph up to half a pixel from where the shaper put it, and the
    /// eye reads that as uneven spacing ("rn" crowding, "il" gaps). So the
    /// glyph is rasterised with the pen's fraction baked into its outline and
    /// drawn at the integer part: sharp texels AND placement on the grid the
    /// shaper asked for.
    ///
    /// How finely: exactly as CoreGraphics quantises glyph positions
    /// (CGContextSetShouldSubpixelQuantizeFonts, the macOS default), measured
    /// by drawing a glyph at every 1/96 px offset and finding where its ink
    /// jumps: the fraction is FLOORED to 1/N px with N = 1 + floor(100 / 3s)
    /// for an s px font, at most 5 -- quarters below 11.1 px, thirds to
    /// 16.7 px, halves to 33.3 px, whole pixels above. Rounding to quarters
    /// at every size (Skia's choice) put every SF glyph ~0.15 px right of
    /// where macOS draws it.
    static constexpr int max_subpixel_phases = 5;

    /// Glyph sizes are cached and rasterised in 1/64 px steps (see
    /// glyph(): quarter-pixel buckets moved edges visibly against macOS).
    /// One encode/decode pair, used by the cache key, the rasteriser and the
    /// merged-run hash, so they cannot round differently.
    static constexpr float size_steps_per_px = 64.0f;
    [[nodiscard]] static std::uint32_t size_bucket_of(float size_px) noexcept {
        return static_cast<std::uint32_t>(num::clamp(num::round(size_px * size_steps_per_px), 1.0f, 16777216.0f));
    }
    [[nodiscard]] static float size_of_bucket(std::uint32_t bucket) noexcept {
        return static_cast<float>(bucket) / size_steps_per_px;
    }
    [[nodiscard]] static int subpixel_phases_for(float size_px) noexcept {
        if (!(size_px > 0.0f)) return 1;
        const int n = 1 + static_cast<int>(std::floor(100.0f / (3.0f * size_px) + 1e-4f));
        return std::clamp(n, 1, max_subpixel_phases);
    }

    /// Split a pen x into the integer pixel a coverage glyph is drawn at and
    /// the phase (0..phases-1, in 1/phases px) it must be rasterised with.
    /// CoreGraphics adds 0.001 px before flooring (measured: at 12 px the
    /// 1/3 boundary sits at x = k + 0.33233, the next pixel starts at
    /// k + 0.999), so a pen at 18.66601 — an advance sum a hair under 2/3 —
    /// lands in phase 2 as on macOS, not phase 1.
    struct PenSplit { float pixel; int phase; };
    [[nodiscard]] static PenSplit split_pen(float x, int phases) noexcept {
        phases = std::clamp(phases, 1, max_subpixel_phases);
        const double xb = static_cast<double>(x) + 0.001;
        const double pixel = std::floor(xb);
        const int phase = static_cast<int>(std::floor((xb - pixel) * static_cast<double>(phases)));
        return {static_cast<float>(pixel), std::clamp(phase, 0, phases - 1)};
    }

    /// One glyph of a merged run: its glyph id and its pen position RELATIVE
    /// to the run's first glyph pen, in device px.
    struct MergedGlyph { std::uint16_t gid; Vec2 pos; };

    /// A run of glyphs CoreText draws as ONE bitmap run (Face::merge_mode):
    /// every glyph rasterised exactly as glyph() would (same phase, smoothing,
    /// hint), then combined per pixel with max() into one entry whose origin
    /// is the first glyph's whole-pixel pen. Cached by the run's content.
    [[nodiscard]] const CachedGlyph* merged_run(std::size_t face_index, std::span<const MergedGlyph> run, float first_pen_x,
                                                float size_px, float weight, std::span<const ShapeParams::Axis> axes,
                                                bool italic, int smoothing) {
        if (face_index >= faces_.size() || run.empty()) return nullptr;
        const int phases = subpixel_phases_for(size_px);
        std::uint64_t h = 1469598103934665603ull;
        const auto mix = [&](std::uint64_t v) { h ^= v; h *= 1099511628211ull; };
        struct Piece { const CachedGlyph* g; int px_x; int px_y; };
        std::vector<Piece> pieces;
        pieces.reserve(run.size());
        const auto base = split_pen(first_pen_x, phases);
        mix(static_cast<std::uint64_t>(base.phase));
        mix(static_cast<std::uint64_t>(size_bucket_of(size_px)));
        mix(static_cast<std::uint64_t>(smoothing));
        for (const auto& m : run) {
            const auto sp = split_pen(first_pen_x + m.pos.x, phases);
            const CachedGlyph* g = glyph(face_index, m.gid, size_px, weight, axes, italic, sp.phase, smoothing);
            if (g == nullptr || g->is_lcd) return nullptr;   // merged runs are greyscale
            const int dx = static_cast<int>(sp.pixel - base.pixel);
            const int dy = static_cast<int>(std::lround(m.pos.y));
            pieces.push_back({g, dx, dy});
            mix(m.gid);
            mix(static_cast<std::uint64_t>(static_cast<std::int64_t>(dx) + 65536) << 8 | static_cast<std::uint64_t>(sp.phase));
            mix(static_cast<std::uint64_t>(dy + 4096));
        }
        GlyphKey key;
        key.face_id = instance_for(face_index, weight, axes, italic)->id();   // the run's instance, not the base
        key.glyph_id = static_cast<std::uint16_t>(h);
        key.size_bucket = static_cast<std::uint32_t>(h >> 16);
        key.flags = static_cast<std::uint16_t>(0x8000u | ((h >> 48) & 0x7fffu));
        if (const CachedGlyph* hit = atlas_.find(key)) return hit;
        float l = 1e9f, t = 1e9f, r = -1e9f, b = -1e9f;
        for (const auto& p : pieces) {
            if (p.g->size.x <= 0.0f) continue;
            l = num::min(l, static_cast<float>(p.px_x) + p.g->bearing.x);
            t = num::min(t, static_cast<float>(p.px_y) + p.g->bearing.y);
            r = num::max(r, static_cast<float>(p.px_x) + p.g->bearing.x + p.g->size.x);
            b = num::max(b, static_cast<float>(p.px_y) + p.g->bearing.y + p.g->size.y);
        }
        if (r <= l || b <= t) return nullptr;
        const int W = static_cast<int>(r - l), H = static_cast<int>(b - t);
        Bitmap out{W, H};
        // The atlas may move glyphs while inserting; copy all pieces' pixels
        // first (they are resident: just looked up).
        const auto& pix = atlas_.pixels();
        const int aw = atlas_.width();
        for (const auto& p : pieces) {
            if (p.g->size.x <= 0.0f) continue;
            const int ox = static_cast<int>(static_cast<float>(p.px_x) + p.g->bearing.x - l);
            const int oy = static_cast<int>(static_cast<float>(p.px_y) + p.g->bearing.y - t);
            const int ax = static_cast<int>(p.g->atlas_rect.left()), ay = static_cast<int>(p.g->atlas_rect.top());
            for (int y = 0; y < static_cast<int>(p.g->size.y); ++y)
                for (int x = 0; x < static_cast<int>(p.g->size.x); ++x) {
                    const std::uint8_t v = pix[static_cast<std::size_t>((ay + y) * aw + ax + x)];
                    std::uint8_t& d = out.pixels[static_cast<std::size_t>((oy + y) * W + ox + x)];
                    d = std::max(d, v);
                }
        }
        return atlas_.insert(key, out, Vec2{l, t}, 0.0f, pieces.front().g->raster_scale, 0.0f, false);
    }

    [[nodiscard]] const CachedGlyph* glyph(std::size_t face_index, std::uint16_t gid,
                                           float size_px, float weight = 400.0f,
                                           std::span<const ShapeParams::Axis> axes = {},
                                           bool italic = false, int x_phase = 0,
                                           int smoothing = 4) {
        if (face_index >= faces_.size()) return nullptr;
        const Frozen<Face> inst = instance_for(face_index, weight, axes, italic);
        const Face& face = *inst;

        const bool use_sdf = should_use_sdf(size_px);
        // Phases only mean something for outline coverage: an SDF is resampled
        // anyway, and colour bitmaps are scaled images.
        if (use_sdf || face.is_color() || face.has_colr(gid)) x_phase = 0;
        x_phase = std::clamp(x_phase, 0, subpixel_phases_for(size_px) - 1);
        // The smoothing level only changes coverage rasters (SDF growth is
        // applied per draw).
        if (use_sdf || face.is_color() || face.has_colr(gid) || config_.smoothing <= 0.0f)
            smoothing = 0;
        smoothing = std::clamp(smoothing, 0, 4);

        GlyphKey key;
        key.face_id  = face.id();
        key.glyph_id = gid;
        // The payoff of SDF: sizes share a raster. Entries are made in TIERS
        // (sdf_raster_px, sqrt(2) apart), so a field is minified rather than
        // magnified up to 4x the base raster, while a page with ten type
        // sizes still rasterises each glyph only a few times.
        // Bitmap entries are rasterised for the size they are drawn at, to
        // 1/64 px: CoreGraphics renders the exact size, and quarter-pixel
        // buckets moved edges by up to 0.04 px at body sizes (a dash's top
        // edge steps 0.08 px per 0.25 px of size), visible as coverage
        // steps against macOS. UIs use a handful of sizes, so the cache
        // cost is nil.
        const float sdf_px = use_sdf ? sdf_raster_px(size_px) : 0.0f;
        key.size_bucket = use_sdf
            ? static_cast<std::uint32_t>(sdf_px)
            : size_bucket_of(size_px);
        // Synthesise italic by shearing when the font can't slant itself
        // (static faces, or variable faces with no slnt/ital axis). Variable
        // faces WITH a slant axis already did it for real in their instance (instance_for),
        // so we must not shear those on top. Fallback faces (SF Arabic, PingFang
        // under an italic SF run) stay upright on macOS, as CoreText draws
        // them; browsers and Pango shear them, which is the portable default.
        const bool fallback_face = face_index != 0 && !is_sibling_of(0, face_index);
        const bool synth_italic = italic && !face.has_slant_axis() && !face.is_italic() &&
                                  (!fallback_face || config_.oblique_fallback);

        // Synthesise bold by emboldening the coverage when the font can't reach
        // the requested weight itself — a static face (no wght axis) asked for
        // >= semibold, or a variable face past its wght-axis max. Variable
        // faces that CAN reach the weight already did it for real via the axis.
        const bool synth_bold = weight >= 600.0f && !face.can_reach_weight(weight);

        key.flags = use_sdf ? glyph_flags::sdf : glyph_flags::none;
        if (synth_italic) key.flags |= glyph_flags::synthetic_italic;
        if (synth_bold)   key.flags |= glyph_flags::synthetic_bold;
        // Subpixel coverage: plain outline glyphs only.
        const bool use_lcd = config_.lcd != LcdMode::off && !use_sdf && !synth_bold && !config_.native_raster &&
                             !face.is_color() && !face.has_colr(gid);
        if (use_lcd) key.flags |= glyph_flags::lcd | (config_.lcd == LcdMode::bgr ? glyph_flags::lcd_bgr : 0);
        key.flags |= glyph_flags::encode_phase(x_phase);
        key.flags |= glyph_flags::encode_smoothing(smoothing);
        // CoreGraphics' vertical autohint: only at integer device ppem 7-18
        // and only for outline coverage.
        std::optional<cg_autohint::Transform> hint;
        if (config_.cg_autohint && !use_sdf && !face.is_color() && !face.has_colr(gid)) {
            if (const auto m = face.cg_hint_metrics()) {
                double stem = apple::autohint_stem(face.file().postscript_name());
                // Fonts this Mac's registry snapshot doesn't know (user-installed
                // OpenType/CFF): libFontParser serves StdHW, rescaled to 1000 upem.
                if (stem <= 0.0)
                    if (const float hw = face.cff_std_hw(); hw > 0.0f)
                        stem = std::round(static_cast<double>(hw) * 1000.0 / face.units_per_em());
                hint = cg_autohint::create(static_cast<double>(size_px), face.units_per_em(), static_cast<double>(m->xh),
                                           static_cast<double>(m->cap), static_cast<double>(m->asc),
                                           stem, static_cast<double>(smoothing_px(size_px, smoothing)),
                                           config_.centred ? cg_autohint::Targets::nearest
                                                           : cg_autohint::Targets::coregraphics);
            }
        }
        if (hint) key.flags |= glyph_flags::cg_hinted;

        // The OS rasteriser (os_raster: DirectWrite on Windows, none
        // elsewhere): its own coverage for an ordinary outline glyph of a
        // file-backed static face. Everything else -- SDF tiers, colour
        // glyphs, synthetic bold/italic, variable faces, in-memory faces --
        // keeps mayag's rasteriser below. One path on every platform.
        os_raster::FaceRef native_face;
        if (config_.native_raster && !use_sdf && !synth_italic && !synth_bold && !face.is_color() &&
            !face.has_colr(gid)) {
            native_face = face.os_face();
            if (native_face) key.flags |= glyph_flags::native;
        }

        if (const CachedGlyph* hit = atlas_.find(key)) return hit;

        // Not in the atlas: rasterising it is the expensive part. Over a
        // flood's budget it waits for a later frame (set_raster_budget).
        if (raster_budget_ > 0.0 && raster_spent_ >= raster_budget_) { ++deferred_; return nullptr; }
        struct Spend {
            double& spent;
            std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
            ~Spend() { spent += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(); }
        } spend{raster_spent_};

        if (native_face) {
            const float phase = static_cast<float>(x_phase) / static_cast<float>(subpixel_phases_for(size_px));
            const float quantised = size_of_bucket(key.size_bucket);
            if (auto g = os_raster::rasterize(native_face, gid, quantised, phase))
                return atlas_.insert(key, g->bitmap, g->offset, face.advance(gid, size_px), face.scale_for(quantised),
                                     0.0f, false, /*is_native=*/true);
            key.flags &= static_cast<std::uint16_t>(~glyph_flags::native);   // fall through to our own raster
            if (const CachedGlyph* hit = atlas_.find(key)) return hit;
        }

        Outline o = face.outline(gid);
        if (synth_italic) {
            // Shear ~12deg: x' = x + shear * y (font units, y-up), pivoting on
            // the baseline so ascenders lean right and descenders left — the
            // classic faux-oblique every browser falls back to.
            constexpr float shear = 0.2125f;   // tan(12deg)
            o.transform(Affine{1.0f, 0.0f, shear, 1.0f, 0.0f, 0.0f});
        }
        const float advance = face.advance(gid, size_px);

        // Colour glyph (emoji): the face has no outline, but a CBDT/sbix
        // strike. Decode it, scale the strike to the requested size, and pack
        // it into the atlas's RGBA plane. Marked is_color so the renderer
        // emits an untinted colour-glyph quad.
        if (face.has_colr(gid)) {
            // Vector colour glyph: render at native size (crisp at any scale),
            // no strike rescale. Palette index 0xFFFF resolves to black here;
            // the emit path tints colour glyphs by alpha only, so real palette
            // colours pass through untouched.
            const ColorBitmap cb = face.render_colr(gid, size_px, colr::Rgba{0, 0, 0, 255});
            if (cb.valid()) {
                // bearing_y is px ABOVE the baseline (positive up); the emit
                // path expects y-down, so negate it like the CBDT path.
                const Vec2 bearing{cb.bearing_x, -cb.bearing_y};
                return atlas_.insert_color(key, cb.rgba.data(), cb.width, cb.height,
                                           bearing, advance);
            }
            // Empty COLR render (e.g. all-empty layers) — fall through.
        }

        if (face.is_color()) {
            // Strike for the size it will be DRAWN at (device px, emoji box
            // included): HarfBuzz's smallest-strike-at-least rule.
            float want_pt = size_px;
            for (const auto& ax : axes) if (ax.tag == ot::tag("opsz")) want_pt = ax.value;
            const int want_ppem = static_cast<int>(std::ceil(size_px * face.bitmap_box(want_pt).scale));
            ColorBitmap cb = color_bitmap_for(face.file(), gid, want_ppem);
            if (cb.valid()) {
                // The strike is authored at cb.ppem px/em; scale it so the em
                // matches the requested size_px -- times CoreText's emoji box
                // (Face::bitmap_box) at the logical point size.
                float pt = size_px;
                for (const auto& ax : axes) if (ax.tag == ot::tag("opsz")) pt = ax.value;
                const Face::BitmapBox box = face.bitmap_box(pt);
                const float scale = (cb.ppem > 0 ? size_px / static_cast<float>(cb.ppem) : 1.0f) * box.scale;
                const int dw = std::max(1, static_cast<int>(static_cast<float>(cb.width) * scale + 0.5f));
                const int dh = std::max(1, static_cast<int>(static_cast<float>(cb.height) * scale + 0.5f));
                std::vector<std::uint8_t> scaled;
                const std::uint8_t* pixels = cb.rgba.data();
                if (dw != cb.width || dh != cb.height) {
                    scaled = scale_rgba(cb.rgba, cb.width, cb.height, dw, dh);
                    pixels = scaled.data();
                }
                // Emoji sit on the baseline. CBDT bearingY is the height of
                // the bitmap ABOVE the baseline (positive up); mayag's dst is
                // pen.y + bearing.y with y growing DOWN, so the top of the
                // bitmap is at -bearingY from the pen. bearingX is a normal
                // left offset. CoreText's emoji box moves the bottom to
                // box.bottom em and centres the image in its tracked advance.
                Vec2 bearing{cb.bearing_x * scale, -cb.bearing_y * scale};
                if (int xb = 0, yb = 0, w = 0, h = 0; box.scale == 1.0f && box.bottom == 0.0f && face.pictures_only() && face.extents(gid, xb, yb, w, h)) {
                    const float k = face.scale_for(size_px);   // (as FreeType places them)
                    bearing.x += static_cast<float>(xb) * k;
                    bearing.y -= static_cast<float>(yb + h) * k;
                }
                if (box.scale != 1.0f || box.bottom != 0.0f) {
                    // CoreText puts the image's bottom on a whole pixel,
                    // rounding half up (y-up): -2.5 px at 10 pt draws at -2,
                    // so emoji at 10 and 14 pt sat a pixel low without it.
                    bearing.y = -(static_cast<float>(dh) + std::floor(box.bottom * size_px + 0.5f));
                    bearing.x += face.tracking(pt, size_px) * 0.4f * box.scale;   // CoreText, measured
                }
                return atlas_.insert_color(key, pixels, dw, dh, bearing, advance);
            }
            // No usable strike: a face with outlines draws the outline (a
            // colour face's text glyphs); a bitmap-only one caches a blank so
            // we stop retrying.
            if (o.empty() || face.pictures_only()) return atlas_.insert(key, Bitmap{}, Vec2{}, advance, 1.0f, 0.0f, false);
        }

        if (o.empty()) {
            // Blank (space) — cache the metrics so we stop re-checking.
            return atlas_.insert(key, Bitmap{}, Vec2{}, advance, 1.0f, 0.0f, use_sdf);
        }

        if (use_sdf) {
            const float raster_scale = face.scale_for(sdf_px);
            // Faux-bold in the SDF path: thicken the outline by ~3% of the
            // raster size, matching the coverage path so bold looks the same
            // on both sides of the SDF threshold.
            const float embolden_px = synth_bold
                ? num::max(sdf_px * 0.03f, 1.0f) : 0.0f;
            // Spread: the base tier also serves pure-SDF mode down to tiny
            // sizes (one display px spans many texels), so it keeps the
            // configured spread. Higher tiers are only ever minified by up to
            // sqrt(2) (or magnified past the top tier), so +-3 texels covers
            // the smoothing growth and the edge band, and the 8-bit field gets
            // ~3x finer steps (0.067 -> 0.024 texels at the 68 px tier),
            // which is visible as edge error against CoreText.
            const float base_px = num::max(config_.sdf_raster_size, 1.0f);
            const float spread = sdf_px <= base_px + 0.5f ? config_.sdf_spread : num::max(3.0f, embolden_px + 2.0f);
            // Flatten as CoreGraphics would at the tier's typical display
            // size: thresholds are 0.8 / k device px, with k = display/field
            // scale, here the tier's geometric mean 2^-1/4 (fields serve
            // k in (1/sqrt2, 1]). Flattening the true curve instead left
            // large SDF text ~1.5% off CoreText along every arch.
            const float flat = config_.cg_flattening ? -std::exp2(0.25f) : 0.02f;
            // Font smoothing baked into the geometry on tiers above the base:
            // CoreGraphics' dilation (cg_autohint::dilate) at the saturated
            // 0.3 display px, scaled to field px at the tier's mean k. emit()
            // applies only the remainder as a threshold shift.
            const float baked = sdf_baked_growth_field(sdf_px);
            Outline fo = o;
            fo.transform(Affine{raster_scale, 0.0f, 0.0f, raster_scale, 0.0f, 0.0f});
            if (baked > 0.0f) {
                fo = cg_autohint::dilate(fo, baked, baked);
                if (config_.centred) fo.transform(Affine{1.0f, 0.0f, 0.0f, 1.0f, 0.0f, -baked});   // grown evenly
            }
            auto r = rasterize_sdf(fo, 1.0f, spread, 2, embolden_px, /*chebyshev=*/false, flat);
            return atlas_.insert(key, r.bitmap, r.offset, advance,
                                 raster_scale, spread, true);
        }

        // Rasterise at the size the KEY represents, not the raw request, so
        // two calls that share a cache slot also share identical pixels.
        const float quantised = size_of_bucket(key.size_bucket);
        const float scale = face.scale_for(quantised);
        const float grow = smoothing_px(quantised, smoothing);
        // macOS's glyph pipeline, in device px (y up): the font-smoothing
        // dilation (cg_autohint::dilate: each curve piece translated by a
        // corner of [-g, g] x [0, 2g]), then the vertical autohint at integer
        // ppem 7-18, then flattening the CoreGraphics way and exact-area
        // coverage. Each step is ported from CoreGraphics.
        o.transform(Affine{scale, 0.0f, 0.0f, scale, 0.0f, 0.0f});
        if (grow > 0.0f) o = cg_autohint::dilate(o, grow, grow);
        if (hint) {
            o.map_points([&](Vec2 p) {
                return Vec2{p.x, static_cast<float>(hint->apply(static_cast<double>(p.y)))};
            });
        }
        // The dilation grew the outline by [0, 2g] in y: centred, the glyph
        // moves back down by g so it grows equally above and below.
        if (config_.centred && grow > 0.0f) o.transform(Affine{1.0f, 0.0f, 0.0f, 1.0f, 0.0f, -grow});
        if (x_phase != 0) {
            // Bake the pen's fraction into the outline. rasterize() floors
            // the bounds, so the bitmap's offset stays integral and the shift
            // lands in the coverage, where it belongs.
            const float dx = static_cast<float>(x_phase) / static_cast<float>(subpixel_phases_for(size_px));
            o.transform(Affine{1.0f, 0.0f, 0.0f, 1.0f, dx, 0.0f});
        }
        if (use_lcd) {
            auto r = rasterize_lcd(o, config_.lcd == LcdMode::bgr);
            return atlas_.insert(key, r.bitmap, r.offset, advance, scale, 0.0f, false, false, /*is_lcd=*/true);
        }
        auto r = rasterize(o, 1.0f, 1, config_.cg_flattening ? cg_glyph_flattening : 0.02f);   // exact to ~1/255: FreeType agrees within 0.1% ink (tools/ft_compare.cpp)
        if (synth_bold) {
            // Emboldening grows the bitmap by `pad` on every side; keep the
            // glyph visually centred by shifting the offset back by the same.
            const float strength = num::max(quantised * 0.03f, 0.6f);   // ~stem +6%
            const int pad = static_cast<int>(num::ceil(strength));
            r.bitmap = embolden(r.bitmap, strength);
            r.offset -= Vec2{static_cast<float>(pad), static_cast<float>(pad)};
        }
        return atlas_.insert(key, r.bitmap, r.offset, advance, scale, 0.0f, false);
    }


    /// The `trak` tracking for one glyph of `face` at these params. Tracking
    /// is chosen by POINT size, i.e. the logical size, which the shaper only
    /// sees as the optical-size axis: shape_params_of and the painter both pin
    /// opsz to the logical size before scaling to device pixels. Without an
    /// opsz pin, size_px is the best guess (the 1x case).
    [[nodiscard]] static float tracking_px(const Face& face, const ShapeParams& params) noexcept {
        float pt = params.size_px;
        for (std::uint8_t a = 0; a < params.axis_count; ++a)
            if (params.axes[a].tag == ot::tag("opsz")) pt = params.axes[a].value;
        return face.tracking(pt, params.size_px);
    }

    /// Font-smoothing growth per side, in device pixels, for a glyph drawn
    /// at `size_px` at smoothing `level` (0..4, smoothing_level): exactly
    /// CoreGraphics' min(0.3, (0.0058 + 0.0025 * level) * size), scaled by
    /// FontConfig::smoothing / 0.3 so 0 turns it off.
    [[nodiscard]] float smoothing_px(float size_px, int level = 4) const noexcept {
        if (config_.smoothing <= 0.0f) return 0.0f;
        constexpr float cg_max = static_cast<float>(cg_autohint::kSmoothingMax);
        const float g = static_cast<float>(cg_autohint::smoothing_growth(static_cast<double>(size_px), std::clamp(level, 0, 4)));
        return g * (config_.smoothing / cg_max);
    }

    /// CoreGraphics' font-smoothing level for text drawn in `c`: the colour's
    /// linear-light luminance (BT.709 weights on decoded sRGB) in quarters,
    /// round(4 L) — 0 for black, 4 for white (fitted on 72 colours against
    /// CGFontGetDefaultDilationParameters: no mismatch). The background
    /// plays no part.
    [[nodiscard]] static int smoothing_level(Color<Srgb> c) noexcept {
        const auto lin = [](float v) { return ::mayag::detail::srgb_to_linear(v); };   // core/color.hpp
        const float l = 0.2126f * lin(c.c0) + 0.7152f * lin(c.c1) + 0.0722f * lin(c.c2);
        return std::clamp(static_cast<int>(std::lround(4.0f * l)), 0, 4);
    }

    [[nodiscard]] bool should_use_sdf(float size_px) const noexcept {
        switch (config_.mode) {
            case RenderMode::bitmap: return false;
            case RenderMode::sdf:    return true;
            case RenderMode::hybrid: return size_px >= config_.sdf_threshold;
        }
        return false;
    }

  public:
    [[nodiscard]] bool should_use_sdf_public(float size_px) const noexcept { return should_use_sdf(size_px); }

    /// Smoothing growth baked into an SDF tier's geometry, in FIELD px: 0 on
    /// the base tier (it serves arbitrarily small sizes, whose growth varies
    /// with size and colour), else the saturated 0.3 px at the tier's mean
    /// display/field scale 2^-1/4. Sizes above the base tier are past
    /// 0.3 / 0.0058 = 51.7 px for all but the darkest text between 48.5 and
    /// 51.7 px, where emit()'s remainder shift (negative) corrects it.
    [[nodiscard]] float sdf_baked_growth_field(float tier_px) const noexcept {
        if (config_.smoothing <= 0.0f || tier_px <= num::max(config_.sdf_raster_size, 1.0f) + 0.5f) return 0.0f;
        return config_.smoothing * std::exp2(0.25f);
    }

    /// The pixel size an SDF entry for text drawn at `size_px` is rasterised
    /// at: sdf_raster_size stepped up by sqrt(2) (48, 68, 96, 136, 192 by
    /// default) to the first tier at least as large as the drawn size, so
    /// fields are only ever minified, up to 4x the base; past that the top
    /// tier is magnified. A field magnified 4x blurred the ~1 texel strokes
    /// of dense CJK (龘) into grey bars and shifted thin features.
    [[nodiscard]] float sdf_raster_px(float size_px) const noexcept {
        const float base = num::max(config_.sdf_raster_size, 1.0f);
        float px = base;
        for (int i = 0; i < 4 && size_px > px + 0.5f; ++i)
            px = num::round(base * std::exp2(static_cast<float>(i + 1) * 0.5f));
        return px;
    }

  private:
    FontConfig                          config_;
    Atlas                               atlas_;
    double                              raster_budget_ = 0.0;   ///< ms a frame may rasterise (set_raster_budget)
    double                              raster_spent_ = 0.0;    ///< ...spent this frame
    std::uint64_t                       deferred_ = 0;          ///< glyphs skipped for it, ever
    std::vector<std::shared_ptr<Face>>  faces_;
    /// Variable-face instances by (face, axis values): see instance_for.
    struct InstanceKey {
        std::size_t                                  face = 0;
        std::vector<std::pair<std::uint32_t, float>> vals;
        bool operator==(const InstanceKey&) const = default;
    };
    struct InstanceHash {
        std::size_t operator()(const InstanceKey& k) const noexcept {
            std::size_t h = k.face * 0x9E3779B97F4A7C15ull;
            for (const auto& [t, v] : k.vals) h = (h ^ (std::size_t{t} * 31u + std::hash<float>{}(v))) * 0x100000001B3ull;
            return h;
        }
    };
    using InstanceMap = std::unordered_map<InstanceKey, Frozen<Face>, InstanceHash>;
    mutable Cell<InstanceMap> instances_;
    std::vector<std::vector<std::array<char32_t, 2>>> limits_;   ///< per face; empty = unlimited
    struct Preferred { char32_t lo, hi; std::size_t face; };
    std::vector<Preferred> preferred_;   ///< sorted by lo
    [[nodiscard]] std::size_t preferred_face(char32_t cp) const noexcept {
        if (preferred_.empty()) return static_cast<std::size_t>(-1);
        auto it = std::upper_bound(preferred_.begin(), preferred_.end(), cp,
                                   [](char32_t c, const Preferred& p) { return c < p.lo; });
        if (it == preferred_.begin()) return static_cast<std::size_t>(-1);
        --it;
        return cp <= it->hi ? it->face : static_cast<std::size_t>(-1);
    }

    // Shape cache: keyed by text + every ShapeParams field, aged by frame.
    struct ShapeKey {
        std::uint64_t hash;
        std::string   text;
        ShapeParams   params;
    };
    struct ShapeProbe {
        std::uint64_t      hash;
        std::string_view   text;
        const ShapeParams* params;
    };
    struct ShapeEntry {
        ShapedRun     run;
        std::uint64_t last_used = 0;
    };
    static bool same_params(const ShapeParams& a, const ShapeParams& b) noexcept {
        if (a.size_px != b.size_px || a.letter_spacing != b.letter_spacing || a.kerning != b.kerning ||
            a.ligatures != b.ligatures || a.weight != b.weight || a.italic != b.italic ||
            a.axis_count != b.axis_count || a.languages != b.languages || a.family != b.family || a.cell_px != b.cell_px)
            return false;
        for (std::uint8_t i = 0; i < a.axis_count; ++i)
            if (a.axes[i].tag != b.axes[i].tag || a.axes[i].value != b.axes[i].value) return false;
        return true;
    }
    struct ShapeHash {
        using is_transparent = void;
        std::size_t operator()(const ShapeKey& k) const noexcept { return k.hash; }
        std::size_t operator()(const ShapeProbe& k) const noexcept { return k.hash; }
    };
    struct ShapeEq {
        using is_transparent = void;
        bool operator()(const ShapeKey& a, const ShapeKey& b) const noexcept {
            return a.hash == b.hash && a.text == b.text && same_params(a.params, b.params);
        }
        bool operator()(const ShapeProbe& a, const ShapeKey& b) const noexcept {
            return a.hash == b.hash && a.text == b.text && same_params(*a.params, b.params);
        }
        bool operator()(const ShapeKey& a, const ShapeProbe& b) const noexcept { return (*this)(b, a); }
    };
    static std::uint64_t shape_hash(std::string_view s, const ShapeParams& p) noexcept {
        std::uint64_t h = 0xcbf29ce484222325ull;
        const auto mix = [&h](std::uint64_t v) { h = (h ^ v) * 0x100000001b3ull; h ^= h >> 29; };
        std::size_t i = 0;
        for (; i + 8 <= s.size(); i += 8) { std::uint64_t w; std::memcpy(&w, s.data() + i, 8); mix(w); }
        std::uint64_t tail = 0;
        if (i < s.size()) std::memcpy(&tail, s.data() + i, s.size() - i);   // an empty view's data() may be null
        mix(tail ^ (static_cast<std::uint64_t>(s.size()) << 56));
        const auto bits = [](float f) { std::uint32_t u; std::memcpy(&u, &f, 4); return std::uint64_t{u}; };
        mix(bits(p.size_px) | bits(p.weight) << 32);
        mix(bits(p.cell_px));
        mix(bits(p.letter_spacing) | std::uint64_t{p.kerning} << 32 | std::uint64_t{p.ligatures} << 33 |
            std::uint64_t{p.italic} << 34 | std::uint64_t{p.axis_count} << 40 |
            std::uint64_t{index_of(p.family)} << 48);
        for (std::uint8_t a = 0; a < p.axis_count; ++a) mix(p.axes[a].tag | bits(p.axes[a].value) << 32);
        for (const std::uint32_t l : p.languages) if (l) mix(l);
        return h;
    }
    static constexpr std::size_t kMaxShapes = 1u << 15;
    /// Shaped runs by (text, params), with the frame each was last used in.
    struct ShapeCache {
        std::unordered_map<ShapeKey, ShapeEntry, ShapeHash, ShapeEq> map;
        std::uint64_t frame = 0;
        // Drop runs not used since `now - ttl` (the whole cache when full).
        void evict(std::uint64_t now, std::uint64_t ttl) {
            if (map.size() >= kMaxShapes) ttl = 0;
            std::erase_if(map, [&](const auto& kv) { return kv.second.last_used + ttl < now; });
        }
    };
    mutable Cell<ShapeCache> shapes_;

    struct Sibling { std::size_t of, at; std::uint16_t weight; bool italic; float min_pt = 0.0f; };
    std::vector<Sibling> siblings_;
    [[nodiscard]] bool is_sibling(std::size_t i) const noexcept {
        for (const auto& s : siblings_) if (s.at == i) return true;
        return false;
    }

    /// Faces assigned to a family role, and which face plays each role.
    std::vector<std::size_t> exclusive_;
    mutable Cell<std::uint64_t> generation_;   ///< bumped when faces or their order change
    mutable Cell<bool>          drawing_;      ///< a DrawLease is held
    std::array<std::string, font_family_count> family_names_{};   ///< see family_name()
    std::array<std::vector<FeatureSetting>, font_family_count> family_features_{};   ///< see set_features()
    std::array<std::vector<std::size_t>, font_family_count> family_fallbacks_{};    ///< see set_family_fallbacks()
    std::array<std::size_t, font_family_count> family_face_ = [] {
        std::array<std::size_t, font_family_count> a{};
        a.fill(static_cast<std::size_t>(-1));
        return a;
    }();
    /// A face that only ever stands in for another (a sibling weight) or
    /// plays a role (add_family): never part of the generic fallback chain.
    [[nodiscard]] bool stands_in(std::size_t i) const noexcept {
        if (!siblings_.empty() && is_sibling(i)) return true;
        for (const std::size_t e : exclusive_) if (e == i) return true;
        return false;
    }
};

// ════════════════════════════════════════════════════════════════════════
// mayag integration
// ════════════════════════════════════════════════════════════════════════

/// The `layout::TextMeasurer` implementation. Layout asks this how big a
/// string is before there is a GPU or a window.
namespace detail {

/// Build the per-run shaping inputs from a text style: size, spacing, the
/// effective wght (numeric override or the FontWeight enum), and any extra
/// variable-font axis overrides. One place, so measure/draw stay in sync.
[[nodiscard]] inline ShapeParams shape_params_of(const TextStyle& st) {
    ShapeParams p;
    p.size_px        = st.size;
    p.letter_spacing = st.letter_spacing;
    p.kerning        = true;
    p.ligatures      = st.ligatures;
    p.cell_px        = st.cell_px;
    p.weight         = st.effective_weight();
    p.italic         = st.italic;
    p.family         = st.family;
    // Layout measures in logical units, so st.size IS the logical size here;
    // the painter pinned opsz to the same value before scaling to device px,
    // so measure and draw select the same design.
    FontVariations vars = st.variations;
    vars.auto_optical_size(st.size);
    for (std::uint8_t i = 0; i < vars.count && p.axis_count < ShapeParams::max_axes; ++i) {
        const auto& a = vars.axes[i];
        p.axes[p.axis_count++] = ShapeParams::Axis{a.tag, a.value};
    }
    if (st.language[0] != '\0') {
        const std::string_view lang{st.language.data(), std::char_traits<char>::length(st.language.data())};
        const auto tags = ot::ot_language_tags(lang);
        for (std::size_t k = 0; k < tags.size() && k < p.languages.size(); ++k) p.languages[k] = tags[k];
    }
    return p;
}

}  // namespace detail

namespace detail {
/// The glyphs [begin, end) of one line in VISUAL order (UAX #9 L1 + L2,
/// per line). Glyphs are stored logically. L1: whitespace and isolate
/// controls at the END of the line, and whitespace before a tab or
/// segment separator, take the paragraph level, so a trailing space of
/// an RTL run in an LTR paragraph sits at the line's end, not mid-line.
/// L2: reverse every maximal sequence at or above each odd level, from
/// the highest down. A right-to-left run's glyphs are reversed as a unit
/// (the shaper's own visual order within it is preserved).
inline void visual_glyph_order(std::string_view text, const ShapeResult& shaped, std::size_t begin, std::size_t end,
                         std::vector<std::size_t>& out) {
    out.clear();
    if (begin >= end) return;
    bool any_rtl = false;
    for (std::size_t i = begin; i < end; ++i)
        any_rtl |= ((shaped.glyphs[i].level | shaped.glyphs[i].para_level) & 1) != 0;
    if (!any_rtl) {
        for (std::size_t i = begin; i < end; ++i) out.push_back(i);
        return;
    }
    // L1 levels for this line.
    const auto ws_or_iso = [&](std::size_t i) {
        const std::uint32_t c = shaped.glyphs[i].cluster;
        if (c >= text.size()) return false;
        std::size_t at = c;
        const std::uint32_t cp = utf8::decode(text, at);
        const auto bc = ucd::bidi_class(cp);
        using B = ucd::BidiClass;
        return bc == B::WS || bc == B::FSI || bc == B::LRI || bc == B::RLI || bc == B::PDI ||
               bc == B::BN || bc == B::LRE || bc == B::RLE || bc == B::LRO || bc == B::RLO || bc == B::PDF;
    };
    const auto seg_sep = [&](std::size_t i) {
        const std::uint32_t c = shaped.glyphs[i].cluster;
        if (c >= text.size()) return false;
        std::size_t at = c;
        const auto bc = ucd::bidi_class(utf8::decode(text, at));
        return bc == ucd::BidiClass::S || bc == ucd::BidiClass::B;
    };
    std::vector<std::uint8_t> lv(end - begin);
    for (std::size_t i = begin; i < end; ++i) lv[i - begin] = shaped.glyphs[i].level;
    bool trailing = true;   // walking backwards: still in the line's trailing whitespace
    for (std::size_t i = end; i-- > begin;) {
        const std::uint8_t para = shaped.glyphs[i].para_level;
        if (seg_sep(i)) { lv[i - begin] = para; trailing = true; continue; }
        if (trailing && ws_or_iso(i)) { lv[i - begin] = para; continue; }
        trailing = false;
    }
    // Segments: same run AND same (line) level.
    struct Seg { std::size_t first, last; std::uint8_t level; };
    std::vector<Seg> segs;
    for (std::size_t i = begin; i < end;) {
        std::size_t j = i + 1;
        while (j < end && shaped.glyphs[j].run == shaped.glyphs[i].run && lv[j - begin] == lv[i - begin]) ++j;
        segs.push_back({i, j, lv[i - begin]});
        i = j;
    }
    std::vector<std::uint8_t> levels(segs.size());
    for (std::size_t k = 0; k < segs.size(); ++k) levels[k] = segs[k].level;
    for (const std::uint32_t k : bidi::visual_order(levels)) {
        const Seg& sg = segs[k];
        if (sg.level & 1)
            for (std::size_t i = sg.last; i > sg.first; --i) out.push_back(i - 1);
        else
            for (std::size_t i = sg.first; i < sg.last; ++i) out.push_back(i);
    }
}

}  // namespace detail

class StackMeasurer final : public layout::TextMeasurer {
  public:
    explicit StackMeasurer(const FontStack& stack) : stack_{&stack} {}

    /// Measured sizes of recent (text, style, width) triples. Views rebuild
    /// the same labels every frame; a hit here skips the shape cache's hash
    /// map, lock and refcounts. Direct-mapped, so a miss just overwrites.
    struct SizeMemo {
        std::uint64_t key = 0;
        float         max_width = 0.0f;
        Vec2          size{};
        std::string   text;
        TextStyle     style{};
    };

    [[nodiscard]] float advance(std::string_view s, const TextStyle& st) const override {
        return s.empty() ? 0.0f : stack_->shaped(s, detail::shape_params_of(st))->width;
    }

    [[nodiscard]] std::pair<float, float> ink_x(std::string_view s, const TextStyle& st) const override {
        if (s.empty()) return {0.0f, 0.0f};
        const auto shaped = stack_->shaped(s, detail::shape_params_of(st));
        float pen = 0.0f, lo = std::numeric_limits<float>::max(), hi = std::numeric_limits<float>::lowest();
        for (const auto& g : shaped->glyphs) {
            int xb = 0, yb = 0, w = 0, h = 0;
            const Face* f = stack_->face_at(g.face_index);
            if (f != nullptr && f->pictures_only()) {
                // its picture fills its natural advance; a variation selector left over is none
                if (g.advance > 0.0f) {
                    lo = std::min(lo, pen + g.offset.x);
                    hi = std::max(hi, pen + g.offset.x + f->advance(g.glyph_id, st.size));
                }
            } else if (f != nullptr && f->extents(g.glyph_id, xb, yb, w, h) && w > 0) {
                const float k = f->scale_for(st.size);
                lo = std::min(lo, pen + g.offset.x + static_cast<float>(xb) * k);
                hi = std::max(hi, pen + g.offset.x + static_cast<float>(xb + w) * k);
            } else if (f != nullptr && f->is_color() && g.glyph_id != 0) {
                // A bitmap glyph (emoji) has no outline: its picture fills its
                // own advance -- on a grid, the natural one snap_to_cells
                // centred in the cells (offset = half the slack).
                lo = std::min(lo, pen + g.offset.x);
                hi = std::max(hi, pen + g.advance - g.offset.x);
            }
            pen += g.advance;
        }
        if (lo > hi) return {0.0f, pen};
        return {lo, hi};
    }

    // ── bidi-exact editing geometry ──
    //
    // The line is shaped ONCE (contextual forms and kerning included, unlike
    // measuring a prefix, which reshapes "مرح" as if it ended the word) and
    // laid out in visual order (L1 + L2, as it is painted). Each grapheme
    // gets a visual span [x0, x1) and a direction; a glyph that covers
    // several graphemes (a ligature) is split evenly between them, the
    // fallback CoreText and HarfBuzz-based editors use without GDEF carets.
    struct GraphemeBox { std::size_t begin = 0, end = 0; float x0 = 0, x1 = 0; bool rtl = false; };

    [[nodiscard]] std::vector<GraphemeBox> grapheme_boxes(std::string_view s, const TextStyle& st) const {
        std::vector<GraphemeBox> out;
        if (s.empty()) return out;
        const auto shaped = stack_->shaped(s, detail::shape_params_of(st));
        std::vector<std::size_t> order;
        detail::visual_glyph_order(s, *shaped, 0, shaped->glyphs.size(), order);
        // Grapheme starts, to split clusters.
        std::vector<std::size_t> gstarts;
        for (std::size_t b = 0; b < s.size(); b = seg::next_grapheme(s, b)) gstarts.push_back(b);
        gstarts.push_back(s.size());
        const auto graphemes_in = [&](std::size_t lo, std::size_t hi) {
            std::vector<std::size_t> v;
            for (std::size_t k = 0; k + 1 < gstarts.size(); ++k)
                if (gstarts[k] >= lo && gstarts[k] < hi) v.push_back(k);
            return v;
        };
        // Cluster -> byte end: the next larger cluster value in the text.
        std::vector<std::uint32_t> clusters;
        for (const auto& g : shaped->glyphs) clusters.push_back(g.cluster);
        std::sort(clusters.begin(), clusters.end());
        clusters.erase(std::unique(clusters.begin(), clusters.end()), clusters.end());
        const auto cluster_end = [&](std::uint32_t c) -> std::size_t {
            const auto it = std::upper_bound(clusters.begin(), clusters.end(), c);
            return it == clusters.end() ? s.size() : *it;
        };
        // Walk glyphs visually, merging consecutive glyphs of one cluster.
        float x = 0.0f;
        for (std::size_t k = 0; k < order.size();) {
            const auto& g0 = shaped->glyphs[order[k]];
            const std::uint32_t c = g0.cluster;
            float w = 0.0f;
            std::size_t j = k;
            while (j < order.size() && shaped->glyphs[order[j]].cluster == c) { w += shaped->glyphs[order[j]].advance; ++j; }
            const bool rtl = (g0.level & 1) != 0;
            const auto gs = graphemes_in(c, cluster_end(c));
            const std::size_t m = gs.empty() ? 1 : gs.size();
            for (std::size_t q = 0; q < m; ++q) {
                // In an RTL cluster the first grapheme is on the RIGHT.
                const std::size_t slot = rtl ? m - 1 - q : q;
                GraphemeBox gb;
                gb.begin = gs.empty() ? c : gstarts[gs[q]];
                gb.end = gs.empty() ? cluster_end(c) : gstarts[gs[q] + 1];
                gb.x0 = x + w * static_cast<float>(slot) / static_cast<float>(m);
                gb.x1 = x + w * static_cast<float>(slot + 1) / static_cast<float>(m);
                gb.rtl = rtl;
                out.push_back(gb);
            }
            x += w;
            k = j;
        }
        return out;
    }

    [[nodiscard]] float caret_x(std::string_view s, const TextStyle& st, std::size_t offset) const override {
        const auto boxes = grapheme_boxes(s, st);
        if (boxes.empty()) return 0.0f;
        // The caret before `offset` hugs the grapheme that STARTS there, on
        // its leading edge (left for LTR, right for RTL). At the end of the
        // text, the trailing edge of the last logical grapheme.
        for (const auto& b : boxes)
            if (b.begin == offset) return b.rtl ? b.x1 : b.x0;
        for (const auto& b : boxes)
            if (b.end == offset) return b.rtl ? b.x0 : b.x1;
        return 0.0f;
    }

    [[nodiscard]] std::size_t hit(std::string_view s, const TextStyle& st, float x) const override {
        const auto boxes = grapheme_boxes(s, st);
        if (boxes.empty()) return 0;
        // Left of everything / right of everything: the visual extremes.
        if (x <= boxes.front().x0) return boxes.front().rtl ? boxes.front().end : boxes.front().begin;
        for (const auto& b : boxes) {
            if (x >= b.x1) continue;
            const bool left_half = x < (b.x0 + b.x1) * 0.5f;
            // Left half of an LTR grapheme = before it; of an RTL one = after.
            return (left_half != b.rtl) ? b.begin : b.end;
        }
        return boxes.back().rtl ? boxes.back().begin : boxes.back().end;
    }

    [[nodiscard]] std::vector<std::pair<float, float>> selection_spans(std::string_view s, const TextStyle& st,
                                                                       std::size_t a, std::size_t b) const override {
        if (b < a) std::swap(a, b);
        std::vector<std::pair<float, float>> spans;
        if (a == b) return spans;
        // Every grapheme inside [a, b), merged where visually adjacent: a
        // logical selection across a direction change is 2+ rectangles.
        for (const auto& g : grapheme_boxes(s, st)) {
            if (g.begin < a || g.end > b) continue;
            if (!spans.empty() && std::abs(spans.back().second - g.x0) < 0.01f) spans.back().second = g.x1;
            else spans.push_back({g.x0, g.x1});
        }
        return spans;
    }

    [[nodiscard]] float ascent(const TextStyle& st) const override {
        const FaceMetrics fm = stack_->metrics(st.size, st.family);
        return text_first_baseline(fm, st.line_height > 0.0f ? st.size * st.line_height : fm.line_height);
    }

    [[nodiscard]] layout::FontVMetrics vmetrics(const TextStyle& st) const override {
        const FaceMetrics fm = stack_->metrics(st.size, st.family);
        return {.ascent = fm.ascent, .descent = fm.descent, .line_gap = fm.line_gap,
                .x_height = fm.x_height, .cap_height = fm.cap_height,
                .underline_top = fm.underline_top, .underline_size = fm.underline_size,
                .strike_top = fm.strike_top, .strike_size = fm.strike_size};
    }

    [[nodiscard]] Vec2 measure(std::string_view s, const TextStyle& st,
                               float max_width) const override {
        if (s.empty()) {
            const FaceMetrics fm = stack_->metrics(st.size, st.family);
            return {0.0f, st.line_height > 0.0f ? st.size * st.line_height : fm.line_height};
        }
        // Hash the text and width; the style is compared in full on a hit.
        // A face added or a family role reassigned since makes every entry
        // stale (the same style now resolves to other glyphs): start over.
        if (const std::uint64_t g = stack_->generation(); g != memo_gen_) {
            for (auto& e : memo_) e.key = 0;
            memo_gen_ = g;
        }
        std::uint64_t h = 0xcbf29ce484222325ull ^ s.size();
        for (unsigned char c : s) h = (h ^ c) * 0x100000001b3ull;
        std::uint32_t wbits; std::memcpy(&wbits, &max_width, 4);
        h ^= wbits * 0x9E3779B97F4A7C15ull;
        h ^= h >> 31;
        SizeMemo& slot = memo_[h & (kMemo - 1)];
        if (slot.key == h && slot.max_width == max_width && slot.text == s && slot.style == st) return slot.size;
        const Vec2 r = measure_uncached(s, st, max_width);
        slot.key = h; slot.max_width = max_width; slot.text.assign(s); slot.style = st; slot.size = r;
        return r;
    }

  private:
    static constexpr std::size_t kMemo = 1024;
    mutable std::vector<SizeMemo> memo_ = std::vector<SizeMemo>(kMemo);
    mutable std::uint64_t memo_gen_ = 0;

    [[nodiscard]] Vec2 measure_uncached(std::string_view s, const TextStyle& st, float max_width) const {
        const FaceMetrics fm = stack_->metrics(st.size, st.family);
        const float line_h = st.line_height > 0.0f ? st.size * st.line_height : fm.line_height;

        const auto run = stack_->shaped(s, detail::shape_params_of(st));
        const ShapeResult& shaped = *run;

        const bool wrapping = st.overflow == TextOverflow::wrap &&
                              max_width > 0.0f && !num::is_inf(max_width);

        // The cache filled in the unwrapped extent. A wrapping line that
        // already fits (the usual case) measures the same as a non-wrapping one.
        if (shaped.line_count > 0 &&
            (!wrapping || (shaped.widest_line <= max_width && st.max_lines == 0))) {
            return {shaped.widest_line, static_cast<float>(shaped.line_count) * line_h};
        }

        if (!wrapping) {
            // Still honour explicit newlines.
            float widest = 0.0f, cur = 0.0f;
            int lines = 1;
            for (const auto& g : shaped.glyphs) {
                if (is_newline(s, g.cluster)) {
                    widest = num::max(widest, cur);
                    cur = 0.0f;
                    ++lines;
                } else {
                    cur += g.advance;
                }
            }
            return {num::max(widest, cur), static_cast<float>(lines) * line_h};
        }

        // Greedy wrap at break opportunities.
        const auto lines = wrap_lines(s, shaped, max_width);
        std::size_t n = num::max<std::size_t>(lines.size(), 1);
        if (st.max_lines > 0) n = num::min<std::size_t>(n, st.max_lines);
        float widest = 0.0f;
        for (std::size_t i = 0; i < lines.size() && i < n; ++i)
            widest = num::max(widest, lines[i].width);
        return {widest, static_cast<float>(n) * line_h};
    }

  public:
    /// One wrapped line: a glyph range and its measured width.
    struct Line {
        std::size_t begin = 0, end = 0;   ///< indices into ShapeResult::glyphs
        float       width = 0.0f;
    };

    /// Break `shaped` into lines fitting `max_width`.
    ///
    /// Break opportunities follow the parts of UAX #14 a UI actually needs:
    /// after spaces, between ideographs, and never before closing punctuation
    /// or after opening brackets. A word longer than the line breaks
    /// mid-word rather than overflowing.
    [[nodiscard]] static std::vector<Line> wrap_lines(std::string_view text,
                                                      const ShapeResult& shaped,
                                                      float max_width) {
        std::vector<Line> lines;
        if (shaped.glyphs.empty()) return lines;

        // A box too narrow for even one glyph must NOT wrap to one character
        // per line. That produces a vertical ribbon of letters that is
        // unreadable, arbitrarily tall, and — worst — makes the layout look
        // like the text engine failed when the real fault is upstream sizing.
        //
        // Overflowing horizontally is the lesser evil: it is obviously wrong,
        // it points at the actual problem, and `clip` still contains it. So
        // below the width of the widest single glyph we stop wrapping.
        float widest_glyph = 0.0f;
        for (const auto& g : shaped.glyphs) widest_glyph = num::max(widest_glyph, g.advance);
        if (max_width < widest_glyph * 2.5f) {
            lines.push_back(Line{0, shaped.glyphs.size(), shaped.width});
            return lines;
        }

        std::size_t line_start = 0;
        std::size_t last_break = std::string_view::npos;
        float       width = 0.0f;
        float       width_at_break = 0.0f;

        // UAX #14 opportunities, by byte offset. A glyph can start a line
        // when it is the first glyph of its cluster and the cluster's
        // offset is an opportunity (mandatory ones are newlines, handled
        // below). Thai/Lao/Khmer/Myanmar break between syllables, so long
        // lines in them wrap at all.
        std::vector<std::uint8_t> opportunity(text.size() + 1, 0);
        for (std::size_t o : seg::line_break_offsets(text, seg::Tailoring::sea_syllables))
            if (o < opportunity.size()) opportunity[o] = 1;
        const auto can_break_before = [&](std::size_t i) {
            const std::uint32_t c = shaped.glyphs[i].cluster;
            return c < opportunity.size() && opportunity[c] && shaped.glyphs[i - 1].cluster != c;
        };

        for (std::size_t i = 0; i < shaped.glyphs.size(); ++i) {
            const auto& g = shaped.glyphs[i];

            if (is_newline(text, g.cluster)) {
                lines.push_back(Line{line_start, i, width});
                line_start = i + 1;
                last_break = std::string_view::npos;
                width = 0.0f;
                continue;
            }

            // Record a break opportunity BEFORE adding this glyph.
            if (i > line_start && can_break_before(i)) {
                last_break = i;
                width_at_break = width;
            }

            width += g.advance;

            if (width > max_width && i > line_start) {
                if (last_break != std::string_view::npos && last_break > line_start) {
                    lines.push_back(Line{line_start, last_break, width_at_break});
                    line_start = last_break;
                    // Leading spaces on the new line are consumed.
                    while (line_start < shaped.glyphs.size() &&
                           uni::is_space(codepoint_at(text, shaped.glyphs[line_start].cluster))) {
                        ++line_start;
                    }
                    width = 0.0f;
                    for (std::size_t k = line_start; k <= i && k < shaped.glyphs.size(); ++k) {
                        width += shaped.glyphs[k].advance;
                    }
                } else {
                    // No break opportunity: break mid-word.
                    lines.push_back(Line{line_start, i, width - g.advance});
                    line_start = i;
                    width = g.advance;
                }
                last_break = std::string_view::npos;
            }
        }

        lines.push_back(Line{line_start, shaped.glyphs.size(), width});
        return lines;
    }

    [[nodiscard]] static bool is_newline(std::string_view s, std::uint32_t cluster) noexcept {
        return cluster < s.size() && (s[cluster] == '\n' || s[cluster] == '\r');
    }

    [[nodiscard]] static std::uint32_t codepoint_at(std::string_view s,
                                                    std::uint32_t cluster) noexcept {
        if (cluster >= s.size()) return 0;
        std::size_t i = cluster;
        return utf8::decode(s, i);
    }

  private:
    const FontStack* stack_;
};

/// The `render::GlyphRenderer` implementation: emits one atlas-sampled quad
/// per glyph into the draw list.
class StackGlyphRenderer final : public render::GlyphRenderer {
  public:
    explicit StackGlyphRenderer(FontStack& stack, std::uint32_t atlas_slot = 1)
        : stack_{&stack}, slot_{atlas_slot} {}

    /// Draw `s` in `box`. A run drawn before with the same text, style, box
    /// size and sub-pixel phase of its origin, under the same glyph atlas
    /// layout, comes back as the quads it made then, moved by the whole
    /// pixels the box moved: no shaping lookup, no line breaking, no glyph
    /// lookups. Labels, tabs and status text that are merely re-laid out
    /// (a divider dragged, a list scrolled) cost a copy each.
    void draw_text(DrawList& dl, std::string_view s, const Rect& box,
                   const TextStyle& st) const override {
        if (s.empty()) return;
        static const bool runs_on = [] { const char* e = std::getenv("MAYAG_TEXT_RUNS"); return e == nullptr || *e != '0'; }();
        if (!runs_on) { draw_uncached(dl, s, box, st); return; }
        Atlas& atlas = stack_->atlas();
        const std::uint64_t now = atlas.frame();
        if (now != runs_frame_) {
            runs_frame_ = now;
            if (now % 120 == 0)
                std::erase_if(runs_, [now](const auto& kv) { return kv.second.frame + kRunTtl < now; });
            if (runs_.size() > kMaxRuns)   // churning (a fast fling): keep what is on screen
                std::erase_if(runs_, [now](const auto& kv) { return kv.second.frame + 1 < now; });
        }
        const std::uint64_t epoch = atlas.layout_epoch(), gen = stack_->generation();
        const Vec2 whole{std::floor(box.origin.x), std::floor(box.origin.y)};
        const Vec2 frac{box.origin.x - whole.x, box.origin.y - whole.y};
        std::uint64_t h = 0xcbf29ce484222325ull ^ s.size();
        for (unsigned char c : s) h = (h ^ c) * 0x100000001b3ull;
        const auto mixf = [&h](float f) { std::uint32_t u; std::memcpy(&u, &f, 4); h = (h ^ u) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; };
        mixf(box.size.x); mixf(box.size.y); mixf(frac.x); mixf(frac.y);
        mixf(st.size); mixf(st.color.c0); mixf(st.color.c1); mixf(st.color.c2); mixf(st.color.a);
        if (auto it = runs_.find(h); it != runs_.end()) {
            Run& r = it->second;
            if (r.epoch == epoch && r.gen == gen && r.size == box.size && r.frac == frac &&
                r.text == s && r.style == st) {
                r.frame = now;
                for (const CachedGlyph* g : r.glyphs) atlas.touch(*g);
                dl.push_text_run(r.quads.data(), r.quads.size(), whole - r.origin);
                return;
            }
        }
        std::vector<const CachedGlyph*> used;
        rec_ = &used;
        const std::size_t first = dl.size();
        const std::uint64_t deferred0 = stack_->deferred();
        draw_uncached(dl, s, box, st);
        rec_ = nullptr;
        // A run that moved the atlas mid-draw holds stale uvs (the host
        // redraws such a frame), and one that skipped glyphs for the frame's
        // rasterising budget is missing them: neither is worth keeping.
        if (atlas.layout_epoch() != epoch || stack_->deferred() != deferred0) return;
        Run& r = runs_[h];
        r.text.assign(s); r.style = st; r.size = box.size; r.frac = frac; r.origin = whole;
        r.epoch = epoch; r.gen = gen; r.frame = now;
        r.quads.assign(dl.instances().begin() + static_cast<std::ptrdiff_t>(first), dl.instances().end());
        r.glyphs = std::move(used);
    }

  private:
    void draw_uncached(DrawList& dl, std::string_view s, const Rect& box,
                       const TextStyle& st) const {
        const FaceMetrics fm = stack_->metrics(st.size, st.family);
        const float line_h = st.line_height > 0.0f ? st.size * st.line_height : fm.line_height;

        const ShapeParams sp = detail::shape_params_of(st);
        const auto run = stack_->shaped(s, sp);
        const ShapeResult& shaped = *run;

        const bool wrapping = st.overflow == TextOverflow::wrap && box.width() > 0.0f;
        const auto lines = wrapping
            ? StackMeasurer::wrap_lines(s, shaped, box.width())
            : std::vector<StackMeasurer::Line>{{0, shaped.glyphs.size(), shaped.width}};

        // Line clamp: draw at most max_lines, and if that hides later lines the
        // last drawn line gets an ellipsis (CSS line-clamp).
        const std::size_t line_count =
            (st.max_lines > 0 && lines.size() > st.max_lines)
                ? st.max_lines : lines.size();
        const bool clamped = line_count < lines.size();

        float baseline_y = box.top() + text_first_baseline(fm, line_h);

        for (std::size_t li = 0; li < line_count; ++li) {
            const auto& line = lines[li];
            // Horizontal alignment happens per LINE, which is the only way
            // centred multi-line text looks right.
            float pen_x = box.left();
            if (st.align == TextAlign::center)     pen_x += (box.width() - line.width) * 0.5f;
            else if (st.align == TextAlign::right) pen_x += box.width() - line.width;

            // Justify: spread the slack across inter-word gaps so the line
            // fills the box — every line but the LAST (a justified last line
            // looks broken), and only when there is a real target width.
            float word_gap = 0.0f;
            if (st.align == TextAlign::justify && wrapping && li + 1 < lines.size()) {
                std::size_t spaces = 0;
                for (std::size_t i = line.begin; i < line.end && i < shaped.glyphs.size(); ++i) {
                    const std::uint32_t c = shaped.glyphs[i].cluster;
                    if (c < s.size() && (s[c] == ' ' || s[c] == '\t')) ++spaces;
                }
                const float slack = box.width() - line.width;
                if (spaces > 0 && slack > 0.0f) word_gap = slack / static_cast<float>(spaces);
            }

            float line_start_x = pen_x;

            // Ellipsis truncation: for a non-wrapping line that overflows the
            // box, drop the trailing glyphs that don't fit and append “…”. This
            // is the DEFAULT overflow, so a too-long label reads "Some long na…"
            // instead of clipping mid-glyph. Only the last visual line ellipses.
            std::size_t draw_end = line.end;
            bool show_ellipsis = false;
            float ellipsis_x = 0.0f;
            const CachedGlyph* ell_glyph = nullptr;
            std::uint16_t ell_gid = 0;
            // Ellipsis when: a non-wrapping line overflows, OR this is the last
            // line of a clamped block that hides further lines.
            const bool last_clamped_line = clamped && (li + 1 == line_count);
            const bool overflow_line = st.overflow == TextOverflow::ellipsis &&
                                       !wrapping && line.width > box.width() + 0.5f;
            if ((overflow_line || last_clamped_line) && box.width() > 0.0f) {
                ell_gid = stack_->ellipsis_glyph(st.family);
                ell_glyph = stack_->glyph(stack_->lead_face(st.family), ell_gid, st.size, st.effective_weight(),
                                          {sp.axes.data(), sp.axis_count}, sp.italic);
                const float ell_w = ell_glyph ? ell_glyph->advance : st.size * 0.5f;
                const float budget = box.width() - ell_w;
                float kept = 0.0f;
                draw_end = line.begin;
                for (std::size_t i = line.begin; i < line.end && i < shaped.glyphs.size(); ++i) {
                    const float nx = kept + shaped.glyphs[i].advance;
                    if (nx > budget) break;
                    kept = nx;
                    draw_end = i + 1;
                }
                // aligned by what is drawn: by its whole width a cut line began
                // left of its box, over whatever is there
                if (st.align == TextAlign::center)     pen_x = box.left() + (box.width() - kept - ell_w) * 0.5f;
                else if (st.align == TextAlign::right) pen_x = box.left() + box.width() - kept - ell_w;
                line_start_x = pen_x;
                ellipsis_x = pen_x + kept;
                show_ellipsis = true;
            }

            const std::size_t line_end = std::min(draw_end, shaped.glyphs.size());
            std::vector<std::size_t> order;
            detail::visual_glyph_order(s, shaped, line.begin, line_end, order);
            // Positions first, so runs CoreText would merge (Face::merge_mode)
            // can be drawn as one max()-combined bitmap.
            struct Placed { std::size_t i; Vec2 pen; };
            std::vector<Placed> placed;
            placed.reserve(order.size());
            for (const std::size_t i : order) {
                const auto& g = shaped.glyphs[i];
                if (g.glyph_id == 0 && g.advance == 0.0f) continue;   // newline marker
                // The baseline lands on a device row first and the glyph's own
                // y offset is added (and rounded) on top, as CoreGraphics does:
                // rounding baseline + offset in one step moved a Persian glyph
                // with a -0.09 px cursive offset a whole row when the line's
                // baseline fraction sat near .5.
                Vec2 at{pen_x + g.offset.x, num::round(baseline_y) + g.offset.y};
                // A MARK's vertical offset is not rounded but floored in y-up
                // (ceil downward): SF Devanagari's u-sign at -1.05..-1.40 px
                // draws 2 rows down in CoreText, at -2.1/-2.24 px 3 rows
                // (measured 10..36 px); a base glyph's small cursive offset
                // (-0.09 px, Persian) still rounds to the baseline.
                if (g.advance == 0.0f && g.offset.y > 0.0f)
                    at.y = num::round(baseline_y) + std::ceil(g.offset.y - 1e-3f);
                placed.push_back({i, at});
                pen_x += g.advance;
                if (word_gap > 0.0f && g.cluster < s.size() &&
                    (s[g.cluster] == ' ' || s[g.cluster] == '\t')) {
                    pen_x += word_gap;
                }
            }
            std::vector<FontStack::MergedGlyph> group;
            for (std::size_t k = 0; k < placed.size();) {
                const auto& g0 = shaped.glyphs[placed[k].i];
                const Face* face = stack_->face_at(g0.face_index);
                std::size_t e = k + 1;
                if (face != nullptr && stack_->config().merge_glyphs && face->merge_mode() != Face::MergeMode::none && !face->is_color()) {
                    // Extend over the same face; MERG faces only while the
                    // table asks for the pair to be merged.
                    while (e < placed.size() && shaped.glyphs[placed[e].i].face_index == g0.face_index) {
                        if (face->merge_mode() == Face::MergeMode::table &&
                            !face->merg_pair(shaped.glyphs[placed[e - 1].i].glyph_id, shaped.glyphs[placed[e].i].glyph_id, false))
                            break;
                        ++e;
                    }
                    // max() and one-over-another compositing differ only
                    // where glyph masks overlap: merge just the clusters of
                    // glyphs whose bitmaps intersect (same pixels, small
                    // atlas entries, Latin keeps one instance per glyph).
                    if (e - k >= 2 && !stack_->should_use_sdf_public(st.size)) {
                        const int phases = FontStack::subpixel_phases_for(st.size);
                        const auto rect_of = [&](std::size_t j, Rect& out) {
                            const auto sp2 = FontStack::split_pen(placed[j].pen.x, phases);
                            const CachedGlyph* cg = stack_->glyph(g0.face_index, shaped.glyphs[placed[j].i].glyph_id, st.size,
                                                                  st.effective_weight(), {sp.axes.data(), sp.axis_count}, sp.italic,
                                                                  sp2.phase, FontStack::smoothing_level(st.color));
                            if (cg == nullptr || cg->size.x <= 0.0f) return false;
                            // Inset the 1 px empty margin rasterize() adds.
                            out = Rect{sp2.pixel + cg->bearing.x + 1.0f, num::round(placed[j].pen.y) + cg->bearing.y + 1.0f,
                                       num::max(cg->size.x - 2.0f, 0.0f), num::max(cg->size.y - 2.0f, 0.0f)};
                            return true;
                        };
                        Rect u{};
                        bool have = rect_of(k, u);
                        std::size_t cut = k + 1;
                        for (; cut < e; ++cut) {
                            Rect r{};
                            if (!rect_of(cut, r)) break;
                            if (!have) { u = r; have = true; continue; }
                            const bool overlaps = r.left() < u.right() && u.left() < r.right() && r.top() < u.bottom() && u.top() < r.bottom();
                            if (!overlaps) break;
                            const float l = num::min(u.left(), r.left()), t = num::min(u.top(), r.top());
                            u = Rect{l, t, num::max(u.right(), r.right()) - l, num::max(u.bottom(), r.bottom()) - t};
                        }
                        e = cut;
                    }
                }
                if (e - k >= 2 && !stack_->should_use_sdf_public(st.size)) {
                    group.clear();
                    const Vec2 p0 = placed[k].pen;
                    for (std::size_t j = k; j < e; ++j)
                        group.push_back({shaped.glyphs[placed[j].i].glyph_id, placed[j].pen - p0});
                    const CachedGlyph* merged = stack_->merged_run(g0.face_index, group, p0.x, st.size, st.effective_weight(),
                                                                {sp.axes.data(), sp.axis_count}, sp.italic,
                                                                FontStack::smoothing_level(st.color));
                    if (merged != nullptr && merged->size.x > 0.0f) {
                        const auto split = FontStack::split_pen(p0.x, FontStack::subpixel_phases_for(st.size));
                        emit(dl, *merged, Vec2{split.pixel, num::round(p0.y)}, st);
                        k = e;
                        continue;
                    }
                }
                for (std::size_t j = k; j < e; ++j)
                    place(dl, shaped.glyphs[placed[j].i].face_index, shaped.glyphs[placed[j].i].glyph_id, placed[j].pen, st, sp);
                k = e;
            }

            // Draw the ellipsis glyph after the truncated run.
            if (show_ellipsis && ell_glyph != nullptr && ell_glyph->size.x > 0.0f) {
                place(dl, stack_->lead_face(st.family), ell_gid, Vec2{ellipsis_x, baseline_y}, st, sp);
            }

            const float line_end_x = (st.align == TextAlign::justify && word_gap > 0.0f)
                                     ? box.left() + box.width() : line_start_x + line.width;

            if (st.underline) {
                const float y = baseline_y - fm.underline_position;
                dl.line({line_start_x, y}, {line_end_x, y},
                        fm.underline_thickness, st.color);
            }
            if (st.strikethrough) {
                const float y = baseline_y - fm.x_height * 0.5f;
                dl.line({line_start_x, y}, {line_end_x, y},
                        fm.underline_thickness, st.color);
            }

            baseline_y += line_h;
        }
    }

  private:
    /// Fetch and emit one glyph whose origin the shaper put at `pen`.
    ///
    /// A coverage glyph is drawn at the pen's whole pixel with the fraction
    /// rasterised into its bitmap (FontStack::subpixel_phases_for), so it is
    /// sharp AND where the shaper put it. An SDF glyph is resampled, but is
    /// placed on the SAME grid: x floored to 1/N px and, for both, the
    /// baseline on a whole device pixel, as CoreGraphics positions glyphs (x
    /// subpixel, y never), so coverage bitmaps are never resampled vertically
    /// and text sits on the rows macOS puts it on.
    /// Colour glyphs take the pen as is.
    void place(DrawList& dl, std::size_t face_index, std::uint16_t gid, Vec2 pen,
               const TextStyle& st, const ShapeParams& sp) const {
        const int phases = FontStack::subpixel_phases_for(st.size);
        const auto split = FontStack::split_pen(pen.x, phases);
        const CachedGlyph* cached = stack_->glyph(face_index, gid, st.size, st.effective_weight(),
                                                   {sp.axes.data(), sp.axis_count}, sp.italic,
                                                   split.phase, FontStack::smoothing_level(st.color));
        if (cached == nullptr || cached->size.x <= 0.0f) return;
        Vec2 at = pen;
        if (cached->is_sdf && !cached->is_color)
            at = Vec2{split.pixel + static_cast<float>(split.phase) / static_cast<float>(phases), num::round(pen.y)};
        else if (!cached->is_color)
            at = Vec2{split.pixel, num::round(pen.y)};
        emit(dl, *cached, at, st);
    }

    void emit(DrawList& dl, const CachedGlyph& g, Vec2 pen, const TextStyle& st) const {
        if (rec_ != nullptr) rec_->push_back(&g);
        // An SDF entry was rasterised at one size and is reused at every
        // other, so its bearing and extent scale by the ratio between them.
        // A bitmap entry was made for this exact size, so the ratio is 1.
        // Every SDF entry is rasterised at its tier, sdf_raster_px(size), so
        // the ratio is size / tier whatever the face: deriving it from face
        // 0's units-per-em scaled glyphs of faces with another upem wrongly
        // (PingFang UI Display, 1064 upem behind SF's 2048, came out half
        // size from the 56 px SDF threshold up).
        float k = 1.0f;
        if (g.is_sdf && g.raster_scale > 0.0f) k = st.size / stack_->sdf_raster_px(st.size);

        Rect dst{pen.x + g.bearing.x * k,
                 pen.y + g.bearing.y * k,
                 g.size.x * k,
                 g.size.y * k};

        // ── snap bitmap glyphs to the pixel grid ────────────────────────
        //
        // A bitmap entry was rasterised at EXACTLY this pixel size, so its
        // texels map 1:1 onto the framebuffer — but only if the destination
        // starts on an integer pixel. Landing at x=44.484 makes every texel
        // straddle two pixels, and the bilinear fetch averages them: the
        // glyph comes out blurred, and no amount of rasteriser quality can
        // recover it. Measured on the real UI, EVERY glyph was fractional.
        //
        // So the origin lands on the pixel grid and the size stays integral.
        // Horizontally that is exact: place() passes the pen's whole pixel
        // and the glyph's bitmap carries the fraction (a subpixel phase), and
        // the bearing of a coverage bitmap is integral, so the round() below
        // changes nothing in x. Vertically the baseline rounds to the grid.
        //
        // SDF entries are resampled by design and must NOT be snapped —
        // that is the whole point of a scale-free field.
        if (!g.is_sdf) {
            dst = Rect{num::round(dst.origin.x), num::round(dst.origin.y),
                       g.size.x, g.size.y};
        }

        const std::uint32_t linear_flag = stack_->config().linear_light ? instance_flags::glyph_linear : 0u;
        if (g.is_color) {
            // Colour glyph: sample RGBA verbatim, tinted only by the run's
            // opacity (from the text colour's alpha), never by its hue.
            dl.color_glyph(dst, g.uv, st.color.a);
        } else if (g.is_sdf) {
            // The SDF field changes by ~1/(2*spread) per RASTER texel; one
            // DISPLAY pixel spans 1/k raster texels, so the field moves
            // 1/(2*spread*k) per display pixel.
            const float spread = g.spread > 0.0f ? g.spread : 4.0f;
            const float per_px = 1.0f / (2.0f * spread * num::max(k, 0.01f));
            // Half a display pixel in field units: the kernel turns the field
            // into an exact distance in px (Euclidean field) and evaluates
            // box-filtered half-plane coverage along the field's gradient.
            const float edge = num::max(per_px * 0.5f, 1e-4f);
            // Font smoothing: tiers above the base carry CoreGraphics'
            // dilation in their geometry (FontStack::sdf_baked_growth_field);
            // only the remainder against this size's real growth is applied
            // here, as a threshold shift (per_px field units per display px)
            // plus CoreGraphics' vertical asymmetry: the top grows 2x, the
            // bottom not at all, i.e. the dilated glyph moves up by it.
            const float baked_px = stack_->sdf_baked_growth_field(stack_->sdf_raster_px(st.size)) * k;
            const float grow_px = stack_->smoothing_px(st.size, FontStack::smoothing_level(st.color)) - baked_px;
            const float grow = grow_px * per_px;
            if (!stack_->config().centred) dst.origin.y -= grow_px;   // CoreGraphics: the growth goes up
            dl.glyph(dst, g.uv, st.color, true, edge, grow, linear_flag);
        } else if (g.is_native) {   // only ever set where os_raster::available
            static const os_raster::TextParams tp = os_raster::text_params();
            dl.glyph_native(dst, g.uv, st.color,
                            Vec4{tp.gamma_ratios[0], tp.gamma_ratios[1], tp.gamma_ratios[2], tp.gamma_ratios[3]},
                            tp.grayscale_contrast);
        } else if (g.is_lcd) {
            dl.glyph_lcd(dst, g.uv, st.color, linear_flag);
        } else {
            dl.glyph(dst, g.uv, st.color, false, 0.0f, 0.0f, linear_flag);
        }
    }

  public:
    /// The texture slot this renderer's glyph quads sample (backends bind
    /// the atlas there).
    [[nodiscard]] std::uint32_t atlas_slot() const noexcept { return slot_; }

  private:
    FontStack*    stack_;
    std::uint32_t slot_;

    /// A drawn run: its quads at `origin` (whole pixels) and the atlas
    /// glyphs they sample, kept alive in the atlas while it is replayed.
    struct Run {
        std::string text;
        TextStyle style;
        Vec2 size{}, frac{}, origin{};
        std::uint64_t epoch = 0, gen = 0, frame = 0;
        std::vector<Instance> quads;
        std::vector<const CachedGlyph*> glyphs;
    };
    static constexpr std::size_t kMaxRuns = 4096;
    static constexpr std::uint64_t kRunTtl = 120;
    mutable std::unordered_map<std::uint64_t, Run> runs_;
    mutable std::uint64_t runs_frame_ = ~0ull;
    mutable std::vector<const CachedGlyph*>* rec_ = nullptr;
};

/// The `backend::CoverageSampler` implementation, so the software rasteriser
/// can read the atlas.
class StackSampler final : public backend::CoverageSampler {
  public:
    explicit StackSampler(const FontStack& stack) : stack_{&stack} {}

    /// Returns the RAW atlas texel. Interpreting it — coverage as-is, or a
    /// distance field that needs thresholding — is the renderer's job,
    /// because only the renderer knows which kind of entry each instance
    /// points at.
    ///
    /// Deciding here from `config().mode` was a bug: in hybrid mode a frame
    /// contains BOTH kinds, so one rule applied to all of them ran small
    /// bitmap text through an SDF threshold and snapped every antialiased
    /// pixel to 0 or 1.
    [[nodiscard]] float sample(std::uint32_t, float u, float v) const override {
        return stack_->atlas().sample(u, v);
    }

    [[nodiscard]] Plane coverage_plane(std::uint32_t) const override {
        const auto& a = stack_->atlas();
        if (a.pixels().empty()) return {};
        return Plane{a.pixels().data(), a.width(), a.height()};
    }

    /// Colour-glyph atlas texel, for `color_glyph` instances (emoji). Straight
    /// RGBA; the renderer premultiplies and blends it verbatim.
    [[nodiscard]] Vec4 sample_rgba(std::uint32_t, float u, float v) const override {
        return stack_->atlas().sample_color(u, v);
    }
    [[nodiscard]] std::uint64_t version() const noexcept override { return stack_->atlas().content_version() + 1; }

  private:
    const FontStack* stack_;
};

}  // namespace mayag::typo
