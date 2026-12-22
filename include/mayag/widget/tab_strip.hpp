#pragma once
// mayag::widget tab_strip — terminal tabs that show what each tab is doing
//
//   tab_strip(c, "tabs", tabs, active, &m.tab_motion, {.inset_left = 78, .width = win.x})
//
// A terminal tab is a window onto a running process, so the tab says what
// that process is up to, without switching to it:
//
//   * a process icon in the tab's own colour (stable, derived from its cwd,
//     so the same project is always the same colour)
//   * a STATUS RING around the icon: a turning arc while a command runs, a
//     filling ring when the program reports progress (OSC 9;4), red on error
//   * an OUTPUT SPARKLINE: how much output arrived over the last seconds, so
//     the tab that is spewing logs (or has gone quiet) is visible at a glance
//   * a RESULT FLASH: the tab glows green / red for a few seconds when a
//     background command finishes
//   * its words: the title, then quieter DETAIL (the program running in the
//     folder: "hand · nvim"); two lines when asked for: cwd or ssh host below,
//     elapsed time while running
//   * unread-output dot, bell, last exit code, ⌘N hints while ⌘ is held,
//     close on hover, pinned (icon-only) tabs
//
// Styles (TabStripStyle): pill, underline, flat, browser, segment, minimal
// draw here; line and powerline are monospace cells (tab_line.hpp).
//
// Responsive: given the strip's width (`width`), every tab knows how wide it
// will be before layout, and says what fits -- the detail goes first, then
// the icon and the second line, then the words shrink to the tab's initials.
// Tabs share the width equally and shrink before anything is clipped.
//
// Motion: keep a TabStripMotion in the model and pass its address; the strip
// tracks the active tab and steps the marker itself while it is drawn.
//
// Interaction:
//   Clicked on part_id(id, i)                  -> activate tab i (middle button: close)
//   Clicked on part_id(id, tab_part_close + i) -> close tab i
//   Clicked on part_id(id, part_inc)           -> new tab
//   Clicked on part_id(id, part_menu)          -> new-tab menu (tab_launcher)
//   Entered / Left on part_id(id, i)           -> hover, for tab_peek

#include "../core/target.hpp"
#include "control.hpp"
#include "agent_state.hpp"   // spinner_frame
#include "../core/motion.hpp"
#include "../render/draw_list.hpp"
#include "../render/painter.hpp"   // CanvasContext: a canvas's dpi
#include "../font/segment.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace mayag::dsl {

struct TermTabInfo {
    std::string title;                 ///< what the shell set (OSC 0/2), or the process
    std::string detail;                ///< quieter words after the title ("nvim" in "hand · nvim"); a narrow tab drops it first
    std::string cwd;                   ///< "~/src/mayag"
    std::string process;               ///< foreground process: "zsh", "nvim", "cargo", "ssh"
    std::string host;                  ///< remote host for ssh tabs ("" = local)
    bool        host_danger = false;   ///< a production machine: the tab says so in red
    bool        running = false;       ///< a command is executing (shell integration)
    double      elapsed = 0.0;         ///< seconds it has been running
    int         progress = -1;         ///< 0..100 from OSC 9;4, -1 none
    bool        progress_error = false;
    int         last_exit = -1;        ///< last command's status, -1 unknown
    double      finished_ago = 1e9;    ///< seconds since it finished (drives the flash)
    bool        bell = false;
    bool        unread = false;        ///< output arrived since the tab was last viewed
    bool        dirty = false;         ///< a file tab with unsaved edits: a dot, even when active
    std::vector<float> activity;       ///< recent output rate per sample, 0..1, oldest first
    std::uint32_t hue = 0;             ///< 0xRRGGBB override; 0 = derived from cwd
    bool        pinned = false;        ///< icon-only
};

/// The marker's motion. The host steps both Trackeds and asks for frames
/// while they move, but only while the strip is DRAWN (a hidden strip
/// registers nothing). So there is deliberately no `animating()` here: an app
/// that subscribed frames on it (hand did) kept a hidden strip's stale
/// "moving" pill asking for 60 frames a second, forever, on an idle window.
struct TabStripMotion {
    Tracked pill{.glue = true};    ///< the active tab's rect: slides to a new tab, sticks to its own through a resize
    Tracked strip{.glue = true};   ///< the marker's frame of reference (the strip; segment: its track)
    // (glued: a resize moves the marker with its tab in the same frame --
    // the host builds a frame again when layout moved a glued rect)
};

/// How the active tab is marked. Append only: apps store these as numbers.
// GCC 16's -Wshadow flags these as shadowing dsl::pill / dsl::underline, but
// a SCOPED enumerator is only ever written TabStripStyle::pill: it cannot
// shadow anything. A false positive, silenced for this enum alone.
MAYAG_GCC_IGNORE("-Wshadow")
enum class TabStripStyle : std::uint8_t {
    pill,        ///< a lifted card that slides between tabs (default)
    underline,   ///< flat tabs; a bar slides under the active one
    flat,        ///< a filled block with an accent edge on top, no lift
    line,        ///< tmux-like: one mono line, square cells, numbered, no curves (tab_line)
    browser,     ///< a rounded-top card in the terminal's own paper: the active tab opens into it
    segment,     ///< a segmented control: the tabs share a recessed track, the active one a raised thumb
    minimal,     ///< words only: the active tab in full ink with a short bar under it
    powerline,   ///< tmux / vim-airline: mono cells, the active one a solid arrow (tab_line)
    slant,       ///< angled tabs (classic Chrome): trapezoids, the active one in the terminal's paper
    capsule,     ///< every tab a chip in its own colour; the active one filled and ringed
    neon,        ///< words only, the active one lit in its colour over a glowing bar
    tmux,        ///< tmux's own status line: one coloured bar of `1:zsh*` cells (tab_line)
};
MAYAG_GCC_RESTORE()
/// How the active-tab marker moves to a newly selected tab.
enum class TabMotion : std::uint8_t {
    stretch,   ///< the leading edge races ahead, the trailing edge catches up (elastic)
    slide,     ///< the marker glides as one piece
    instant,   ///< it jumps
};
/// When a tab shows its close button.
enum class TabClose : std::uint8_t { hover, always, never };

/// The mono styles: one line of terminal cells.
[[nodiscard]] constexpr bool tab_style_mono(TabStripStyle s) noexcept {
    return s == TabStripStyle::line || s == TabStripStyle::powerline || s == TabStripStyle::tmux;
}

/// tmux's bar: a colour of the theme's that reads as tmux's green.
[[nodiscard]] inline Color<Srgb> tmux_bar(const Theme& t) { return t.success; }

/// The strip's paper and its edge hairline in each style: what chrome beside
/// it (a side panel's title band) wears to read as one line across the window.
struct TabStripPaper { Color<Srgb> paper, hairline; };
[[nodiscard]] inline TabStripPaper tab_strip_paper(const Theme& t, TabStripStyle s) {
    if (s == TabStripStyle::tmux) { const auto b = tmux_bar(t); return {b, b}; }
    if (tab_style_mono(s)) {
        const auto bar = mix(t.background, t.text_primary, 0.045f);
        return {bar, mix(bar, t.text_primary, 0.08f)};
    }
    if (s == TabStripStyle::browser || s == TabStripStyle::slant) return {mix(t.surface, t.text_primary, 0.055f), t.border};
    return {t.surface, t.border};
}

struct TabStripOptions {
    float inset_left = 0.0f;       ///< room for window controls (macOS traffic lights: 78)
    bool  show_numbers = false;    ///< ⌘ held: show ⌘1..9
    float max_tab = 236.0f;
    float min_tab = 96.0f;
    float height = 46.0f;
    /// The strip's width, px. Known, each tab chooses what to say for the
    /// width it will get (responsive); 0: unknown, tabs assume they are wide.
    float width = 0.0f;
    TabStripStyle style = TabStripStyle::pill;
    float radius = -1.0f;          ///< corner radius, px; < 0: the theme's
    bool  icon = true;             ///< the process icon with its status ring
    bool  subtitle = true;         ///< the second line: directory / host / elapsed
    bool  activity = true;         ///< the output sparkline
    bool  hue = true;              ///< colour each tab by its directory (else: the accent)
    bool  new_button = true;       ///< the + / menu group
    bool  new_menu = true;         ///< the ⌄ beside + (a launcher: profiles, hosts); off: + alone
    TabClose close = TabClose::hover;
    TabMotion motion = TabMotion::stretch;
    float stretch = 0.6f;          ///< how far the leading edge runs ahead (0..1)
    std::string number_prefix = "\u2318";   ///< before the 1..9 hints ("alt+" off macOS)
    bool  bottom = false;          ///< the strip sits under the content: its hairline goes on top
    float font_scale = 1.0f;
    /// The window has no title bar: the strip is its title area. Draws
    /// minimise / maximise / close at the right end; the strip's empty space
    /// is the place to drag the window from (the app maps a press on
    /// node_id(id) to WindowAction::move, a double click to toggle_maximize).
    bool  window_controls = false;
    /// The strip's paper alpha. Below 1, a translucent window shows through
    /// the strip too, so it reads as the same sheet of glass as the content
    /// (its hairline still marks the edge); 1 = solid chrome.
    float paper_alpha = 1.0f;
};

inline constexpr std::size_t tab_part_close = part_dec + 6144;
/// part_id(id, tab_part_window + 0 / 1 / 2): minimise, maximise, close.
inline constexpr std::size_t tab_part_window = part_dec + 6100;

/// The ink for a mark on the scheme's red: white, or the scheme's own paper
/// when that reads better (a pastel red on a dark scheme takes dark ink);
/// a mid red neither reads on takes the red's own darkest shade.
[[nodiscard]] inline Color<Srgb> ink_on_danger(const Theme& t, Color<Srgb> red) {
    const auto paper = t.background.fade(1.0f);
    const float cw = contrast_ratio(colors::white, red), cp = contrast_ratio(paper, red);
    if (std::max(cw, cp) >= 4.5f) return cp > cw ? paper : colors::white;
    return ::mayag::detail::contrasting_on(red, 4.5f, 0.35f);
}

/// The window's own buttons, for a strip that is the title area: three
/// square cells, full strip height, mono glyphs; close lights in the
/// scheme's own red.
template <ControlContext C>
[[nodiscard]] inline Node window_controls(const C& c, std::string_view id, float height, float fs, Color<Srgb> base,
                                          Color<Srgb> ink_on = colors::transparent) {
    const Theme& t = c.theme;
    const auto ink = ink_on.a > 0.0f ? ink_on : t.text_primary;   // on a coloured bar (tmux's), its own ink
    const auto dim = mix(ink, base, 0.38f);
    const float w = std::round(height * 1.55f);
    std::vector<Node> cells;
    static constexpr const char* glyphs[] = {"\u2212", "\u25A1", "\u00D7"};
    static constexpr const char* names[] = {"minimise", "maximise", "close window"};
    for (std::size_t k = 0; k < 3; ++k) {
        const auto pid = part_id(id, tab_part_window + k);
        const bool hov = c.hovered(pid), close = k == 2;
        cells.push_back((h(text_owned(glyphs[k]) | glyph_size(close ? fs * 1.15f : fs) | monospace | fg(hov ? (close ? ink_on_danger(t, t.danger) : ink) : dim))
                         | size(w, height) | center
                         | bg(hov ? (close ? t.danger : mix(base, ink, 0.10f)) : base.fade(0.0f))
                         | pointer_cursor | label(names[k]) | id_of(id, tab_part_window + k)).build());
    }
    return h_list(std::move(cells)).build();
}

// ── pieces, public so other widgets (peek, launcher) look the same ─────

[[nodiscard]] inline Color<Srgb> rgb_hex(std::uint32_t v) noexcept {
    return Color<Srgb>{static_cast<float>((v >> 16) & 255) / 255.0f, static_cast<float>((v >> 8) & 255) / 255.0f,
                       static_cast<float>(v & 255) / 255.0f, 1.0f};
}

/// The tab's colour: stable per directory (or title), pleasant in Oklch.
[[nodiscard]] inline Color<Srgb> tab_hue(const TermTabInfo& tb) {
    if (tb.hue != 0) return rgb_hex(tb.hue);
    const std::string_view key = !tb.host.empty() ? std::string_view{tb.host} : !tb.cwd.empty() ? std::string_view{tb.cwd}
                                                                                                 : std::string_view{tb.title};
    const float deg = static_cast<float>(node_id(key) % 360u);
    return oklch(0.75f, 0.12f, deg).to<Srgb>();
}

/// A one- or two-letter mark for the foreground process.
[[nodiscard]] inline const char* process_glyph(std::string_view p, bool remote = false) {
    if (remote || p == "ssh" || p == "mosh" || p == "et") return "\u21C4";
    if (p == "settings") return "\u2699";
    if (p == "edit" || p == "vim" || p == "nvim" || p == "vi" || p == "hx" || p == "helix" || p == "nano" || p == "emacs" || p == "micro") return "\u270E";
    if (p == "cargo" || p == "make" || p == "ninja" || p == "cmake" || p == "go" || p == "gradle" || p == "bazel" || p == "zig") return "\u2699";
    if (p == "npm" || p == "node" || p == "pnpm" || p == "yarn" || p == "bun" || p == "deno") return "\u2B22";
    if (p == "python" || p == "python3" || p == "ipython" || p == "uv") return "Py";
    if (p == "htop" || p == "btop" || p == "top" || p == "glances") return "\u2593";
    if (p == "git" || p == "lazygit" || p == "tig" || p == "gitui") return "\u2387";
    if (p == "less" || p == "man" || p == "bat" || p == "more") return "\u2261";
    if (p == "tail" || p == "journalctl" || p == "kubectl" || p == "docker" || p == "k9s") return "\u2195";
    if (p == "psql" || p == "mysql" || p == "sqlite3" || p == "redis-cli" || p == "mongosh") return "\u25A6";
    if (p == "claude" || p == "codex" || p == "aider" || p == "gemini") return "\u2726";
    return "\u276F";   // a shell
}

[[nodiscard]] inline std::string short_duration(double s) {
    char b[24];
    if (s < 60.0) std::snprintf(b, sizeof b, "%ds", static_cast<int>(s));
    else if (s < 3600.0) std::snprintf(b, sizeof b, "%dm %02ds", static_cast<int>(s / 60.0), static_cast<int>(s) % 60);
    else std::snprintf(b, sizeof b, "%dh %02dm", static_cast<int>(s / 3600.0), static_cast<int>(s / 60.0) % 60);
    return b;
}

/// `s` in at most `cells` terminal cells (a CJK character or an emoji is
/// two), cut between graphemes -- a byte cut split UTF-8 and ZWJ sequences
/// into \uFFFD -- with "…" as the last cell when it is cut (`mark`).
[[nodiscard]] inline std::string cut_cells(std::string_view s, int cells, bool mark = true) {
    if (cells <= 0) return {};
    if (typo::seg::grid_cells(s) <= cells) return std::string{s};
    const int keep = mark ? cells - 1 : cells;
    std::size_t at = 0;
    int used = 0;
    while (at < s.size()) {
        const std::size_t nx = typo::seg::next_grapheme(s, at);
        const int w = typo::seg::grid_cells(s.substr(at, nx - at));
        if (used + w > keep) break;
        used += w;
        at = nx;
    }
    std::string out{s.substr(0, at)};
    if (mark) out += "\u2026";
    return out;
}

/// A tab's words in full, for a tooltip once the tab has had to shorten them.
[[nodiscard]] inline std::string tab_words(const TermTabInfo& tb) {
    std::string w = tb.title.empty() ? tb.process : tb.title;
    if (!tb.detail.empty()) w += " \u00B7 " + tb.detail;
    return w;
}

namespace detail {

/// A crisp ring arc via the renderer's analytic arc SDF. A canvas callback is
/// a plain function pointer, so the arc's parameters ride in the node's own
/// style (unused fields of a canvas): fill colour = arc, stroke colour =
/// track, corners = start / length (turns).
inline void arc_ring_paint(DrawList& dl, const Rect& r, const void* user) {
    const Style& s = *static_cast<const Style*>(user);
    const float d = std::min(r.width(), r.height());
    const float th = std::max(2.0f, d * 0.11f);
    const Vec2 c = r.center();
    const float rad = d * 0.5f - th * 0.5f;
    constexpr float tau = 6.2831853f;
    if (s.stroke.color.a > 0.0f) dl.ring(c, rad, th, s.stroke.color);
    // Angles are y-down: -0.25 turn is 12 o'clock, sweeping clockwise.
    if (s.corners.tr > 0.0f) dl.arc(c, rad, th, (s.corners.tl - 0.25f) * tau, s.corners.tr * tau, s.fill.color);
}

/// `col` over [a0, a0+len) turns, `track` (may be transparent) behind it.
[[nodiscard]] inline Node arc_ring(Color<Srgb> col, Color<Srgb> track, float a0, float len, float d) {
    Style s;
    s.layout.width = px(d);
    s.layout.height = px(d);
    s.fill.color = col;
    s.stroke.color = track;
    s.corners.tl = a0 - std::floor(a0);
    s.corners.tr = std::clamp(len, 0.0f, 1.0f);
    Node n = Node::make_canvas(&arc_ring_paint, nullptr, s);
    return n;
}

/// How wide each of `n` tabs (`pinned` of them 40 px) will be laid out:
/// what the strip has after `fixed` (its padding, separators, buttons),
/// shared equally up to max_tab. Below the app's min_tab too when that is
/// all there is (the strip then sets that as the floor: no tab, and not the
/// + after them, is pushed off the end), but never under 24 px. Unknown
/// strip width: as wide as a tab grows.
[[nodiscard]] inline float tab_share(const TabStripOptions& o, std::size_t n, std::size_t pinned, float fixed) {
    if (o.width <= 0.0f || n <= pinned) return o.max_tab;
    const float room = o.width - fixed - static_cast<float>(pinned) * 40.0f;
    const float share = std::floor(room / static_cast<float>(n - pinned));
    return std::clamp(std::max(share, 24.0f), 24.0f, std::max(o.max_tab, 24.0f));
}

/// What a tab says when not even a shortened word fits: its first letters
/// (no ellipsis: "ha", not "h…"), or its number when not even two cells do.
[[nodiscard]] inline std::string tab_initials(const TermTabInfo& tb, std::size_t i, int cells) {
    const std::string& w = tb.title.empty() ? tb.process : tb.title;
    if (cells < 2 || w.empty()) return std::to_string(i + 1);
    return cut_cells(w, 2, false);
}

/// `s` as it fits in `room` px, cut at its END between graphemes, with "…"
/// when `mark` ("notes" -> "no…", unmarked "not"); "" when fewer than two
/// graphemes would be left.
template <class C>
[[nodiscard]] std::string fit_end(const C& c, std::string_view s, float room, float size, bool mark = true) {
    if (text_advance(c, s, size) <= room) return std::string{s};
    std::vector<std::size_t> at;   // where each grapheme starts
    for (std::size_t k = 0; k < s.size(); k = typo::seg::next_grapheme(s, k)) at.push_back(k);
    const auto prefix = [&](std::size_t k) { return std::string{s.substr(0, k < at.size() ? at[k] : s.size())} + (mark ? "\u2026" : ""); };
    std::size_t lo = 0, hi = at.size();
    while (lo < hi) {   // the most graphemes that fit before the ellipsis
        const std::size_t mid = (lo + hi + 1) / 2;
        if (text_advance(c, prefix(mid), size) <= room) lo = mid;
        else hi = mid - 1;
    }
    return lo < 2 ? std::string{} : prefix(lo);
}

/// A slant tab, painted from its canvas: the trapezoid's foot (the edge
/// on the terminal) reaches `over` px past the canvas on each side, so two
/// neighbours' slopes cross half way up -- the classic stacked-card look,
/// each later tab over the one before it. `Style` carries it: fill colour;
/// stroke colour for the slopes (and the far edge); corners.tl the run of
/// each slope, px; corners.tr the flags (1 the strip is under the terminal:
/// the foot on top; 2 / 8 the left / right side tucks behind the active tab;
/// 4 stroke the far edge too); corners.bl how far the foot stops short of
/// the terminal's edge (a resting tab leaves the strip's hairline showing);
/// corners.br `over`.
///
/// The active tab stands in front of both neighbours, but it is drawn behind
/// the tabs (a sliding marker; the tabs hold its words). So a neighbour
/// TUCKS its side behind it: below the crossing the side follows the active
/// tab's slope instead of its own, and nothing of it reaches into the
/// active tab -- which can then be a hole in a translucent strip.
inline void trapezoid_paint(DrawList& dl, const Rect& r, const void* user) {
    const Style& s = *static_cast<const Style*>(user);
    const int flags = static_cast<int>(s.corners.tr + 0.5f);
    const bool flip = (flags & 1) != 0, tuck_l = (flags & 2) != 0, far_edge = (flags & 4) != 0, tuck_r = (flags & 8) != 0;
    // the rect is in device pixels; the style's lengths are logical
    const auto* cx = static_cast<const render::CanvasContext*>(dl.canvas_context());
    const float dpi = cx != nullptr && cx->dpi > 0.0f ? cx->dpi : 1.0f;
    const float over = s.corners.br * dpi;
    const float l = r.left() - over, rr = r.right() + over;
    const float run = std::min(s.corners.tl * dpi, (rr - l) * 0.45f);
    const float yf = flip ? r.top() + s.corners.bl * dpi : r.bottom() - s.corners.bl * dpi;   // the foot
    const float yt = flip ? r.bottom() : r.top();                                 // the far edge
    const float ym = (flip ? r.top() : r.bottom()) * 0.5f + yt * 0.5f;              // where neighbours' slopes cross
    const Vec2 fl{l, yf}, tl{l + run, yt}, tr{rr - run, yt}, fr{rr, yf};
    // a tucked side: down its own slope to the crossing, then down the active tab's
    const Vec2 cl{l + run * 0.5f, ym}, cr{rr - run * 0.5f, ym};
    if (s.fill.color.a > 0.0f) {
        const Vec2 lf = tuck_l ? Vec2{tl.x, yf} : fl, rf = tuck_r ? Vec2{tr.x, yf} : fr;
        dl.quad(lf, tl, tr, rf, s.fill.color);
        // the tucked wedge: a triangle (its fourth corner on its upright side)
        if (tuck_l) dl.quad(tl, cl, Vec2{tl.x, yf}, Vec2{tl.x, ym}, s.fill.color);
        if (tuck_r) dl.quad(tr, Vec2{tr.x, ym}, Vec2{tr.x, yf}, cr, s.fill.color);
    }
    if (s.stroke.color.a > 0.0f) {
        // a hairline (a logical pixel, whole device pixels) just inside each
        // slope, stopping half of it short of the foot
        const float th = std::max(1.0f, std::round(dpi)), hf = th * 0.5f;
        const float in = flip ? -hf : hf;
        dl.line(tuck_l ? Vec2{cl.x + hf, ym} : Vec2{fl.x + hf, yf - in}, Vec2{tl.x + hf, yt + in}, th, s.stroke.color);
        dl.line(tuck_r ? Vec2{cr.x - hf, ym} : Vec2{fr.x - hf, yf - in}, Vec2{tr.x - hf, yt + in}, th, s.stroke.color);
        if (far_edge) dl.line(Vec2{tl.x + hf, yt + in}, Vec2{tr.x - hf, yt + in}, th, s.stroke.color);
    }
}
struct Slant { float run = 0.0f, over = 0.0f, foot_gap = 0.0f; bool flip = false, far_edge = false, tuck_l = false, tuck_r = false; };
[[nodiscard]] inline Node trapezoid(Color<Srgb> fill_col, Color<Srgb> edge, const Slant& k) {
    Style s;
    s.layout.width = pct(100);
    s.layout.height = pct(100);
    s.fill.color = fill_col;
    s.stroke.color = edge;
    s.corners.tl = k.run;
    s.corners.tr = static_cast<float>((k.flip ? 1 : 0) | (k.tuck_l ? 2 : 0) | (k.far_edge ? 4 : 0) | (k.tuck_r ? 8 : 0));
    s.corners.bl = k.foot_gap;
    s.corners.br = k.over;
    return Node::make_canvas(&trapezoid_paint, nullptr, s);
}

/// A translucent strip's paper with the active tab cut out of it. A tab
/// that opens into the terminal must BE the terminal's paper; laid over the
/// strip's glass, paper is denser than the terminal's (darker on a dark
/// scheme) -- so the strip leaves a hole there instead, and the window's own
/// glass shows through, exactly as under the terminal. Painted in device
/// rows (each band of rows with the same span is one rect): rows meet on
/// pixel boundaries, so no seam doubles the glass.
struct StripHole {
    Color<Srgb> paper, hairline;
    int   kind = 0;          ///< 1 flat (a rect), 2 slant (a trapezoid), 3 browser (rounded far corners, flared feet)
    float x = 0.0f, w = 0.0f;   ///< the tab, from the strip's left
    float depth = 0.0f;      ///< how far the tab reaches from the terminal's edge
    float run = 0.0f;        ///< slant: each slope's run (the foot reaches half of it past the tab)
    float rad = 0.0f, foot = 0.0f;   ///< browser: its far corners' radius; its feet's flare
    bool  bottom = false;    ///< the strip is under the terminal: the tab hangs from the strip's top
};
inline void strip_hole_paint(DrawList& dl, const Rect& r, const void* user) {
    const StripHole& h0 = *static_cast<const StripHole*>(user);
    // the rect is in device pixels (rows are whole ones); the hole is logical
    const auto* cx = static_cast<const render::CanvasContext*>(dl.canvas_context());
    const float dpi = cx != nullptr && cx->dpi > 0.0f ? cx->dpi : 1.0f;
    const float H = r.height();
    // the hole's span at depth d from the terminal's edge (none past the
    // tab), logical px; then as device px from the rect's left
    const auto span = [&](float d, float& x0, float& x1) {
        if (d >= h0.depth) return false;
        x0 = h0.x; x1 = h0.x + h0.w;
        if (h0.kind == 2) {
            const float k = h0.run * (0.5f - d / std::max(h0.depth, 1.0f));
            x0 -= k; x1 += k;
        } else if (h0.kind == 3) {
            if (const float c = d - (h0.depth - h0.rad); c > 0.0f && h0.rad > 0.0f) {   // the rounded far corners
                const float in = h0.rad - std::sqrt(std::max(h0.rad * h0.rad - c * c, 0.0f));
                x0 += in; x1 -= in;
            }
            if (d < h0.foot) {   // the feet flare into the terminal: a concave quarter circle each side
                const float e = h0.foot - d;
                const float out = h0.foot - std::sqrt(std::max(h0.foot * h0.foot - e * e, 0.0f));
                x0 -= h0.foot - out; x1 += h0.foot - out;
            }
        }
        x0 *= dpi; x1 *= dpi;
        return x1 > x0;
    };
    const auto band = [&](float y0, float y1, bool cut, float x0, float x1, Color<Srgb> col) {
        if (y1 <= y0) return;
        if (!cut) { dl.fill_rect(Rect{Vec2{r.left(), y0}, Vec2{r.width(), y1 - y0}}, col); return; }
        if (x0 > 0.0f) dl.fill_rect(Rect{Vec2{r.left(), y0}, Vec2{x0, y1 - y0}}, col);
        if (x1 < r.width()) dl.fill_rect(Rect{Vec2{r.left() + x1, y0}, Vec2{r.width() - x1, y1 - y0}}, col);
    };
    const int d0 = static_cast<int>(std::floor(r.top())), d1 = static_cast<int>(std::ceil(r.bottom()));
    int from = d0;
    bool cut0 = false;
    float a0 = 0.0f, b0 = 0.0f;
    for (int row = d0; row <= d1; ++row) {
        bool cut = false;
        float a = 0.0f, b = 0.0f;
        if (row < d1) {
            const float yc = static_cast<float>(row) + 0.5f - r.top();
            cut = span((h0.bottom ? yc : H - yc) / dpi, a, b);
        }
        const bool same = row < d1 && cut == cut0 && (!cut || (std::fabs(a - a0) < 0.01f && std::fabs(b - b0) < 0.01f));
        if (row > d0 && !same) {
            band(std::max(static_cast<float>(from), r.top()), std::min(static_cast<float>(row), r.bottom()), cut0, a0, b0, h0.paper);
            from = row;
        }
        if (row == d0 || !same) { cut0 = cut; a0 = a; b0 = b; }
    }
    // the strip's hairline on the terminal's edge (a logical pixel, whole
    // device ones), broken where the tab opens
    float a = 0.0f, b = 0.0f;
    const bool cut = span(0.5f, a, b);
    const float th = std::max(1.0f, std::round(dpi));
    const float hy = h0.bottom ? r.top() : r.bottom() - th;
    band(hy, hy + th, cut, a, b, h0.hairline);
}
[[nodiscard]] inline Node strip_hole(const StripHole& h0) {
    Style s;
    s.layout.width = pct(100);
    s.layout.height = pct(100);
    return Node::make_canvas(&strip_hole_paint, std::make_shared<const StripHole>(h0), s);
}

/// The concave flare at a browser tab's foot: a `r` x `r` corner of `paper`
/// with a quarter circle of `strip` cut out of it. `left`: the tab's left
/// foot; `top`: the strip is under the terminal (the feet point up).
[[nodiscard]] inline Node tab_foot(Color<Srgb> paper, Color<Srgb> strip, float r, bool left, bool top) {
    const Radius cut = top ? (left ? radius(0.0f, 0.0f, r, 0.0f) : radius(0.0f, 0.0f, 0.0f, r))
                           : (left ? radius(0.0f, r, 0.0f, 0.0f) : radius(r, 0.0f, 0.0f, 0.0f));
    return z(node((box() | size(r, r) | bg(paper)).build()), node((box() | size(r, r) | bg(strip) | cut | absolute(0, 0)).build())).build();
}

}  // namespace detail

/// The process icon with its status ring. `d` is the outer diameter.
[[nodiscard]] inline Node tab_icon(const Theme& t, const TermTabInfo& tb, double time, bool active, float d = 24.0f) {
    const Color<Srgb> hue = tb.host_danger ? t.danger : tab_hue(tb);
    const Color<Srgb> chip = mix(t.surface, hue, active ? 0.34f : 0.20f);
    const float inner = d - 5.0f;
    const char* g = process_glyph(tb.process, !tb.host.empty());
    const bool two = std::string_view{g}.size() == 2 && static_cast<unsigned char>(g[0]) < 0x80;
    Node core = (h(text_owned(g) | glyph_size(two ? inner * 0.42f : inner * 0.56f) | bold | fg(mix(hue, colors::white, active ? 0.35f : 0.12f)))
                 | size(inner, inner) | center | radius(inner * 0.5f) | bg(chip) | absolute(2.5f, 2.5f)).build();
    Node ring;
    const Color<Srgb> track = mix(t.surface, hue, 0.16f);
    if (tb.running && tb.progress >= 0)
        ring = detail::arc_ring(tb.progress_error ? t.danger : hue, track, 0.0f, static_cast<float>(tb.progress) / 100.0f, d);
    else if (tb.running)
        // a busy ring turns by itself (ambient: 30 Hz, scheduled from the frame clock)
        ring = detail::arc_ring(hue, t.surface.fade(0.0f), static_cast<float>(ambient_time(time) * 0.85), 0.30f, d);
    else
        ring = (box() | size(d, d)).build();
    return (z(node(std::move(ring)), node(std::move(core))) | size(d, d)).build();
}

/// Output rate over recent samples, as bars.
[[nodiscard]] inline Node activity_sparkline(const std::vector<float>& a, Color<Srgb> col, float h_px = 12.0f, int bars = 14) {
    std::vector<Node> v;
    const int n = static_cast<int>(a.size());
    for (int i = std::max(0, n - bars); i < n; ++i) {
        const float x = std::clamp(a[static_cast<std::size_t>(i)], 0.0f, 1.0f);
        const float age = static_cast<float>(n - 1 - i) / static_cast<float>(bars);   // older bars fade
        v.push_back((box() | size(2.0f, std::max(1.5f, x * h_px)) | bg(col.fade(1.0f - 0.6f * age)) | radius(1)).build());
    }
    return (h_list(std::move(v), 1.0f) | align(Align::end) | height(h_px)).build();
}

[[nodiscard]] inline bool recently_active(const std::vector<float>& a) {
    const std::size_t n = a.size();
    for (std::size_t i = n > 6 ? n - 6 : 0; i < n; ++i) if (a[i] > 0.04f) return true;
    return false;
}

/// A tab's trailing slot: `status` (a glyph, a meter, or nothing) at least
/// `slot` wide, and -- when `show_close` -- the × stacked over it at the
/// same size. The × is in the tree only while shown (a click on a tab's
/// empty slot selects the tab), but the slot's SIZE is the same either way:
/// hovering never reflows the strip, so nothing shifts under the pointer.
template <ControlContext C>
[[nodiscard]] inline Node tab_close_slot(const C& c, std::string_view id, std::size_t i, Node status, bool can_close,
                                         bool show_close, float rad, float fs, Color<Srgb> wash = colors::transparent, float slot = 18.0f,
                                         Color<Srgb> ink = colors::transparent) {
    const Theme& t = c.theme;
    const auto cid = part_id(id, tab_part_close + i);
    Node base = (h(node(std::move(status)) | opacity(show_close ? 0.0f : 1.0f))
                 | min_size(can_close ? slot : 0.0f, slot) | align(Align::center) | justify(Justify::center)).build();
    if (!show_close) return base;
    const bool xh = c.hovered(cid);
    // under the pointer the × warms to the scheme's red on a wash of it: it
    // closes something, and says so in the theme's own colours
    const Color<Srgb> under = wash.a > 0.0f ? wash : t.surface;
    const Color<Srgb> hover_bg = mix(under, t.danger, 0.20f);
    const Color<Srgb> x_ink = xh ? (ink.a > 0.0f ? ink : legible(mix(t.danger, t.text_primary, 0.15f), hover_bg, 4.5f))
                                 : ink.a > 0.0f ? ink : t.text_secondary;
    Node x = (h(text<"\u00D7"> | font(fs) | monospace | fg(x_ink))
              | width(pct(100)) | height(pct(100)) | center | radius(rad)
              | bg(xh ? hover_bg : t.surface.fade(0.0f))
              | pointer_cursor | label("close tab") | id_of(id, tab_part_close + i)).build();
    return z(std::move(base), std::move(x)).build();
}

// ── the strip ───────────────────────────────────────────────────────────

template <ControlContext C>
[[nodiscard]] inline Node tab_line(const C& c, std::string_view id, const std::vector<TermTabInfo>& tabs, int active,
                                   const TabStripOptions& o);

template <ControlContext C>
[[nodiscard]] inline Node tab_strip(const C& c, std::string_view id, const std::vector<TermTabInfo>& tabs, int active,
                                    const TabStripMotion* motion, const TabStripOptions& o = {}) {
    if (tab_style_mono(o.style)) return tab_line(c, id, tabs, active, o);
    const double time = frame_time(c);   // the frame clock: the ring and spinner book their own frames
    const Theme& t = c.theme;
    using S = TabStripStyle;
    const bool lifted = o.style == S::pill, browser = o.style == S::browser, segment = o.style == S::segment,
               minimal = o.style == S::minimal, flat = o.style == S::flat, underline_s = o.style == S::underline,
               slant = o.style == S::slant, capsule = o.style == S::capsule, neon = o.style == S::neon;
    // the strip may be scaled (its tiers follow); a strip shorter than its words shrinks them to fit
    const float fs = std::min(t.type_at(t.font_size * o.font_scale, Tier::body), std::floor((o.height - 2.0f) / 1.3f));
    // The tab's own height: a card floats inside the strip with air around
    // it, the browser's and the slant's stand on its edge, the segment's
    // thumb sits in a track; the rest are the strip. Never shorter than its
    // words need (a 22 px strip still reads), never taller than the strip.
    const float H = o.height;
    float tab_h = lifted || capsule ? H - std::clamp(H * 0.24f, 4.0f, 10.0f)
                : segment           ? H - std::clamp(H * 0.30f, 6.0f, 14.0f)
                : browser || slant  ? H - std::clamp(H * 0.18f, 3.0f, 7.0f)
                                    : H - 1.0f;
    tab_h = std::round(std::clamp(tab_h, std::min(H - 2.0f, fs * 1.45f), H));
    const float track_pad = segment ? std::clamp(std::floor((H - tab_h) * 0.5f) - 1.0f, 2.0f, 3.0f) : 0.0f;
    const float rad = capsule ? tab_h * 0.5f : std::min(o.radius >= 0.0f ? o.radius : t.rounded(10), tab_h * 0.5f);
    // a slant tab's slope: its run each side (~25 degrees off upright); the
    // foot reaches half of it past the tab, so neighbours cross half way up
    const float sw = slant ? std::round(tab_h * 0.48f) : 0.0f;
    // a production host is red whatever the palette says: its icon and pill
    // carry it even when the strip is one line and has no room for the address
    const auto hue_of = [&](const TermTabInfo& tb) { return tb.host_danger ? t.danger : o.hue ? tab_hue(tb) : t.accent; };
    const std::string track_id = std::string{id} + ".track";
    if (motion != nullptr && active >= 0 && active < static_cast<int>(tabs.size())) {
        const std::uint64_t frame = segment ? node_id(track_id) : node_id(id);
        if constexpr (requires { c.track(motion->pill, std::uint64_t{}); }) {
            c.track(motion->pill, part_id(id, static_cast<std::size_t>(active)));
            c.track(motion->strip, frame);
        } else if constexpr (requires { c.c.track(motion->pill, std::uint64_t{}); }) {
            c.c.track(motion->pill, part_id(id, static_cast<std::size_t>(active)));
            c.c.track(motion->strip, frame);
        }
    }
    const bool slide = motion != nullptr && motion->pill.ready() && motion->strip.ready();
    const Color<Srgb> active_hue = active >= 0 && active < static_cast<int>(tabs.size()) ? hue_of(tabs[static_cast<std::size_t>(active)]) : t.accent;
    const Color<Srgb> pill_base = mix(t.surface_raised, active_hue, 0.07f);
    const Color<Srgb> pill_edge = mix(t.border_strong, active_hue, 0.18f);
    const Color<Srgb> track_col = mix(t.surface, t.text_primary, 0.10f);
    const Color<Srgb> thumb_col = mix(mix(t.surface_raised, t.text_primary, 0.13f), active_hue, 0.08f);
    const Color<Srgb> paper = t.background.fade(o.paper_alpha);   // the terminal's: a browser tab opens into it
    // a browser's or a slant's strip is a shade off the terminal, so the active
    // tab -- the terminal's own paper -- reads as opening into it
    const Color<Srgb> strip_col = (browser || slant ? mix(t.surface, t.text_primary, 0.055f) : t.surface).fade(o.paper_alpha);
    const Color<Srgb> clear = t.surface.fade(0.0f);
    // a tab tinted in its own colour (capsule), readable on the strip
    const auto chip_of = [&](Color<Srgb> hue, bool on) { return mix(t.surface, hue, on ? 0.30f : 0.13f); };

    // ── how wide a tab will be, and so what it says ─────────────────────
    // capsules stand apart; slant tabs meet at their feet; the rest are 4 px apart
    const float kGap = capsule ? 6.0f : slant ? 0.0f : 4.0f;
    const bool seps = !(minimal || capsule || neon || slant || segment);   // hairlines between resting tabs
    std::size_t pinned = 0;
    for (const auto& tb : tabs) pinned += tb.pinned ? 1u : 0u;
    const float n = static_cast<float>(tabs.size());
    const float bh = std::min(tab_h, 26.0f);
    const float plus_w = o.new_button ? bh + (o.new_menu ? 16.0f + t.spaced(1) : 0.0f) + 4.0f + sw * 0.5f + kGap : 0.0f;
    const float ctl_w = o.window_controls ? 3.0f * std::round(o.height * 1.55f) + kGap : 0.0f;
    const float edges = t.spaced(6) + (o.window_controls ? 0.0f : t.spaced(6));
    const float sep_w = seps ? std::max(n - 1.0f, 0.0f) * (1.0f + kGap) : 0.0f;
    const float fixed = edges + o.inset_left + kGap * (n + 2.0f) + sep_w + plus_w + ctl_w + 2.0f * track_pad;
    const float tw = detail::tab_share(o, tabs.size(), pinned, fixed);
    const float min_tab = std::min(o.min_tab, tw);   // the floor gives way before a tab is pushed off
    // the tiers, narrowest first: a word alone (compact, below); words and
    // status; the icon; two lines
    const bool show_icon = o.icon && tw >= 104.0f && tab_h >= 24.0f && !neon;
    // Two lines only when they actually fit (title + subtitle at their line
    // heights, plus breathing room); otherwise a single, centred title line
    // rather than text crammed against the tab's edges.
    const bool two_lines = o.subtitle && tw >= 120.0f && tab_h >= fs * (0.98f + 0.78f) * 1.3f + t.spaced(1) + 8.0f;
    const float icon_d = std::clamp(tab_h - 10.0f, 16.0f, two_lines ? 26.0f : 20.0f);
    const bool centred = minimal || neon;   // words in the middle of the tab
    const float pad_l = (capsule ? std::max(t.spaced(8.0f), tab_h * 0.42f) : t.spaced(show_icon ? 6.0f : centred ? 7.0f : 10.0f)) + sw * 0.55f;
    const float pad_r = (capsule ? std::max(t.spaced(5.0f), tab_h * 0.25f) : t.spaced(7.0f)) + sw * 0.55f;
    const float row_gap = t.spaced(two_lines ? 9.0f : 7.0f);
    constexpr float slot = 18.0f;
    // what the words have: the tab less its padding, icon and trailing slot
    // (centred words balance the slot with as much on the left)
    const float words_room = tw - pad_l - pad_r - slot - row_gap - (show_icon ? icon_d + row_gap : 0.0f) -
                             (centred && !show_icon ? slot + row_gap : 0.0f);
    // too little for a short word beside a dot, the status and ×: the
    // compact tab instead, its whole width for the word ("hand" beats "h…"
    // squeezed by a meter)
    const bool compact = words_room < 5.0f * fs;
    const Radius tab_r = browser ? (o.bottom ? radius(0.0f, 0.0f, rad, rad) : radius(rad, rad, 0.0f, 0.0f))
                                 : radius(lifted || segment || capsule ? rad : 0.0f);
    // where the words' baseline band sits, for a bar drawn just under them
    const float under_text = std::round(H * 0.5f + fs * 0.66f + 1.0f);

    // ── the marker, behind the tabs ─────────────────────────────────────
    std::vector<Node> layers;
    // the strip's bottom hairline first: the flat and browser markers cover
    // it (the active tab opens into the terminal), the underline sits on it
    layers.push_back((box() | size(1e4f, 1) | bg(var::border) | absolute(0, o.bottom ? 0.0f : H - 1.0f)).build());
    Node thumb;   // segment: the marker lives in the track, under its tabs
    bool has_thumb = false;
    Node slant_front;   // slant: the active plate's slopes again, over its neighbours' feet
    bool has_front = false;
    // a translucent window's flat, browser or slant strip: the active tab is
    // a hole in the strip's glass (see StripHole), not paper laid over it
    const bool glass = o.paper_alpha < 0.999f && (flat || browser || slant);
    bool holed = false;
    const auto hole = [&](detail::StripHole h0) {
        h0.paper = strip_col;
        h0.hairline = t.border;
        h0.bottom = o.bottom;
        layers[0] = (node(detail::strip_hole(h0)) | size(1e4f, H) | absolute(0.0f, 0.0f)).build();   // in place of the hairline
        holed = true;
    };
    if (slide && active >= 0) {
        // The marker in its frame's coordinates. Both rects are measured from
        // layout, so use the frame's MEASURED origin (its target), never its
        // spring: a strip that moved (sliding in, a resize) must not drag the
        // marker off.
        Rect r = motion->pill.rect();
        const Vec2 tpos = motion->pill.position.target(), tsize = motion->pill.extent.target();
        if (o.motion == TabMotion::instant) r = Rect{tpos, tsize};
        float left = r.left(), right = r.right();
        if (o.motion == TabMotion::stretch) {   // elastic: the edge facing the destination leads
            const float k = std::clamp(o.stretch, 0.0f, 0.95f);
            if (tpos.x > left + 0.5f) right += (tpos.x + tsize.x - right) * k;
            else if (tpos.x < left - 0.5f) left += (tpos.x - left) * k;
        }
        r = Rect{Vec2{left, r.top()}, Vec2{right - left, r.height()}};
        const Vec2 o2 = motion->strip.position.target();
        const std::string marker_id = std::string{id} + ".marker";
        const float x = r.left() - o2.x, y = r.top() - o2.y;
        switch (o.style) {
            case S::pill:
                // the card alone: its tinted edge and lift say "active"; a
                // tick under it collided with the subtitle and read as noise
                layers.push_back((box() | size(r.width(), r.height()) | bg(pill_base) | border(t.stroke(1), pill_edge)
                                  | radius(rad) | shadow(4.0f, colors::black.fade(0.18f), {0.0f, 1.0f}) | absolute(x, y) | id_of(marker_id)).build());
                break;
            case S::underline: {   // on the edge that meets the terminal, a little in from the tab's sides
                const float inset = std::min(10.0f, std::round(r.width() * 0.12f)), mh = 2.0f;
                layers.push_back((box() | size(std::max(r.width() - 2.0f * inset, 4.0f), mh) | bg(active_hue) | radius(1.0f)
                                  | absolute(x + inset, o.bottom ? 0.0f : H - mh) | id_of(marker_id)).build());
                break;
            }
            case S::flat:
                // the active tab is the terminal's own paper, full height: it opens into it
                if (glass) hole({.kind = 1, .x = x, .w = r.width(), .depth = H + 1.0f});
                layers.push_back((box() | size(r.width(), H) | bg(glass ? clear : paper) | absolute(x, 0.0f) | id_of(marker_id)).build());
                layers.push_back((box() | size(r.width(), 2.0f) | bg(active_hue)
                                  | absolute(x, o.bottom ? H - 2.0f : 0.0f)).build());
                break;
            case S::browser: {
                // a card in the terminal's paper standing on the strip's edge,
                // rounded on its far corners, flaring into the terminal at its
                // feet (two concave corners): one sheet with what is below
                const float run = 2.0f;
                const float top = o.bottom ? -run : y;
                const float tall = o.bottom ? y + r.height() + run : H - y + run;
                const float fr = std::min(rad, 7.0f);
                const Radius far_r = o.bottom ? radius(0.0f, 0.0f, rad, rad) : radius(rad, rad, 0.0f, 0.0f);
                if (glass) hole({.kind = 3, .x = x, .w = r.width(), .depth = tall - run, .rad = rad, .foot = fr >= 2.0f ? fr : 0.0f});
                layers.push_back((box() | size(r.width(), tall) | bg(glass ? clear : paper) | far_r | border(t.stroke(1), mix(t.border, active_hue, 0.2f))
                                  | inner_shadow(0.0f, active_hue.fade(0.85f), {0.0f, o.bottom ? -2.0f : 2.0f})   // its colour along the far edge
                                  | when(!glass, shadow(5.0f, colors::black.fade(0.22f), {0.0f, 0.0f})) | absolute(x, top) | id_of(marker_id)).build());
                if (fr >= 2.0f && !glass) {
                    const float fy = o.bottom ? 0.0f : H - fr;
                    layers.push_back((node(detail::tab_foot(paper, strip_col, fr, true, o.bottom)) | absolute(x - fr, fy)).build());
                    layers.push_back((node(detail::tab_foot(paper, strip_col, fr, false, o.bottom)) | absolute(x + r.width(), fy)).build());
                }
                break;
            }
            case S::slant: {
                // a trapezoid of the terminal's paper, its wide foot on the
                // edge it opens into; its outline, in a touch of its colour, is
                // drawn over the tabs (the neighbours' slopes tuck under it)
                const float top = o.bottom ? 0.0f : y;
                const float tall = o.bottom ? y + r.height() : H - y;
                const detail::Slant k{.run = sw, .over = sw * 0.5f, .foot_gap = 0.0f, .flip = o.bottom};
                if (glass) hole({.kind = 2, .x = x, .w = r.width(), .depth = tall, .run = sw});
                layers.push_back((h(node(detail::trapezoid(glass ? clear : paper, clear, k)))
                                  | size(r.width(), tall) | absolute(x, top) | id_of(marker_id)).build());
                detail::Slant f = k;
                f.far_edge = true;
                slant_front = (h(node(detail::trapezoid(clear, mix(t.border_strong, active_hue, 0.45f), f)))
                               | size(r.width(), tall) | absolute(x, top)).build();
                has_front = true;
                break;
            }
            case S::segment:
                // the thumb is the track's child: placed in its content box, inside the track's padding
                thumb = (box() | size(r.width(), r.height()) | bg(thumb_col) | border(t.stroke(1), mix(t.border, active_hue, 0.15f))
                         | radius(rad) | shadow(3.0f, colors::black.fade(0.22f), {0.0f, 1.0f})
                         | absolute(x - track_pad, y - track_pad) | id_of(marker_id)).build();
                has_thumb = true;
                break;
            case S::minimal: {
                // a short bar just under the centred words (a strip too short
                // for that: on its edge, thinner); stretched on the way
                const float base = std::min(18.0f, tsize.x * 0.4f);
                const float w = base + std::max(0.0f, r.width() - tsize.x);
                const bool room = under_text <= H - 3.5f;
                const float bh2 = room ? 2.5f : 2.0f;
                layers.push_back((box() | size(w, bh2) | bg(active_hue) | radius(bh2 * 0.5f)
                                  | absolute(std::round(x + (r.width() - w) * 0.5f), room ? under_text : H - bh2)
                                  | id_of(marker_id)).build());
                break;
            }
            case S::capsule:
                // the chip, filled in its colour and ringed
                layers.push_back((box() | size(r.width(), r.height()) | bg(chip_of(active_hue, true))
                                  | border(1.5f, mix(active_hue, t.text_primary, 0.15f)) | radius(r.height() * 0.5f)
                                  | absolute(x, y) | id_of(marker_id)).build());
                break;
            case S::neon: {
                // a soft pool of its colour rising from the terminal's edge (no
                // box: it fades out sideways too), and a bar there that glows
                const float inset = std::min(12.0f, std::round(r.width() * 0.16f));
                layers.push_back((box() | size(r.width(), H)
                                  | radial_gradient(active_hue.fade(0.26f), active_hue.fade(0.0f), Vec2{0.5f, o.bottom ? 0.0f : 1.0f}, 0.62f)
                                  | absolute(x, 0.0f)).build());
                // a short strip keeps its glow to the edge, clear of the words
                const float glow = std::clamp((H - fs) * 0.9f, 3.0f, 9.0f);
                layers.push_back((box() | size(std::max(r.width() - 2.0f * inset, 4.0f), 2.0f) | bg(mix(active_hue, t.text_primary, 0.2f)) | radius(1.0f)
                                  | shadow(glow, active_hue.fade(0.9f), {0.0f, 0.0f}, 1.0f)
                                  | absolute(x + inset, o.bottom ? (H >= 20.0f ? 1.0f : 0.0f) : H - (H >= 20.0f ? 3.0f : 2.0f)) | id_of(marker_id)).build());
                break;
            }
            case S::line: case S::powerline: case S::tmux: break;   // drawn by tab_line, never here
        }
    }

    // ── the tabs ────────────────────────────────────────────────────────
    const auto sized = [&](auto el) -> Node {   // every tab the same share of the strip (segment: of its track)
        return (std::move(el) | width(0) | grow() | shrink() | min_size(min_tab, tab_h) | max_size(o.max_tab, tab_h) | height(tab_h)).build();
    };
    // The tab around its content: a slant tab's trapezoid plate behind it
    // (the content then carries the padding), the hover words and the rest.
    const auto finish = [&](Node inner, std::size_t i, const TermTabInfo& tb, bool on, bool hov, bool tip) -> Node {
        Node body = std::move(inner);
        if (slant) {
            // a resting card a tint over the strip (glass stays glass; where two
            // feet cross the tint doubles, a stacked card's edge), its slopes
            // ruled; it stops short of the strip's hairline, which only the
            // active tab crosses, and tucks under the active tab beside it
            const Color<Srgb> plate = on ? (slide ? clear : paper) : t.text_primary.fade(hov ? 0.085f : 0.045f);
            const Color<Srgb> rule = on ? (slide ? clear : mix(t.border_strong, hue_of(tb), 0.45f)) : mix(t.border, t.text_primary, hov ? 0.10f : 0.0f);
            const detail::Slant k{.run = sw, .over = sw * 0.5f, .foot_gap = on ? 0.0f : 1.0f, .flip = o.bottom, .far_edge = on,
                                  .tuck_l = !on && static_cast<int>(i) == active + 1, .tuck_r = !on && static_cast<int>(i) + 1 == active};
            std::vector<Node> kids;
            kids.push_back((h(node(detail::trapezoid(plate, rule, k))) | width(pct(100)) | height(pct(100)) | absolute(0, 0)).build());
            kids.push_back((node(std::move(body)) | grow() | height(pct(100)) | min_size(0, 0)).build());
            body = h_list(std::move(kids)).build();
        }
        return sized(node(std::move(body)) | when(tip, tooltip(tab_words(tb))) | pointer_cursor | role(a11y::Role::tab)
                     | selected(on) | label(tb.title) | id_of(id, i));
    };
    std::vector<Node> row_tabs;
    const auto tab_hov = [&](std::size_t k) {
        return c.hovered(part_id(id, k)) || c.hovered(part_id(id, tab_part_close + k));
    };
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        const TermTabInfo& tb = tabs[i];
        const bool on = static_cast<int>(i) == active;
        const bool hov = tab_hov(i);
        // a hairline between two resting tabs gives each its own edge; it
        // steps aside next to the active or hovered one, which has a surface
        if (i > 0 && seps) {
            const bool quiet = on || hov || static_cast<int>(i - 1) == active || tab_hov(i - 1);
            row_tabs.push_back((box() | size(1, std::round(tab_h * 0.42f))
                                | bg(quiet ? t.border.fade(0.0f) : t.border)).build());
        }
        const Color<Srgb> hue = hue_of(tb);
        // the active tab before the sliding marker has a rect (the first frame), and a hovered one
        const Color<Srgb> on_bg = lifted || flat ? pill_base : browser ? paper : segment ? thumb_col : capsule ? chip_of(hue, true) : clear;
        const Color<Srgb> rest_bg = capsule ? chip_of(hue, false) : clear;
        const Color<Srgb> hover_bg = minimal || neon || underline_s || slant ? clear   // words-only styles brighten their words instead
                                   : segment ? mix(track_col, t.text_primary, 0.035f)
                                   : capsule ? mix(chip_of(hue, false), t.text_primary, 0.07f)
                                             : mix(t.surface, t.text_primary, browser ? 0.05f : 0.045f);
        const Color<Srgb> tab_bg = on ? (slide ? clear : on_bg) : hov ? hover_bg : rest_bg;
        const Color<Srgb> title_col = on ? (neon ? t.readable(mix(hue, t.text_primary, 0.25f)) : t.text_primary)
                                    : capsule ? t.readable(mix(hue, t.text_primary, hov ? 0.7f : 0.5f))
                                    : tb.unread || hov ? mix(t.text_secondary, t.text_primary, 0.6f)
                                    : centred ? mix(t.text_secondary, t.text_disabled, 0.35f) : t.text_secondary;
        const std::string& name = tb.title.empty() ? tb.process : tb.title;

        if (tb.pinned) {
            row_tabs.push_back((h(node(tab_icon(t, tb, time, on, icon_d)),
                                  node(tb.unread && !on ? (box() | size(5, 5) | bg(hue) | radius(t.rounded(2.5f)) | absolute(27, 6)).build() : Node{}))
                                | size(40, tab_h) | center | tab_r | bg(tab_bg)
                                | pointer_cursor | role(a11y::Role::tab) | selected(on) | label(tb.title)
                                | id_of(id, i)).build());
            continue;
        }

        // the status a tab would show, as one colour: what a compact tab's dot says
        const bool failed = !tb.running && tb.last_exit > 0 && tb.finished_ago < 30.0;
        const float pulse = tb.running ? 0.55f + 0.45f * static_cast<float>(std::sin(ambient_time(time) * 5.0)) : 1.0f;

        if (compact) {
            // too narrow for words: a word cut short (or its first letters),
            // centred, and one dot for whatever it would say; the words on
            // hover. No ×: a tab this small is all target, and the middle
            // button still closes it.
            Color<Srgb> dot_col = colors::transparent;
            if (failed) dot_col = t.danger;
            else if (tb.bell && !on) dot_col = t.warning;
            else if (tb.running) dot_col = hue.fade(pulse);
            else if ((tb.unread && !on) || tb.dirty) dot_col = mix(hue, t.text_secondary, 0.3f);
            std::vector<Node> bits;
            const float label_room = tw - 8.0f;
            // a word cut short, unmarked ("not", not "no…": every compact tab is cut, and the tooltip has it whole)
            std::string said = detail::fit_end(c, name, label_room, fs, false);
            if (said.empty()) said = detail::tab_initials(tb, i, static_cast<int>(label_room / (fs * 0.62f)));
            bits.push_back((text_owned(std::move(said)) | font(fs) | (on ? semibold : weight(FontWeight::medium))
                            | fg(title_col)).build());
            // the dot in the tab's top corner, over nothing: the word keeps the width
            if (dot_col.a > 0.0f) bits.push_back((box() | size(5, 5) | bg(dot_col) | radius(2.5f) | absolute(std::max(0.0f, tw - 9.0f - 1.1f * sw), 4.0f)).build());
            row_tabs.push_back(finish((h_list(std::move(bits), 3.0f) | align(Align::center) | justify(Justify::center) | tab_r | bg(tab_bg)
                                       | pad(0, sw * 0.55f, 0, sw * 0.55f)).build(),
                                      i, tb, on, hov, true));
            continue;
        }

        // Result: a glyph that fades, never a coloured card over the whole tab.
        const float flash = !tb.running && tb.last_exit >= 0 && tb.finished_ago < 4.0
                                ? 1.0f - static_cast<float>(tb.finished_ago / 4.0) : 0.0f;
        const auto glyph = [&](std::string s, Color<Srgb> col) {
            return (text_owned(std::move(s)) | font(t.type_at(fs, Tier::small)) | monospace | semibold | fg(col)).build();
        };

        // Trailing slot: the status glyph defines its size and is ALWAYS laid
        // out; on hover the × floats over it (and the glyph hides). Hovering
        // therefore changes no size anywhere -- nothing shifts under the
        // pointer, so nothing can flicker between hovered and not.
        Node status;
        if (o.show_numbers && i < 9) {
            status = glyph(o.number_prefix + std::to_string(i + 1), t.text_disabled);
        } else if (failed) {
            status = glyph("\u2717" + std::to_string(tb.last_exit), mix(t.danger, t.text_secondary, on ? 0.0f : 0.15f));
        } else if (tb.bell && !on) {
            status = glyph("!", t.warning);
        } else if (flash > 0.0f && tb.last_exit == 0 && !on) {
            status = glyph("\u2713", t.success.fade(flash));
        } else if (o.activity && !on && recently_active(tb.activity)) {
            // background tabs only: the one you are looking at needs no meter
            status = activity_sparkline(tb.activity, mix(hue, t.text_secondary, 0.35f), 10.0f, 8);
        }
        const bool want_close = o.close == TabClose::always || (o.close == TabClose::hover && hov);
        Node trailing = tab_close_slot(c, id, i, std::move(status), o.close != TabClose::never, want_close,
                                       capsule ? slot * 0.5f : std::min(rad, 3.0f), fs,
                                       segment ? mix(track_col, t.text_primary, 0.12f) : capsule ? mix(chip_of(hue, on), t.text_primary, 0.14f) : colors::transparent);

        std::string line2 = !tb.host.empty() ? tb.host : tb.cwd;
        if (tb.running) line2 = short_duration(tb.elapsed) + (line2.empty() ? "" : " \u00B7 " + line2);
        // no icon: a running command still shows, as a pulsing dot
        const bool dot = (tb.unread && !on) || tb.dirty || ((!o.icon || !show_icon) && tb.running);
        // the detail only when the title fits with a few letters of it to
        // spare; past that it is noise, and the title keeps the room
        const float room = words_room - (dot ? 5.0f + t.spaced(5) : 0.0f);
        const std::string sep = "\u00B7 ";   // after the row's gap: "hand · nvim"
        const bool with_detail = !tb.detail.empty() &&
                                 detail::text_advance(c, name, fs) * 1.04f + t.spaced(5) + detail::text_advance(c, sep + tb.detail.substr(0, std::min<std::size_t>(tb.detail.size(), 3)), fs) <= room;
        // children only when present: an empty slot still takes a gap, which
        // indents one tab's title against its neighbours'
        std::vector<Node> title_parts;
        if (dot) title_parts.push_back((box() | size(5, 5) | bg((tb.running ? hue : mix(hue, t.text_secondary, 0.45f)).fade(pulse))
                                        | radius(2.5f)).build());
        const auto weight_of = on ? semibold : weight(FontWeight::medium);
        if (with_detail) {
            // the title whole; the detail takes the rest and is the one cut
            title_parts.push_back((text_owned(name) | font(fs) | weight_of | fg(title_col)).build());
            title_parts.push_back((text_owned(sep + tb.detail) | font(fs) | fg(on ? t.text_secondary : t.text_disabled)
                                   | ellipsis | shrink() | min_size(0, 0)).build());
        } else if (centred) {
            title_parts.push_back((text_owned(name) | font(fs) | weight_of | fg(title_col) | ellipsis | shrink() | min_size(0, 0)).build());
        } else {
            title_parts.push_back((text_owned(name) | font(fs) | weight_of | fg(title_col) | ellipsis | grow() | min_size(0, 0)).build());
        }
        Node title_row = (h_list(std::move(title_parts), t.spaced(5)) | align(Align::center)
                          | justify(centred ? Justify::center : Justify::start) | width(pct(100))).build();
        std::vector<Node> lines;
        lines.push_back(std::move(title_row));
        if (two_lines)
            lines.push_back((text_owned(line2) | font(t.type_at(fs, Tier::small))
                             | fg(!tb.host.empty() && tb.host_danger ? t.danger : tb.running ? mix(hue, t.text_secondary, 0.3f) : t.text_disabled)
                             | ellipsis | width(pct(100)) | when(centred, text_align(TextAlign::center))).build());

        std::vector<Node> row;
        if (show_icon) row.push_back(tab_icon(t, tb, time, on, icon_d));
        else if (centred) row.push_back((box() | size(slot, 1)).build());   // balances the trailing slot: centred words
        row.push_back((v_list(std::move(lines), t.spaced(1)) | justify(Justify::center) | grow() | min_size(0, 0)).build());
        row.push_back(std::move(trailing));
        const bool cut = !with_detail && !tb.detail.empty();
        row_tabs.push_back(finish((h_list(std::move(row), row_gap)
                                   | align(Align::center) | pad(0, pad_r, 0, pad_l)
                                   | tab_r | bg(tab_bg)
                                   | border(t.stroke(1), on && !slide && lifted ? pill_edge : t.border.fade(0.0f))).build(),
                                  i, tb, on, hov, cut));
    }

    std::vector<Node> items;
    items.push_back((box() | size(o.inset_left, 1)).build());
    if (segment) {
        // the track: recessed, holding the thumb (first, so it draws under the
        // tabs). It takes the strip's room before the spacer does (a far
        // larger grow), up to what its tabs at their widest need: it hugs them.
        std::vector<Node> in;
        in.reserve(row_tabs.size() + 1);
        if (has_thumb) in.push_back(std::move(thumb));
        for (auto& tn : row_tabs) in.push_back(std::move(tn));
        const float widest = static_cast<float>(tabs.size() - pinned) * o.max_tab + static_cast<float>(pinned) * 40.0f +
                             std::max(n - 1.0f, 0.0f) * (1.0f + 2.0f * kGap) + 6.0f;
        items.push_back((h_list(std::move(in), kGap) | align(Align::center) | pad(track_pad) | bg(track_col) | radius(rad + track_pad)
                         | inner_shadow(2.0f, colors::black.fade(0.22f), {0.0f, 1.0f})
                         | width(0) | grow(1000.0f) | shrink() | min_size(0, 0) | max_size(widest, o.height) | id_of(track_id)).build());
    } else {
        for (auto& tn : row_tabs) items.push_back(std::move(tn));
    }

    // New tab + profile menu, as one rounded group.
    const auto plus = part_id(id, part_inc), menu = part_id(id, part_menu);
    if (o.new_button) items.push_back((h(h(text<"+"> | glyph_size(fs * 1.1f) | monospace | fg(c.hovered(plus) ? t.text_primary : t.text_secondary))
                           | size(bh, bh) | center | radius(std::min(rad, 3.0f)) | bg(c.hovered(plus) ? mix(t.surface, t.text_primary, 0.07f) : t.surface.fade(0.0f))
                           | pointer_cursor | label("new tab") | id_of(id, part_inc),
                       when(o.new_menu, h(text<"\u2304"> | glyph_size(fs * 0.8f) | fg(c.hovered(menu) ? t.text_primary : t.text_disabled))
                           | size(16, bh) | center | radius(std::min(rad, 3.0f)) | bg(c.hovered(menu) ? mix(t.surface, t.text_primary, 0.07f) : t.surface.fade(0.0f))
                           | pointer_cursor | label("new tab menu") | id_of(id, part_menu)))
                     | gap(t.spaced(1)) | align(Align::center) | height(tab_h) | margin(0, 0, 0, 4.0f + sw * 0.5f)).build());
    items.push_back((spacer()).build());
    if (o.window_controls) items.push_back(window_controls(c, id, o.height, fs, strip_col.fade(1.0f)));

    // a browser's and a slant's tabs stand on the strip's edge; every other style centres them
    const Align along = browser || slant ? (o.bottom ? Align::start : Align::end) : Align::center;
    layers.push_back((h_list(std::move(items), kGap) | align(along) | height(o.height) | width(pct(100))
                      | pad(0, o.window_controls ? 0.0f : t.spaced(6), 0, t.spaced(6)) | clip).build());
    if (has_front) layers.push_back(std::move(slant_front));

    // the row fills the strip, so the spacer between the tabs and the
    // buttons has room to push them into the corner
    return (z(h_list(std::move(layers)) | width(pct(100)) | height(o.height) | clip) | width(pct(100)) | height(o.height)
            | bg(holed ? clear : strip_col) | role(a11y::Role::list) | label("tabs") | id_of(id)).build();
}

}  // namespace mayag::dsl

#include "tab_line.hpp"
