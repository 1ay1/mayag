// examples/touch.cpp -- mayag's touch widgets on a phone's screen
//
//   ./mayag_touch                      a window the size of a phone
//   ./mayag_touch --png out.png        PAGE=home|sheet|keys|empty|swipe|tiles|ring|studio  LIGHT=1
//
// Everything here is a widget of widget/touch/: the example only says what is
// on the page and what a touch means.

#include <mayag/mayag.hpp>
#include <mayag/widget/touch/all.hpp>

#include "harness.hpp"

#include <cstdlib>
#include <string>
#include <variant>
#include <vector>

using namespace mayag;
using namespace mayag::dsl;

struct Touch {
    enum class Page { home, sheet, keys, empty, swipe, tiles, ring, studio };
    struct Model {
        Page page = Page::home;
        bool light = false;
        ScrollState scroll, keys, rows, chips;
        RingState ring;
        StudioState studio;
        SwipeState sheet, row;
        TextEditState host;
        KeyPad pad;
        bool ctrl = false;
        int column = 0, line = 0;
    };
    struct Show { Page page; };
    struct Scrolls { Vec2 d; };
    struct Pulls { Scrolled e; };
    struct Swipes { Scrolled e; };
    struct Pads { Scrolled e; };
    struct Keys { Vec2 d; };
    struct Ctrl {};
    struct Tick { float dt; };
    using Msg = std::variant<Show, Scrolls, Pulls, Swipes, Pads, Keys, Ctrl, Tick>;
    using Cmd = mayag::Cmd<Msg>;
    using Sub = mayag::Sub<Msg>;

    static Cmd init(Model& m) {
        const char* p = std::getenv("PAGE");
        const std::string_view want = p != nullptr ? p : "home";
        m.page = want == "sheet" ? Page::sheet : want == "keys" ? Page::keys : want == "empty" ? Page::empty : want == "swipe" ? Page::swipe : want == "tiles" ? Page::tiles : want == "ring" ? Page::ring : want == "studio" ? Page::studio : Page::home;
        if (m.page == Page::ring) { m.ring.begin({360.0f, 850.0f}); m.ring.move({330.0f, 820.0f}); m.ring.shown = 1.0f; }
        if (m.page == Page::studio) { m.studio.enter(Rect{{0.0f, 780.0f}, {412.0f, 135.0f}}, {412.0f, 915.0f}); m.studio.step(10.0f, {412.0f, 915.0f}, SafeArea{.edges = {52, 0, 24, 0}}); }
        m.light = std::getenv("LIGHT") != nullptr;
        if (m.page == Page::swipe) m.row.put(-kSwipeOpen);
        m.host.text = m.page == Page::sheet ? "ayush@studio.local" : "";
        m.host.caret = m.host.anchor = m.host.text.size();
        return {};
    }
    static Cmd update(Model& m, Show s) { m.page = s.page; m.sheet.put(s.page == Page::sheet ? kSheetAway : 0.0f); m.sheet.go(0.0f); return {}; }
    static Cmd update(Model& m, Scrolls s) { m.scroll.scroll_by(s.d); return {}; }
    static Cmd update(Model& m, Keys s) { m.keys.scroll_by(s.d); return {}; }
    static Cmd update(Model& m, Pulls p) { (void)sheet_drag(m.sheet, p.e); return {}; }
    static Cmd update(Model& m, Swipes p) { (void)swipe_drag(m.row, p.e); return {}; }
    static Cmd update(Model& m, Pads p) { const auto s = m.pad.steps(p.e); m.column += s.x; m.line += s.y; return {}; }
    static Cmd update(Model& m, Ctrl) { m.ctrl = !m.ctrl; return {}; }
    static Cmd update(Model& m, Tick t) {
        (void)m.sheet.step(t.dt);
        (void)m.row.step(t.dt);
        if (m.page == Page::sheet && !m.sheet.moving() && m.sheet.at >= kSheetAway) m.page = Page::home;
        return {};
    }
    static Sub subscribe(const Model& m) {
        return m.sheet.moving() || m.row.moving() ? Sub::every(std::chrono::milliseconds(8), Msg{Tick{0.008f}}) : Sub{};
    }
    static std::optional<Msg> on(const Model&, const Scrolled& e) {
        if (is(e, "page")) return Scrolls{e.delta};
        if (is(e, "add")) return Pulls{e};
        if (is(e, "t1row")) return Swipes{e};
        if (is(e, "keys")) return Keys{e.delta};
        if (is(e, "keys", part_pad)) return Pads{e};
        return std::nullopt;
    }

    static Theme theme(const Model& m) { return looks::touch({.accent = m.light ? rgb<0x8839EF> : rgb<0xCBA6F7>, .mode = m.light ? Mode::light : Mode::dark}); }

    static Node tabs(const Ctx& c, const Model& m) {
        const Theme& t = c.theme;
        std::vector<Node> rows;
        rows.push_back(swipe_row(c, "t1", m.row,
                                 (touch_row(c, "t1row", {.title = "nvim src/view/terminal.cpp", .subtitle = "~/Projects/hand", .detail = "now", .icon = Icon::terminal, .tone = t.accent}) | on_click(Show{Page::keys})).build(),
                                 {.icon = Icon::close, .says = "Close"}, Show{Page::home}));
        rows.push_back(touch_row(c, "t2", {.title = "cargo watch -x test", .subtitle = "~/Projects/zero", .detail = "2m", .icon = Icon::terminal, .tone = t.success}).build());
        rows.push_back(touch_row(c, "t3", {.title = "fish", .subtitle = "~", .detail = "asleep", .icon = Icon::terminal}).build());
        return touch_group(c, "", std::move(rows), 70.0f);
    }
    static TermGrid screen(std::vector<std::string> lines) {
        TermGrid g;
        g.cols = 60;
        g.rows = static_cast<int>(lines.size());
        g.cursor_row = g.rows - 1;
        for (const std::string& s : lines) {
            TermRowView r;
            for (const char ch : s) { TermCell x; x.text = std::string(1, ch); r.cells.push_back(x); }
            r.cells.resize(60);
            g.lines.push_back(std::move(r));
        }
        return g;
    }
    static Node tiles(const Ctx& c) {
        const Theme& t = c.theme;
        const float w = (c.size.x - 2 * touch::kEdge - 12.0f) / 2.0f;
        const auto tile = [&](std::string_view id, std::string title, std::string detail, Color<Srgb> tone, float stir, bool veiled) {
            return touch_tile(c, id, {.title = std::move(title), .detail = std::move(detail), .tone = tone, .stir = stir, .veiled = veiled, .size = {w, 160.0f}},
                              touch_screen(c, std::string{id} + " look", screen({"$ cargo test", "running 214 tests", "test ring::pick ... ok", "test ring::reach ... ok", "", "test result: ok.", "$ _"}), TermTheme{}, {.font = 7.0f}));
        };
        std::vector<Node> all;
        all.push_back(tile("a", "nvim", "", t.accent, 0.0f, false).build());
        all.push_back(tile("b", "cargo watch", "now", t.success, 1.0f, false).build());
        all.push_back(tile("d", "fish", "asleep", t.warning, 0.0f, true).build());
        return touch_tiles(c, 2, std::move(all));
    }
    static std::vector<Node> tuning(const Ctx& c) {
        static constexpr std::array<std::string_view, 3> where{"Top", "Bottom", "Hidden"};
        const std::array<Color<Srgb>, 6> tints{rgb<0xF38BA8>, rgb<0xA6E3A1>, rgb<0xF9E2AF>, rgb<0x89B4FA>, rgb<0xF5C2E7>, rgb<0x94E2D5>};
        const std::vector<TouchChip> chips{{"esc"}, {"tab"}, {.cap = "ctrl", .on = true}, {"alt"}, {"|"}, {"~"}};
        std::vector<Node> r;
        r.push_back(touch_slider(c, "size", {.name = "Text size", .value = "13", .at = 0.4f}));
        r.push_back(touch_hue(c, "hue", 300.0f));
        r.push_back(touch_switch(c, "live", {.name = "Live cards", .says = "Each card is its tab's own screen", .on = true}).build());
        r.push_back(touch_choice(c, "bar", "Where the bar is", where, 1));
        r.push_back(touch_swatches(c, "tint", tints, 3));
        r.push_back(touch_chips(c, "acts", chips, 4));
        return r;
    }
    static std::vector<RingItem> around() {
        return {{"^C", "Interrupt"}, {.says = "New tab", .icon = Icon::plus}, {"^D", "End"}, {.says = "Paste", .icon = Icon::copy},
                {"^Z", "Suspend"}, {"^R", "History"}, {"^L", "Clear"}, {.says = "All tabs", .icon = Icon::layout}};
    }
    static Node view(const Model& m) {
        Ctx c = ctx();
        if (c.safe == SafeArea{}) c.safe = SafeArea{.edges = {52, 0, 24, 0}, .keyboard = m.page == Page::sheet ? 0.0f : 0.0f};   // (a phone's, in a window)
        const Theme& t = c.theme;
        std::vector<Node> body, action;
        if (m.page == Page::empty) {
            body.push_back(touch_empty(c, {.icon = Icon::terminal, .title = "Your terminals, in your pocket",
                                           .body = "Add a computer you can ssh to. Its open tabs are here too, exactly as you left them."}));
        } else if (m.page == Page::tiles) {
            std::vector<Node> one, two;
            one.push_back(tiles(c));
            two.push_back(touch_ring_map(c, "map", around(), 5));
            body.push_back(touch_section(c, "studio", touch_status(c, "4 ms", t.success), std::move(one)));
            body.push_back((h(std::move(two)) | center | width(pct(100))).build());
        } else {
            std::vector<Node> one, two;
            one.push_back(tabs(c, m));
            body.push_back(touch_section(c, "studio", touch_status(c, "4 ms", t.success), std::move(one)));
            two.push_back(touch_banner(c, "retry", {.icon = Icon::triangle_alert, .title = "pi does not answer", .body = "Trying again in 8 s", .action = "Try now"}));
            body.push_back(touch_section(c, "pi", touch_status(c, "Reconnecting", t.warning, true), std::move(two)));
        }
        action.push_back((touch_button(c, "new", "Add a computer", {.icon = Icon::plus, .wide = true}) | on_click(Show{Page::sheet})).build());
        TouchPage p{.title = "hand", .detail = m.page == Page::empty ? "" : "2 computers"};
        p.after.push_back(touch_icon(c, "settings", Icon::settings, "Settings").build());
        Node page = touch_page(c, "page", m.scroll, std::move(p), std::move(body), std::move(action));

        if (m.page == Page::keys || m.page == Page::ring || m.page == Page::studio) {
            const float foot = c.safe.bottom();
            std::vector<Node> before, after;
            before.push_back((touch_icon(c, "back", Icon::chevron_left, "Back") | on_click(Show{Page::home})).build());
            after.push_back(touch_dots(c, 3, 0));
            after.push_back(touch_icon(c, "more", Icon::plus, "New tab").build());
            Node app = (v(box() | height(c.safe.edges.top),
                      touch_bar(c, "nvim src/view/terminal.cpp", touch_status(c, "studio", t.success), std::move(before), std::move(after)),
                      v(text_owned("cursor " + std::to_string(m.column) + ", " + std::to_string(m.line)) | monospace | type(Tier::small) | fg(t.text_secondary), spacer(),
                        touch_notice(c, "undo", {.words = "Copied 3 lines", .icon = Icon::check}))
                          | grow() | width(pct(100)) | pad(16.0f),
                      touch_keys(c, "keys", m.keys, {{"esc"}, {"tab"}, {"ctrl", true}, {"alt"}, {"/"}, {"-"}, {"|"}, {"~"}, {"home"}, {"end"}}),
                      box() | height(foot) | width(pct(100)) | bg(t.surface))
                    | width(pct(100)) | height(pct(100)) | bg(t.background)).build();
            if (m.page == Page::ring)
                return (z(std::move(app), edge_glow(c, t.accent, 0.8f), touch_ring(c, "ring", m.ring, around())) | width(pct(100)) | height(pct(100))).build();
            static constexpr std::array<std::string_view, 6> names{"Looks", "Home", "Terminal", "Bar", "Keys", "Ring"};
            if (m.page == Page::studio) return touch_studio(c, "studio", std::move(app), m.studio, {.sections = names, .at = 4, .can_undo = true}, m.rows, m.chips, tuning(c), Ctrl{});
            return app;
        }
        if (m.page != Page::sheet) return page;
        std::vector<Node> in, acts;
        in.push_back(touch_field(c, "host", m.host, {.label = "Address", .placeholder = "user@address", .hint = "As you would write it after ssh"}).build());
        acts.push_back((touch_button(c, "cancel", "Cancel", {.tone = TouchTone::plain}) | on_click(Show{Page::home})).build());
        acts.push_back(touch_button(c, "ok", "Add").build());
        return (z(std::move(page), touch_sheet(c, "add", m.sheet, {.title = "Add a computer", .icon = Icon::terminal}, std::move(in), std::move(acts), Show{Page::home}))
                | width(pct(100)) | height(pct(100))).build();
    }
};

int main(int argc, char** argv) {
    const auto opts = demo::parse_args(argc, argv, {412, 915});
    AppConfig cfg;
    cfg.title = "mayag touch";
    cfg.size  = opts.size;
    return demo::run<Touch>(opts, std::move(cfg), [](auto&) { return 0; });
}
