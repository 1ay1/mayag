#pragma once
// mayag::widget terminal_view — draws a terminal's cell grid
//
//   TermGrid g = my_emulator.snapshot();          // the app's emulator fills it
//   terminal_view(c, "term", g, TermTheme::from(t), {.focused = true})
//
// UI only: this header knows nothing about escape sequences or ptys. It
// draws a grid of styled cells, the way Ghostty/WezTerm/Kitty draw theirs:
//
//   * cells on an exact monospace grid (cell size measured from the real
//     font), runs of equal style merged into one text node per row segment
//   * fg/bg per cell, bold / dim / italic / strike / inverse / hidden,
//     underline styles (single, double, curly, dotted, dashed) in their own
//     colour, wide (2-cell) characters
//   * cursor: block / beam / underline, hollow when the pane is unfocused,
//     drawn over the cell with the glyph re-inverted under a block
//   * selection, search matches (current one emphasised), quick-select hint
//     labels, the hovered hyperlink underlined, IME preedit at the cursor
//   * prompt marks in the left margin (shell integration), a visual-bell
//     flash, dimming of an unfocused split
//
// Interaction (translate with term_hit):
//   Pressed / Dragged on node_id(id) -> term_hit(g, metrics, local) -> cell
//   Scrolled on node_id(id)          -> the app scrolls its viewport

#include "control.hpp"
#include "quad.hpp"
#include "terminal_paint.hpp"
#include "../font/segment.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace mayag::dsl {

// ── the data the widget draws ───────────────────────────────────────────

namespace term_attr {
inline constexpr std::uint16_t bold = 1 << 0, dim = 1 << 1, italic = 1 << 2, inverse = 1 << 3,
                               hidden = 1 << 4, strike = 1 << 5, overline = 1 << 6, link = 1 << 7,
                               blink = 1 << 8,   ///< SGR 5/6: drawn only in TermViewOptions::text_blink_on
                               exact = 1 << 9,   ///< the foreground is a colour the program chose exactly (true colour, 256-colour cube): bold never brightens it
                               rgb_fg = 1 << 10, ///< the foreground is a true colour (not the default or a palette index)
                               rgb_bg = 1 << 11; ///< the background is a true colour
}
enum class TermUnderline : std::uint8_t { none, single, double_, curly, dotted, dashed };
enum class TermCursorShape : std::uint8_t { block, beam, underscore };
enum class TermMark : std::uint8_t { none, prompt, ok, error, running };

/// A symbol the grid fits to its cell, like an icon, when the face that draws
/// it (usually a fallback: Apple Symbols' ⇒, STIX's 𝔄, the emoji font's ☃)
/// is wider than the cell: math and arrows, dingbats and other symbols,
/// number forms (½ Ⅻ), letterlike symbols (℃ №) and mathematical letters.
/// Unfitted they spilled onto their neighbours: "→⇒≠" read as one smear
/// and "a☃b" lost both letters. Unlike an icon, a symbol never borrows the
/// blank cell after it: "a ⇒ b" keeps an even pitch (Ghostty's rule).
[[nodiscard]] constexpr bool term_symbol(char32_t cp) noexcept {
    if (cp < 0x80) return false;
    if (cp >= 0x2800 && cp <= 0x28FF) return false;   // braille: drawn to the cell already, and a TUI graph is thousands of them
    using GC = typo::ucd::GeneralCategory;
    const GC gc = typo::ucd::general_category(cp);
    if (gc == GC::Sm || gc == GC::So) return true;
    if (cp >= 0x2100 && cp <= 0x218F) return true;     // letterlike symbols, number forms
    if (cp >= 0x1D400 && cp <= 0x1D7FF) return true;   // mathematical alphanumerics
    return gc == GC::No && cp >= 0x2150;               // vulgar fractions, circled numbers (not Latin-1's ² ³ ½)
}

struct TermCell {
    std::string   text = " ";          ///< UTF-8 grapheme (may carry combining marks); "" for a wide char's right half
    std::uint32_t fg = 0, bg = 0;      ///< 0xRRGGBB; 0 with `default_fg/bg` set means the theme default
    bool          default_fg = true, default_bg = true;
    std::uint16_t flags = 0;
    TermUnderline ul_style = TermUnderline::none;
    std::uint32_t ul_color = 0;        ///< 0: same as fg (black: 0x01000000, a bit above the colour says "set")
    std::uint8_t  width = 1;           ///< 2 left half of a wide char, 0 right half
    std::uint16_t link = 0;            ///< hyperlink id, 0 none
};

struct TermRowView {
    std::vector<TermCell> cells;
    TermMark              mark = TermMark::none;   ///< shell-integration mark drawn in the margin
    /// A token for `cells`: two rows with the same nonzero version have equal
    /// cells, so the view keys the row's cached subtree on it instead of
    /// hashing every cell each frame. 0 = unknown: the cells are hashed. A
    /// producer that can't PROVE the promise (hand uses toe's row_version,
    /// property-tested in toe/tests/damage_test.cpp) must leave it 0.
    std::uint64_t         version = 0;
    /// Some cell carries term_attr::blink: the row is rebuilt when the text
    /// blink's phase turns (and only such rows are).
    bool                  blinks = false;
};

struct TermSpan { int row = 0, col = 0, len = 1; };     ///< a run of cells on one visible row

struct TermGrid {
    int cols = 80, rows = 24;
    std::vector<TermRowView> lines;    ///< `rows` visible rows, top to bottom
    // cursor
    int             cursor_row = 0, cursor_col = 0;
    bool            cursor_visible = true;
    TermCursorShape cursor_shape = TermCursorShape::block;
    // overlays, all in visible-row coordinates
    std::vector<TermSpan> selection;   ///< selected runs
    std::vector<TermSpan> matches;     ///< search matches
    int                   current_match = -1;
    struct HintLabel { TermSpan at; std::string label; };
    std::vector<HintLabel> hints;      ///< quick select
    std::string            hint_typed; ///< prefix already typed: matching labels highlight it
    std::uint16_t          hover_link = 0;
    std::string            preedit;    ///< IME composition at the cursor
};

/// Colours of the terminal surface.
struct TermTheme {
    std::uint32_t fg = 0xC0CAF5, bg = 0x1A1B26, cursor = 0xC0CAF5, cursor_text = 0x1A1B26;
    std::uint32_t selection_bg = 0x33467C, selection_fg = 0;   ///< 0: keep the cell's fg (black: 0x01000000, any bit above the 24 colour bits says "set")
    std::uint32_t match_bg = 0x3D59A1, match_current_bg = 0xE0AF68, match_current_fg = 0x1A1B26;
    std::uint32_t hint_bg = 0xE0AF68, hint_fg = 0x1A1B26, hint_typed_fg = 0x8C4351;
    std::uint32_t mark_prompt = 0x565F89, mark_ok = 0x9ECE6A, mark_error = 0xF7768E, mark_running = 0x7AA2F7;
    std::uint32_t link = 0x7DCFFF;
    float         bold_brighten = 0.0f;   ///< >0: bold text is mixed this far toward white (not cells flagged term_attr::exact)
    /// >1: every glyph reaches at least this contrast against the colour
    /// behind it (Ghostty's minimum-contrast). The hue stays; only its
    /// lightness moves, and only as far as it must -- a program's yellow on
    /// a white scheme stays yellow and becomes readable. 1 = off.
    float         min_contrast = 1.0f;
    /// Faint (SGR 2) text: how far it stays from the colour behind it, 0..1
    /// (kitty's dim_opacity, Ghostty's faint-opacity). Mixed in Oklab, so
    /// every hue dims by the same perceived step, against the cell's own
    /// background: faint text on a program's panel dims toward the panel.
    float         faint = 0.6f;
    /// >1: a glyph whose colours BOTH come from the palette (the default, an
    /// index) and are indistinguishable on each other -- under 2:1, the
    /// same slot as text and as ground, a scheme whose bright black is its
    /// black -- is lifted to this contrast, its hue kept (Windows Terminal's
    /// adjustIndistinguishableColors "indexed"). A program that named a true
    /// colour meant it: never touched. 0 = off.
    float         distinguish = 0.0f;
};

struct TermViewOptions {
    std::string says{};   ///< for a screen reader: what is on the screen ("": only that it is a terminal)
    float font_size = 13.0f;
    float line_height = 1.25f;      ///< multiple of the font size
    float cell_width = 1.0f;        ///< multiple of the face's advance (glyphs centred in the cell)
    float padding = 8.0f;
    /// Where column 0 starts (logical px); < 0: padding + the mark margin.
    /// An app that centres the grid in its space (equal gaps both sides)
    /// passes the origin it fitted the columns to.
    float origin_x = -1.0f;
    /// Where row 0 starts (logical px); < 0: padding. An app that splits the
    /// leftover of a cell between top and bottom passes the origin it fitted.
    float origin_y = -1.0f;
    bool  focused = true;
    bool  cursor_on = true;         ///< blink phase (the app's clock)
    bool  takes_typing = false;     ///< what is typed goes here with nothing else focused: the input method is on, at the cursor (Style::takes_typing)
    float dim_unfocused = 0.0f;     ///< 0..1 darken when not focused (splits)
    float veil = 0.0f;              ///< 0..1 every colour of the grid this far toward the paper, and no cursor: a still of a screen, not a live one
    float bell = 0.0f;              ///< 0..1 visual-bell flash strength
    bool  marks = true;             ///< draw shell-integration marks in a margin
    float opacity = 1.0f;           ///< background opacity (translucent windows)
    /// The face role cells are set in. FontFamily::mono by default: a
    /// stack with a monospace face (FontStack::add_family) gets a true grid;
    /// one without falls back to its UI chain, as before.
    FontFamily family = FontFamily::mono;
    /// Programming ligatures (`liga`, `clig`, `calt`): `->` `!=` `===` as the
    /// face draws them. They never break the grid: every cluster still takes
    /// exactly the cells of the characters it joined.
    bool ligatures = false;
    /// The phase of SGR 5/6 blinking text: false hides it (the app's clock).
    bool text_blink_on = true;
    /// Anything that changes what the stack shapes without changing a cell
    /// (FontStack::generation: a face swapped, its features set): rows built
    /// before are rebuilt.
    std::uint64_t font_key = 0;
    /// Smooth cursor: where the cursor is DRAWN, as an offset in cells from
    /// its cell (the app eases it toward 0).
    float cursor_dx = 0.0f, cursor_dy = 0.0f;
    /// The cursor's opacity: an app fading its blink in and out passes the
    /// phase here (with cursor_on true) instead of toggling cursor_on.
    float cursor_alpha = 1.0f;
    /// kitty's cursor trail: the quad tl, tr, br, bl (cells, in the grid's
    /// frame) the app's cursor_fx::Trail has its corners at, drawn in the
    /// cursor colour over the text and under the cursor, which it ends in.
    /// `cursor_trail_a` 0 = none.
    float cursor_trail_x[4]{}, cursor_trail_y[4]{};
    float cursor_trail_a = 0.0f;
    /// Smooth scrolling: every row is drawn this many px lower (the app passes
    /// one extra row above the viewport and a negative offset of up to a row,
    /// so the grid slides by sub-row amounts; the view clips the rest).
    float y_offset = 0.0f;
    /// The first row's ground reaches this many px above its cells, the last
    /// row's this many below (an app that runs a program's bar on to the edge
    /// of its room): its colours, a selection on it and the characters that
    /// draw a shape fill the taller row; its text, and the cursor and hints on
    /// it, stand in the middle (TermRowPaint::rise, term_fill_row,
    /// term_edge_shift). Which row is where does not move: hit testing.
    float first_row_rise = 0.0f, last_row_drop = 0.0f;
    /// Glow under the cursor (0..1), for a cursor that reads as a light source.
    float cursor_glow = 0.0f;
    /// What to draw: everything, or one half of the grid so a host can slot
    /// pictures between them (kitty's z < 0: over cell backgrounds, under
    /// the text) -- `backgrounds` is the cell colours and the marks;
    /// `text` the rest (glyphs, decorations, cursor, overlays).
    enum class Layer : std::uint8_t { all, backgrounds, text };
    Layer layer = Layer::all;
};

/// How far the text of view row `row` (fractional: a cursor on its way) stands
/// from its cells, `rows` of them, when the first row reaches `rise` px above
/// its own and the last `drop` px below: half of each, eased over the row beside.
[[nodiscard]] inline float term_edge_shift(float row, int rows, float rise, float drop, float dpr) noexcept {
    const auto mid = [&](float v) { return std::round(v * 0.5f * dpr) / dpr; };
    if (rows == 1) return mid(rise + drop) - rise;
    const float first = std::clamp(1.0f - row, 0.0f, 1.0f), last = std::clamp(row - static_cast<float>(rows - 2), 0.0f, 1.0f);
    return (mid(rise) - rise) * first + mid(drop) * last;
}

/// Geometry of the last draw, for hit testing and for sizing the pty
/// (cols/rows that fit). Written by the view, like ScrollState.
struct TermMetrics {
    float cell_w = 8.0f, cell_h = 16.0f;
    float origin_x = 8.0f, origin_y = 8.0f;   ///< first cell, relative to the widget
    int   fit_cols = 80, fit_rows = 24;       ///< what the widget's size can hold
};

[[nodiscard]] constexpr Color<Srgb> rgb_of(std::uint32_t v, float a = 1.0f) noexcept {
    return Color<Srgb>{static_cast<float>((v >> 16) & 255) / 255.0f, static_cast<float>((v >> 8) & 255) / 255.0f,
                       static_cast<float>(v & 255) / 255.0f, a};
}

/// A local point (relative to the widget) to the cell under it.
[[nodiscard]] inline TermSpan term_hit(const TermGrid& g, const TermMetrics& m, Vec2 local) {
    const int col = std::clamp(static_cast<int>(std::floor((local.x - m.origin_x) / m.cell_w)), 0, std::max(g.cols - 1, 0));
    const int row = std::clamp(static_cast<int>(std::floor((local.y - m.origin_y) / m.cell_h)), 0, std::max(g.rows - 1, 0));
    return {row, col, 1};
}

namespace detail {
/// The context's text measurer and device-pixel ratio (a control context, or
/// a wrapper holding one as `.c`); the default measurer and 1 without them.
template <class C>
[[nodiscard]] const layout::TextMeasurer& term_measurer(const C& c) {
    if constexpr (requires { c.c.measurer(); }) return c.c.measurer();
    else if constexpr (requires { c.measurer(); }) return c.measurer();
    else return layout::default_measurer();
}
template <class C>
[[nodiscard]] float term_dpr(const C& c) {
    if constexpr (requires { c.c.dpi_scale; }) return c.c.dpi_scale > 0.0f ? c.c.dpi_scale : 1.0f;
    else if constexpr (requires { c.dpi_scale; }) return c.dpi_scale > 0.0f ? c.dpi_scale : 1.0f;
    else return 1.0f;
}
/// The width of a cell: the face's advance, in whole device pixels.
template <class C>
[[nodiscard]] float term_cell_width(const C& c, float size, FontFamily fam = FontFamily::mono) {
    return term_cell_metrics(term_measurer(c), size, 1.0f, fam, term_dpr(c)).cell_w;
}
[[nodiscard]] inline bool in_spans(const std::vector<TermSpan>& v, int row, int col, int* which = nullptr) {
    for (std::size_t i = 0; i < v.size(); ++i)
        if (v[i].row == row && col >= v[i].col && col < v[i].col + v[i].len) { if (which) *which = static_cast<int>(i); return true; }
    return false;
}

/// A glyph that draws a SHAPE in its colour rather than a letter: box drawing,
/// block elements, braille, Powerline. A TUI paints a groove or a half-block
/// picture with them in the same colour as the ground on purpose; lifting
/// that colour would draw a seam, so neither `distinguish` nor `min_contrast`
/// touches them (a card padded with half blocks of its own colour got a bright
/// frame around it).
[[nodiscard]] inline bool drawn_shape(const std::string& t) noexcept {
    const auto u = [&](std::size_t i) { return static_cast<unsigned char>(t[i]); };
    if (t.size() == 4) {   // sextants, wedges, eighths; octants
        const char32_t cp = static_cast<char32_t>((u(0) & 0x07) << 18 | (u(1) & 0x3F) << 12 | (u(2) & 0x3F) << 6 | (u(3) & 0x3F));
        return (cp >= 0x1FB00 && cp <= 0x1FBAF) || (cp >= 0x1CD00 && cp <= 0x1CDE5);
    }
    if (t.size() != 3) return false;
    const char32_t cp = static_cast<char32_t>((u(0) & 0x0F) << 12 | (u(1) & 0x3F) << 6 | (u(2) & 0x3F));
    return (cp >= 0x2500 && cp <= 0x259F) || (cp >= 0x2800 && cp <= 0x28FF) || (cp >= 0xE0B0 && cp <= 0xE0D7);
}

}  // namespace detail

template <ControlContext C>
[[nodiscard]] inline Node terminal_view(const C& c, std::string_view id, const TermGrid& g, const TermTheme& th,
                                        const TermViewOptions& o, TermMetrics* out_metrics = nullptr) {
    const float dpr = detail::term_dpr(c);
    const layout::TextMeasurer& tmeas = detail::term_measurer(c);
    const TermCellMetrics cm = term_cell_metrics(tmeas, o.font_size, o.line_height, o.family, dpr, o.cell_width);
    const float cw = cm.cell_w, ch = cm.cell_h;   // whole device pixels
    // Every edge on a device pixel: the cell (above), the origin and the
    // smooth-scroll offset, so column n starts at exactly origin + n * cw.
    const auto snap = [&](float v) { return std::round(v * dpr) / dpr; };
    const float margin = o.marks ? 10.0f : 0.0f;
    const float ox = snap(o.origin_x >= 0.0f ? o.origin_x : o.padding + margin), oy = snap(o.origin_y >= 0.0f ? o.origin_y : o.padding);
    const float yoff = snap(o.y_offset);
    if (out_metrics != nullptr) {
        out_metrics->cell_w = cw; out_metrics->cell_h = ch;
        out_metrics->origin_x = ox; out_metrics->origin_y = oy;
    }
    const auto col_x = [&](int col) { return ox + static_cast<float>(col) * cw; };
    const auto row_y = [&](int row) { return oy + yoff + static_cast<float>(row) * ch; };
    const auto bright = [&](Color<Srgb> col, bool is_bold) {
        return is_bold && th.bold_brighten > 0.0f ? mix(col, colors::white, th.bold_brighten) : col;
    };
    // the veil, in each colour drawn (glyphs paint over every rect of the view:
    // a wash laid on top would cover the cell colours and leave the text as bright)
    const float veil = std::clamp(o.veil, 0.0f, 1.0f);
    const auto veiled = [&](Color<Srgb> col) { return veil > 0.0f ? mix(col, rgb_of(th.bg, col.a), veil) : col; };

    std::vector<Node> layers;
    const auto rect = [&](float x, float y, float w, float h, Color<Srgb> col, float r = 0.0f) {
        layers.push_back((box() | size(std::max(w, 0.0f), std::max(h, 0.0f)) | bg(col) | radius(r) | absolute(x, y)).build());
    };

    const int nrows = std::min(g.rows, static_cast<int>(g.lines.size()));
    const float rise = std::max(snap(o.first_row_rise), 0.0f), drop = std::max(snap(o.last_row_drop), 0.0f);
    const auto text_y = [&](float row) { return oy + yoff + row * ch + term_edge_shift(row, nrows, rise, drop, dpr); };   // where a row's text stands
    // ── rows, each one memoised subtree ──
    // A typed character changes one row: the other rows come back from last
    // frame already cascaded and laid out, and paint reuses them too. The key
    // is everything a row draws from -- its cells, its mark, the selection /
    // search spans on it, the hovered link, the theme and the metrics -- but
    // NOT where it is: each row is built at y = 0 and placed by a wrapper, so
    // a scroll (a glide by the pixel, a whole row, a page) moves last frame's
    // rows -- layout translates them, paint replays them -- and builds only
    // the rows that came into view.
    const std::uint64_t frame_key = [&] {
        MemoKey k;
        k.add(cw).add(ch).add(ox).add(oy).add(o.font_size).add(o.marks).add(o.padding).add(dpr)
         .add(cm.ascent).add(cm.descent).add(cm.underline_top).add(cm.underline_size).add(cm.strike_top)
         .add(static_cast<int>(o.family)).add(o.ligatures).add(o.font_key).add(g.hover_link).add(g.cols)
         .add(th.fg).add(th.bg).add(th.selection_bg).add(th.selection_fg).add(th.match_bg).add(th.match_current_bg)
         .add(th.match_current_fg).add(th.link).add(th.bold_brighten).add(th.mark_prompt).add(th.mark_ok)
         .add(th.mark_error).add(th.mark_running).add(th.min_contrast).add(th.faint).add(th.distinguish).add(static_cast<int>(o.layer)).add(o.veil);
        return static_cast<std::uint64_t>(k);
    }();
    // Two rows with equal keys in one frame (blank rows, a repeated line)
    // would share one cache entry; the second of them is told apart by its
    // count, which stays put while the rows scroll together.
    // (a table of the keys so far, probed: a map made a node for every row of every frame)
    std::size_t seen_mask = 64;
    while (seen_mask < static_cast<std::size_t>(std::max(g.rows, 0)) * 2) seen_mask *= 2;
    std::vector<std::pair<std::uint64_t, int>> seen(seen_mask, {0, 0});
    --seen_mask;
    const auto seen_times = [&](std::uint64_t key) {
        for (std::size_t at = static_cast<std::size_t>(key ^ (key >> 29)) & seen_mask;; at = (at + 1) & seen_mask) {
            auto& [k, n] = seen[at];
            if (n != 0 && k != key) continue;
            k = key;
            return n++;
        }
    };
    const auto row_key = [&](int r, const TermRowView& row) {
        MemoKey k;
        k.add(frame_key).add(static_cast<int>(row.mark)).add(row.cells.size());
        if (row.blinks) k.add(o.text_blink_on ? 2 : 1);
        if (row.version != 0) k.add(row.version);
        else for (const auto& cell : row.cells)
            k.add(cell.text).add(cell.fg).add(cell.bg).add(cell.default_fg).add(cell.default_bg).add(cell.flags)
             .add(static_cast<int>(cell.ul_style)).add(cell.ul_color).add(cell.width).add(cell.link);
        for (const auto& sp : g.selection) if (sp.row == r) k.add(sp.col).add(sp.len);
        k.add(-1);
        for (std::size_t i = 0; i < g.matches.size(); ++i)
            if (const auto& sp = g.matches[i]; sp.row == r) k.add(sp.col).add(sp.len).add(static_cast<int>(i) == g.current_match);
        const auto key = static_cast<std::uint64_t>(k);
        const int dup = seen_times(key);
        return dup == 0 ? key : static_cast<std::uint64_t>(MemoKey{}.add(key).add(dup));
    };
    const float row_w = ox + static_cast<float>(g.cols + 2) * cw + margin;
    std::vector<Node> all_layers = std::move(layers);
    all_layers.reserve(all_layers.size() + static_cast<std::size_t>(std::max(nrows, 0)) + 16);
    // What every row's key holds of the context (its size, its scale, its
    // theme by value) is asked for once, where the context can say it.
    std::uint64_t memo_fp = 0, memo_ia = 0;
    if constexpr (requires { c.memo_fingerprint(); c.memo_interaction(); }) { memo_fp = c.memo_fingerprint(); memo_ia = c.memo_interaction(); }
    const auto row_memo = [&](std::uint64_t key, auto&& build) -> Node {
        if constexpr (requires { c.memoize_with(memo_fp, memo_ia, std::uint64_t{}, key, build); }) return c.memoize_with(memo_fp, memo_ia, 0, key, build);
        else return memo(key, build);
    };
    // A row is two subtrees: what lies under its text (its mark, its cells'
    // backgrounds, the characters drawn as geometry) and its text (glyphs,
    // decorations) -- and the screen is every row's first half, then every
    // row's second. Row by row, each background lay over the row before: a
    // descender that reaches a pixel into the next cell was cut off where
    // that cell had a colour and showed where it had none, and whoever plans
    // the frame for a GPU had to keep that order -- row 2's backgrounds above
    // row 1's text, its text above those -- a layer and a render pass a row
    // until the layers ran out: a screen of coloured cells (an editor with a
    // theme, a file manager) was seventeen passes, planned anew and presented
    // whole each frame. Backgrounds under all the text is two passes, and no
    // glyph is cut by a neighbour's colour. One walk of the row's cells makes
    // both halves (`build`: the half not asked for is kept for the other's
    // memo, which misses when this one does -- their keys differ by a word).
    // A row with nothing under its text -- most rows of a shell -- is one
    // subtree, as it always was: its text half says so (TermRowPaint::has_under,
    // on the glyphs' canvas, which a row in halves always has).
    const bool halves = o.layer == TermViewOptions::Layer::all;
    const auto has_under = [](const Node& half) {
        const auto find = [](auto&& self, const Node& n, int depth) -> const TermRowPaint* {
            if (n.canvas() == &term_detail::paint_row) return static_cast<const TermRowPaint*>(n.canvas_user());
            if (depth > 0)
                for (const Node& k : n.children())
                    if (const TermRowPaint* p = self(self, k, depth - 1)) return p;
            return nullptr;
        };
        const TermRowPaint* p = find(find, half, 2);   // (the canvas itself, or one of a box's list of layers)
        return p == nullptr || p->has_under;           // (nobody to say: ask for it)
    };
    std::vector<Node> text_halves;
    if (halves) text_halves.reserve(static_cast<std::size_t>(std::max(nrows, 0)));
    for (int r = 0; r < nrows; ++r) {
        const auto& row = g.lines[static_cast<std::size_t>(r)];
        constexpr float y = 0.0f;   // the row's own top: it is placed below (Node::place_at)
        const float up = r == 0 ? rise : 0.0f, down = r == nrows - 1 ? drop : 0.0f, row_h = ch + up + down;
        const std::uint64_t cells_key = row_key(r, row), key = row_h == ch ? cells_key : static_cast<std::uint64_t>(MemoKey{}.add(cells_key).add(up).add(down));
        std::optional<Node> spare_under, spare_text;
        const auto build = [&](TermViewOptions::Layer part) -> Node {
        layers.clear();
        const int ncols = std::min(g.cols, static_cast<int>(row.cells.size()));

        // ── shell-integration mark ──
        if (o.marks && row.mark != TermMark::none) {
            const std::uint32_t mc = row.mark == TermMark::error ? th.mark_error : row.mark == TermMark::ok ? th.mark_ok
                                   : row.mark == TermMark::running ? th.mark_running : th.mark_prompt;
            rect(ox - margin + 2, y + up + 2, 3, ch - 4, rgb_of(mc), 1.5f);   // in the gutter left of column 0, clear of the window's edge
        }

        // ── backgrounds: merged runs of equal colour, painted with the
        // drawn characters and decorations by the row's canvases ──
        auto below = std::make_shared<TermRowPaint>();   // under the text: backgrounds
        auto glyphs = std::make_shared<TermRowPaint>();  // the text: shaped runs
        auto over = std::make_shared<TermRowPaint>();    // above it: drawn characters, decorations
        below->m = glyphs->m = over->m = cm;
        below->cols = glyphs->cols = over->cols = g.cols;
        below->rise = glyphs->rise = over->rise = up;
        below->drop = glyphs->drop = over->drop = down;
        const std::size_t below_at = layers.size();
        int run_start = 0;
        Color<Srgb> run_bg{};
        bool run_on = false;
        const auto cell_bg = [&](int col) -> std::pair<bool, Color<Srgb>> {
            const TermCell& cell = row.cells[static_cast<std::size_t>(col)];
            int mi = -1;
            if (detail::in_spans(g.matches, r, col, &mi))
                return {true, rgb_of(mi == g.current_match ? th.match_current_bg : th.match_bg)};
            if (detail::in_spans(g.selection, r, col)) return {true, rgb_of(th.selection_bg)};
            const bool inv = (cell.flags & term_attr::inverse) != 0;
            const bool def = inv ? cell.default_fg : cell.default_bg;
            if (def && !inv) return {false, {}};
            return {true, veiled(rgb_of(inv ? (cell.default_fg ? th.fg : cell.fg) : cell.bg))};
        };
        for (int col = 0; col <= ncols; ++col) {
            const auto [has, colr] = col < ncols ? cell_bg(col) : std::pair<bool, Color<Srgb>>{false, {}};
            const bool same = has == run_on && (!has || colr == run_bg);
            if (!same) {
                if (run_on) below->fills.push_back({run_start, col, run_bg});
                run_start = col; run_bg = colr; run_on = has;
            }
        }

        // ── glyphs: merged runs of equal style ──
        std::vector<Node> runs;
        Color<Srgb> mc_in_f{-1.0f, 0.0f, 0.0f, 0.0f}, mc_in_b{}, mc_out{};   // min_contrast: the last pair fixed
        float mc_want = 0.0f;
        // the last pair measured: a run's cells share both colours, and the
        // ratio is two gamma decodes (powf) a cell otherwise
        Color<Srgb> cr_f{-1.0f, 0.0f, 0.0f, 0.0f}, cr_b{};
        float cr_v = 1.0f;
        const auto ratio = [&](Color<Srgb> f, Color<Srgb> b) {
            if (!(f == cr_f) || !(b == cr_b)) { cr_f = f; cr_b = b; cr_v = contrast_ratio(f, b); }
            return cr_v;
        };
        int c0 = 0;
        // A cell's ink is worked out from its own style and the theme's
        // alone unless a selection or a match lies on the row -- and a
        // row's cells are runs of one style. The last one's ink is the
        // next one's when both are styled alike: each cell of a row was
        // put through bold, contrast and veil to learn it is the colour of
        // the cell before it.
        const bool row_spans = [&] {
            for (const auto& sp : g.matches) if (sp.row == r) return true;
            for (const auto& sp : g.selection) if (sp.row == r) return true;
            return false;
        }();
        struct FgMemo {
            bool on = false, default_fg = false, default_bg = false, fix_pair = false, lift = false;
            std::uint16_t flags = 0, link = 0;
            std::uint32_t fg = 0, bg = 0;
            Color<Srgb> out{};
        } fg_memo;
        while (c0 < ncols) {
            const TermCell& a = row.cells[static_cast<std::size_t>(c0)];
            const auto fg_of = [&](const TermCell& cell, int col) -> Color<Srgb> {
                int mi = -1;
                if (row_spans) {
                    if (detail::in_spans(g.matches, r, col, &mi) && mi == g.current_match) return rgb_of(th.match_current_fg);
                    if (detail::in_spans(g.selection, r, col) && th.selection_fg != 0) return rgb_of(th.selection_fg);
                }
                const bool inv = (cell.flags & term_attr::inverse) != 0;
                const bool faint = (cell.flags & term_attr::dim) != 0;
                const bool shown = (cell.flags & term_attr::hidden) == 0;
                // both colours the palette's (whichever way inverse swaps them): a pair the scheme made, not the program
                const bool palette_pair = (cell.flags & (term_attr::rgb_fg | term_attr::rgb_bg)) == 0;
                const bool words = shown && !((th.distinguish > 1.0f || th.min_contrast > 1.0f) && detail::drawn_shape(cell.text));
                const bool fix_pair = th.distinguish > 1.0f && palette_pair && words, lift = th.min_contrast > 1.0f && words;
                if (!row_spans && fg_memo.on && fg_memo.flags == cell.flags && fg_memo.link == cell.link &&
                    fg_memo.default_fg == cell.default_fg && fg_memo.default_bg == cell.default_bg &&
                    fg_memo.fg == cell.fg && fg_memo.bg == cell.bg && fg_memo.fix_pair == fix_pair && fg_memo.lift == lift)
                    return fg_memo.out;
                Color<Srgb> f = inv ? (cell.default_bg ? rgb_of(th.bg) : rgb_of(cell.bg))
                                    : (cell.default_fg ? rgb_of(th.fg) : rgb_of(cell.fg));
                f = bright(f, (cell.flags & term_attr::bold) != 0 && (cell.flags & term_attr::exact) == 0);
                if (faint || fix_pair || lift) {
                    const auto [has_bg, under] = cell_bg(col);
                    const Color<Srgb> b = has_bg ? under : rgb_of(th.bg);
                    // against the cell's own background (inverse: its fg colour); the
                    // last pair is remembered -- a run's cells share both colours
                    float want = lift ? th.min_contrast : 1.0f;
                    if (fix_pair && want < th.distinguish && ratio(f, b) < 2.0f) want = th.distinguish;
                    if (want > 1.0f) {
                        if (!(f == mc_in_f) || !(b == mc_in_b) || mc_want != want) { mc_in_f = f; mc_in_b = b; mc_want = want; mc_out = legible(f, b, want); }
                        f = mc_out;
                    }
                    // faint: th.faint of the way from its background, mixed in Oklab (an even perceived
                    // step for every hue) -- an opaque colour, so on a translucent window the text does
                    // not take on the desktop behind
                    if (faint) {
                        const float k = th.faint < 0.0f ? 0.0f : th.faint > 1.0f ? 1.0f : th.faint;
                        const auto fo = f.to<Oklab>(), bo = b.to<Oklab>();
                        const auto m = Color<Oklab>{bo.c0 + (fo.c0 - bo.c0) * k, bo.c1 + (fo.c1 - bo.c1) * k, bo.c2 + (fo.c2 - bo.c2) * k, f.a}.to<Srgb>();
                        f = Color<Srgb>{m.c0, m.c1, m.c2, f.a};
                    }
                }
                if (cell.link != 0 && cell.link == g.hover_link) f = rgb_of(th.link);
                f = veiled(f);
                if (!row_spans) fg_memo = {true, cell.default_fg, cell.default_bg, fix_pair, lift, cell.flags, cell.link, cell.fg, cell.bg, f};
                return f;
            };
            const Color<Srgb> fa = fg_of(a, c0);
            int c1 = c0 + 1;
            while (c1 < ncols) {
                const TermCell& b = row.cells[static_cast<std::size_t>(c1)];
                if (b.flags != a.flags || b.ul_style != a.ul_style || b.link != a.link || !(fg_of(b, c1) == fa) ||
                    b.width == 2 || a.width == 2) break;
                ++c1;
            }
            // Text of the run, as SEGMENTS of non-blank cells: blank stretches
            // (the trailing spaces that fill most of every terminal row, the
            // gaps between `ls` columns) produce no glyphs at all. A run used
            // to be one string including them: a fullscreen frame shaped and
            // placed ~38k space glyphs to draw ~500 characters (11 ms of
            // paint). Wide characters' right halves are skipped; box and
            // block characters are drawn as geometry and count as blank.
            const bool hidden_run = (a.flags & term_attr::hidden) != 0 || ((a.flags & term_attr::blink) != 0 && !o.text_blink_on);
            const auto blank_at = [&](int k) {
                const TermCell& cell = row.cells[static_cast<std::size_t>(k)];
                if (cell.width == 0) return true;
                if (const char32_t cp = term_single_cp(cell.text); cp != 0 && term_drawn(cp)) return true;
                return cell.text.empty() || cell.text == " ";
            };
            for (int k = c0; k < c1; ++k) {
                const TermCell& cell = row.cells[static_cast<std::size_t>(k)];
                if (cell.width == 0 || hidden_run) continue;
                if (const char32_t cp = term_single_cp(cell.text); cp != 0 && term_drawn(cp)) {
                    // opaque, so strokes that meet (overlapping at a join)
                    // never show a darker seam: faint is pre-mixed with what is under it
                    Color<Srgb> fc = fa;
                    if (fc.a < 0.999f) {
                        const auto [has_bg, ub] = cell_bg(k);
                        fc = mix(has_bg ? ub : rgb_of(th.bg), Color<Srgb>{fa.c0, fa.c1, fa.c2, 1.0f}, fa.a);
                    }
                    (halves ? below : over)->cells.push_back({k, cp, fc});   // (no glyph shares its cell: under the text when the row is in halves)
                }
            }
            constexpr int kGap = 4;   // this many blank cells end a segment
            // One shaped run: `cells` columns from `col`, nudged by `shift`, at
            // `scale` of the size -- painted by the row's glyph canvas exactly
            // as a text node there would be (render::canvas_text), with the
            // style these modifiers give one.
            const auto emit = [&](std::string text, int col, int cells, float shift, float scale = 1.0f) {
                // The line box is exactly the cell: the baseline lands where
                // text_first_baseline puts it for a box `ch` tall (half the
                // leading above the ascent, half below the descent), which
                // is where the row's canvas puts the underline and strike.
                // The grid is cells, not text roles: its size IS the cell metric (cw, ch are
                // measured from o.font_size), so it is never a tier and never snapped.
                const float fs = o.font_size * scale;
                Style run;
                font(fs).apply(run); family(o.family).apply(run); fg(fa).apply(run); ligatures(o.ligatures).apply(run);
                clip_text.apply(run);
                cell_grid(cw).apply(run);   // every cluster exactly its cells: a fallback glyph never shifts the row
                line_height(ch / fs).apply(run);
                (((a.flags & term_attr::bold) != 0) ? bold : weight(FontWeight::regular)).apply(run);
                if ((a.flags & term_attr::italic) != 0) run.text.italic = true;
                const float w = static_cast<float>(std::max(cells, 1)) * cw;
                glyphs->texts.push_back({std::move(text), col_x(col) + shift - ox, w, run.text});
            };
            int s = c0;
            while (!hidden_run && s < c1) {
                while (s < c1 && blank_at(s)) ++s;
                if (s >= c1) break;
                int e = s, last = s, gap = 0;   // last: one past the last non-blank cell
                for (; e < c1; ++e) {
                    if (blank_at(e)) { if (++gap >= kGap) break; }
                    else { gap = 0; last = e + 1; }
                }
                std::string text;
                int from = s, cells = 0;
                for (int k = s; k < last; ++k) {
                    const TermCell& cell = row.cells[static_cast<std::size_t>(k)];
                    if (cell.width == 0) continue;
                    if (text.empty()) from = k;
                    if (const char32_t cp = term_single_cp(cell.text); cp != 0 && term_drawn(cp)) { text += ' '; ++cells; continue; }
                    const std::string_view ctext = cell.text.empty() ? std::string_view{" "} : std::string_view{cell.text};
                    const int want = cell.width == 2 ? 2 : 1;
                    // The shaper sets a grapheme in the cells modern terminals
                    // give it; a program that disagrees (wcwidth from another
                    // Unicode, mode 2027 off: a ❤\uFE0F in one cell) still owns
                    // its columns -- that cell is shaped alone, centred in them,
                    // so nothing after it moves.
                    const int got = ctext.size() == 1 && static_cast<unsigned char>(ctext[0]) < 0x80u ? 1 : typo::seg::grid_cells(ctext);
                    // Icons (Nerd Fonts' private-use symbols), symbols
                    // (term_symbol: arrows, math, dingbats, a text-default
                    // emoji) and emoji sequences drawn as one picture (a
                    // keycap without VS16 in one cell, a ZWJ pair the font
                    // has no single image for): the face often draws them
                    // wider than their cells and they spilled over their
                    // neighbours. Their ink is fitted: into two cells when a
                    // blank one follows, as Ghostty and kitty allow, else
                    // shrunk into their own; centred either way.
                    const char32_t ic = term_single_cp(ctext);
                    const bool emoji_seq = ic == 0 && [&] {
                        std::size_t at = 0;
                        const char32_t first = typo::seg::detail::decode_at(ctext, at);
                        return typo::ucd::is_extended_pictographic(first) || ctext.find("\xE2\x83\xA3") != std::string_view::npos;   // U+20E3
                    }();
                    if ((emoji_seq || (ic != 0 && (term_icon(ic) || term_symbol(ic)))) && got == want) {
                        TextStyle st;
                        st.size = o.font_size;
                        st.family = o.family;
                        st.cell_px = cw;   // measured as drawn: the same face (text presentation) and centring
                        if ((a.flags & term_attr::bold) != 0) st.weight = FontWeight::bold;
                        const auto [il, ir] = tmeas.ink_x(ctext, st);
                        const float room = static_cast<float>(want) * cw, slack = 0.5f / dpr;
                        if (ir - il > 0.0f && (il < -slack || ir > room + slack)) {
                            const auto blank_after = [&] {
                                if (k + 1 >= ncols) return false;
                                const TermCell& nx = row.cells[static_cast<std::size_t>(k + 1)];
                                return nx.width == 1 && (nx.text.empty() || nx.text == " ");
                            };
                            // an icon or an emoji (square art) may borrow a blank cell after it;
                            // a symbol keeps its own, so "a ⇒ b" keeps an even pitch
                            const bool may_borrow = emoji_seq || term_icon(ic);
                            const int span = want == 1 && may_borrow && blank_after() ? 2 : want;
                            const float scale = std::min(1.0f, static_cast<float>(span) * cw / (ir - il));
                            // the ink was measured on the grid (centred in `want` cells, the face
                            // the grid picks); scaled by `scale` its centre moves to room/2 + scale
                            // * (its offset from there) -- shift that onto the span's centre
                            const float shift = static_cast<float>(span) * cw * 0.5f - room * 0.5f - ((il + ir) * 0.5f - room * 0.5f) * scale;
                            if (!text.empty()) emit(std::move(text), from, cells, 0.0f);
                            text.clear();
                            cells = 0;
                            emit(std::string{ctext}, k, want, shift, scale);
                            continue;
                        }
                    }
                    if (got != want) {
                        if (!text.empty()) emit(std::move(text), from, cells, 0.0f);
                        text.clear();
                        cells = 0;
                        emit(std::string{ctext}, k, got, static_cast<float>(want - got) * cw * 0.5f);
                        continue;
                    }
                    text += ctext;
                    cells += want;
                }
                if (!text.empty()) emit(std::move(text), from, cells, 0.0f);
                s = e;
            }
            // Decorations.
            const Color<Srgb> ulc = a.ul_color != 0 ? veiled(rgb_of(a.ul_color)) : fa;
            const float run_w = static_cast<float>(c1 - c0) * cw;
            // A hyperlink run says so under the pointer: an id-less layer
            // with a pointer cursor. Clicks pass through to the grid (no id);
            // only the pointer's shape changes, as in every modern terminal.
            if (a.link != 0)
                layers.push_back((box() | size(run_w, row_h) | absolute(col_x(c0), y)
                                  | cursor(CursorShape::pointer)).build());
            const bool link_hover = a.link != 0 && a.link == g.hover_link;
            const TermUnderline ul = link_hover ? TermUnderline::single : a.ul_style;
            using Deco = TermRowPaint::Deco;
            if (ul != TermUnderline::none) {
                const Deco kind = ul == TermUnderline::double_ ? Deco::double_ : ul == TermUnderline::curly ? Deco::curly
                                : ul == TermUnderline::dotted ? Deco::dotted : ul == TermUnderline::dashed ? Deco::dashed : Deco::single;
                over->lines.push_back({c0, c1, kind, ulc});
            }
            if ((a.flags & term_attr::strike) != 0 && !hidden_run) over->lines.push_back({c0, c1, Deco::strike, fa});
            if ((a.flags & term_attr::overline) != 0) over->lines.push_back({c0, c1, Deco::overline, fa});
            c0 = c1;
        }
        (void)runs;
        if (row_h != ch) term_fill_row((halves ? below : over)->cells);
        // sized by the GRID, not the view: a view resized around an unchanged
        // grid (a pane edge being dragged) keeps every row's layout and paint
        // (out of flow at no place of its own: where it goes is not the row's to know)
        const auto boxed = [&](std::vector<Node> ls) { return (z(h_list(std::move(ls))) | size(row_w, row_h) | absolute(0.0f, 0.0f)).build(); };
        if (halves) {
            std::vector<Node> text_layers(std::make_move_iterator(layers.begin() + static_cast<std::ptrdiff_t>(below_at)), std::make_move_iterator(layers.end()));
            layers.resize(below_at);
            const bool under = below_at != 0 || !below->empty();
            glyphs->has_under = over->has_under = under;
            if (!below->empty()) layers.push_back(term_row_canvas(std::move(below), ox, y));
            text_layers.push_back(term_row_canvas(std::move(glyphs), ox, y));   // (always, a blank row's too: it says whether the row has an under half)
            if (!over->empty()) text_layers.push_back(term_row_canvas(std::move(over), ox, y));
            // (backgrounds alone, no mark: the canvas is the half -- a box around it was a node a row for nothing)
            Node under_half = !under ? Node{} : layers.size() == 1 && below_at == 0 ? std::move(layers.front()) : boxed(std::move(layers));
            const bool lone_text = text_layers.size() == 1;
            Node text_half = lone_text ? std::move(text_layers.front()) : boxed(std::move(text_layers));
            if (part == TermViewOptions::Layer::backgrounds) { spare_text = std::move(text_half); return under_half; }
            if (under) spare_under = std::move(under_half);
            return text_half;
        }
        if (o.layer == TermViewOptions::Layer::backgrounds) {   // the cell colours (and the mark) alone
            layers.resize(below_at);
            if (!below->empty()) layers.push_back(term_row_canvas(std::move(below), ox, y));
        } else {
            if (o.layer == TermViewOptions::Layer::text)   // no backgrounds, no mark: the other layer has them
                layers.erase(layers.begin(), layers.begin() + static_cast<std::ptrdiff_t>(below_at));
            else if (!below->empty())
                layers.insert(layers.begin() + static_cast<std::ptrdiff_t>(below_at), term_row_canvas(std::move(below), ox, y));
            if (!glyphs->empty()) layers.push_back(term_row_canvas(std::move(glyphs), ox, y));
            if (!over->empty()) layers.push_back(term_row_canvas(std::move(over), ox, y));
        }
        return boxed(std::move(layers));
      };
        const Vec2 at{0.0f, row_y(r) - up};
        // (the text first: it says whether the row has an under half)
        Node row_node = row_memo(key, [&]() -> Node {
            if (spare_text) return std::move(*spare_text);
            return build(TermViewOptions::Layer::text);
        });
        // (a half that is one canvas starts at the grid's left; a box of layers at the view's)
        const auto put = [&](Node& n) { n.place_at(n.canvas() == &term_detail::paint_row ? Vec2{ox + at.x, at.y} : at); };
        put(row_node);
        if (halves && has_under(row_node)) {
            Node under_node = row_memo(static_cast<std::uint64_t>(MemoKey{}.add(key).add(0x756E646572)), [&]() -> Node {
                if (spare_under) return std::move(*spare_under);
                return build(TermViewOptions::Layer::backgrounds);
            });
            put(under_node);
            all_layers.push_back(std::move(under_node));
        }
        if (halves) text_halves.push_back(std::move(row_node));
        else all_layers.push_back(std::move(row_node));
    }
    for (Node& n : text_halves) all_layers.push_back(std::move(n));
    layers = std::move(all_layers);
    if (o.layer == TermViewOptions::Layer::backgrounds)
        return (z(h_list(std::move(layers))) | grow() | width(pct(100)) | height(pct(100)) | min_size(0, 0) | clip
                | bg(rgb_of(th.bg, o.opacity))).build();

    // ── cursor ──
    const bool moving = std::fabs(o.cursor_dx) > 0.02f || std::fabs(o.cursor_dy) > 0.02f;
    if (o.focused && o.cursor_trail_a > 0.0f) {   // the trail: a comet from where it was to the cell, fading to its tail
        const float shift = term_edge_shift(static_cast<float>(g.cursor_row), nrows, rise, drop, dpr);   // the head meets the cursor where it stands
        const auto at = [&](int i) { return Vec2{ox + o.cursor_trail_x[i] * cw, oy + yoff + o.cursor_trail_y[i] * ch + shift}; };
        const float a = std::clamp(o.cursor_trail_a, 0.0f, 1.0f);
        // corners: tail +, head +, head -, tail -; their midpoints are the ends' centres
        const Vec2 head = (at(1) + at(2)) * 0.5f, tail = (at(0) + at(3)) * 0.5f;
        layers.push_back(quad_node(at(0), at(1), at(2), at(3), rgb_of(th.cursor, a), rgb_of(th.cursor, a * 0.002f), head, tail));
    }
    if (g.cursor_visible && o.veil <= 0.0f && g.cursor_row >= 0 && g.cursor_row < nrows && (o.cursor_on || !o.focused || moving)) {
        const float tx = col_x(g.cursor_col);
        const float x = tx + o.cursor_dx * cw, y = text_y(static_cast<float>(g.cursor_row) + o.cursor_dy);
        if (o.focused && o.cursor_glow > 0.0f)
            layers.push_back((box() | size(cw, ch) | absolute(x, y)
                              | shadow(cw * 1.2f, rgb_of(th.cursor, 0.25f * std::clamp(o.cursor_glow, 0.0f, 1.0f)), {0.0f, 0.0f})).build());
        const TermCell* under = g.cursor_col < static_cast<int>(g.lines[static_cast<std::size_t>(g.cursor_row)].cells.size())
                                    ? &g.lines[static_cast<std::size_t>(g.cursor_row)].cells[static_cast<std::size_t>(g.cursor_col)] : nullptr;
        const float w = (under && under->width == 2 ? 2.0f : 1.0f) * cw;
        const float ca = std::clamp(o.focused ? o.cursor_alpha : 1.0f, 0.0f, 1.0f);
        const Color<Srgb> cc = rgb_of(th.cursor, ca);
        // weights in whole device pixels: a bar a little heavier than the
        // font's stems, the hollow box at their weight
        const float bar = std::max(1.0f, std::round(std::max(1.5f, cm.underline_size * 1.5f) * dpr)) / dpr;
        const float hair = std::max(1.0f, std::round(cm.underline_size * dpr)) / dpr;
        if (!o.focused) {   // hollow box: the pane is not receiving keys
            layers.push_back((box() | size(w, ch) | border(hair, cc) | absolute(x, y)).build());
        } else if (g.cursor_shape == TermCursorShape::beam) {
            rect(x, y, bar, ch, cc);
        } else if (g.cursor_shape == TermCursorShape::underscore) {
            // on the font's underline, where an underlined cell's line is
            const float uy = std::min(snap(cm.baseline() - cm.underline_top), ch - bar);
            rect(x, y + uy, w, bar, cc);
        } else {
            rect(x, y, w, ch, cc);
            const Color<Srgb> ct = rgb_of(th.cursor_text, ca);
            if (moving || under == nullptr || under->text.empty() || under->text == " ") {
            } else if (const char32_t cp = term_single_cp(under->text); cp != 0 && term_drawn(cp)) {
                auto p = std::make_shared<TermRowPaint>();   // drawn, as in the row, in the cursor's text colour
                p->m = cm; p->cols = 1;
                p->cells.push_back({0, cp, ct});
                layers.push_back(term_row_canvas(std::move(p), x, y));
            } else {
                // alone in its cell, as the row drew it when no ligature
                // joined it (one glued across the cursor reads as two)
                const int want = under->width == 2 ? 2 : 1;
                const int got = typo::seg::grid_cells(under->text);
                Node n = (text_owned(under->text) | font(o.font_size) | family(o.family) | fg(ct) | no_ligatures | clip_text
                          | cell_grid(cw) | line_height(ch / o.font_size)
                          | (((under->flags & term_attr::bold) != 0) ? bold : weight(FontWeight::regular))).build();
                if ((under->flags & term_attr::italic) != 0) n.style().text.italic = true;
                layers.push_back((h(node(std::move(n))) | size(static_cast<float>(std::max(got, 1)) * cw + cw, ch) | align(Align::center)
                                  | absolute(x + static_cast<float>(want - got) * cw * 0.5f, y)).build());
            }
        }
    }
    // IME preedit: underlined composition where the cursor is -- drawn or not
    // (blinked off, or hidden by a program that draws its own).
    const bool cursor_here = g.cursor_row >= 0 && g.cursor_row < nrows;
    if (!g.preedit.empty() && o.veil <= 0.0f && cursor_here) {
        layers.push_back((h(text_owned(g.preedit) | font(o.font_size) | family(o.family) | fg(rgb_of(th.fg)) | underline)
                          | height(ch) | align(Align::center) | pad(0, 2) | bg(rgb_of(th.bg))
                          | border(1, rgb_of(th.cursor)) | absolute(col_x(g.cursor_col) + o.cursor_dx * cw, text_y(static_cast<float>(g.cursor_row) + o.cursor_dy))).build());
    }

    // ── quick-select hint labels ──
    // In the grid's own cells, a letter to each: a label a cell and a half wide cut the letter after it in two.
    for (const auto& hnt : g.hints) {
        const bool typed = !g.hint_typed.empty() && hnt.label.rfind(g.hint_typed, 0) == 0;
        if (!g.hint_typed.empty() && !typed) continue;
        const auto letters = [&](std::string s, std::uint32_t col) {
            return (text_owned(std::move(s)) | font(o.font_size) | family(o.family) | bold | no_ligatures | cell_grid(cw) | fg(rgb_of(col))).build();
        };
        std::vector<Node> parts;
        if (typed) parts.push_back(letters(g.hint_typed, th.hint_typed_fg));
        parts.push_back(letters(hnt.label.substr(typed ? g.hint_typed.size() : 0), th.hint_fg));
        layers.push_back((h(h_list(std::move(parts))) | size(static_cast<float>(std::max<std::size_t>(hnt.label.size(), 1)) * cw, ch) | align(Align::center)
                          | bg(rgb_of(th.hint_bg)) | absolute(col_x(hnt.at.col), text_y(static_cast<float>(hnt.at.row)))).build());
    }

    if (o.bell > 0.0f) rect(0, 0, 1e5f, 1e5f, colors::white.fade(0.12f * std::clamp(o.bell, 0.0f, 1.0f)));
    if (!o.focused && o.dim_unfocused > 0.0f) rect(0, 0, 1e5f, 1e5f, colors::black.fade(0.35f * o.dim_unfocused));

    // Fit: how many cells the given size holds. The view does not know its
    // size until layout, so it reports from the last measured frame via the
    // app's Tracked rect; here only the cell metrics are known.
    Node view = (z(h_list(std::move(layers))) | grow() | width(pct(100)) | height(pct(100)) | min_size(0, 0) | clip
                 | bg(rgb_of(th.bg, o.opacity)) | cursor(CursorShape::text)
                 | role(a11y::Role::text_field) | label(o.says.empty() ? std::string{"terminal"} : o.says) | id_of(id)).build();
    if (o.focused && cursor_here) {   // the input method's popup opens at the cursor's cell
        view.style().caret_rect = Rect{Vec2{col_x(g.cursor_col), text_y(static_cast<float>(g.cursor_row))}, Vec2{cw, ch}};
        view.style().takes_typing = o.takes_typing;
    }
    return view;
}

/// How many columns/rows fit a pane of `size` (logical px), for resizing the
/// pty after a layout change.
[[nodiscard]] inline std::pair<int, int> term_fit(Vec2 size, const TermMetrics& m, bool marks = true, float padding = 8.0f) {
    const float margin = marks ? 10.0f : 0.0f;
    const int cols = std::max(2, static_cast<int>((size.x - 2.0f * padding - margin) / m.cell_w));
    const int rows = std::max(1, static_cast<int>((size.y - 2.0f * padding) / m.cell_h));
    return {cols, rows};
}

}  // namespace mayag::dsl

namespace mayag::dsl {

/// The 16 ANSI colours markup and engines resolve against (0-7 normal,
/// 8-15 bright). The default is the palette term_row always drew with.
using TermPalette = std::array<std::uint32_t, 16>;
inline constexpr TermPalette default_term_palette{
    0x15161E, 0xF7768E, 0x9ECE6A, 0xE0AF68, 0x7AA2F7, 0xBB9AF7, 0x7DCFFF, 0xC0CAF5,
    0x565F89, 0xFF899D, 0xB9F27C, 0xFF9E64, 0x9AB8FF, 0xC7A9FF, 0xA4DAFF, 0xE6E9F5};

/// A TermRowView from a tiny markup, for previews, empty states, tests and
/// docs (not a VT parser): {r}{g}{y}{b}{m}{c}{w} ANSI colours, {d} dim grey,
/// {R}{G}{Y}{N}{M}{C}{W} their bright twins, {k} black (slot 0) {n} default
/// foreground; {1}..{8} background = palette slot 1..8, {9} default
/// background (powerline segments: "{4}{k} ~/src {9}{b}\uE0B0"); {B} bold
/// {I} italic {D} dim {S} strike {V} inverse {U} underline {~} curly red
/// underline {L} hyperlink 1 {K} green background {0} reset. Colours come
/// from `pal`, so the same markup recolours with the user's scheme.
[[nodiscard]] inline TermRowView term_row(std::string_view markup, int cols, TermMark mark = TermMark::none,
                                          const TermPalette& pal = default_term_palette) {
    TermRowView r;
    r.mark = mark;
    TermCell pen;
    for (std::size_t i = 0; i < markup.size();) {
        if (markup[i] == '{' && i + 2 < markup.size() && markup[i + 2] == '}') {
            const char k = markup[i + 1];
            i += 3;
            const auto fgc = [&](std::uint32_t v) { pen.fg = v; pen.default_fg = false; };
            switch (k) {
                case '0': pen = TermCell{}; break;
                case 'k': fgc(pal[0]); break;
                case 'n': pen.default_fg = true; pen.fg = 0; break;
                case '1': case '2': case '3': case '4': case '5': case '6': case '7': case '8':
                    pen.bg = pal[static_cast<std::size_t>(k - '0')]; pen.default_bg = false; break;
                case '9': pen.default_bg = true; pen.bg = 0; break;
                case 'r': fgc(pal[1]); break;  case 'g': fgc(pal[2]); break;  case 'y': fgc(pal[3]); break;
                case 'b': fgc(pal[4]); break;  case 'm': fgc(pal[5]); break;  case 'c': fgc(pal[6]); break;
                case 'w': fgc(pal[7]); break;  case 'd': fgc(pal[8]); break;
                case 'R': fgc(pal[9]); break;  case 'G': fgc(pal[10]); break; case 'Y': fgc(pal[11]); break;
                case 'N': fgc(pal[12]); break; case 'M': fgc(pal[13]); break; case 'C': fgc(pal[14]); break;
                case 'W': fgc(pal[15]); break;
                case 'B': pen.flags |= term_attr::bold; break;
                case 'I': pen.flags |= term_attr::italic; break;
                case 'D': pen.flags |= term_attr::dim; break;
                case 'S': pen.flags |= term_attr::strike; break;
                case 'V': pen.flags |= term_attr::inverse; break;
                case 'U': pen.ul_style = TermUnderline::single; break;
                case '~': pen.ul_style = TermUnderline::curly; pen.ul_color = pal[1]; break;
                case 'L': pen.link = 1; break;
                case 'K': pen.bg = pal[2]; pen.default_bg = false; pen.flags |= term_attr::dim; break;
                default: break;
            }
            continue;
        }
        std::size_t n = 1;
        const auto c = static_cast<unsigned char>(markup[i]);
        if (c >= 0xF0) n = 4; else if (c >= 0xE0) n = 3; else if (c >= 0xC0) n = 2;
        n = std::min(n, markup.size() - i);
        char32_t cp = c;
        const auto b = [&](std::size_t k) { return static_cast<char32_t>(static_cast<unsigned char>(markup[i + k]) & 0x3Fu); };
        if (n == 2) cp = ((c & 0x1Fu) << 6) | b(1);
        if (n == 3) cp = ((c & 0x0Fu) << 12) | (b(1) << 6) | b(2);
        if (n == 4) cp = ((c & 0x07u) << 18) | (b(1) << 12) | (b(2) << 6) | b(3);
        const bool wide = (cp >= 0x2E80 && cp <= 0xA4CF) || (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
                          (cp >= 0xFF00 && cp <= 0xFF60) || (cp >= 0x1F300 && cp <= 0x1FAFF);
        TermCell cell = pen;
        cell.text = std::string{markup.substr(i, n)};
        cell.width = wide ? 2 : 1;
        r.cells.push_back(cell);
        if (wide) { TermCell right = pen; right.text = ""; right.width = 0; r.cells.push_back(right); }
        i += n;
    }
    r.cells.resize(static_cast<std::size_t>(std::max(cols, 0)));
    return r;
}

/// A TermGrid from markup lines.
[[nodiscard]] inline TermGrid term_grid(std::initializer_list<std::string_view> lines, int cols, bool cursor = false) {
    TermGrid g;
    g.cols = cols;
    g.rows = static_cast<int>(lines.size());
    for (auto l : lines) g.lines.push_back(term_row(l, cols));
    g.cursor_visible = cursor;
    return g;
}

}  // namespace mayag::dsl
