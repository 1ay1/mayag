#pragma once
// mayag::widget tab_line — the monospace tab strips (tab_strip draws these
// for TabStripStyle::line and ::powerline; same interaction ids)
//
//   line       1 zsh  2 cargo build ⠹  3 notes ●  4 prod-db                       +
//              ^^^^^ the active one: a tinted cell with an accent edge; the rest quiet text
//
//   powerline  ▌1 hand·nvim ▶ 2 notes › 3 logs ›                                   +
//              the active cell a solid arrow in the accent, the rest thin chevrons
//
// Per tab: its number, its title (and quieter detail: the program in its
// folder), then one status glyph -- a turning ring while a command runs (a
// filling one with OSC 9;4 progress), ✗N when the last one failed, ✓ when one
// just finished, ● unread output, ! bell. × replaces it on hover. A prod
// host's tab is red.
//
// Responsive: the strip's width (options.width) is shared out in cells. Short
// titles keep their words and long ones give theirs up first (water-filling:
// every cell gets the same cap, those under it keep the rest); a cell drops
// its detail before its title shrinks, and below three cells shows only its
// number. Past that the ×'s slot goes (the middle button still closes).

#include "tab_strip.hpp"

namespace mayag::dsl {

namespace detail {

/// A powerline chevron. Parameters ride in the canvas's style, as arc_ring's
/// do: fill colour = a solid arrow (its back on the left edge, its tip on the
/// right), stroke colour = a thin › between two resting cells; corners.tl
/// > 0.5: the notch instead -- the fill round the arrow (what is left of the
/// cell when the bar's arrow points into the next one), so the arrow itself
/// is the bar showing through, whatever the bar's alpha.
inline void chevron_paint(DrawList& dl, const Rect& r, const void* user) {
    const Style& s = *static_cast<const Style*>(user);
    const float l = r.left(), rr = r.right(), tp = r.top(), bt = r.bottom(), mid = r.center().y;
    if (s.corners.tl > 0.5f) {
        // two wedges reaching a pixel into the cell after them: no seam there
        dl.quad(Vec2{l, tp}, Vec2{rr + 1.0f, tp}, Vec2{rr + 1.0f, mid + 0.5f}, Vec2{rr + 0.0f, mid + 0.5f}, s.fill.color);
        dl.quad(Vec2{rr, mid - 0.5f}, Vec2{rr + 1.0f, mid - 0.5f}, Vec2{rr + 1.0f, bt}, Vec2{l, bt}, s.fill.color);
        return;
    }
    // a kite whose fourth corner sits a hair inside the cell it leaves: no seam
    if (s.fill.color.a > 0.0f) dl.quad(Vec2{l, tp}, Vec2{rr, mid}, Vec2{l, bt}, Vec2{l - 1.0f, mid}, s.fill.color);
    if (s.stroke.color.a > 0.0f) {
        const float th = std::max(1.0f, r.height() * 0.045f);
        const float x0 = l + r.width() * 0.22f, x1 = rr - r.width() * 0.22f, dy = r.height() * 0.27f;
        dl.line(Vec2{x0, tp + dy}, Vec2{x1, mid}, th, s.stroke.color);
        dl.line(Vec2{x1, mid}, Vec2{x0, bt - dy}, th, s.stroke.color);
    }
}

/// A chevron `w` x `ht` over `back` (`notch`: the fill round the arrow).
[[nodiscard]] inline Node chevron(Color<Srgb> fill, Color<Srgb> stroke_col, Color<Srgb> back, float w, float ht, bool notch = false) {
    Style s;
    s.layout.width = px(w);
    s.layout.height = px(ht);
    s.fill.color = fill;
    s.stroke.color = stroke_col;
    s.corners.tl = notch ? 1.0f : 0.0f;
    Node canvas = Node::make_canvas(&chevron_paint, nullptr, s);
    return (h(node(std::move(canvas))) | size(w, ht) | bg(back)).build();
}

}  // namespace detail

template <ControlContext C>
[[nodiscard]] inline Node tab_line(const C& c, std::string_view id, const std::vector<TermTabInfo>& tabs, int active,
                                   const TabStripOptions& o) {
    const double time = frame_time(c);
    const Theme& t = c.theme;
    const bool power = o.style == TabStripStyle::powerline, tmx = o.style == TabStripStyle::tmux;
    const float hgt = std::clamp(o.height, 14.0f, 40.0f);
    const float fs = std::min(t.type_at(t.font_size * o.font_scale, Tier::body), std::floor((hgt - 2.0f) / 1.3f));   // a short strip: smaller words
    // the strip: one step off the terminal (tmux: its coloured bar, dark words on it)
    const auto paper = t.background;
    const auto bar = tmx ? tmux_bar(t) : mix(paper, t.text_primary, 0.045f);
    const auto ink = tmx ? ::mayag::detail::contrasting_on(bar, 7.0f, 0.0f) : t.text_primary;
    const auto dim = tmx ? mix(ink, bar, 0.18f) : mix(ink, paper, 0.42f), faint = tmx ? mix(ink, bar, 0.3f) : mix(ink, paper, 0.62f);
    const auto mono = [&](std::string s, Color<Srgb> col) { return text_owned(std::move(s)) | font(fs) | monospace | fg(col); };
    const std::size_t n = tabs.size();
    constexpr int kName = 28, kDetail = 16;   // the most cells a title / a detail takes, however wide the strip

    // ── what each cell would say, in full ───────────────────────────────
    struct Want {
        std::string name, detail, glyph;
        int name_c = 0, detail_c = 0, full = 0;
        bool number = false, status = false;
        Color<Srgb> gcol{};
    };
    std::vector<Want> want(n);
    for (std::size_t i = 0; i < n; ++i) {
        const TermTabInfo& tb = tabs[i];
        const bool on = static_cast<int>(i) == active;
        Want& w = want[i];
        w.name = tb.title.empty() ? tb.process : tb.title;
        w.detail = tb.detail;
        w.name_c = std::min(typo::seg::grid_cells(w.name), kName);
        w.detail_c = w.detail.empty() ? 0 : std::min(typo::seg::grid_cells(w.detail), kDetail);
        w.full = w.name_c + (w.detail_c > 0 ? 1 + w.detail_c : 0);
        w.number = o.show_numbers || i < 9;
        // the status glyph
        const Color<Srgb> tone = tb.host_danger ? t.danger : t.accent;
        w.gcol = dim;
        if (tb.running) w.gcol = t.info;   // drawn as a turning arc, centred on the text
        else if (tb.last_exit > 0 && tb.finished_ago < 30.0) { w.glyph = "\u2717" + std::to_string(tb.last_exit); w.gcol = t.readable(t.danger); }
        else if (tb.last_exit == 0 && tb.finished_ago < 4.0 && !on) { w.glyph = "\u2713"; w.gcol = t.readable(t.success, 3.0f); }
        else if (tb.bell && !on) { w.glyph = "!"; w.gcol = t.readable(t.warning, 3.0f); }
        else if (tb.dirty || (tb.unread && !on)) { w.glyph = tmx && !tb.dirty ? "#" : "\u25CF"; w.gcol = mix(tone, dim, 0.3f); }   // tmux's activity flag
        if (tmx) w.gcol = ink;   // flags on tmux's bar are its ink
        w.status = tb.running || !w.glyph.empty();
    }

    // ── the width, shared out in cells ──────────────────────────────────
    const float cw = std::max(1.0f, detail::text_advance(c, "0", fs, FontFamily::mono));
    float cell_pad = tmx ? fs * 0.45f : fs * 0.75f;
    const float in_gap = fs * 0.5f, slot_w = std::round(hgt * 0.62f);
    const float chev_w = power ? std::round(hgt * 0.5f) : 0.0f;
    bool marks = true;   // the status glyphs in their own slots (else: told by the number's colour)
    const auto cost = [&](std::size_t i, bool closes) {   // a cell less its words
        float w = 2.0f * cell_pad + (power ? chev_w : tmx ? 0.0f : 1.0f);
        // tmux: "1:" runs into the words, and the current window wears a "*"
        if (want[i].number) w += cw * ((i + 1 >= 10 ? 2.0f : 1.0f) + (tmx ? 1.0f : 0.0f)) + (tmx ? 0.0f : in_gap);
        if (tmx && static_cast<int>(i) == active) w += cw;
        if (closes || (marks && want[i].status)) w += slot_w + in_gap;
        return w;
    };
    const float chrome = o.inset_left + (o.new_button ? cw + 1.6f * fs : 0.0f) +
                         (o.window_controls ? 3.0f * std::round(hgt * 1.55f) : 0.0f);
    bool closes = o.close != TabClose::never;
    int cap = kName + 1 + kDetail;   // unbounded: every cell says all it has
    if (o.width > 0.0f && n > 0) {
        const auto room_for = [&](bool cl) {
            float r = o.width - chrome;
            for (std::size_t i = 0; i < n; ++i) r -= cost(i, cl);
            return r;
        };
        const auto cap_for = [&](float room) {   // the largest equal cap whose words fit
            const int cells = static_cast<int>(std::floor(room / cw));
            int lo = 0, hi = 0;
            for (const Want& w : want) hi = std::max(hi, w.full);
            while (lo < hi) {
                const int mid = (lo + hi + 1) / 2;
                int sum = 0;
                for (const Want& w : want) sum += std::min(w.full, mid);
                if (sum <= cells) lo = mid;
                else hi = mid - 1;
            }
            return lo;
        };
        cap = cap_for(room_for(closes));
        if (cap < 3 && closes) {   // too tight for words: the ×'s slot goes first
            closes = false;
            cap = cap_for(room_for(false));
        }
        if (cap < 3) {   // ...then the air in each cell
            cell_pad = fs * 0.35f;
            cap = cap_for(room_for(false));
        }
        if (cap < 3) {   // ...then the status slots: a name says more than a spinner (its number takes the colour)
            marks = false;
            cap = cap_for(room_for(false));
            if (cap < 3) {   // no words even so: numbers, with their marks back
                marks = true;
                cap = cap_for(room_for(false));
            }
        }
    }

    std::vector<Node> cells;
    for (std::size_t i = 0; i < n; ++i) {
        const TermTabInfo& tb = tabs[i];
        const Want& w = want[i];
        const bool on = static_cast<int>(i) == active;
        const auto pid = part_id(id, i), cid = part_id(id, tab_part_close + i);
        const bool hov = c.hovered(pid) || c.hovered(cid);
        const Color<Srgb> tone = tb.host_danger ? t.danger : t.accent;
        // line: the active cell tinted, with a 2px edge in the accent -- marked, not shouting;
        // powerline: the active cell IS the accent, its words in a neutral ink that reads on it;
        // tmux: the current window inverse (the bar's colour on its ink)
        const Color<Srgb> cell = tmx ? ink : power ? tone : mix(bar, tone, tb.host_danger ? 0.30f : 0.20f);
        const Color<Srgb> on_ink = tmx ? bar : power ? ::mayag::detail::contrasting_on(tone, 4.5f, 0.0f) : ink;
        const Color<Srgb> fg_ = on ? on_ink : hov ? ink : tb.host_danger && !tmx ? mix(t.danger, dim, 0.3f) : dim;
        const Color<Srgb> num0 = on ? (power || tmx ? on_ink.fade(0.75f) : tone) : tmx ? dim : faint;
        // no room for the status slot: the number says it in the glyph's colour
        const Color<Srgb> num = !marks && w.status && !on ? w.gcol : num0;
        const bool inverse = power || tmx;   // the active cell is a solid block: its words and marks in its own ink
        const Color<Srgb> gcol = on && inverse ? on_ink : w.gcol;

        // its words, in the cells it was given
        const int b = std::min(w.full, cap);
        std::string words, more;
        if (b >= w.full) {
            words = cut_cells(w.name, kName);
            if (w.detail_c > 0) more = "\u00B7" + cut_cells(w.detail, kDetail);
        } else if (w.detail_c > 0 && b >= w.name_c + 4) {
            words = cut_cells(w.name, kName);
            more = "\u00B7" + cut_cells(w.detail, b - w.name_c - 1);
        } else if (b >= 3 || !w.number) {
            words = cut_cells(w.name, std::max(b, 2), b >= 6);   // "han" reads better than "ha…" in a cell this small
        }   // else: the number alone says which tab
        const bool cut = words != w.name || (!w.detail.empty() && more != "\u00B7" + w.detail);

        std::vector<Node> bits;
        if (w.number && !tmx) bits.push_back(mono(std::to_string(i + 1), num).build());
        if (tmx) {   // "1:hand·nvim*": tmux's window list
            std::vector<Node> said;
            if (w.number) said.push_back(mono(std::to_string(i + 1) + ":", num).build());
            if (!words.empty()) said.push_back((mono(std::move(words), fg_) | (on ? bold : weight(FontWeight::regular))).build());
            if (!more.empty()) said.push_back(mono(std::move(more), on ? on_ink.fade(0.75f) : faint).build());
            if (on) said.push_back((mono("*", on_ink) | bold).build());
            bits.push_back(h_list(std::move(said)).build());
        } else if (!words.empty() || !more.empty()) {
            std::vector<Node> said;
            if (!words.empty()) said.push_back((mono(std::move(words), fg_) | (on ? semibold : weight(FontWeight::regular))).build());
            if (!more.empty()) said.push_back(mono(std::move(more), on ? (power ? on_ink.fade(0.72f) : dim) : faint).build());
            bits.push_back(h_list(std::move(said)).build());
        }
        const bool show_x = closes && (hov || o.close == TabClose::always);
        const float ring_d = std::round(fs * 0.72f);
        const Color<Srgb> under = on ? cell : bar;
        // a program reporting progress (OSC 9;4) fills the ring; otherwise it turns
        Node mark = tb.running && tb.progress >= 0
                        ? detail::arc_ring(tb.progress_error && !(on && inverse) ? t.readable(t.danger) : gcol, mix(under, on && inverse ? on_ink : ink, 0.12f), 0.0f,
                                           static_cast<float>(tb.progress) / 100.0f, ring_d)
                  : tb.running ? detail::arc_ring(gcol, mix(under, on && inverse ? on_ink : ink, 0.12f), static_cast<float>(ambient_time(time) * 0.85), 0.30f, ring_d)
                  : w.glyph.empty() ? Node{} : mono(w.glyph, gcol).build();
        if (closes || (marks && w.status))
            bits.push_back(tab_close_slot(c, id, i, std::move(mark), closes, show_x, 0.0f, fs,
                                          mix(under, on && inverse ? on_ink : ink, 0.14f), slot_w,
                                          on && inverse ? on_ink : tmx ? ink : colors::transparent));
        // what the cell has no room for, on hover: its words when they were
        // cut, and the address (and its round trip) for a remote tab, else
        // where the shell is
        const std::string where = !tb.host.empty() ? tb.host : tb.cwd;
        const std::string tip = cut ? (where.empty() ? tab_words(tb) : tab_words(tb) + "  \u2014  " + where) : where;
        // powerline: no hover wash (it would show seams at the arrows), the words brighten instead
        const Color<Srgb> wash = on ? cell : hov && !power ? mix(bar, ink, tmx ? 0.12f : 0.08f) : bar.fade(0.0f);
        cells.push_back((h_list(std::move(bits), in_gap) | align(Align::center) | height(hgt) | pad(0, cell_pad)
                         | bg(wash)
                         | when(on && !inverse, inner_shadow(0.0f, tone, {0.0f, o.bottom ? -2.0f : 2.0f}))
                         | when(!tip.empty(), tooltip(tip))
                         | pointer_cursor | role(a11y::Role::tab) | selected(on) | label(tb.title) | id_of(id, i)).build());
        if (power) {
            // after the active cell: its arrow over the bar; before it: the
            // bar's arrow over the accent (the active one's notch); between
            // two resting cells: a thin ›
            const bool next_on = static_cast<int>(i + 1) == active;
            if (on) cells.push_back(detail::chevron(cell, colors::transparent, bar.fade(0.0f), chev_w, hgt));
            else if (next_on) {
                const Color<Srgb> next_tone = tabs[i + 1].host_danger ? t.danger : t.accent;
                cells.push_back(detail::chevron(next_tone, colors::transparent, bar.fade(0.0f), chev_w, hgt, true));
            } else if (i + 1 < n) cells.push_back(detail::chevron(colors::transparent, faint, bar.fade(0.0f), chev_w, hgt));
        } else if (!tmx && i + 1 < n && !on && static_cast<int>(i + 1) != active) {
            // a 1px rule between two resting cells
            cells.push_back((box() | width(1.0f) | height(std::round(hgt * 0.45f)) | bg(mix(bar, ink, 0.12f))).build());
        }
    }
    std::vector<Node> row;
    row.push_back((box() | width(o.inset_left)).build());
    row.push_back((h_list(std::move(cells)) | align(Align::center) | height(hgt) | min_size(0, 0) | clip).build());
    // the + sits against the last tab, as the pill / underline / flat strips have it
    if (o.new_button) {
        const auto nid = part_id(id, part_inc);
        const bool nh = c.hovered(nid);
        row.push_back((h(mono("+", nh ? ink : dim)) | height(hgt) | pad(0, fs * 0.8f) | center
                       | bg(nh ? mix(bar, ink, 0.06f) : bar.fade(0.0f)) | pointer_cursor | tooltip("new tab") | id_of(id, part_inc)).build());
    }
    row.push_back(spacer().build());
    if (o.window_controls) row.push_back(window_controls(c, id, hgt, fs, bar, tmx ? ink : colors::transparent));
    return (h(std::move(row)) | align(Align::center) | height(hgt) | width(pct(100)) | bg(tmx ? bar : bar.fade(o.paper_alpha))   // tmux's bar is solid
            | inner_shadow(0.0f, mix(bar, ink, 0.08f), {0.0f, o.bottom ? 1.0f : -1.0f})
            | role(a11y::Role::list) | label("tabs") | id_of(id)).build();
}

}  // namespace mayag::dsl
