#pragma once
// mayag::widget terminal_paint -- the pixels a terminal draws itself
//
// A terminal grid is only as sharp as its worst edge. Everything here works
// in DEVICE pixels, the way Ghostty, kitty and foot draw their grids:
//
//   * the cell is a whole number of device pixels wide and tall, so column
//     n starts at origin + n * w exactly: every glyph sits at the same
//     sub-pixel phase, and backgrounds tile with no seams and no
//     half-covered columns at fractional scales (1.25, 1.5, 1.75)
//   * box drawing, blocks, braille, sextants, octants, the legacy-computing
//     eighths and the powerline separators are geometry, stroked at the
//     font's own underline weight and cut on whole pixels. They join their
//     neighbours exactly and look the same in every font -- or whether the font has them
//   * underline, strikethrough and overline come from the face's own
//     metrics (post, OS/2), a whole number of pixels thick, below a baseline
//     placed exactly where the text painter places it. The undercurl is a
//     real antialiased wave, one period per cell, so runs meet in phase.
//
// One canvas node per row carries all of it (the backgrounds in one, the
// marks over the text in another): hundreds of box-drawing cells in a TUI
// are one node, not a node per stroke.

#include "control.hpp"
#include "../layout/text_metrics.hpp"
#include "../render/draw_list.hpp"
#include "../render/painter.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace mayag::dsl {

// ── cell metrics ────────────────────────────────────────────────────────

/// A terminal cell, measured from the real face and snapped to the device
/// pixel grid. Logical px throughout; `cell_w * dpr` and `cell_h * dpr` are
/// whole numbers.
struct TermCellMetrics {
    float cell_w = 8.0f, cell_h = 16.0f;
    float ascent = 11.0f, descent = 3.0f;               ///< the face's, at the font size
    float underline_top = -1.5f, underline_size = 1.0f; ///< y-up from the baseline to the stroke's top
    float strike_top = 4.0f, strike_size = 1.0f;
    float dpr = 1.0f;

    /// The baseline below the cell's top, unrounded: half the leading above
    /// the face's ascent, half below its descent -- where the text painter
    /// puts it for a line box one cell tall (text_first_baseline).
    [[nodiscard]] constexpr float baseline() const noexcept { return ascent + (cell_h - ascent - descent) * 0.5f; }

    friend constexpr bool operator==(const TermCellMetrics&, const TermCellMetrics&) = default;
};

/// The cell for `size` px text in `family`, `line_height` times the size
/// tall, at `dpr` device pixels per logical pixel. The width is the face's
/// advance times `cell_width` (kitty's modify_font cell_width, Ghostty's
/// adjust-cell-width), rounded to whole device pixels (Ghostty's rounding: a
/// glyph is centred in its cell, never stretched), the height likewise.
[[nodiscard]] inline TermCellMetrics term_cell_metrics(const layout::TextMeasurer& tm, float size, float line_height,
                                                      FontFamily family = FontFamily::mono, float dpr = 1.0f,
                                                      float cell_width = 1.0f) {
    TextStyle st;
    st.size = size;
    st.family = family;
    const float k = dpr > 0.0f ? dpr : 1.0f;
    float adv = tm.advance("MMMMMMMMMM", st) / 10.0f;
    if (!(adv > 0.0f)) adv = size * 0.6f;
    const layout::FontVMetrics vm = tm.vmetrics(st);
    TermCellMetrics m;
    m.dpr = k;
    m.cell_w = std::max(1.0f, std::round(adv * (cell_width > 0.0f ? cell_width : 1.0f) * k)) / k;
    m.cell_h = std::max(1.0f, std::round(size * line_height * k)) / k;
    m.ascent = vm.ascent > 0.0f ? vm.ascent : size * 0.8f;
    m.descent = vm.descent > 0.0f ? vm.descent : size * 0.2f;
    m.underline_top = vm.underline_top;
    m.underline_size = vm.underline_size > 0.0f ? vm.underline_size : size * 0.06f;
    m.strike_top = vm.strike_top > 0.0f ? vm.strike_top : m.ascent * 0.3f;
    m.strike_size = vm.strike_size > 0.0f ? vm.strike_size : m.underline_size;
    return m;
}

// ── what the terminal draws itself ──────────────────────────────────────

namespace term_detail {

// Box drawing (U+2500-257F) as line weights: bits 0-1 left, 2-3 right, 4-5
// up, 6-7 down; 0 none, 1 light, 2 heavy, 3 double. Dashes are by
// codepoint (box_dashes); the diagonals 2571-2573 are drawn on their own.
inline constexpr std::uint8_t kBoxLines[128] = {
    0x05, 0x0A, 0x50, 0xA0, 0x05, 0x0A, 0x50, 0xA0, 0x05, 0x0A, 0x50, 0xA0, 0x44, 0x48, 0x84, 0x88,
    0x41, 0x42, 0x81, 0x82, 0x14, 0x18, 0x24, 0x28, 0x11, 0x12, 0x21, 0x22, 0x54, 0x58, 0x64, 0x94,
    0xA4, 0x68, 0x98, 0xA8, 0x51, 0x52, 0x61, 0x91, 0xA1, 0x62, 0x92, 0xA2, 0x45, 0x46, 0x49, 0x4A,
    0x85, 0x86, 0x89, 0x8A, 0x15, 0x16, 0x19, 0x1A, 0x25, 0x26, 0x29, 0x2A, 0x55, 0x56, 0x59, 0x5A,
    0x65, 0x95, 0xA5, 0x66, 0x69, 0x96, 0x99, 0x6A, 0x9A, 0xA6, 0xA9, 0xAA, 0x05, 0x0A, 0x50, 0xA0,
    0x0F, 0xF0, 0x4C, 0xC4, 0xCC, 0x43, 0xC1, 0xC3, 0x1C, 0x34, 0x3C, 0x13, 0x31, 0x33, 0x5C, 0xF4,
    0xFC, 0x53, 0xF1, 0xF3, 0x4F, 0xC5, 0xCF, 0x1F, 0x35, 0x3F, 0x5F, 0xF5, 0xFF, 0x44, 0x41, 0x11,
    0x14, 0x00, 0x00, 0x00, 0x01, 0x10, 0x04, 0x40, 0x02, 0x20, 0x08, 0x80, 0x09, 0x90, 0x06, 0x60,
};

/// Dashed box lines: how many dashes, and whether vertical. 0: not dashed.
[[nodiscard]] constexpr int box_dashes(char32_t cp, bool& vertical) noexcept {
    if (cp >= 0x2504 && cp <= 0x250B) { vertical = ((cp - 0x2504) / 2) % 2 == 1; return cp < 0x2508 ? 3 : 4; }   // ┄┅┆┇ ┈┉┊┋
    if (cp >= 0x254C && cp <= 0x254F) { vertical = cp >= 0x254E; return 2; }                                    // ╌╍╎╏
    return 0;
}

/// The octants U+1CD00-1CDE5 are every 2x4 pattern in order, less the 26
/// Unicode already had (blank, full, halves, quadrants, quarter blocks...).
/// Bit (row * 2 + col), rows top-down.
inline constexpr std::array<std::uint8_t, 230> kOctants = [] {
    constexpr std::uint8_t skip[26] = {0x00, 0x01, 0x02, 0x03, 0x05, 0x0A, 0x0F, 0x14, 0x28, 0x3F, 0x40, 0x50, 0x55,
                                       0x5A, 0x5F, 0x80, 0xA0, 0xA5, 0xAA, 0xAF, 0xC0, 0xF0, 0xF5, 0xFA, 0xFC, 0xFF};
    std::array<std::uint8_t, 230> t{};
    std::size_t n = 0, s = 0;
    for (int m = 0; m < 256; ++m) {
        if (s < 26 && skip[s] == m) { ++s; continue; }
        t[n++] = static_cast<std::uint8_t>(m);
    }
    return t;
}();

/// The sextant U+1FB00-1FB3B as a 2x3 mask, bit (row * 2 + col): every
/// pattern but blank, full and the two halves, in order.
[[nodiscard]] constexpr unsigned sextant_mask(char32_t cp) noexcept {
    unsigned m = static_cast<unsigned>(cp - 0x1FB00) + 1;
    if (m >= 0x15) ++m;
    if (m >= 0x2A) ++m;
    return m;
}

}  // namespace term_detail

/// Does the terminal draw `cp` itself (rather than the font)?
[[nodiscard]] constexpr bool term_drawn(char32_t cp) noexcept {
    if (cp >= 0x2500 && cp <= 0x257F) return term_detail::kBoxLines[cp - 0x2500] != 0 || (cp >= 0x2571 && cp <= 0x2573);
    if (cp >= 0x2580 && cp <= 0x259F) return true;                     // blocks, shades, quadrants
    if (cp >= 0x2800 && cp <= 0x28FF) return true;                     // braille
    if (cp >= 0xE0B0 && cp <= 0xE0BF) return true;                     // powerline separators
    if (cp >= 0x1FB00 && cp <= 0x1FB3B) return true;                   // sextants
    if (cp >= 0x1FB3C && cp <= 0x1FB6F) return true;                   // wedges, triangular blocks
    if (cp >= 0x1FB70 && cp <= 0x1FB8B) return true;                   // eighths
    return cp >= 0x1CD00 && cp <= 0x1CDE5;                             // octants
}

/// A symbol font's icon (Nerd Fonts and kin live in the private-use areas),
/// which the terminal shrinks to its cell when the face draws it wider.
[[nodiscard]] constexpr bool term_icon(char32_t cp) noexcept {
    return (cp >= 0xE000 && cp <= 0xF8FF && !term_drawn(cp)) || (cp >= 0xF0000 && cp <= 0x10FFFD);
}

/// The codepoint of a cell holding exactly one, or 0.
[[nodiscard]] constexpr char32_t term_single_cp(std::string_view s) noexcept {
    const auto b = [&](std::size_t i) { return static_cast<char32_t>(static_cast<unsigned char>(s[i])); };
    if (s.size() == 1 && b(0) < 0x80) return b(0);
    if (s.size() == 2 && (b(0) & 0xE0) == 0xC0) return ((b(0) & 0x1F) << 6) | (b(1) & 0x3F);
    if (s.size() == 3 && (b(0) & 0xF0) == 0xE0) return ((b(0) & 0x0F) << 12) | ((b(1) & 0x3F) << 6) | (b(2) & 0x3F);
    if (s.size() == 4 && (b(0) & 0xF8) == 0xF0)
        return ((b(0) & 0x07) << 18) | ((b(1) & 0x3F) << 12) | ((b(2) & 0x3F) << 6) | (b(3) & 0x3F);
    return 0;
}

/// Paint `cp` (term_drawn) into the device-pixel cell (x, y, w, h), all
/// whole numbers, with light strokes `t` px thick (heavy: 2t).
inline void term_paint_cell(DrawList& dl, char32_t cp, float x, float y, float w, float h, float t, Color<Srgb> col) {
    const auto R = [&](float x0, float y0, float x1, float y1, Color<Srgb> c) {
        if (x1 > x0 && y1 > y0) dl.fill_rect(Rect::from_bounds({x0, y0}, {x1, y1}), c);
    };
    const auto fx = [&](float f) { return x + std::round(w * f); };
    const auto fy = [&](float f) { return y + std::round(h * f); };
    const auto grid = [&](unsigned bits, int cols, int rows) {   // a mask of cols x rows sub-cells
        for (int r = 0; r < rows; ++r)
            for (int c = 0; c < cols; ++c)
                if (bits & (1u << (r * cols + c)))
                    R(fx(static_cast<float>(c) / static_cast<float>(cols)), fy(static_cast<float>(r) / static_cast<float>(rows)),
                      fx(static_cast<float>(c + 1) / static_cast<float>(cols)), fy(static_cast<float>(r + 1) / static_cast<float>(rows)), col);
    };
    const float heavy = 2.0f * t;
    // the band a stroke `s` thick occupies, centred across the cell
    const auto vlo = [&](float s) { return x + std::floor((w - s) * 0.5f); };
    const auto hlo = [&](float s) { return y + std::floor((h - s) * 0.5f); };

    // ── braille: a 2x4 grid of dots ──
    if (cp >= 0x2800 && cp <= 0x28FF) {
        const unsigned bits = static_cast<unsigned>(cp - 0x2800);
        static constexpr int col_of[8] = {0, 0, 0, 1, 1, 1, 0, 1}, row_of[8] = {0, 1, 2, 0, 1, 2, 3, 3};
        const float d = std::max(1.0f, std::round(std::min(w * 0.5f, h * 0.25f) * 0.6f));
        for (int i = 0; i < 8; ++i) {
            if (!(bits & (1u << i))) continue;
            const float sx = x + std::round(w * (0.25f + 0.5f * static_cast<float>(col_of[i])) - d * 0.5f);
            const float sy = y + std::round(h * (0.125f + 0.25f * static_cast<float>(row_of[i])) - d * 0.5f);
            dl.fill_rect(Rect{sx, sy, d, d}, col, d >= 4.0f ? Corners{d * 0.5f} : Corners{});
        }
        return;
    }
    // ── sextants, octants ──
    if (cp >= 0x1FB00 && cp <= 0x1FB3B) { grid(term_detail::sextant_mask(cp), 2, 3); return; }
    // ── wedges: "<corner> BLOCK DIAGONAL <p> TO <q>" -- the cell on the
    // corner's side of the line p-q, on the sextant grid's points (so they
    // meet sextants and each other exactly) ──
    if (cp >= 0x1FB3C && cp <= 0x1FB67) {
        // points: UL UC UR, upper-middle L/R, lower-middle L/R, LL LC LR
        enum : std::uint8_t { UL, UC, UR, UML, UMR, LML, LMR, LL, LC, LR };
        static constexpr std::uint8_t kWedge[44][3] = {   // corner, p, q
            {LL, LML, LC}, {LL, LML, LR}, {LL, UML, LC}, {LL, UML, LR}, {LL, UL, LC},
            {LR, UML, UC}, {LR, UML, UR}, {LR, LML, UC}, {LR, LML, UR}, {LR, LL, UC}, {LR, LML, UMR},
            {LR, LC, LMR}, {LR, LL, LMR}, {LR, LC, UMR}, {LR, LL, UMR}, {LR, LC, UR},
            {LL, UC, UMR}, {LL, UL, UMR}, {LL, UC, LMR}, {LL, UL, LMR}, {LL, UC, LR}, {LL, UML, LMR},
            {UR, LML, LC}, {UR, LML, LR}, {UR, UML, LC}, {UR, UML, LR}, {UR, UL, LC},
            {UL, UML, UC}, {UL, UML, UR}, {UL, LML, UC}, {UL, LML, UR}, {UL, LL, UC}, {UL, LML, UMR},
            {UL, LC, LMR}, {UL, LL, LMR}, {UL, LC, UMR}, {UL, LL, UMR}, {UL, LC, UR},
            {UR, UC, UMR}, {UR, UL, UMR}, {UR, UC, LMR}, {UR, UL, LMR}, {UR, UC, LR}, {UR, UML, LMR},
        };
        const float x0 = x, xm = fx(0.5f), x1 = x + w, y0 = y, y1 = fy(1.0f / 3.0f), y2 = fy(2.0f / 3.0f), y3 = y + h;
        const Vec2 pt[10] = {{x0, y0}, {xm, y0}, {x1, y0}, {x0, y1}, {x1, y1}, {x0, y2}, {x1, y2}, {x0, y3}, {xm, y3}, {x1, y3}};
        const auto& wdg = kWedge[cp - 0x1FB3C];
        const Vec2 p = pt[wdg[1]], q = pt[wdg[2]];
        const auto side = [&](Vec2 v) { return (q.x - p.x) * (v.y - p.y) - (q.y - p.y) * (v.x - p.x); };
        const float want = side(pt[wdg[0]]);
        // the cell (clockwise) clipped to the corner's half-plane: convex, <= 5 points
        const Vec2 sq[4] = {pt[UL], pt[UR], pt[LR], pt[LL]};
        Vec2 poly[8];
        int n = 0;
        for (int i = 0; i < 4; ++i) {
            const Vec2 a = sq[i], b = sq[(i + 1) % 4];
            const float sa = side(a) * want, sb = side(b) * want;
            if (sa >= 0.0f) poly[n++] = a;
            if ((sa > 0.0f && sb < 0.0f) || (sa < 0.0f && sb > 0.0f)) {
                const float tt = sa / (sa - sb);
                poly[n++] = {a.x + (b.x - a.x) * tt, a.y + (b.y - a.y) * tt};
            }
        }
        // a fan of quads that overlap (opaque colour: no seam where they meet)
        if (n == 3) dl.quad(poly[0], poly[1], poly[2], poly[2], col);
        else if (n == 4) dl.quad(poly[0], poly[1], poly[2], poly[3], col);
        else if (n >= 5) { dl.quad(poly[0], poly[1], poly[2], poly[3], col); dl.quad(poly[0], poly[2], poly[3], poly[4], col); }
        return;
    }
    // ── triangular blocks: a quarter (edge to centre), or the three others ──
    if (cp >= 0x1FB68 && cp <= 0x1FB6F) {
        const Vec2 tl{x, y}, tr{x + w, y}, bl{x, y + h}, br{x + w, y + h}, c{x + w * 0.5f, y + h * 0.5f};
        switch (cp) {
            // three quarters: two half-cell triangles that overlap (no seam), the missing one outside both
            case 0x1FB68: dl.quad(tl, tr, br, br, col); dl.quad(tr, br, bl, bl, col); break;   // no left
            case 0x1FB69: dl.quad(tl, br, bl, bl, col); dl.quad(tr, br, bl, bl, col); break;   // no upper
            case 0x1FB6A: dl.quad(tl, tr, bl, bl, col); dl.quad(tl, br, bl, bl, col); break;   // no right
            case 0x1FB6B: dl.quad(tl, tr, bl, bl, col); dl.quad(tl, tr, br, br, col); break;   // no lower
            case 0x1FB6C: dl.quad(tl, c, bl, bl, col); break;
            case 0x1FB6D: dl.quad(tl, tr, c, c, col); break;
            case 0x1FB6E: dl.quad(tr, br, c, c, col); break;
            default:      dl.quad(bl, br, c, c, col); break;
        }
        return;
    }
    if (cp >= 0x1CD00 && cp <= 0x1CDE5) { grid(term_detail::kOctants[cp - 0x1CD00], 2, 4); return; }
    // ── legacy-computing eighths ──
    if (cp >= 0x1FB70 && cp <= 0x1FB8B) {
        const auto col8 = [&](int i) { R(fx(static_cast<float>(i) / 8.0f), y, fx(static_cast<float>(i + 1) / 8.0f), y + h, col); };
        const auto row8 = [&](int i) { R(x, fy(static_cast<float>(i) / 8.0f), x + w, fy(static_cast<float>(i + 1) / 8.0f), col); };
        const unsigned k = static_cast<unsigned>(cp - 0x1FB70);
        if (k <= 5) col8(static_cast<int>(k) + 1);                       // vertical one-eighth block 2..7
        else if (k <= 11) row8(static_cast<int>(k) - 5);                 // horizontal one-eighth block 2..7
        else if (k == 12) { col8(0); row8(7); }                          // left and lower
        else if (k == 13) { col8(0); row8(0); }                          // left and upper
        else if (k == 14) { col8(7); row8(0); }                          // right and upper
        else if (k == 15) { col8(7); row8(7); }                          // right and lower
        else if (k == 16) { row8(0); row8(7); }                          // upper and lower
        else if (k == 17) { row8(0); row8(2); row8(4); row8(7); }        // horizontal 1358
        else if (k <= 22) {                                              // upper 1/4, 3/8, 5/8, 3/4, 7/8
            static constexpr float up[5] = {2, 3, 5, 6, 7};
            R(x, y, x + w, fy(up[k - 18] / 8.0f), col);
        } else {                                                         // right 1/4, 3/8, 5/8, 3/4, 7/8
            static constexpr float rt[5] = {2, 3, 5, 6, 7};
            R(fx(1.0f - rt[k - 23] / 8.0f), y, x + w, y + h, col);
        }
        return;
    }
    // ── powerline: separators that fill the cell to its edges ──
    if (cp >= 0xE0B0 && cp <= 0xE0BF) {
        dl.push_clip(Rect{x, y, w, h});
        const Vec2 tl{x, y}, tr{x + w, y}, bl{x, y + h}, br{x + w, y + h};
        const Vec2 ml{x, y + h * 0.5f}, mr{x + w, y + h * 0.5f};
        const float r = std::min(w, h * 0.5f);
        switch (cp) {
            case 0xE0B0: dl.quad(tl, mr, bl, bl, col); break;                                   // 
            case 0xE0B2: dl.quad(tr, br, ml, ml, col); break;                                   // 
            case 0xE0B1: dl.line({x - t, y - t * 0.5f}, mr, t, col); dl.line(mr, {x - t, y + h + t * 0.5f}, t, col); break;
            case 0xE0B3: dl.line({x + w + t, y - t * 0.5f}, ml, t, col); dl.line(ml, {x + w + t, y + h + t * 0.5f}, t, col); break;
            case 0xE0B4: dl.fill_rect(Rect{x - w, y, 2.0f * w, h}, col, Corners{r}); break;   // right half circle
            case 0xE0B6: dl.fill_rect(Rect{x, y, 2.0f * w, h}, col, Corners{r}); break;       // left half circle
            case 0xE0B5: dl.stroke_rect(Rect{x - w, y, 2.0f * w, h}, t, col, Corners{r}); break;
            case 0xE0B7: dl.stroke_rect(Rect{x, y, 2.0f * w, h}, t, col, Corners{r}); break;
            case 0xE0B8: dl.quad(tl, br, bl, bl, col); break;                                   // ◣
            case 0xE0BA: dl.quad(tr, br, bl, bl, col); break;                                   // ◢
            case 0xE0BC: dl.quad(tl, tr, bl, bl, col); break;                                   // ◤
            case 0xE0BE: dl.quad(tl, tr, br, br, col); break;                                   // ◥
            case 0xE0B9: case 0xE0BF: dl.line({x - t, y - t}, {x + w + t, y + h + t}, t, col); break;   // ╲
            default: dl.line({x - t, y + h + t}, {x + w + t, y - t}, t, col); break;                    // ╱ (E0BB, E0BD)
        }
        dl.pop_clip();
        return;
    }
    // ── block elements ──
    if (cp >= 0x2580 && cp <= 0x259F) {
        const unsigned k = static_cast<unsigned>(cp - 0x2580);
        if (k == 0) R(x, y, x + w, fy(0.5f), col);                                                   // ▀
        else if (k <= 8) R(x, fy(1.0f - static_cast<float>(k) / 8.0f), x + w, y + h, col);         // ▁..█
        else if (k <= 15) R(x, y, fx(static_cast<float>(16 - k) / 8.0f), y + h, col);              // ▉..▏
        else if (k == 16) R(fx(0.5f), y, x + w, y + h, col);                                        // ▐
        else if (k <= 19) R(x, y, x + w, y + h, col.fade(0.25f * static_cast<float>(k - 16)));      // ░▒▓
        else if (k == 20) R(x, y, x + w, fy(0.125f), col);                                          // ▔
        else if (k == 21) R(fx(0.875f), y, x + w, y + h, col);                                      // ▕
        else {
            // Quadrants ▖▗▘▙▚▛▜▝▞▟: bits UL 1, UR 2, LL 4, LR 8 -- the grid's order.
            static constexpr std::uint8_t q[10] = {4, 8, 1, 1 | 4 | 8, 1 | 8, 1 | 2 | 4, 1 | 2 | 8, 2, 2 | 4, 2 | 4 | 8};
            grid(q[k - 22], 2, 2);
        }
        return;
    }
    // ── diagonals ╱ ╲ ╳: parallelograms cut at the cell edges, so a run of
    // them is one unbroken line ──
    if (cp >= 0x2571 && cp <= 0x2573) {
        const float hw = t * 0.5f * std::sqrt(w * w + h * h) / h;   // half the stroke, measured along x
        dl.push_clip(Rect{x, y, w, h});
        if (cp != 0x2572) dl.quad({x - hw, y + h}, {x + hw, y + h}, {x + w + hw, y}, {x + w - hw, y}, col);
        if (cp != 0x2571) dl.quad({x - hw, y}, {x + hw, y}, {x + w + hw, y + h}, {x + w - hw, y + h}, col);
        dl.pop_clip();
        return;
    }
    // ── dashed lines ──
    if (bool vertical = false; const int n = term_detail::box_dashes(cp, vertical)) {
        const float s = (cp - 0x2500) % 2 == 1 ? heavy : t;   // odd codepoints are heavy
        const float len = vertical ? h : w;
        const float gap = std::max(1.0f, std::round(len / static_cast<float>(n) * 0.35f));
        for (int i = 0; i < n; ++i) {
            const float a = std::round(len * static_cast<float>(i) / static_cast<float>(n) + gap * 0.5f);
            const float b = std::round(len * static_cast<float>(i + 1) / static_cast<float>(n) - gap * 0.5f);
            if (vertical) R(vlo(s), y + a, vlo(s) + s, y + b, col);
            else R(x + a, hlo(s), x + b, hlo(s) + s, col);
        }
        return;
    }
    // ── rounded corners ╭╮╯╰: a quarter circle on the light line's centre,
    // and the straight remainder to the cell edges ──
    if (cp >= 0x256D && cp <= 0x2570) {
        const float vx = vlo(t) + t * 0.5f, hy = hlo(t) + t * 0.5f;   // the light lines' centres
        const int corner = static_cast<int>(cp - 0x256D);             // 0 ╭ 1 ╮ 2 ╯ 3 ╰
        const bool right = corner == 0 || corner == 3, down = corner == 0 || corner == 1;
        const float rr = std::max(1.0f, std::floor(std::min(right ? x + w - vx : vx - x, down ? y + h - hy : hy - y)));
        const Vec2 c{vx + (right ? rr : -rr), hy + (down ? rr : -rr)};
        constexpr float pi = 3.14159265f;
        static constexpr float start[4] = {pi, 1.5f * pi, 0.0f, 0.5f * pi};
        if (t <= 2.0f) dl.arc(c, rr, t, start[corner], 0.5f * pi, col);
        else {   // the arc instance pads 1 px past its radius: a thicker ring would lose its outer edge
            constexpr int kSteps = 16;
            Vec2 prev{c.x + rr * std::cos(start[corner]), c.y + rr * std::sin(start[corner])};
            for (int i = 1; i <= kSteps; ++i) {
                const float a = start[corner] + 0.5f * pi * static_cast<float>(i) / kSteps;
                const Vec2 at{c.x + rr * std::cos(a), c.y + rr * std::sin(a)};
                dl.line(prev, at, t, col);
                prev = at;
            }
        }
        if (right) R(c.x, hlo(t), x + w, hlo(t) + t, col);
        else R(x, hlo(t), c.x, hlo(t) + t, col);
        if (down) R(vlo(t), c.y, vlo(t) + t, y + h, col);
        else R(vlo(t), y, vlo(t) + t, c.y, col);
        return;
    }
    // ── lines: light, heavy and double arms meeting at the centre ──
    const std::uint8_t e = term_detail::kBoxLines[cp - 0x2500];
    const int L = e & 3, Rt = (e >> 2) & 3, U = (e >> 4) & 3, D = (e >> 6) & 3;
    const auto sw = [&](int wgt) { return wgt == 2 ? heavy : t; };
    // Double strokes: two light lines with a light line's gap between.
    const float dx0 = vlo(3.0f * t), dy0 = hlo(3.0f * t);
    // The widest single/heavy arm on each axis: what a perpendicular arm joins.
    const float VW = std::max(U == 1 || U == 2 ? sw(U) : 0.0f, D == 1 || D == 2 ? sw(D) : 0.0f);
    const float HW = std::max(L == 1 || L == 2 ? sw(L) : 0.0f, Rt == 1 || Rt == 2 ? sw(Rt) : 0.0f);
    const bool vdbl = U == 3 || D == 3, hdbl = L == 3 || Rt == 3;
    // single / heavy arms
    if (L == 1 || L == 2) {
        const float s = sw(L);
        const float end = vdbl ? (Rt ? dx0 + 3.0f * t : (U == 3 && D == 3 ? dx0 + t : dx0 + 3.0f * t))
                        : VW > 0.0f ? vlo(VW) + VW : vlo(s) + s;
        R(x, hlo(s), end, hlo(s) + s, col);
    }
    if (Rt == 1 || Rt == 2) {
        const float s = sw(Rt);
        const float beg = vdbl ? (L ? dx0 : (U == 3 && D == 3 ? dx0 + 2.0f * t : dx0)) : VW > 0.0f ? vlo(VW) : vlo(s);
        R(beg, hlo(s), x + w, hlo(s) + s, col);
    }
    if (U == 1 || U == 2) {
        const float s = sw(U);
        const float end = hdbl ? (D ? dy0 + 3.0f * t : (L == 3 && Rt == 3 ? dy0 + t : dy0 + 3.0f * t))
                        : HW > 0.0f ? hlo(HW) + HW : hlo(s) + s;
        R(vlo(s), y, vlo(s) + s, end, col);
    }
    if (D == 1 || D == 2) {
        const float s = sw(D);
        const float beg = hdbl ? (U ? dy0 : (L == 3 && Rt == 3 ? dy0 + 2.0f * t : dy0)) : HW > 0.0f ? hlo(HW) : hlo(s);
        R(vlo(s), beg, vlo(s) + s, y + h, col);
    }
    // double arms: each stroke ends where it meets the perpendicular stroke
    // on ITS side, so corners and tees join inner-to-inner, outer-to-outer
    const float in_lo_x = dx0 + t, in_hi_x = dx0 + 2.0f * t, out_hi_x = dx0 + 3.0f * t;
    const float in_lo_y = dy0 + t, in_hi_y = dy0 + 2.0f * t, out_hi_y = dy0 + 3.0f * t;
    const auto h_end = [&](int V, int other) {   // where a left arm's stroke stops (beside vertical V)
        if (V == 3) return in_lo_x;
        if (V > 0) return vlo(VW) + VW;
        return other == 1 || other == 2 ? vlo(VW) + VW : out_hi_x;
    };
    const auto h_beg = [&](int V, int other) {   // where a right arm's stroke starts
        if (V == 3) return in_hi_x;
        if (V > 0) return vlo(VW);
        return other == 1 || other == 2 ? vlo(VW) : dx0;
    };
    const auto v_end = [&](int H, int other) {
        if (H == 3) return in_lo_y;
        if (H > 0) return hlo(HW) + HW;
        return other == 1 || other == 2 ? hlo(HW) + HW : out_hi_y;
    };
    const auto v_beg = [&](int H, int other) {
        if (H == 3) return in_hi_y;
        if (H > 0) return hlo(HW);
        return other == 1 || other == 2 ? hlo(HW) : dy0;
    };
    if (L == 3) { R(x, dy0, h_end(U, D), dy0 + t, col); R(x, in_hi_y, h_end(D, U), out_hi_y, col); }
    if (Rt == 3) { R(h_beg(U, D), dy0, x + w, dy0 + t, col); R(h_beg(D, U), in_hi_y, x + w, out_hi_y, col); }
    if (U == 3) { R(dx0, y, in_lo_x, v_end(L, Rt), col); R(in_hi_x, y, out_hi_x, v_end(Rt, L), col); }
    if (D == 3) { R(dx0, v_beg(L, Rt), in_lo_x, y + h, col); R(in_hi_x, v_beg(Rt, L), out_hi_x, y + h, col); }
}

// ── one row's own pixels, as a canvas ───────────────────────────────────

/// What a row paints itself, in cells. Built by terminal_view; painted in
/// device pixels by term_row_canvas.
struct TermRowPaint {
    TermCellMetrics m;
    int cols = 0;   ///< the canvas spans this many cells
    enum class Deco : std::uint8_t { single, double_, curly, dotted, dashed, strike, overline };
    struct Fill { int c0 = 0, c1 = 0; Color<Srgb> col; };
    struct Cell { int at = 0; char32_t cp = 0; Color<Srgb> col; bool tall = false; };   ///< at: the column; tall: the row's whole height, not the cell's
    struct Line { int c0 = 0, c1 = 0; Deco kind = Deco::single; Color<Srgb> col; };
    /// A shaped run, drawn as the text node it stands for would be
    /// (render::canvas_text): `x` logical px from the canvas's left, `w` its
    /// cells' width, `st` its own style (what the DSL modifiers set).
    struct Text { std::string s; float x = 0.0f, w = 0.0f; TextStyle st; };
    std::vector<Fill> fills;   ///< backgrounds
    std::vector<Cell> cells;   ///< drawn characters (term_drawn)
    std::vector<Line> lines;   ///< decorations
    std::vector<Text> texts;   ///< glyph runs
    /// Said by a row's text, of the row: something of it is drawn under all
    /// the text (backgrounds, a mark, drawn characters), in a subtree of its
    /// own. Not painted; a view that finds this row's text in last frame's
    /// tree reads here whether to look for that other half.
    bool has_under = false;
    /// A row whose ground reaches past its cells (TermViewOptions::first_row_rise,
    /// last_row_drop): this many logical px above them and below. The canvas is
    /// that much taller, its fills and `tall` cells with it; the text and the
    /// rest stand in its middle, `lead` px down.
    float rise = 0.0f, drop = 0.0f;
    [[nodiscard]] float height() const noexcept { return m.cell_h + rise + drop; }
    [[nodiscard]] float lead() const noexcept { return std::round((rise + drop) * 0.5f * m.dpr) / m.dpr; }
    [[nodiscard]] bool empty() const noexcept { return fills.empty() && cells.empty() && lines.empty() && texts.empty(); }
};

namespace term_detail {

inline void paint_row(DrawList& dl, const Rect& f, const void* user) {
    const TermRowPaint& p = *static_cast<const TermRowPaint*>(user);
    const TermCellMetrics& m = p.m;
    if (p.cols <= 0 || m.cell_h <= 0.0f) return;
    const float k = f.size.y / p.height();                                // device px per logical px
    const float kx = f.size.x / (static_cast<float>(p.cols) * m.cell_w);
    const auto X = [&](int c) { return std::round(f.origin.x + static_cast<float>(c) * m.cell_w * kx); };
    const float ground_top = std::round(f.origin.y), ground_bot = std::round(f.origin.y + f.size.y);
    const bool bar = p.rise > 0.0f || p.drop > 0.0f;
    const float top = bar ? std::round(f.origin.y + p.lead() * k) : ground_top, bot = bar ? top + std::round(m.cell_h * k) : ground_bot;
    const auto R = [&](float x0, float y0, float x1, float y1, Color<Srgb> c) {
        if (x1 > x0 && y1 > y0) dl.fill_rect(Rect::from_bounds({x0, y0}, {x1, y1}), c);
    };
    const std::size_t first = dl.size();
    for (const auto& b : p.fills) R(X(b.c0), ground_top, X(b.c1), ground_bot, b.col);
    // glyph runs: one canvas for a row's runs, not a node (and its style,
    // cascade, layout and hit ids) per run -- a row where every cell has its
    // own colours (vtebench's dense_cells) built ~300 nodes
    for (const auto& t : p.texts) render::canvas_text(dl, t.s, Rect{t.x, p.lead(), t.w, m.cell_h}, t.st);
    // A line being typed grows a glyph at a time, and with each one
    // everything drawn after it stood one place further on in the list: the
    // rows below and whatever lies over the screen (megabytes, under a
    // minimap) copied and sent to the GPU again for one character. So a
    // row's glyphs come in whole blocks: the last block is filled up with
    // glyphs of no ink, a pixel inside the last real one (the line's bounds
    // stay its own), and fifteen characters of sixteen leave the list after
    // them where it was.
    constexpr std::size_t kBlock = 16;
    if (const std::size_t n = dl.size() - first; n % kBlock != 0 && !p.texts.empty()) {
        Instance blank = dl.instances().back();
        if (blank.kind == static_cast<std::uint32_t>(ShapeKind::glyph) && blank.rect.z >= 1.0f && blank.rect.w >= 1.0f) {
            blank.rect = {std::floor(blank.rect.x + blank.rect.z * 0.5f), std::floor(blank.rect.y + blank.rect.w * 0.5f), 1.0f, 1.0f};
            blank.color = {};
            blank.color2 = {};
            const std::uint32_t texture = dl.batches().back().texture;
            const BlendMode blend = dl.batches().back().blend;
            for (std::size_t fill = n % kBlock; fill < kBlock; ++fill) dl.push(blank, texture, blend);
        }
    }

    const float t = std::max(1.0f, std::round(m.underline_size * k));     // the font's stroke weight
    for (const auto& c : p.cells) {
        const float y0 = c.tall ? ground_top : top, y1 = c.tall ? ground_bot : bot;
        term_paint_cell(dl, c.cp, X(c.at), y0, X(c.at + 1) - X(c.at), y1 - y0, t, c.col);
    }
    if (p.lines.empty()) return;

    // the baseline exactly where the text painter rounds it
    const float base = std::round(f.origin.y + (p.lead() + m.baseline()) * k);
    float ul = base + std::round(-m.underline_top * k);
    ul = std::min(std::max(ul, base + 1.0f), bot - t);
    const float st = std::max(1.0f, std::round(m.strike_size * k));
    const float sy = base - std::round(m.strike_top * k);
    for (const auto& d : p.lines) {
        const float x0 = X(d.c0), x1 = X(d.c1);
        switch (d.kind) {
            case TermRowPaint::Deco::single: R(x0, ul, x1, ul + t, d.col); break;
            case TermRowPaint::Deco::double_: {
                const float y0 = std::min(ul, bot - 3.0f * t);
                R(x0, y0, x1, y0 + t, d.col);
                R(x0, y0 + 2.0f * t, x1, y0 + 3.0f * t, d.col);
                break;
            }
            case TermRowPaint::Deco::curly: {
                // One period per cell: a run starts in phase wherever it
                // starts, so neighbouring runs (and colours) meet seamlessly.
                const float cw = m.cell_w * kx;
                float amp = std::max(1.0f, std::round(std::min(cw * 0.15f, (bot - ul - t) * 0.5f)));   // half the swing
                float mid = ul + amp + t * 0.5f;
                if (mid + amp + t * 0.5f > bot) mid = bot - amp - t * 0.5f;
                dl.push_clip(Rect::from_bounds({x0, top}, {x1, bot}));
                constexpr int kSteps = 8;
                constexpr float two_pi = 6.28318531f;
                for (int c = d.c0; c < d.c1; ++c) {
                    const float cx = X(c), w = X(c + 1) - cx;
                    Vec2 prev{cx, mid};
                    for (int i = 1; i <= kSteps; ++i) {
                        const float u = static_cast<float>(i) / kSteps;
                        const Vec2 at{cx + w * u, mid - amp * std::sin(two_pi * u)};
                        dl.line(prev, at, t, d.col);
                        prev = at;
                    }
                }
                dl.pop_clip();
                break;
            }
            case TermRowPaint::Deco::dotted: {
                const float dot = std::max(t, std::round(k * 1.5f)), step = 2.0f * dot;
                const float y0 = std::min(ul, bot - dot);
                for (float x = x0; x + dot <= x1 + 0.5f; x += step)
                    dl.fill_rect(Rect{x, y0, dot, dot}, d.col, dot >= 3.0f ? Corners{dot * 0.5f} : Corners{});
                break;
            }
            case TermRowPaint::Deco::dashed:
                for (int c = d.c0; c < d.c1; ++c) {
                    const float cx = X(c), w = X(c + 1) - cx;
                    const float gap = std::max(1.0f, std::round(w * 0.3f));
                    R(cx + std::floor(gap * 0.5f), ul, cx + w - std::ceil(gap * 0.5f), ul + t, d.col);
                }
                break;
            case TermRowPaint::Deco::strike: R(x0, sy, x1, sy + st, d.col); break;
            case TermRowPaint::Deco::overline: R(x0, top, x1, top + t, d.col); break;
        }
    }
}

}  // namespace term_detail

/// In a row taller than its cells, the drawn characters that fill it from top
/// to bottom: separators, chips' caps, boxes, blocks -- in a bar one cell tall
/// they met its edges, and a Powerline arrow shorter than the bar it divides
/// is a notch. Braille stays the size of the text beside it (a spinner, a
/// graph), as does a run of lower blocks of several heights: a meter, not a wall.
inline void term_fill_row(std::vector<TermRowPaint::Cell>& cells) {
    const auto lower = [](char32_t cp) { return cp >= 0x2581 && cp <= 0x2588; };
    for (std::size_t i = 0; i < cells.size();) {
        std::size_t e = i + 1;
        bool meter = false;
        if (lower(cells[i].cp)) {
            const auto part = [&](char32_t cp) { return cp != 0x2584 && cp != 0x2588; };   // ▄ and █ alone are half-block art
            meter = part(cells[i].cp);
            for (; e < cells.size() && cells[e].at == cells[e - 1].at + 1 && lower(cells[e].cp); ++e) meter = meter || part(cells[e].cp);
        }
        for (; i < e; ++i) cells[i].tall = !meter && !(cells[i].cp >= 0x2800 && cells[i].cp <= 0x28FF);
    }
}

/// A row's canvas, `p->cols` cells wide and one cell (and its rise and drop)
/// tall, at (x, y) in its parent (logical px).
[[nodiscard]] inline Node term_row_canvas(std::shared_ptr<TermRowPaint> p, float x, float y) {
    Style s;
    s.layout.position = Positioning::absolute;
    s.layout.offset = Vec2{x, y};
    s.layout.width = px(static_cast<float>(std::max(p->cols, 1)) * p->m.cell_w);
    s.layout.height = px(p->height());
    s.layout.shrink = 0.0f;
    return Node::make_canvas(&term_detail::paint_row, std::shared_ptr<const void>(std::move(p)), s);
}

}  // namespace mayag::dsl
