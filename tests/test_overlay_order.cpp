// tests/test_overlay_order.cpp — a box laid over a scrolled list covers it.
//
// z(list, bar): the bar is a later child, so it is drawn after the list and
// whatever of the list lies under it must not show. A glyph and a fill blend
// differently on a GPU and go in different passes (render::FramePlanner), so
// "later in the list" has to survive the planning: every glyph the bar covers
// must be drawn before the bar's fill. Checked in the software reference
// (pixels) and in the plan (order), at several scroll offsets, with the rows
// memoized and not, and on the GPU when there is one.

#include <mayag/core/target.hpp>
#include <mayag/mayag.hpp>
#include <mayag/render/frame_plan.hpp>
#include <mayag/widget/scroll_view.hpp>
#include <mayag/widget/terminal_view.hpp>
#if MAYAG_GPU_VULKAN
#include <mayag/backend/vulkan.hpp>
#endif

#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <variant>
#include <vector>

using namespace mayag;
using namespace mayag::dsl;

namespace {

int checks = 0, failures = 0;
void check(bool ok, const std::string& what) {
    ++checks;
    std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++failures;
}

constexpr int W = 420, H = 300;
constexpr float kBarH = 34.0f;
const auto kBg = rgb<0x141821>;
const auto kBar = rgb<0x2B3550>;

struct Case {
    bool rows = true;       ///< false: the list is empty (what the bar's pixels must equal)
    float offset = 0.0f;
    bool clip_bar = false;
    bool round = false;
};

Node tree(const Case& k, ScrollState& st) {   // (scroll() keeps the state's address: layout writes its sizes there)
    Ctx c;
    st = {};
    st.viewport = Vec2{static_cast<float>(W), static_cast<float>(H)};
    st.content = Vec2{static_cast<float>(W), 40.0f * 30.0f};
    st.max_offset = Vec2{0.0f, st.content.y - st.viewport.y};
    st.offset = Vec2{0.0f, k.offset};
    std::vector<Node> rows;
    for (int i = 0; k.rows && i < 30; ++i)
        rows.push_back((h(text_owned("row " + std::to_string(i) + " MMMM WWWW gjpqy 0123456789") | font(16) | fg(rgb<0xF2F5FA>))
                        | pad(8) | height(38) | width(pct(100)) | bg(i % 2 ? rgb<0x1C2230> : rgb<0x202838>))
                           .build());
    auto list = scroll_view(c, "list", st, v(std::move(rows)) | gap(2) | width(pct(100)));
    auto bar = h(text<"pinned: the machine at the top"> | font(16) | fg(rgb<0xFFD080>))
               | pad(8) | size(static_cast<float>(W), kBarH) | bg(kBar) | absolute(0, 0)
               | radius(k.round ? 8.0f : 0.0f);
    Node bar_node = k.clip_bar ? (std::move(bar) | clip).build() : std::move(bar).build();
    return (z(std::move(list), node(std::move(bar_node))) | size(static_cast<float>(W), static_cast<float>(H)) | bg(kBg)).build();
}

struct Painted {
    DrawList dl;
    std::vector<std::uint8_t> sw;
};

struct Fonts {
    std::shared_ptr<typo::FontStack> stack = typo::system::default_stack();
    typo::StackMeasurer meas{*stack};
    typo::StackGlyphRenderer glyphs{*stack};
    typo::StackSampler sampler{*stack};
};

Painted paint_of(Fonts& f, const Case& v) {
    Painted p;
    ScrollState st;
    Node n = tree(v, st);
    layout::layout_tree(n, {static_cast<float>(W), static_cast<float>(H)}, f.meas);
    render::PaintOptions po{};
    po.clear_color = kBg;
    po.measurer = &f.meas;
    po.glyphs = &f.glyphs;
    render::paint(n, p.dl, po);
    backend::Framebuffer fb{W, H};
    backend::Tiled::render(p.dl, fb, &f.sampler, &backend::shared_pool(), kBg);
    backend::Tiled::encode_parallel(fb, p.sw, &backend::shared_pool());
    return p;
}

/// The worst channel difference inside the bar (its rows, at whatever scale the picture is: `a` is of a W-wide view).
int bar_diff(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    int worst = 0;
    if (a.size() != b.size()) return 255;
    const std::size_t scale = std::max<std::size_t>(1, static_cast<std::size_t>(std::lround(std::sqrt(static_cast<double>(a.size()) / (4.0 * W * H)))));
    const std::size_t rows = static_cast<std::size_t>(kBarH) * scale;
    for (std::size_t i = 0; i < rows * W * scale * 4 && i < a.size(); ++i)
        worst = std::max(worst, std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])));
    return worst;
}

/// Where in the planned frame each instance is drawn (its step and run), and
/// whether any glyph that lies under the bar's fill is drawn after it.
std::string plan_fault(const DrawList& dl) {
    render::FramePlanner planner;
    const auto& plan = planner.plan(dl, W, H, true);
    const auto& insts = dl.instances();
    std::vector<std::uint32_t> at(insts.size(), 0xFFFFFFFFu);
    std::uint32_t order = 0;
    for (const auto& s : plan.steps) {
        if (s.kind == render::PassStep::Kind::capture) continue;
        for (std::uint32_t r = s.runs_begin; r < s.runs_end; ++r)
            for (std::uint32_t k = 0; k < plan.runs[r].count; ++k) at[plan.runs[r].first + k] = order++;
    }
    // the bar's fill: the last full-width rect at the top (the list's own rows are narrower: the scroll bar's gutter)
    std::uint32_t bar = 0xFFFFFFFFu;
    for (std::uint32_t i = 0; i < insts.size(); ++i) {
        const Instance& in = insts[i];
        if (in.kind == static_cast<std::uint32_t>(ShapeKind::glyph)) continue;
        if (in.rect.x == 0.0f && in.rect.y == 0.0f && in.rect.z == static_cast<float>(W) && in.rect.w == kBarH)
            bar = i;
    }
    if (bar == 0xFFFFFFFFu) return "the bar's fill is not in the list";
    if (at[bar] == 0xFFFFFFFFu) return "the bar's fill is not drawn";
    int late = 0;
    const auto& batches = dl.batches();
    for (std::uint32_t i = 0; i < bar; ++i) {
        const Instance& in = insts[i];
        if (in.kind != static_cast<std::uint32_t>(ShapeKind::glyph) || at[i] == 0xFFFFFFFFu) continue;
        Rect r{in.rect.x, in.rect.y, in.rect.z, in.rect.w};
        for (const Batch& b : batches)
            if (i >= b.first && i < b.first + b.count) r = r.intersect(b.clip);
        if (r.empty() || r.top() >= kBarH) continue;
        if (at[i] > at[bar]) ++late;
    }
    return late == 0 ? std::string{} : std::to_string(late) + " glyphs under the bar are drawn after its fill";
}

/// The same picture through an app's host -- memoized rows, their recordings
/// replayed where a scroll puts them, frame after frame -- as hand's tabs page
/// draws it.
bool g_rows = true;
struct Page {
    struct Model { ScrollState scroll{}; };
    struct Wheel { float dy; };
    using Msg = std::variant<Wheel>;
    using Cmd = mayag::Cmd<Msg>;
    using Sub = mayag::Sub<Msg>;
    static Cmd init(Model&) { return {}; }
    static Cmd update(Model& m, Wheel w) { m.scroll.scroll_by({0.0f, w.dy}); return {}; }
    static Theme theme(const Model&) { return themes::midnight; }
    static Node view(const Model& m) {
        std::vector<Node> rows;
        for (int i = 0; g_rows && i < 30; ++i)
            rows.push_back(memo(static_cast<std::uint64_t>(100 + i), [i] {
                return (h(text_owned("row " + std::to_string(i) + " MMMM WWWW gjpqy 0123456789") | font(16) | fg(rgb<0xF2F5FA>))
                        | pad(8) | height(38) | width(pct(100)) | bg(i % 2 ? rgb<0x1C2230> : rgb<0x202838>))
                    .build();
            }));
        if (!g_rows) rows.push_back((box() | size(10, 40.0f * 30.0f - 2.0f)).build());   // as tall, and empty
        auto list = scroll_view(ctx(), "list", m.scroll, v(std::move(rows)) | gap(2) | width(pct(100)));
        auto bar = h(text<"pinned: the machine at the top"> | font(16) | fg(rgb<0xFFD080>))
                   | pad(8) | size(static_cast<float>(W), kBarH) | bg(kBar) | absolute(0, 0);
        return (z(std::move(list), std::move(bar)) | size(static_cast<float>(W), static_cast<float>(H)) | bg(kBg)).build();
    }
};

std::vector<std::vector<std::uint8_t>> page_frames(bool rows) {
    g_rows = rows;
    std::vector<std::vector<std::uint8_t>> frames;
    AppConfig cfg;
    cfg.size = {static_cast<float>(W), static_cast<float>(H)};
    (void)run_headless<Page>(cfg, [&](auto& rt) {
        const auto shot = [&] { rt.tick(); frames.push_back(rt.window().read_pixels()); };
        shot();
        shot();
        for (const float dy : {-7.0f, -12.5f, -40.0f, -40.0f, -3.25f, -200.0f, 90.0f, 400.0f, -19.0f}) {
            rt.send(Page::Wheel{dy});
            shot();
            shot();   // the steady frame after: reused
        }
        return 0;
    });
    return frames;
}

}  // namespace

int main() {
    std::printf("mayag: a box over a scrolled list\n");
    Fonts fonts;
#if MAYAG_GPU_VULKAN
    backend::VulkanDevice dev;
    const bool gpu = dev.init_offscreen();
    std::printf("gpu: %s\n", gpu ? dev.device_name() : "none (the GPU half is skipped)");
#else
    std::printf("gpu: this build has no Vulkan (the GPU half is skipped)\n");
#endif
    for (const bool round : {false, true})
        for (const bool clip_bar : {false, true})
            for (const float off : {0.0f, 7.0f, 19.5f, 40.0f, 133.25f, 600.0f}) {
                const std::string tag = std::string{round ? "round " : ""} + (clip_bar ? "clipped " : "") + "bar, scrolled " + std::to_string(off).substr(0, 6);
                Painted with = paint_of(fonts, Case{.rows = true, .offset = off, .clip_bar = clip_bar, .round = round});
                Painted without = paint_of(fonts, Case{.rows = false, .offset = off, .clip_bar = clip_bar, .round = round});
                const int d = round ? 0 : bar_diff(with.sw, without.sw);   // (a round bar shows the rows at its corners)
                check(d == 0, tag + ": the bar's pixels are its own in the software reference (worst " + std::to_string(d) + ")");
                const std::string fault = plan_fault(with.dl);
                check(fault.empty(), tag + ": planned for a GPU, no glyph under the bar is drawn after it" + (fault.empty() ? "" : " (" + fault + ")"));
#if MAYAG_GPU_VULKAN
                if (gpu && !round) {
                    dev.sync_atlas(fonts.stack->atlas());
                    std::vector<std::uint8_t> a, b;
                    const bool drew = dev.render_offscreen(with.dl, W, H, kBg, a) && dev.render_offscreen(without.dl, W, H, kBg, b);
                    const int g = drew ? bar_diff(a, b) : 255;
                    check(drew && g == 0, tag + ": ...nor on the GPU (worst " + std::to_string(g) + ")");
                }
#endif
            }
    {
        const auto with = page_frames(true), without = page_frames(false);
        int worst = 0;
        std::size_t at = 0;
        for (std::size_t f = 0; f < with.size() && f < without.size(); ++f)
            if (const int d = bar_diff(with[f], without[f]); d > worst) { worst = d; at = f; }
        check(with.size() == without.size() && !with.empty() && worst == 0,
              "an app's frames, its rows memoized and scrolled under the bar: the bar's pixels are its own in all " + std::to_string(with.size()) +
                  (worst == 0 ? "" : " (worst " + std::to_string(worst) + ", frame " + std::to_string(at) + ")"));
    }
    {
        // A terminal's screen, every cell with a colour of its own: all the
        // backgrounds, then all the text -- two passes on a GPU, whatever the
        // rows hold, and a letter that reaches a pixel past its cell is whole.
        Ctx c;
        c.text_measurer = &fonts.meas;
        TermGrid g;
        g.cols = 40; g.rows = 12;
        g.cursor_visible = false;
        const std::string words = "gjpqy [{|}] quay_gyp jumpy";
        for (int r = 0; r < g.rows; ++r) {
            TermRowView row;
            for (int k = 0; k < g.cols; ++k) {
                TermCell cell;
                cell.text = std::string(1, words[static_cast<std::size_t>(r + k) % words.size()]);
                cell.default_bg = false;
                cell.bg = r % 2 != 0 ? 0x203050u : 0x502030u;
                row.cells.push_back(std::move(cell));
            }
            g.lines.push_back(std::move(row));
        }
        TermTheme th;
        TermViewOptions o;
        o.font_size = 16.0f;
        o.line_height = 1.0f;   // tight: descenders reach into the row below
        o.marks = false;
        TermMetrics tm;
        Node n = (z(node(terminal_view(c, "term", g, th, o, &tm))) | size(static_cast<float>(W) * 1.6f, static_cast<float>(H))).build();
        layout::layout_tree(n, {static_cast<float>(W) * 1.6f, static_cast<float>(H)}, fonts.meas);
        render::PaintOptions po{};
        po.measurer = &fonts.meas;
        po.glyphs = &fonts.glyphs;
        DrawList dl;
        render::paint(n, dl, po);
        render::FramePlanner planner;
        const auto& plan = planner.plan(dl, static_cast<std::uint32_t>(W * 1.6f), H, true);
        check(plan.passes() <= 2 && !plan.fell_back, "a terminal's screen of coloured cells: its backgrounds, then its text (" + std::to_string(plan.passes()) + " passes)");
        // in list order too: no background after the first glyph
        bool seen_glyph = false, fill_after = false;
        for (const Instance& i : dl.instances()) {
            const bool glyph = i.kind == static_cast<std::uint32_t>(ShapeKind::glyph);
            seen_glyph = seen_glyph || glyph;
            fill_after = fill_after || (seen_glyph && !glyph && i.rect.w >= tm.cell_h - 0.5f && i.rect.z >= tm.cell_w * 2.0f);
        }
        check(seen_glyph && !fill_after, "...no row's background is drawn over the text of the row before");
        // a row with nothing under its text is one subtree, as it was: the halves cost a plain screen nothing
        const auto subtrees = [&](bool coloured) {
            TermGrid plain = g;
            for (auto& row : plain.lines)
                for (auto& cell : row.cells) { cell.default_bg = !coloured; if (!coloured) cell.bg = 0; }
            std::size_t most = 0;
            for (int pass = 0; pass < 2; ++pass) {   // (the second time every row is known)
                Node t = terminal_view(c, "term", plain, th, o);
                std::size_t count = 0;
                const auto walk = [&](auto&& self, const Node& x) -> void {
                    if (x.placed_at() != nullptr) ++count;   // (a row's subtree is placed; nothing else in the view is)
                    for (const Node& k : x.children()) self(self, k);
                };
                walk(walk, t);
                most = pass == 0 ? count : std::min(most, count);
            }
            return most;
        };
        const std::size_t plain_rows = subtrees(false), coloured_rows = subtrees(true);
        check(plain_rows == static_cast<std::size_t>(g.rows) && coloured_rows == 2 * static_cast<std::size_t>(g.rows),
              "...and a row with no colour under it is one subtree, not two (" + std::to_string(plain_rows) + " for " + std::to_string(g.rows) +
                  " plain rows, " + std::to_string(coloured_rows) + " coloured)");
        {   // a row whose text half is a box of layers (glyphs and an underline) still has its backgrounds
            TermGrid u = g;
            for (auto& row : u.lines)
                for (auto& cell : row.cells) cell.ul_style = TermUnderline::single;
            Node t = (z(node(terminal_view(c, "term", u, th, o))) | size(static_cast<float>(W) * 1.6f, static_cast<float>(H))).build();
            layout::layout_tree(t, {static_cast<float>(W) * 1.6f, static_cast<float>(H)}, fonts.meas);
            DrawList ul;
            render::paint(t, ul, po);
            int fills = 0;
            for (const Instance& i : ul.instances())
                fills += i.kind != static_cast<std::uint32_t>(ShapeKind::glyph) && i.rect.w >= tm.cell_h - 0.5f && i.rect.z >= tm.cell_w * 2.0f ? 1 : 0;
            check(fills >= g.rows, "...and an underlined row keeps its backgrounds (" + std::to_string(fills) + " fills for " + std::to_string(g.rows) + " rows)");
        }
    }
    std::printf("%s  %d checks, %d failures\n", failures ? "FAIL" : "PASS", checks, failures);
    return failures ? 1 : 0;
}
