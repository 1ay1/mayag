// tests/test_discovery.cpp — font discovery and the last-resort face
//
// The contract this file guards: mayag renders correct text on a fresh machine
// with no font configuration, and never falls back to tofu when an installed
// face could draw the character. It is split so CI is meaningful:
//
//   * The LAST-RESORT face is synthesized in memory and needs no files, so its
//     checks run everywhere and are exact.
//   * The DISCOVERY checks adapt to whatever fonts the machine has: they assert
//     the invariants ("if a face covers a script, covering() finds it") rather
//     than the presence of any particular font, so they pass on a minimal CI
//     image and on a fully-loaded desktop alike.

#include <mayag/core/target.hpp>
#include <mayag/mayag.hpp>
#include <mayag/font/last_resort.hpp>
#include <mayag/font/system.hpp>

#include <cstdio>
#include <string>
#include <string_view>

using namespace mayag;
using namespace mayag::typo;

namespace {

int failures = 0, checks = 0;

void check(bool ok, std::string_view what) {
    ++checks;
    if (!ok) { ++failures; std::printf("  FAIL  %.*s\n",
                                       static_cast<int>(what.size()), what.data()); }
}
void section(std::string_view s) { std::printf("\n%.*s\n",
                                               static_cast<int>(s.size()), s.data()); }

// ── the synthesized last-resort face ────────────────────────────────────

void test_last_resort() {
    section("last-resort face");

    const auto& bytes = lastresort::font_bytes();
    check(bytes.size() > 2000, "the synthesized font has real content");
    check(bytes.size() < 64 * 1024, "and is small (it is a fallback, not a library)");

    auto face = lastresort::face();
    check(face != nullptr, "the last-resort face parses back through the engine");
    if (!face) return;

    check(face->num_glyphs() > 90, "it has a glyph per printable ASCII char");
    check(face->units_per_em() > 0, "upem is valid");
    check(face->has_outlines(), "it has real vector outlines (not blank)");

    // ASCII must map and produce ink.
    const std::uint16_t ga = face->glyph_for('A');
    const std::uint16_t g0 = face->glyph_for('0');
    check(ga != 0, "A maps to a glyph");
    check(g0 != 0, "0 maps to a glyph");
    check(!face->outline(ga).empty(), "A has an outline");
    check(!face->outline(g0).empty(), "0 has an outline");

    // .notdef must be a real box, so unknown text is visibly missing rather
    // than invisibly absent.
    check(!face->outline(0).empty(), ".notdef is a drawable box");

    const auto m = face->metrics(16.0f);
    check(m.ascent > 0.0f && m.descent > 0.0f, "metrics are sane at 16px");

    // It must render ink through the standard pipeline.
    auto stack = std::make_shared<FontStack>();
    stack->add(lastresort::face());
    auto ui = dsl::v(dsl::text<"ABC 012"> | dsl::font(32) | dsl::fg(colors::white))
              | dsl::pad(8) | dsl::bg(colors::black);
    RenderOptions o; o.fonts = stack;
    const auto px = render_to_pixels(ui, {240, 60}, o);
    int lit = 0;
    for (std::size_t i = 0; i + 3 < px.size(); i += 4)
        if (px[i] > 20 || px[i + 1] > 20 || px[i + 2] > 20) ++lit;
    check(lit > 200, "the last-resort face renders visible text");
}

// ── the colour/bitmap parser fix ────────────────────────────────────────

void test_color_fonts_load() {
    section("colour / bitmap fonts");

    const auto& db = system::Database::instance();

    // If the machine has ANY emoji or colour font, the parser must now accept
    // it — this is the regression that made emoji tofu. On a machine with none
    // installed the check is vacuously skipped, not failed.
    int color_faces = 0;
    for (const auto& e : db.entries()) if (e.color) ++color_faces;

    if (color_faces == 0) {
        std::printf("  (no colour fonts installed — skipped)\n");
    } else {
        check(true, "colour/bitmap fonts load instead of being rejected");
        // And at least one of them must actually cover the emoji block.
        bool any_emoji = false;
        for (const auto& e : db.entries())
            if (e.covers(system::Script::emoji)) { any_emoji = true; break; }
        check(any_emoji, "an installed colour font reports emoji coverage");
    }
}

// ── coverage routing ────────────────────────────────────────────────────

void test_coverage_routing() {
    section("script routing");

    // script_of must place representative codepoints in the right script.
    using system::Script;
    using system::script_of;
    check(script_of('A')     == Script::latin,      "Latin A routes to latin");
    check(script_of(0x4E2D)  == Script::han,        "中 routes to han");
    check(script_of(0x0410)  == Script::cyrillic,   "А routes to cyrillic");
    check(script_of(0x0627)  == Script::arabic,     "ا routes to arabic");
    check(script_of(0x0915)  == Script::devanagari, "क routes to devanagari");
    check(script_of(0x05D0)  == Script::hebrew,     "א routes to hebrew");
    check(script_of(0x0E01)  == Script::thai,       "ก routes to thai");
    check(script_of(0xAC00)  == Script::hangul,     "가 routes to hangul");
    check(script_of(0x1F600) == Script::emoji,      "😀 routes to emoji");
    check(script_of(0x0391)  == Script::greek,      "Α routes to greek");

    const auto& db = system::Database::instance();

    // A family's Condensed cuts share its name and its weights: asked for by
    // name it is the normal width, whichever the directory lists first.
    for (const auto& f : db.families()) {
        const auto cuts = db.family(f.name);
        if (std::ranges::none_of(cuts, [](const auto* e) { return e->width == 5; })) continue;
        const auto* e = db.find(f.name);
        check(e != nullptr && e->width == 5, "find(\"" + f.name + "\") is its normal width");
    }

    // The core invariant: if ANY entry covers a script, covering() for a
    // codepoint in that script returns a covering entry. This is what makes
    // tofu structurally impossible.
    for (const auto& probe : system::script_probes) {
        bool anyone = false;
        for (const auto& e : db.entries())
            if (e.covers(probe.script)) { anyone = true; break; }
        if (!anyone) continue;   // this machine has no font for that script

        const system::FontEntry* c = db.covering(probe.codepoint);
        check(c != nullptr && c->covers(probe.script),
              std::string{"covering() finds a face for script "} +
              std::to_string(static_cast<int>(probe.script)));
    }
}

// ── the whole point: default_stack never yields tofu ────────────────────

void test_default_stack_completeness() {
    section("default stack");

    auto stack = system::default_stack();
    check(stack != nullptr && !stack->empty(),
          "default_stack() is never empty, even with no fonts");

    // For every script the machine has a font for, the assembled stack must be
    // able to resolve that script's representative codepoint. This is the
    // end-to-end no-tofu guarantee, tested against the actual machine.
    const auto& db = system::Database::instance();
    for (const auto& probe : system::script_probes) {
        bool installed = false;
        for (const auto& e : db.entries())
            if (e.covers(probe.script)) { installed = true; break; }
        if (!installed) continue;

        const auto [face, gid] = stack->resolve(probe.codepoint);
        check(gid != 0,
              std::string{"default stack resolves script "} +
              std::to_string(static_cast<int>(probe.script)) +
              " (U+" + std::to_string(probe.codepoint) + ")");
    }

    // Latin ALWAYS resolves — either a system face or the last-resort one.
    check(stack->resolve('A').second != 0, "Latin always resolves");
}

// ── Linux: the faces a Linux desktop would pick ───────────────────────────────
//
// "Most specialised covering face" used to give Arabic to Noto Kufi (a
// display design) and Hebrew to Noto Rashi (a historical script). Where the
// standard text face is installed, it must be the one the stack resolves.
// Each check skips itself on a machine without that family.

void test_linux_conventions() {
#if !MAYAG_OS_APPLE && !MAYAG_OS_WINDOWS
    section("linux fallback conventions");
    const auto& db = system::Database::instance();
    const auto family_for = [](const typo::FontStack& s, char32_t cp) -> std::string {
        const auto [face, gid] = s.resolve(cp);
        const typo::Face* f = gid != 0 ? s.face_at(face) : nullptr;
        return f != nullptr ? f->family() : std::string{};
    };
    auto stack = system::default_stack();
    struct Want { char32_t cp; const char* family; };
    for (const Want w : {Want{0x0627, "Noto Sans Arabic"}, Want{0x05D0, "Noto Sans Hebrew"},
                         Want{0x1D538, "Noto Sans Math"}}) {
        if (db.find(w.family) == nullptr) continue;
        const std::string got = family_for(*stack, w.cp);
        check(got == w.family, std::string{"U+"} + std::to_string(w.cp) + " resolves to " +
                               w.family + " (got " + got + ")");
    }
    // The math face must not take Arabic text (it maps the Arabic math
    // alphabet's letters too).
    check(family_for(*stack, 0x0644) != "Noto Sans Math", "Arabic text never comes from the math face");

    // Han follows the locale: one codepoint, five regional designs.
    if (db.find("Noto Sans CJK TC") != nullptr && db.find("Noto Sans CJK JP") != nullptr) {
        check(system::detail::han_region("zh-tw") == "TC" && system::detail::han_region("zh-cn") == "SC" &&
              system::detail::han_region("ja-jp") == "JP" && system::detail::han_region("ko-kr") == "KR" &&
              system::detail::han_region("zh-hk") == "HK" && system::detail::han_region("en-us") == "JP",
              "locale -> Han region");
        const auto fams = system::linux_script_families(system::Script::han, "zh-tw");
        check(!fams.empty() && fams.front() == "Noto Sans CJK TC", "zh-TW prefers Noto Sans CJK TC");
    }
#endif
}

// ── colour emoji actually renders ────────────────────────────────
//
// The end-to-end payoff: a colour font's glyph is decoded from its CBDT/sbix
// PNG strike, packed into the RGBA atlas, and blended with its own colours —
// not tinted, not blank. Skips when no colour font is installed.

void test_color_emoji_renders() {
    section("colour emoji rendering");

    auto stack = system::default_stack();
    // As text draws it: resolve() answers for one codepoint, and only shaping
    // knows an emoji wants the colour picture before DejaVu's outline of it.
    ShapeParams sp;
    sp.size_px = 48.0f;
    const auto run = stack->shape("\xF0\x9F\x98\x80", sp);   // grinning face
    const std::size_t   face_idx = run.glyphs.empty() ? 0 : run.glyphs.front().face_index;
    const std::uint16_t gid = run.glyphs.empty() ? std::uint16_t{0} : run.glyphs.front().glyph_id;
    if (gid == 0) { std::printf("  (no emoji font — skipped)\n"); return; }

    const typo::Face* face = stack->face_at(face_idx);
    // DejaVu Sans draws U+1F600 in outline: with no colour face that has it
    // there is nothing to test, but one that lost to it is a failure.
    bool have_colour = false;
    for (std::size_t i = 0; i < stack->face_count() && !have_colour; ++i)
        have_colour = stack->face_at(i)->is_color() && stack->face_at(i)->glyph_for(0x1F600) != 0;
    if (!have_colour) { std::printf("  (no colour emoji font — skipped)\n"); return; }
    check(face != nullptr && face->is_color(), "U+1F600 resolves to a colour face");
    if (face == nullptr) return;

    // The atlas entry must be a colour glyph with real pixels.
    const typo::CachedGlyph* g = stack->glyph(face_idx, gid, 48.0f);
    check(g != nullptr && g->valid && g->is_color, "the emoji is cached as a colour glyph");
    if (g == nullptr || !g->is_color) return;

    // Its atlas must hold actual colour, not greyscale. Sampled across the
    // glyph rather than at its exact centre: Segoe UI Emoji's grinning face
    // has an open white mouth there (#F9EEF5), a legitimately near-grey
    // texel that says nothing about whether colour reached the atlas.
    int coloured_texels = 0, opaque_texels = 0;
    for (int yy = 0; yy < 8; ++yy)
        for (int xx = 0; xx < 8; ++xx) {
            const Vec4 c = stack->atlas().sample_color(g->uv.left() + g->uv.width() * (static_cast<float>(xx) + 0.5f) / 8.0f,
                                                       g->uv.top() + g->uv.height() * (static_cast<float>(yy) + 0.5f) / 8.0f);
            if (c.w > 0.5f) ++opaque_texels;
            if (c.w > 0.5f && (std::abs(c.x - c.y) > 0.1f || std::abs(c.y - c.z) > 0.1f)) ++coloured_texels;
        }
    check(opaque_texels > 0 && coloured_texels * 4 >= opaque_texels,
          "the atlas holds real colour pixels, not coverage");

    // Render a string with an emoji and confirm coloured pixels reach the frame.
    auto ui = dsl::v(dsl::text_owned("A \xF0\x9F\x98\x80 B") | dsl::font(48)
                                          | dsl::fg(colors::white))
              | dsl::pad(16) | dsl::bg(colors::black);
    RenderOptions o; o.fonts = stack;
    const auto px = render_to_pixels(ui, {360, 100}, o);
    int coloured_px = 0;
    for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
        if (std::abs(int(px[i]) - int(px[i + 1])) > 25 ||
            std::abs(int(px[i + 1]) - int(px[i + 2])) > 25) ++coloured_px;
    }
    check(coloured_px > 200,
          std::string{"the rendered frame has colour-emoji pixels ("} +
          std::to_string(coloured_px) + ")");
}

}  // namespace

// ── every OS's font data, from ANY machine: they are tables, not #ifs ──
namespace {
const char* fake_env(const char* k) {
    const std::string_view v{k};
    if (v == "HOME") return "/home/u";
    if (v == "WINDIR") return "C:\\Windows";
    if (v == "LOCALAPPDATA") return "C:\\Users\\u\\AppData\\Local";
    return nullptr;
}
void test_every_os_table() {
    section("font tables, every OS");
    using K = target::os_kind;
    namespace d = system::detail;
    const auto first_dir = [](K os) { return d::font_directories(os, fake_env).front().string(); };
    check(first_dir(K::apple) == "/home/u/Library/Fonts" && first_dir(K::windows) == "C:\\Windows\\Fonts" &&
              first_dir(K::gnu_linux) == "/home/u/.local/share/fonts",
          "font directories: the user's own first, on macOS, Windows and Linux");
    {   // XDG: $XDG_DATA_HOME and every $XDG_DATA_DIRS entry (Flatpak, Nix), each directory once
        const auto xdg = [](const char* v) -> const char* {
            if (std::string_view{v} == "XDG_DATA_HOME") return "/home/u/.data";
            if (std::string_view{v} == "XDG_DATA_DIRS") return "/nix/profile/share:/usr/share::/var/lib/flatpak/exports/share";
            return fake_env(v);
        };
        const auto ds = d::font_directories(K::gnu_linux, xdg);
        const auto has = [&](std::string_view p) { return std::ranges::count(ds, std::filesystem::path{p}); };
        check(ds.front() == "/home/u/.data/fonts" && has("/nix/profile/share/fonts") == 1 &&
                  has("/var/lib/flatpak/exports/share/fonts") == 1 && has("/usr/share/fonts") == 1,
              "font directories: XDG data dirs searched, each once");
    }
    // (as paths: this machine's own separator joins them)
    const auto cache = [](K os) { return std::filesystem::path{d::cache_path(os, fake_env)}.generic_string(); };
    check(cache(K::apple) == "/home/u/Library/Caches/mayag/fonts.cache" &&
              cache(K::gnu_linux) == "/home/u/.cache/mayag/fonts.cache" &&
              !d::cache_path(K::windows, fake_env).empty(),
          "the font cache: ~/Library/Caches, XDG, %LOCALAPPDATA%");
    check(system::ui_font_families(K::apple).front() == "SF Pro Text" &&
              system::ui_font_families(K::windows).front() == "Segoe UI Variable Text" &&
              system::mono_font_families(K::windows).front() == "Cascadia Mono" &&
              system::emoji_font_families(K::gnu_linux).size() > 1,
          "default families: each OS's own faces");
    check(!system::desktop_script_conventions(K::apple) && !system::desktop_script_conventions(K::windows) &&
              system::desktop_script_conventions(K::gnu_linux) && system::desktop_script_conventions(K::freebsd),
          "script conventions on the free desktops only");
    check(system::ui_font_families() == system::ui_font_families(target::os) &&
              d::font_directories() == d::font_directories(target::os, d::real_env),
          "this build reads its own OS's rows");
}
void test_tofu() {
    section("tofu: nothing a character is ever blank");
    auto tofu = lastresort::tofu_face();
    check(tofu != nullptr, "the tofu face parses back (cmap format 13)");
    if (!tofu) return;
    check(tofu->glyph_for(0x13400) != 0 && tofu->glyph_for(0x20000) != 0 && tofu->glyph_for(0x10FFFD) != 0 &&
              tofu->glyph_for(0xE000) != 0 && tofu->glyph_for(0x378) != 0,
          "hieroglyphs, CJK Ext B, plane 16, private use and unassigned all map");
    check(tofu->glyph_for(0x13400) == tofu->glyph_for(0x134FF) && tofu->glyph_for(0x13400) != tofu->glyph_for(0x13500),
          "one glyph per 256-codepoint row, each its own");
    check(tofu->glyph_for('\n') == 0 && tofu->glyph_for(0x200D) == 0 && tofu->glyph_for(0xFE0F) == 0 &&
              tofu->glyph_for(0xD800) == 0 && tofu->glyph_for(' ') == 0,
          "controls, joiners, variation selectors, surrogates and spaces stay invisible");
    check(!tofu->outline(tofu->glyph_for(0x13400)).empty() && !tofu->outline(tofu->glyph_for(0x2A700)).empty(),
          "a row's glyph has real outlines (the box and its hex)");

    // every wanted codepoint gets a glyph
    int unmapped = 0;
    for (char32_t c = 0; c <= 0x10FFFF; ++c)
        if (lastresort::tofu_wanted(c) && tofu->glyph_for(c) == 0) ++unmapped;
    check(unmapped == 0, "every codepoint tofu_wanted() names is mapped");

    // format 13 is many-to-one: the parser must not treat it as format 12
    check(tofu->glyph_for(0x13401) == tofu->glyph_for(0x13400), "format 13 maps a range to ONE glyph");

    // through a real default stack: no assigned character is unserved
    auto stack = system::default_stack();
    int blank = 0, tofud = 0;
    for (char32_t c : {U'A', U'\u00e9', U'\u4e2d', U'\u2603', U'\U00013400', U'\U00020000', U'\U0002A700', U'\U0001FBF0'}) {
        const auto [fi, gid] = stack->resolve(c);
        if (gid == 0) ++blank;
        else if (stack->face_at(fi)->family() == "mayag Tofu") ++tofud;
    }
    check(blank == 0, "the default stack resolves every probe character (a font or the tofu)");
    (void)tofud;
}

void test_coverage_index() {
    section("coverage index: every cmap, exactly");
    const auto& db = system::Database::instance();
    int checked = 0, wrong = 0;
    for (const auto& e : db.entries()) {
        if (e.cover.empty() || checked >= 12) continue;
        auto face = Face::from_file(e.path, e.face_index);
        if (!face) continue;
        ++checked;
        for (const auto& [lo, hi] : e.cover)
            if (face->glyph_for(lo) == 0 || face->glyph_for(hi) == 0) ++wrong;
    }
    check(checked > 0 && wrong == 0, "every indexed run starts and ends on a mapped codepoint");
}
}  // namespace

int main() {
    std::printf("mayag font discovery\n====================\n");
    test_every_os_table();
    test_last_resort();
    test_tofu();
    test_coverage_index();
    test_color_fonts_load();
    test_color_emoji_renders();
    test_coverage_routing();
    test_default_stack_completeness();
    test_linux_conventions();
    std::printf("\n%s  %d checks, %d failures\n",
                failures == 0 ? "PASS" : "FAIL", checks, failures);
    return failures == 0 ? 0 : 1;
}
