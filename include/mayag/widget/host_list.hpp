#pragma once
// mayag::widget host_list — every SSH host, as a view of the sidebar
//
//   ▤ ⇄ │ Hosts                        +  ⟳  ▯
//   ⌕ filter hosts…
//   CONNECTED                          2
//   ● prod-db   deploy@10.0.3.4  PROD   23 ms
//   PINNED
//   ○ bastion   jump.example            3h
//   WORK / EU                          4      a folder from hosts.vibe
//   ...
//   KNOWN HOSTS                        ▸ 31   collapsed until asked
//   ⏎ connect  b files  e edit  m more
//
// Sections (each host once): connected, pinned, then your folders, the
// folderless hosts you have used, the rest of ~/.ssh/config, hosts you
// typed, known_hosts. While filtering it is one ranked list (rank_hosts).
// A row: a status dot (connected, answering with its round trip, refused),
// the alias -- red for production, as its tab is -- user@host, and on the
// right the round trip, the tabs on it, or when you last used it. Hovering
// shows connect / files / edit; right-click (or m) is the menu.
//
// UI only: the app owns the hosts (SshHost, as the picker uses them), runs
// the connections and probes, and drains HostListState::out.

#include "control.hpp"
#include "context_menu.hpp"
#include "icons.hpp"
#include "scroll_view.hpp"
#include "side_panel.hpp"
#include "ssh.hpp"
#include "tab_strip.hpp"   // window_controls
#include "virtual_list.hpp"
#include "../app/handlers.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace mayag::dsl {

struct HostListAction {
    enum class Kind : std::uint8_t {
        connect,      ///< the host's tab (or a new connection when it has none)
        connect_new,  ///< another connection, even with one open
        connect_here, ///< typed at this tab's prompt
        browse,       ///< its files: a terminal on it (switched to, or opened) with the panel showing
        edit, add, import, pin, copy_command, remove, reload, close,
        view,         ///< the sidebar shows view `alias` (an index)
    };
    Kind        kind = Kind::connect;
    std::string alias;
};

struct HostListState {
    int           sel = 0;               ///< a row (headers included)
    ScrollState   scroll;
    bool          focused = false;
    bool          filtering = false;
    std::string   filter;
    std::set<std::string> toggled;       ///< sections flipped from how they start (open / closed)
    std::optional<int>  menu;            ///< the menu is open on this row
    int           menu_key = -1;
    std::optional<Vec2> menu_point;      ///< the last right-click (window px)
    std::vector<HostListAction> out;
};
using HostListOp = Edit<HostListState>;

struct HostListProps {
    std::vector<SshHost> hosts;
    std::int64_t now = 0;
    float        width = 300.0f;
    bool         left = true;
    float        title_h = 30.0f;
    Color<Srgb>  title_bg{}, title_line{};
    bool         window_controls = false;
    std::vector<SideTab> views;
    int          view = 0;
    float        text_size = 0.0f;       ///< the list's names (0: 10.5)
};

/// One row: a section header, or a host (an index into props.hosts).
struct HostRow {
    bool        header = false;
    std::string section;                 ///< "CONNECTED", "WORK / EU"
    int         host = -1;
    int         count = 0;               ///< header: hosts under it
    bool        open = true;             ///< header: its hosts shown
};

namespace host_list_detail {
[[nodiscard]] inline float name_px(const HostListProps& p) { return p.text_size > 0.0f ? p.text_size : 10.5f; }
[[nodiscard]] inline float row_h(const HostListProps& p) { return std::max(24.0f, std::round(name_px(p) * 2.2f + 4.0f)); }
inline constexpr float kHeadH = 24.0f;
/// Sections that start closed: long lists of machines you rarely pick.
[[nodiscard]] inline bool starts_closed(std::string_view s) { return s == "KNOWN HOSTS" || s == "TYPED"; }
[[nodiscard]] inline std::string upper(std::string s) {
    for (char& ch : s) if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    std::string out;
    for (char ch : s) { if (ch == '/') out += " / "; else out += ch; }
    return out;
}
[[nodiscard]] inline std::string age(std::int64_t now, std::int64_t t) {
    if (t <= 0 || now <= 0) return {};
    const std::int64_t d = std::max<std::int64_t>(now - t, 0);
    if (d < 60) return "now";
    if (d < 3600) return std::to_string(d / 60) + "m";
    if (d < 86400) return std::to_string(d / 3600) + "h";
    if (d < 86400 * 30) return std::to_string(d / 86400) + "d";
    return std::to_string(d / (86400 * 30)) + "mo";
}
}  // namespace host_list_detail

/// The rows as shown, top to bottom.
[[nodiscard]] inline std::vector<HostRow> host_list_rows(const HostListProps& p, const HostListState& st) {
    namespace d = host_list_detail;
    std::vector<HostRow> rows;
    if (!st.filter.empty()) {   // one ranked list
        for (const int i : rank_hosts(p.hosts, st.filter, p.now)) rows.push_back({false, {}, i, 0, true});
        return rows;
    }
    std::vector<std::pair<std::string, std::vector<int>>> secs;
    const auto add = [&](const std::string& s, int i) {
        for (auto& [name, v] : secs) if (name == s) { v.push_back(i); return; }
        secs.push_back({s, {i}});
    };
    // the order sections appear in is fixed; within one, the ranking (frecency)
    const auto order = rank_hosts(p.hosts, "", p.now);
    std::vector<std::string> fixed = {"CONNECTED", "PINNED"};
    std::set<std::string> folders;
    for (const auto& h : p.hosts) if (!h.folder.empty()) folders.insert(d::upper(h.folder));
    for (const auto& f : folders) fixed.push_back(f);
    for (const char* s : {"RECENT", "SSH CONFIG", "SAVED", "TYPED", "KNOWN HOSTS"}) fixed.push_back(s);
    for (const auto& s : fixed) secs.push_back({s, {}});
    for (const int i : order) {
        const SshHost& h = p.hosts[static_cast<std::size_t>(i)];
        if (h.connected) add("CONNECTED", i);
        else if (h.pinned) add("PINNED", i);
        else if (!h.folder.empty()) add(d::upper(h.folder), i);
        else if (h.uses > 0 && h.last_used > 0) add("RECENT", i);
        else if (h.source == "known") add("KNOWN HOSTS", i);
        else if (h.source == "typed") add("TYPED", i);
        else if (h.editable) add("SAVED", i);
        else add("SSH CONFIG", i);
    }
    for (auto& [name, v] : secs) {
        if (v.empty()) continue;
        const bool open = d::starts_closed(name) == (st.toggled.count(name) > 0);
        rows.push_back({true, name, -1, static_cast<int>(v.size()), open});
        if (open) for (const int i : v) rows.push_back({false, name, i, 0, true});
    }
    return rows;
}

namespace host_list_detail {
[[nodiscard]] inline float row_top(const HostListProps& p, const std::vector<HostRow>& rows, int i) {
    float y = 0.0f;
    for (int k = 0; k < i && k < static_cast<int>(rows.size()); ++k) y += rows[static_cast<std::size_t>(k)].header ? kHeadH : row_h(p);
    return y;
}
}  // namespace host_list_detail

struct HostListMenuEntry { MenuItem item; HostListOp run; };

/// What a right-click on row `row` offers (a host's actions, or the list's).
[[nodiscard]] inline std::vector<HostListMenuEntry> host_list_menu(const HostListProps& p, const std::vector<HostRow>& rows, int row) {
    using A = HostListAction;
    std::vector<HostListMenuEntry> out;
    const auto emit = [](A::Kind k, std::string alias) {
        return HostListOp{[k, alias](HostListState& s) { s.menu.reset(); s.out.push_back({k, alias}); }};
    };
    const auto add = [&](std::string label, std::string key, HostListOp run, bool danger = false, bool enabled = true) {
        MenuItem it; it.label = std::move(label); it.shortcut = std::move(key); it.danger = danger; it.enabled = enabled;
        out.push_back({std::move(it), std::move(run)});
    };
    const auto rule = [&] { MenuItem it; it.separator = true; out.push_back({it, HostListOp{[](HostListState&) {}}}); };
    const HostRow* r = row >= 0 && row < static_cast<int>(rows.size()) && !rows[static_cast<std::size_t>(row)].header
                           ? &rows[static_cast<std::size_t>(row)] : nullptr;
    if (r) {
        const SshHost& h = p.hosts[static_cast<std::size_t>(r->host)];
        add(h.connected ? "Go to its tab" : "Connect", "\u23CE", emit(A::Kind::connect, h.alias));
        add("Connect in a new tab", "\u2325\u23CE", emit(A::Kind::connect_new, h.alias));
        add("Connect in this tab", "", emit(A::Kind::connect_here, h.alias));
        add("Files (a terminal there)", "b", emit(A::Kind::browse, h.alias));
        rule();
        add("Copy ssh command", "y", emit(A::Kind::copy_command, h.alias));
        add(h.pinned ? "Unpin" : "Pin", "p", emit(A::Kind::pin, h.alias));
        add(h.editable ? "Edit\u2026" : "Edit hand's notes\u2026", "e", emit(A::Kind::edit, h.alias));
        rule();
        add(h.editable ? "Remove\u2026" : "Forget hand's notes\u2026", "d", emit(A::Kind::remove, h.alias), true);
    } else {
        add("New host\u2026", "a", emit(A::Kind::add, {}));
        add("Import from PuTTY / MobaXterm\u2026", "", emit(A::Kind::import, {}));
        rule();
        add("Reload", "F5", emit(A::Kind::reload, {}));
    }
    return out;
}

/// The keyboard, while the list has it.
///
///   ↑↓ jk  move      ⏎ connect (its tab, if open)   ⌥⏎ a new connection
///   b      files     e F2 edit   a new   p pin   y copy the ssh command
///   ← h    close a section       → l open it       / filter   m the menu
///   d ⌦    remove    F5 reload   esc unfilter, leave
[[nodiscard]] inline std::optional<HostListOp> host_list_key(const HostListState& st, const HostListProps& p, Key k, Mods md) {
    namespace d = host_list_detail;
    using A = HostListAction;
    const auto rows = host_list_rows(p, st);
    const int n = static_cast<int>(rows.size());
    const int cur = std::clamp(st.sel, 0, std::max(n - 1, 0));
    const HostRow* r = n > 0 ? &rows[static_cast<std::size_t>(cur)] : nullptr;
    const SshHost* h = r && !r->header ? &p.hosts[static_cast<std::size_t>(r->host)] : nullptr;
    const std::string alias = h ? h->alias : std::string{};
    const auto emit = [](A::Kind kind, std::string a) { return HostListOp{[kind, a](HostListState& s) { s.out.push_back({kind, a}); }}; };
    const auto nothing = [] { return HostListOp{[](HostListState&) {}}; };
    const auto go_to = [&](int to) {
        to = std::clamp(to, 0, std::max(n - 1, 0));
        const float y = d::row_top(p, rows, to);
        const float hh = n > 0 && rows[static_cast<std::size_t>(to)].header ? d::kHeadH : d::row_h(p);
        return HostListOp{[to, y, hh](HostListState& s) {
            s.sel = to;
            if (y < s.scroll.offset.y) s.scroll.offset.y = y;
            else if (s.scroll.viewport.y > 0.0f && y + hh > s.scroll.offset.y + s.scroll.viewport.y) s.scroll.offset.y = y + hh - s.scroll.viewport.y;
        }};
    };
    const auto toggle = [](std::string sec, int at) {
        return HostListOp{[sec, at](HostListState& s) {
            if (!s.toggled.erase(sec)) s.toggled.insert(sec);
            s.sel = at;
        }};
    };
    const auto header_of = [&]() {
        for (int i = cur; i >= 0; --i) if (rows[static_cast<std::size_t>(i)].header) return i;
        return -1;
    };
    // ── the menu has the keys ──
    if (st.menu) {
        const auto items = host_list_menu(p, rows, *st.menu);
        const int m = static_cast<int>(items.size());
        const auto usable = [&](int i) { return items[static_cast<std::size_t>(i)].item.enabled && !items[static_cast<std::size_t>(i)].item.separator; };
        const auto next = [&](int from, int dir) {
            for (int i = 1; i <= m; ++i) { const int j = ((from + dir * i) % m + m) % m; if (usable(j)) return j; }
            return -1;
        };
        switch (k) {
            case Key::escape: return HostListOp{[](HostListState& s) { s.menu.reset(); }};
            case Key::down: case Key::j: case Key::up: case Key::k: {
                const bool down = k == Key::down || k == Key::j;
                const int to = next(st.menu_key < 0 && !down ? m : st.menu_key, down ? 1 : -1);
                return HostListOp{[to](HostListState& s) { s.menu_key = to; }};
            }
            case Key::enter: case Key::space:
                if (st.menu_key >= 0 && st.menu_key < m && usable(st.menu_key)) return items[static_cast<std::size_t>(st.menu_key)].run;
                return nothing();
            default: return HostListOp{[](HostListState& s) { s.menu.reset(); }};
        }
    }
    // ── the filter field ──
    if (st.filtering) {
        switch (k) {
            case Key::escape: return HostListOp{[](HostListState& s) { s.filter.clear(); s.filtering = false; s.sel = 0; }};
            case Key::backspace:
                return HostListOp{[](HostListState& s) {
                    if (s.filter.empty()) { s.filtering = false; return; }
                    while (!s.filter.empty() && (static_cast<unsigned char>(s.filter.back()) & 0xC0) == 0x80) s.filter.pop_back();
                    if (!s.filter.empty()) s.filter.pop_back();
                    s.sel = 0;
                }};
            case Key::enter:
                if (!h) return nothing();
                return HostListOp{[a = alias, nw = md.alt](HostListState& s) {
                    s.out.push_back({nw ? A::Kind::connect_new : A::Kind::connect, a});
                    s.filter.clear(); s.filtering = false;
                }};
            case Key::down: return go_to(cur + 1);
            case Key::up: return go_to(cur - 1);
            default: return std::nullopt;
        }
    }
    if (md.primary() || md.ctrl) return std::nullopt;   // the window's chords
    switch (k) {
        case Key::escape:
            if (!st.filter.empty()) return HostListOp{[](HostListState& s) { s.filter.clear(); s.sel = 0; }};
            return HostListOp{[](HostListState& s) { s.focused = false; }};
        case Key::down: case Key::j: return go_to(cur + 1);
        case Key::up: case Key::k: return go_to(cur - 1);
        case Key::page_down: return go_to(cur + 10);
        case Key::page_up: return go_to(cur - 10);
        case Key::home: return go_to(0);
        case Key::end: return go_to(n - 1);
        case Key::enter: case Key::space:
            if (r && r->header) return toggle(r->section, cur);
            if (!h || k == Key::space) return nothing();
            return emit(md.alt ? A::Kind::connect_new : A::Kind::connect, alias);
        case Key::right: case Key::l:
            if (r && r->header && !r->open) return toggle(r->section, cur);
            return go_to(cur + 1);
        case Key::left: case Key::h:
            if (r && r->header && r->open) return toggle(r->section, cur);
            if (r && !r->header) { const int hd = header_of(); if (hd >= 0) return go_to(hd); }
            return nothing();
        case Key::slash: return HostListOp{[](HostListState& s) { s.filtering = true; s.sel = 0; s.scroll.offset.y = 0.0f; }};
        case Key::b: if (h) return emit(A::Kind::browse, alias); return nothing();
        case Key::e: case Key::f2: if (h) return emit(A::Kind::edit, alias); return nothing();
        case Key::a: case Key::n: return emit(A::Kind::add, {});
        case Key::p: if (h) return emit(A::Kind::pin, alias); return nothing();
        case Key::y: if (h) return emit(A::Kind::copy_command, alias); return nothing();
        case Key::d: case Key::del: if (h) return emit(A::Kind::remove, alias); return nothing();
        case Key::f5: return emit(A::Kind::reload, {});
        case Key::m: return HostListOp{[row = cur](HostListState& s) { s.menu = row; s.menu_key = -1; s.menu_point.reset(); }};
        default: return nothing();
    }
}

/// Typed text: the filter's (typing anywhere in the list starts it).
[[nodiscard]] inline std::optional<HostListOp> host_list_text(const HostListState& st, std::string_view text) {
    std::string add;
    for (char ch : text) if (static_cast<unsigned char>(ch) >= 0x20 && ch != 0x7f) add.push_back(ch);
    if (add.empty()) return std::nullopt;
    if (!st.filtering) {   // a / starts the filter (a paste or an IME may bring the query with it)
        if (add[0] != '/') return std::nullopt;
        return HostListOp{[q = add.substr(1)](HostListState& s) { s.filtering = true; s.filter = q; s.sel = 0; s.scroll.offset.y = 0.0f; }};
    }
    if (st.filter.empty() && add == "/") return HostListOp{[](HostListState&) {}};   // the / that began it
    return HostListOp{[add](HostListState& s) { s.filter += add; s.sel = 0; s.scroll.offset.y = 0.0f; }};
}

template <ControlContext C, class On, class OnResize = std::nullptr_t>
    requires std::invocable<const On&, HostListOp>
[[nodiscard]] inline Node host_list(const C& c, std::string_view id, const HostListState& st, const HostListProps& p, On on,
                                    OnResize on_resize = nullptr) {
    namespace d = host_list_detail;
    using A = HostListAction;
    const Theme& t = c.theme;
    const float ui = t.type(Tier::body), ui2 = t.type(Tier::small), ui3 = t.type(Tier::fine);
    const float nf = t.type_at(d::name_px(p), Tier::body), nf2 = t.type_at(d::name_px(p), Tier::small);
    const float rh = d::row_h(p);
    const std::string base{id};
    const auto paper = t.background, ink = t.text_primary;
    const auto muted = mix(ink, paper, 0.45f), faint = mix(ink, paper, 0.62f), line = mix(paper, ink, 0.09f);
    const auto op = [on](auto f) { return on(HostListOp{std::move(f)}); };
    const auto emit = [](A::Kind k, std::string a) { return [k, a](HostListState& s) { s.out.push_back({k, a}); }; };
    const auto rows = host_list_rows(p, st);

    // ── the title band: the views, "Hosts", new / reload / hide ──
    const float band = p.title_h > 0.0f ? p.title_h : 30.0f;
    const Color<Srgb> band_bg = p.title_bg.a > 0.0f ? p.title_bg : t.surface;
    const Color<Srgb> band_line = p.title_line.a > 0.0f ? p.title_line : t.border;
    const float bb = std::min(22.0f, band - 4.0f);
    const auto band_btn = [&](std::string_view bid, Icon ic, std::string tip, auto click, float isz = 13.0f) {
        const auto nid = node_id(base + "." + std::string{bid});
        const bool hov = c.hovered(nid);
        return (h(node(icon_node(ic, isz, hov ? ink : muted)))
                | size(bb, bb) | center | radius(t.rounded(5.0f)) | bg(hov ? mix(band_bg, ink, 0.09f) : band_bg.fade(0.0f))
                | pointer_cursor | tooltip(std::move(tip)) | id_of_raw(nid) | on_click([op, click] { return op(click); })).build();
    };
    int connected = 0;
    for (const auto& hh : p.hosts) connected += hh.connected ? 1 : 0;
    std::vector<Node> band_items;
    if (!p.views.empty())
        band_items.push_back(side_tabs(c, base, p.views, p.view, band_bg, bb,
                                       [op](int i) { return op([i](HostListState& s) { s.out.push_back({HostListAction::Kind::view, std::to_string(i)}); }); }));
    band_items.push_back((text<"Hosts"> | font(ui) | semibold | fg(ink) | margin(0, 0, 0, 4)).build());
    band_items.push_back((text_owned(connected ? std::to_string(connected) + " connected" : std::to_string(p.hosts.size()))
                          | font(ui2) | fg(connected ? t.readable(t.success) : faint) | ellipsis | grow() | min_size(0, 0)).build());
    band_items.push_back(band_btn("add", Icon::plus, "New host (a)", emit(A::Kind::add, {})));
    band_items.push_back(band_btn("reload", Icon::refresh, "Reload ~/.ssh/config and hosts.vibe (F5)", emit(A::Kind::reload, {}), 12.0f));
    band_items.push_back(band_btn("close", p.left ? Icon::panel_left : Icon::panel_right, "Hide hosts (ctrl+shift+h)", emit(A::Kind::close, {})));
    if (p.window_controls) band_items.push_back((h(window_controls(c, base, band, ui2, band_bg)) | margin(0, 0, 0, 4)).build());
    Node head = (h_list(std::move(band_items), 2.0f) | align(Align::center) | height(band) | width(pct(100))
                 | pad(0, p.window_controls ? 0.0f : 6.0f, 0, 6.0f) | bg(band_bg)
                 | inner_shadow(0.0f, band_line, {0.0f, -1.0f}) | clip | id_of_raw(node_id(base + ".titlebar"))).build();

    // ── the filter: always there (hosts are found by name more than browsed) ──
    Node filter;
    {
        const auto fid = node_id(base + ".filter");
        const bool hov = c.hovered(fid);
        std::vector<Node> bits;
        bits.push_back(node(icon_node(Icon::search, 12.0f, st.filtering ? t.accent : faint)).build());
        bits.push_back((text_owned(st.filter.empty() ? std::string{"filter hosts\u2026"} : st.filter) | font(ui) | monospace
                        | fg(st.filter.empty() ? faint : ink) | ellipsis | min_size(0, 0)).build());
        if (st.filtering) bits.push_back((text<"\u258F"> | font(ui) | fg(t.accent)).build());
        bits.push_back(spacer().build());
        if (!st.filter.empty()) bits.push_back((text_owned(rows.empty() ? std::string{"no match"} : std::to_string(rows.size()))
                                                | font(ui2) | monospace | fg(rows.empty() ? t.readable(t.warning) : muted)).build());
        else bits.push_back((text<"/"> | font(ui2) | monospace | fg(faint)).build());
        filter = (h(h_list(std::move(bits), 6.0f) | align(Align::center) | height(24.0f) | width(pct(100)) | pad(0, 8.0f)
                    | radius(t.rounded(6.0f)) | bg(st.filtering ? t.accent.fade(0.07f) : hov ? mix(paper, ink, 0.05f) : mix(paper, ink, 0.03f))
                    | border(1.0f, st.filtering ? t.accent.fade(0.45f) : line) | cursor(CursorShape::text) | id_of_raw(fid)
                    | on_click([op] { return op([](HostListState& s) { s.filtering = true; s.focused = true; s.sel = 0; }); }))
                  | align(Align::center) | height(32.0f) | width(pct(100)) | pad(0, 8.0f) | inner_shadow(0.0f, line, {0.0f, -1.0f})).build();
    }

    // ── the list: only what is on screen is built ──
    std::vector<Node> list_rows;
    std::vector<float> heights;
    heights.reserve(rows.size());
    for (const auto& r : rows) heights.push_back(r.header ? d::kHeadH : rh);
    ScrollState window = st.scroll;
    if (window.viewport.y <= 0.0f) window.viewport.y = 2000.0f;
    const VisibleRange vr = visible_rows(window, heights, 8);
    if (vr.pad_before > 0.0f) list_rows.push_back((box() | height(vr.pad_before) | width(pct(100))).build());
    if (p.hosts.empty()) {
        const auto btn = [&](std::size_t k, std::string label, std::string key, auto f) {
            const auto bid = part_id(base + ".note", k);
            const bool hov = c.hovered(bid);
            return (h(text_owned(std::move(label)) | font(ui2) | fg(hov ? ink : t.text_secondary), text_owned(std::move(key)) | font(ui3) | monospace | fg(faint))
                    | gap(6.0f) | align(Align::center) | height(24.0f) | pad(0, 9.0f) | radius(t.rounded(5.0f))
                    | bg(hov ? mix(paper, ink, 0.1f) : mix(paper, ink, 0.05f)) | border(1.0f, mix(paper, ink, 0.1f))
                    | pointer_cursor | id_of_raw(bid) | on_click([op, f] { return op(f); })).build();
        };
        list_rows.push_back((v(h(node(icon_node(Icon::server, 14.0f, muted)), text<"No hosts yet"> | font(ui) | semibold | fg(muted)) | gap(7.0f) | align(Align::center),
                               text<"Hosts in ~/.ssh/config show up here, and every host you connect to."> | font(ui2) | fg(t.text_secondary) | wrap_text | width(pct(100)),
                               h(btn(0, "New host", "a", emit(A::Kind::add, {})), btn(1, "Import\u2026", "", emit(A::Kind::import, {}))) | gap(6.0f) | margin(4, 0, 0, 0))
                             | gap(6.0f) | pad(14.0f, 12.0f) | width(pct(100))).build());
    } else if (rows.empty()) {
        list_rows.push_back((v(h(node(icon_node(Icon::search, 14.0f, muted)), text<"No host matches"> | font(ui) | semibold | fg(muted)) | gap(7.0f) | align(Align::center),
                               text_owned("Enter connects to \u201C" + st.filter + "\u201D as typed (ctrl+shift+s).") | font(ui2) | fg(t.text_secondary) | wrap_text | width(pct(100)))
                             | gap(6.0f) | pad(14.0f, 12.0f) | width(pct(100))).build());
    }
    for (int q = vr.first; q < vr.last; ++q) {
        const HostRow& r = rows[static_cast<std::size_t>(q)];
        const auto rid = part_id(base + ".row", static_cast<std::size_t>(q));
        // the row's own buttons are part of it: hovering one is hovering the row
        // (else they vanish under the pointer, the row is hovered again, they
        // come back -- a flicker every frame)
        const auto act_id = [&](std::size_t k) { return part_id(base + ".act", static_cast<std::size_t>(q) * 4 + k); };
        const bool on_act = !r.header && (c.hovered(act_id(0)) || c.hovered(act_id(1)) || c.hovered(act_id(2)));
        const bool sel = q == st.sel, hov = c.hovered(rid) || on_act, lit = sel && st.focused;
        if (r.header) {   // a section: small caps, its count, a chevron that folds it
            list_rows.push_back((h(node(icon_node(r.open ? Icon::chevron_down : Icon::chevron_right, 9.0f, hov || lit ? ink : faint)),
                                   text_owned(r.section) | font(ui3) | semibold | tracking(0.7f) | fg(hov || lit ? t.text_secondary : faint)
                                       | ellipsis | grow() | min_size(0, 0),
                                   text_owned(std::to_string(r.count)) | font(ui3) | monospace | fg(faint))
                                 | gap(5.0f) | align(Align::center) | height(d::kHeadH) | width(pct(100)) | pad(0, 8.0f, 0, 6.0f) | margin(0, 0, 0, 0)
                                 | radius(t.rounded(4.0f)) | bg(lit ? mix(paper, ink, 0.08f) : paper.fade(0.0f))
                                 | when(lit, inner_shadow(0.0f, t.accent, {2.0f, 0.0f})) | pointer_cursor | id_of_raw(rid)
                                 | on_click([op, q, sec = r.section] {
                                       return op([q, sec](HostListState& s) {
                                           s.focused = true; s.sel = q; s.menu.reset();
                                           if (!s.toggled.erase(sec)) s.toggled.insert(sec);
                                       });
                                   })).build());
            continue;
        }
        const SshHost& h0 = p.hosts[static_cast<std::size_t>(r.host)];
        const bool prod = h0.env == SshHost::Env::prod;
        // the dot: connected (solid), answering (its colour), refused (danger), unknown (hollow)
        const Color<Srgb> dot = h0.connected ? t.readable(t.success)
                              : h0.link == SshHost::Link::up ? t.success.fade(0.65f)
                              : h0.link == SshHost::Link::down ? t.readable(t.danger)
                              : h0.link == SshHost::Link::probing ? t.accent.fade(0.7f) : faint.fade(0.6f);
        const bool solid = h0.connected || h0.link == SshHost::Link::up || h0.link == SshHost::Link::down;
        std::string addr = h0.hostname.empty() || h0.hostname == h0.alias ? std::string{} : (h0.user.empty() ? "" : h0.user + "@") + h0.hostname;
        if (addr.empty() && !h0.user.empty()) addr = h0.user + "@";
        if (h0.port != 22 && h0.port > 0) addr += ":" + std::to_string(h0.port);
        // the right edge: what is most worth knowing now
        std::string meta;
        Color<Srgb> meta_col = faint;
        if (h0.connected && h0.sessions > 1) meta = std::to_string(h0.sessions) + " tabs";
        if (h0.link == SshHost::Link::up && h0.rtt_ms >= 0) { meta = std::to_string(h0.rtt_ms) + " ms"; meta_col = muted; }
        else if (h0.link == SshHost::Link::down) { meta = "down"; meta_col = t.readable(t.danger); }
        else if (h0.link == SshHost::Link::probing) meta = "\u2026";
        else if (meta.empty()) meta = d::age(p.now, h0.last_used);
        // the right edge is ONE slot of one width: the meta at rest, connect /
        // files / edit while hovered -- the name and address never re-squeeze
        constexpr float kSlotW = 3.0f * 20.0f + 2.0f * 2.0f;
        // the name is what you are looking for. When the row is tight the
        // address gives way first -- entirely, never a stub like "www.ag\u2026"
        // (it stays in the tooltip) -- then the env badge shrinks to its
        // initial (P / S / D, still its colour), and only then the name
        // truncates. Measured in the frame's font.
        std::string env_tag = env_name(h0.env);
        {
            const auto badge_w = [&](std::string_view s) {   // bold, tracked, padded, and its gap
                return s.empty() ? 0.0f : 7.0f + 8.0f + detail::text_advance(c, s, ui3) * 1.08f + 0.5f * static_cast<float>(s.size());
            };
            // list pad, row pad, the dot, the slot, the gaps either side of the
            // name, and the panel's edge + the scroll gutter (each badge or
            // address brings its own gap)
            const float room = p.width - 2.0f * 6.0f - (8.0f + 12.0f) - 7.0f - kSlotW - 2.0f * 7.0f - 16.0f;
            const float name_w = detail::text_advance(c, h0.alias, nf, FontFamily::mono) + 1.0f;
            if (room - name_w - badge_w(env_tag) < 7.0f && env_tag.size() > 1) env_tag.resize(1);   // 7: the gap the spacer brings
            const float left = room - name_w - badge_w(env_tag) - 7.0f;
            // the address is worth showing while ~14 of its cells fit
            if (left < std::min(detail::text_advance(c, addr, nf2, FontFamily::mono), detail::text_advance(c, "01234567890123", nf2, FontFamily::mono))) addr.clear();
        }
        const std::string who = (addr.empty() && !h0.hostname.empty() && h0.hostname != h0.alias
                                  ? h0.alias + " \u00B7 " + (h0.user.empty() ? "" : h0.user + "@") + h0.hostname : h0.alias)
                              + (env_tag.size() == 1 ? std::string{" \u00B7 "} + env_name(h0.env) : std::string{});
        std::vector<Node> cells;
        cells.push_back((box() | size(7.0f, 7.0f) | radius(3.5f) | bg(solid ? dot : paper.fade(0.0f)) | border(1.2f, dot)).build());
        cells.push_back((text_owned(h0.alias) | font(nf) | monospace | (h0.connected ? semibold : weight(FontWeight::regular))
                         | fg(prod ? t.readable(t.danger) : ink) | ellipsis | min_size(0, 0) | shrink()).build());
        if (!addr.empty()) cells.push_back((text_owned(addr) | font(nf2) | monospace | fg(faint) | ellipsis | min_size(0, 0) | grow() | shrink(1000.0f)).build());
        if (!env_tag.empty())
            cells.push_back((text_owned(env_tag) | font(ui3) | bold | tracking(0.5f) | fg(env_tone(t, h0.env))
                             | pad(0, 4.0f) | radius(t.rounded(3.0f)) | bg(env_tone(t, h0.env).fade(0.12f)) | shrink(0.0f)).build());
        if (addr.empty()) cells.push_back(spacer().build());   // the badge stays by the name
        // hovered: connect / files / edit, in place of the meta
        if (hov) {
            const auto act = [&](std::size_t k, Icon ic, std::string tip, A::Kind kind) {
                const auto aid = act_id(k);
                const bool ah = c.hovered(aid);
                return (h(node(icon_node(ic, 12.0f, ah ? ink : muted))) | size(20.0f, 20.0f) | center | radius(t.rounded(4.0f))
                        | bg(ah ? mix(paper, ink, 0.12f) : paper.fade(0.0f)) | pointer_cursor | tooltip(std::move(tip)) | id_of_raw(aid)
                        | on_click([op, kind, a = h0.alias] { return op([kind, a](HostListState& s) { s.out.push_back({kind, a}); }); })).build();
            };
            cells.push_back((h(act(0, Icon::terminal, h0.connected ? "Go to its tab (\u23CE) \u00B7 \u2325 for another" : "Connect (\u23CE)", A::Kind::connect),
                               act(1, Icon::folder, "Its files, in a terminal there (b)", A::Kind::browse),
                               act(2, Icon::pencil, "Edit (e)", A::Kind::edit))
                             | gap(2.0f) | align(Align::center) | justify(Justify::end) | width(kSlotW) | shrink(0.0f)).build());
        } else {
            cells.push_back((h(text_owned(meta) | font(nf2) | monospace | fg(meta_col) | ellipsis | min_size(0, 0))
                             | align(Align::center) | justify(Justify::end) | width(kSlotW) | shrink(0.0f)).build());
        }
        const std::string tip = h0.link == SshHost::Link::down && !h0.link_error.empty() ? h0.alias + ": " + h0.link_error
                              : h0.jump.empty() ? who : who + " \u00B7 via " + h0.jump;
        list_rows.push_back((h_list(std::move(cells), 7.0f) | align(Align::center) | height(rh) | width(pct(100)) | pad(0, 8.0f, 0, 12.0f)
                             | radius(t.rounded(5.0f))
                             | bg(lit ? mix(paper, ink, 0.1f) : sel ? mix(paper, ink, 0.06f) : hov ? mix(paper, ink, 0.04f) : paper.fade(0.0f))
                             | when(lit, inner_shadow(0.0f, prod ? t.danger : t.accent, {2.0f, 0.0f}))
                             | pointer_cursor | tooltip(tip) | id_of_raw(rid)
                             | on_click([op, q, a = h0.alias](const Clicked& ck) {
                                   return op([q, a, twice = ck.count >= 2, right = ck.button == MouseButton::right,
                                              alt = ck.mods.alt](HostListState& s) {
                                       s.focused = true; s.sel = q;
                                       if (right) { s.menu = q; s.menu_key = -1; return; }
                                       s.menu.reset();
                                       if (twice) s.out.push_back({alt ? HostListAction::Kind::connect_new : HostListAction::Kind::connect, a});
                                   });
                               })).build());
    }
    if (vr.pad_after > 0.0f) list_rows.push_back((box() | height(vr.pad_after) | width(pct(100))).build());
    list_rows.push_back((box() | height(std::max(rh * 2.0f, 40.0f)) | width(pct(100)) | id_of_raw(node_id(base + ".blank"))
                         | on_click([op](const Clicked& ck) {
                               return op([right = ck.button == MouseButton::right](HostListState& s) {
                                   s.focused = true;
                                   if (right) { s.menu = -1; s.menu_key = -1; } else s.menu.reset();
                               });
                           })).build());
    Node list = scroll_view(c, base + ".list", st.scroll, v(std::move(list_rows)) | width(pct(100)) | pad(4.0f, 6.0f),
                            [op](ScrollOp so) { return op([so](HostListState& s) { so(s.scroll); }); });

    // ── the menu ──
    if (st.menu) {
        std::vector<MenuItem> items;
        for (const auto& en : host_list_menu(p, rows, *st.menu)) items.push_back(en.item);
        const std::uint64_t anchor = *st.menu >= 0 ? part_id(base + ".row", static_cast<std::size_t>(*st.menu)) : node_id(base + ".list");
        context_menu(c, base + ".menu", items, st.menu_point, anchor, st.menu_key, Placement::below_start);
    }

    // ── the foot: the keys that matter here ──
    const auto key = [&](std::string k, std::string what) {
        return (h(text_owned(std::move(k)) | font(ui3) | monospace | fg(t.text_secondary), text_owned(std::move(what)) | font(ui3) | fg(faint))
                | gap(4.0f) | align(Align::center)).build();
    };
    std::vector<Node> keys;
    if (st.filtering) { keys.push_back(key("\u23CE", "connect")); keys.push_back(key("\u2191\u2193", "move")); keys.push_back(key("esc", "clear")); }
    else if (st.focused) {
        keys.push_back(key("\u23CE", "connect")); keys.push_back(key("b", "files"));
        keys.push_back(key("e", "edit")); keys.push_back(key("m", "more"));
    } else { keys.push_back(key("double-click", "connect")); keys.push_back(key("right-click", "more")); }
    Node foot = (h_list(std::move(keys), 12.0f) | align(Align::center) | width(pct(100)) | pad(7.0f, 10.0f)
                 | inner_shadow(0.0f, line, {0.0f, 1.0f})).build();

    std::vector<Node> parts;
    parts.push_back(std::move(head));
    parts.push_back(std::move(filter));
    parts.push_back((node(std::move(list)) | grow() | min_size(0, 0) | width(pct(100))).build());
    parts.push_back(std::move(foot));
    if constexpr (std::is_same_v<OnResize, std::nullptr_t>)
        return side_panel_frame(c, base, std::move(parts), p.width, p.left, st.focused, "Hosts");
    else
        return side_panel_frame(c, base, std::move(parts), p.width, p.left, st.focused, "Hosts", on_resize);
}

/// A click on the list's menu (an overlay: outside the rows' handlers).
[[nodiscard]] inline std::optional<HostListOp> host_list_menu_clicked(const HostListState& st, const HostListProps& p,
                                                                       std::string_view id, std::uint64_t node) {
    if (!st.menu) return std::nullopt;
    const auto rows = host_list_rows(p, st);
    auto entries = host_list_menu(p, rows, *st.menu);
    const std::string base = std::string{id} + ".menu";
    for (std::size_t i = 0; i < entries.size(); ++i)
        if (node == part_id(base, i)) {
            if (!entries[i].item.enabled || entries[i].item.separator) return HostListOp{[](HostListState&) {}};
            return std::move(entries[i].run);
        }
    return std::nullopt;
}
[[nodiscard]] inline bool host_list_menu_left(std::string_view id, std::uint64_t node) {
    return node == part_id(std::string{id} + ".menu", part_menu);
}

}  // namespace mayag::dsl
