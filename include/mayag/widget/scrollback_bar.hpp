#pragma once
// mayag::widget scrollback_bar — the scrollback as a minimap
//
//   scrollback_bar(c, "sb", info, height_px)
//
//      ▏▬▬▬ ▬▬▬▬▬            ←  history, drawn as its own coloured text runs
//      ▏▬▬▬▬▬▬ ▬▬            (one bar per line, or per bucket of lines once
//     ──────────────        the history is taller than the strip)
//      ▏▬▬ ▬▬▬▬▬▬▬▬▬▬▬▬   ┃ ←  search hits on the right edge, merged
//     ╭┃────────────────╮
//     │┃▬▬▬▬▬ ▬▬▬         │  ←  the viewport: a lens with a grip; the rest
//     ╰┃────────────────╯     of the history dimmed around it
//      ▏▬▬▬▬▬▬▬▬▬
//      ^ command stripes: green ok, red failed, blue running; a hairline at each prompt
//
// Rows are abstract line indices (0 = oldest kept line), so it works with
// any scrollback store; the app summarises its lines into `runs`. At rest it
// is a slim strip (the view a pill in it once you scroll back); `expanded`
// (the app sets it while the pointer is near) draws the full minimap. The
// history always spans the full height.
//
// It stays legible at any length: marks are merged per pixel row -- a long
// history has hundreds of prompts, failures and hits on the same few pixels,
// and one box each drew a wall -- prompt hairlines are drawn only where
// there's room between them, hits run together into pills, and the command
// stripes are run-length merged. That also bounds the nodes by the strip's
// height, not the history's length.
//
// Interaction: Pressed / Dragged on node_id(id) carry local.y; the first line
// to show is scrollback_line_at(info, local.y, height).

#include "control.hpp"
#include "../render/draw_list.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace mayag::dsl {

struct ScrollbackMark {
    enum class Kind : std::uint8_t { prompt, error, match, current_match, bookmark };
    int  line = 0;
    Kind kind = Kind::prompt;
};

/// A coloured run of text on one minimap row (x in 0..1 of the line width).
struct ScrollbackRun {
    int           row = 0;            ///< minimap row (bucket), 0 = top
    float         x0 = 0.0f, x1 = 0.0f;
    std::uint32_t rgb = 0xFFFFFF;
};

/// A command's lines, for the status stripe.
struct ScrollbackSpan {
    enum class Kind : std::uint8_t { ok, error, running };
    int  first = 0, last = 0;         ///< lines, inclusive
    Kind kind = Kind::ok;
};

struct ScrollbackInfo {
    int total = 0;      ///< history + screen rows
    int first = 0;      ///< first visible line
    int visible = 24;   ///< rows on screen
    std::vector<ScrollbackMark> marks;
    // the minimap proper (optional): runs per bucket, command spans
    int                          buckets = 0;   ///< rows the runs were binned into (0: no runs)
    std::span<const ScrollbackRun> runs;        ///< the caller's, read while the bar is built (never kept)
    /// Changes whenever `runs` does (0 = unknown: the run layer is rebuilt
    /// every frame). With it, the hundreds of run bars are built once per
    /// content change, not per frame -- the bar redraws on hover and scroll.
    std::uint64_t runs_version = 0;
    /// The view the runs are lit for (the rows in view stand out): `first`
    /// and `total` as they were when the runs were made, for a caller that
    /// shows runs a moment old while output streams -- with the live ones
    /// every new line moved the lit rows, and all the bars were built again
    /// for it. lit_total 0: `first` and `total`.
    int lit_first = 0, lit_total = 0;
    std::vector<ScrollbackSpan>  spans;
    bool  expanded = false;
    float width = 84.0f;     ///< when expanded
    float rest_width = 14.0f;
    float line_px = 2.0f;    ///< max px per line
    // what to draw -- an app's settings (hand: scrollback.minimap_*)
    bool  text = true;       ///< the history's own text runs (off: marks only, a classic scrollbar)
    bool  status = true;     ///< each command's stripe down the left: green ok, red failed, blue running
    bool  prompts = true;    ///< open: a hairline at each prompt, where there's room for one
    bool  matches = true;    ///< search hits, on the right edge
    float shade = 0.38f;     ///< open: how far the history outside the view is dimmed (0 none .. 1)
    float opacity = 0.97f;   ///< open: the map's body over the terminal (0 clear .. 1 solid)
};

/// The scale: px per line. The history always spans the whole strip, like a
/// scrollbar -- a short one is spread out, a long one binned.
[[nodiscard]] inline float scrollback_scale(const ScrollbackInfo& s, float height) {
    return s.total > 0 ? height / static_cast<float>(s.total) : height;
}

[[nodiscard]] inline int scrollback_line_at(const ScrollbackInfo& s, float y, float height) {
    if (s.total <= 0 || height <= 0) return 0;
    const float k = scrollback_scale(s, height);
    return std::clamp(static_cast<int>(y / k) - s.visible / 2, 0, std::max(0, s.total - s.visible));
}

/// The same, unrounded: the exact (fractional) first line under `y`. A drag
/// must use this -- a whole line per step jerks wherever a line is more than
/// a pixel or two of the strip, and stalls between steps where it is less.
[[nodiscard]] inline double scrollback_pos_at(const ScrollbackInfo& s, float y, float height) {
    if (s.total <= 0 || height <= 0) return 0.0;
    const double k = static_cast<double>(scrollback_scale(s, height));
    return std::clamp(static_cast<double>(y) / k - static_cast<double>(s.visible) / 2.0, 0.0,
                      static_cast<double>(std::max(0, s.total - s.visible)));
}

/// How many minimap rows to bin the history into for a strip `height` tall.
[[nodiscard]] inline int scrollback_buckets(int total, float height, float line_px = 2.0f) {
    return std::max(1, std::min(total, static_cast<int>(height / line_px)));
}

template <ControlContext C>
[[nodiscard]] inline Node scrollback_bar(const C& c, std::string_view id, const ScrollbackInfo& s, float height_px) {
    const Theme& t = c.theme;
    const auto nid = node_id(id);
    const bool held = c.pressed(nid);
    const bool open = s.expanded || held;
    const float w = open ? s.width : s.rest_width;
    const float k = scrollback_scale(s, height_px);                 // px per line
    const float used = std::min(height_px, k * static_cast<float>(std::max(s.total, 1)));
    const auto ink = t.text_primary, paper = t.background;
    const auto rgb = [](std::uint32_t v, float a) {
        return rgb8(static_cast<std::uint8_t>(v >> 16), static_cast<std::uint8_t>(v >> 8), static_cast<std::uint8_t>(v)).fade(a);
    };
    const float vy = static_cast<float>(s.first) * k;
    const float vh_true = static_cast<float>(s.visible) * k;
    // The viewport is never thinner than a finger-width band: in a long
    // history the screen is a pixel or two of the strip, and a frame that
    // thin vanished among the text bars. It grows about its true centre.
    const float vh = std::max(vh_true, open ? 18.0f : 12.0f);
    const bool scrolled = s.first + s.visible < s.total;

    std::vector<Node> parts;
    // the body: the paper behind when open (its opacity the app's), and a
    // hairline down the left -- with a faint light beside it open, so the
    // map reads as a panel laid over the text, not a smear on it
    parts.push_back((box() | size(w, height_px)
                     | bg(open ? mix(paper, ink, 0.035f).fade(std::clamp(s.opacity, 0.0f, 1.0f)) : paper.fade(0.0f))).build());
    parts.push_back((box() | size(1.0f, height_px) | absolute(0.0f, 0.0f)
                     | bg(mix(paper, ink, open ? 0.16f : 0.07f))).build());
    if (open) parts.push_back((box() | size(1.0f, height_px) | absolute(1.0f, 0.0f) | bg(ink.fade(0.035f))).build());

    // text runs: one bar per minimap row -- hundreds of nodes. Built once per
    // content change (memo), not every frame: scrolling and hovering redraw
    // the frame and marks over the same layer.
    const float x_l = open ? 7.0f : 4.0f, x_r = w - (open ? 6.0f : 3.0f);
    if (s.text && s.buckets > 0) {
        // (the bars stand where their runs were binned: with the history a
        // line longer, `used` is the same height but for its last bit, and
        // that bit made every bar another bar -- see lit_first)
        const float lit_k = s.lit_total > 0 ? height_px / static_cast<float>(s.lit_total) : k;   // (scrollback_scale of it)
        const float lit_used = s.lit_total > 0 ? std::min(height_px, lit_k * static_cast<float>(s.lit_total)) : used;
        const float bh = lit_used / static_cast<float>(s.buckets);
        // a line is a thin bar however spread out the history is: text, not blocks
        const float row_h = std::clamp(bh - (bh >= 2.0f ? 0.6f : 0.0f), 0.7f, 2.5f);
        const float lit_y = s.lit_total > 0 ? static_cast<float>(s.lit_first) * lit_k : vy;
        const float lit_h = s.lit_total > 0 ? std::max(static_cast<float>(s.visible) * lit_k, open ? 18.0f : 12.0f) : vh;
        const int vis0 = static_cast<int>(lit_y / std::max(bh, 0.001f)), vis1 = static_cast<int>((lit_y + lit_h) / std::max(bh, 0.001f));
        // One canvas node that owns its bars, not a box node per bar: while
        // output streams the runs change every frame, and hundreds of nodes
        // (each a style allocation, then cascade, layout and paint) were most
        // of the view's cost. The bars are the same instances either way.
        const auto build_runs = [&] {
            struct Bars {
                float w = 0, h = 0;                         // logical size the bars are laid out in
                std::vector<DrawList::RectInk> bars;
            };
            auto data = std::make_shared<Bars>();
            data->w = w; data->h = height_px;
            data->bars.reserve(s.runs.size());
            // A map's thousands of bars are a palette's few colours, lit or
            // not: each ink is worked out once here, not once a bar each
            // time the bars are painted.
            std::array<std::pair<std::uint32_t, Vec4>, 64> inks{};
            for (const auto& r : s.runs) {
                const bool in_view = r.row >= vis0 && r.row <= vis1;
                const float a = open ? (in_view ? 0.95f : 0.55f) : (in_view ? 0.55f : 0.22f);
                const float x0 = x_l + r.x0 * (x_r - x_l), x1 = std::max(x_l + r.x1 * (x_r - x_l), x0 + 1.0f);
                // (rgb() reads the colour's three bytes: the key is all an ink is made from.
                // A slot another colour has is passed by: two colours that fell on one
                // took it from each other at every word of a line coloured by the word)
                const std::uint32_t key = (r.rgb & 0xFFFFFFu) | (in_view ? 0x1000000u : 0u) | 0x2000000u;
                const std::uint32_t home = ((key * 0x9E3779B1u) >> 26) & 63u;
                std::uint32_t at = home;
                for (int n = 0; inks[at].first != key && inks[at].first != 0; at = (at + 1) & 63u)
                    if (++n == 8) { at = home; break; }
                auto& slot = inks[at];
                if (slot.first != key) slot = {key, DrawList::ink(rgb(r.rgb, a))};
                data->bars.push_back({Rect{x0, static_cast<float>(r.row) * bh, x1 - x0, row_h}, slot.second});
            }
            Style st;
            st.layout.width = px(w);
            st.layout.height = px(height_px);
            const CanvasFn paint = [](DrawList& dl, const Rect& f, const void* u) {
                const auto& d = *static_cast<const Bars*>(u);
                const float sx = d.w > 0 ? f.width() / d.w : 1.0f, sy = d.h > 0 ? f.height() / d.h : 1.0f;
                dl.fill_inked_rects(d.bars, f.origin, {sx, sy});
            };
            return (z(Node::make_canvas(paint, std::shared_ptr<const void>(std::move(data)), std::move(st)))
                    | size(w, height_px) | absolute(0.0f, 0.0f)).build();
        };
        if constexpr (requires { c.memoize(std::uint64_t{}, std::uint64_t{}, build_runs); }) {
            if (s.runs_version != 0) {
                std::uint64_t key = memo_mix(s.runs_version, static_cast<std::uint64_t>(vis0) << 32 | static_cast<std::uint32_t>(vis1));
                std::uint32_t u;
                for (const float f : {w, height_px, bh, row_h}) { std::memcpy(&u, &f, 4); key = memo_mix(key, u); }
                key = memo_mix(key, (open ? 1u : 0u) | static_cast<std::uint64_t>(s.runs.size()) << 1);
                // the site: while output streams the key changes every frame,
                // and the cache stops paying to keep what it can't reuse
                parts.push_back(c.memoize(memo_mix(node_id(id), 0x5C0B), memo_mix(key, node_id(id)), build_runs));
            } else {
                parts.push_back(build_runs());
            }
        } else {
            parts.push_back(build_runs());
        }
    }
    // Everything below is merged per pixel row of the strip: a long history
    // puts hundreds of prompts, failures and hits on the same few pixels.
    const int rows_px = std::max(1, static_cast<int>(std::ceil(height_px)));
    const auto row_of = [&](double line) { return std::clamp(static_cast<int>(line * static_cast<double>(k)), 0, rows_px - 1); };

    // command stripes down the left edge, one state per pixel row (a failure
    // wins over a running command, which wins over a success), drawn as runs.
    // A failure is worth seeing from across the room; a command still running
    // (it spans to the last row, often the whole strip) is a tick where it
    // began until the map opens -- a full accent line read as the window's edge.
    if (s.status && !s.spans.empty()) {
        using K = ScrollbackSpan::Kind;
        std::vector<std::uint8_t> st(static_cast<std::size_t>(rows_px), 0);
        for (const auto& sp : s.spans) {
            const int y0 = row_of(sp.first);
            int y1 = std::max(y0 + 1, std::min(rows_px, static_cast<int>(std::ceil(static_cast<double>(sp.last + 1) * static_cast<double>(k)))));
            if (sp.kind == K::running && !open) y1 = std::min(y1, y0 + 8);
            const std::uint8_t v = sp.kind == K::error ? 3 : sp.kind == K::running ? 2 : 1;
            for (int y = y0; y < y1; ++y) st[static_cast<std::size_t>(y)] = std::max(st[static_cast<std::size_t>(y)], v);
        }
        const float sw = open ? 3.0f : 2.0f;
        for (int y = 0; y < rows_px;) {
            const std::uint8_t v = st[static_cast<std::size_t>(y)];
            int e = y + 1;
            while (e < rows_px && st[static_cast<std::size_t>(e)] == v) ++e;
            if (v != 0) {
                const auto col = v == 3 ? t.danger : v == 2 ? t.accent : t.success;
                const float a = v == 3 ? 0.9f : v == 2 ? (open ? 0.75f : 0.6f) : (open ? 0.5f : 0.32f);
                parts.push_back((box() | size(sw, static_cast<float>(e - y)) | absolute(1.0f, static_cast<float>(y)) | bg(col.fade(a))).build());
            }
            y = e;
        }
    }

    // marks: sorted pixel rows per kind
    std::vector<int> prompt_y, error_y, match_y, book_y;
    int current_y = -1;
    for (const auto& m : s.marks) {
        using K = ScrollbackMark::Kind;
        const int y = row_of(m.line);
        switch (m.kind) {
            case K::prompt: prompt_y.push_back(y); break;
            case K::error: prompt_y.push_back(y); error_y.push_back(y); break;
            case K::match: match_y.push_back(y); break;
            case K::current_match: current_y = y; break;
            case K::bookmark: book_y.push_back(y); break;
        }
    }
    const auto unique_sorted = [](std::vector<int>& v) { std::ranges::sort(v); v.erase(std::unique(v.begin(), v.end()), v.end()); };
    unique_sorted(prompt_y); unique_sorted(error_y); unique_sorted(match_y); unique_sorted(book_y);
    // a hairline at each prompt, open -- only one that stands clear of its
    // neighbours on both sides: where prompts come every few pixels a line
    // each is a hatching, not a mark (the stripes and notches still show them)
    if (open && s.prompts) {
        for (std::size_t i = 0; i < prompt_y.size(); ++i) {
            const int y = prompt_y[i];
            const int before = i > 0 ? y - prompt_y[i - 1] : 1 << 20, after = i + 1 < prompt_y.size() ? prompt_y[i + 1] - y : 1 << 20;
            if (before < 8 || after < 8) continue;
            parts.push_back((box() | size(w - 9.0f, 1.0f) | absolute(5.0f, static_cast<float>(y)) | bg(mix(paper, ink, 0.2f))).build());
        }
    }
    // a failed command's prompt: a red notch over its stripe
    for (const int y : error_y)
        parts.push_back((box() | size(open ? 6.0f : 4.0f, 2.0f) | absolute(1.0f, static_cast<float>(y)) | bg(t.danger)).build());
    for (const int y : book_y)
        parts.push_back((box() | size(w - 2.0f, 1.0f) | absolute(1.0f, static_cast<float>(y)) | bg(t.accent)).build());
    // search hits: on the right edge, hits within a couple of pixels run
    // together into one pill; a long run (hits all down a long history) is
    // thin and faint -- "everywhere" isn't a place -- and the current one
    // stands out
    if (s.matches) {
        const float mw = open ? 4.0f : 3.0f;
        for (std::size_t i = 0; i < match_y.size();) {
            std::size_t j = i;
            while (j + 1 < match_y.size() && match_y[j + 1] - match_y[j] <= 3) ++j;
            const float y0 = static_cast<float>(match_y[i]), y1 = static_cast<float>(match_y[j]) + 2.0f;
            const bool longrun = y1 - y0 > 24.0f;
            const float ww = longrun ? 2.0f : mw;
            parts.push_back((box() | size(ww, y1 - y0) | absolute(w - ww - 1.0f, y0) | radius(ww * 0.5f)
                             | bg(t.warning.fade(longrun ? 0.35f : 0.75f))).build());
            i = j + 1;
        }
        if (current_y >= 0) {
            const float cw = open ? 9.0f : 6.0f;
            parts.push_back((box() | size(cw, 3.0f) | absolute(w - cw - 1.0f, static_cast<float>(current_y) - 0.5f) | radius(1.5f)
                             | bg(t.warning)).build());
        }
    }

    // the viewport. Open: a lens -- a soft accent wash in a rounded outline,
    // a grip down its left -- with the history around it dimmed, so the lit
    // band reads at a glance however long the scrollback is. At rest, once
    // you've scrolled back: a pill, like a system scrollbar's thumb.
    if (open || scrolled) {
        const float fy = std::clamp(vy + (vh_true - vh) * 0.5f, 0.0f, std::max(height_px - vh, 0.0f));
        const auto tone = t.accent;
        if (open) {
            const float sh = std::clamp(s.shade, 0.0f, 1.0f);
            if (sh > 0.0f) {
                parts.push_back((box() | size(w - 2.0f, fy) | absolute(2.0f, 0.0f) | bg(paper.fade(sh))).build());
                parts.push_back((box() | size(w - 2.0f, std::max(height_px - fy - vh, 0.0f)) | absolute(2.0f, fy + vh)
                                 | bg(paper.fade(sh))).build());
            }
            parts.push_back((box() | size(w - 5.0f, vh) | absolute(3.0f, fy) | radius(4.0f)
                             | bg(tone.fade(held ? 0.16f : 0.1f))
                             | border(1.0f, tone.fade(held ? 0.95f : 0.6f))).build());
            parts.push_back((box() | size(3.0f, std::max(vh - 8.0f, 4.0f)) | absolute(5.0f, fy + std::min(4.0f, vh * 0.25f))
                             | radius(1.5f) | bg(tone)).build());   // the grip
        } else {
            const float pw = std::max(s.rest_width - 6.0f, 3.0f);
            parts.push_back((box() | size(pw, vh) | absolute(s.rest_width - pw - 2.0f, fy) | radius(pw * 0.5f)
                             | bg(tone.fade(held ? 0.95f : 0.7f))).build());
        }
    }
    return (z(std::move(parts)) | size(w, height_px) | clip | pointer_cursor
            | role(a11y::Role::slider) | label("scrollback") | id_of(id)).build();
}

/// The bar docked on the right edge of a `width`-wide view (a terminal's minimap).
template <ControlContext C>
[[nodiscard]] inline Node scrollback_dock(const C& c, std::string_view id, const ScrollbackInfo& s, Vec2 view) {
    return (node(scrollback_bar(c, id, s, view.y)) | absolute(view.x - s.width, 0.0f)).build();
}

}  // namespace mayag::dsl
