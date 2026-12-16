// tests/test_svg.cpp — mayag's SVG renderer: known pixels, then real files,
// then hostile input (it must render what it can and never crash).

#include <mayag/image/svg.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

using namespace mayag;

namespace {
int checks = 0, failures = 0;
void check(bool ok, const std::string& what) {
    ++checks;
    if (!ok) { ++failures; std::printf("  FAIL %s\n", what.c_str()); }
}
struct Px { int r, g, b, a; };
Px at(const imageio::DecodedImage& im, int x, int y) {
    const auto* p = &im.rgba[(static_cast<std::size_t>(y) * static_cast<std::size_t>(im.width) + static_cast<std::size_t>(x)) * 4];
    return {p[0], p[1], p[2], p[3]};
}
bool near(Px p, int r, int g, int b, int a, int tol = 6) {
    return std::abs(p.r - r) <= tol && std::abs(p.g - g) <= tol && std::abs(p.b - b) <= tol && std::abs(p.a - a) <= tol;
}
std::string slurp(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
} // namespace

int main() {
    std::printf("svg: shapes land on the pixels they should\n");
    {
        const auto im = imageio::render_svg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="40" height="20">
            <rect x="0" y="0" width="20" height="20" fill="#ff0000"/>
            <circle cx="30" cy="10" r="8" fill="rgb(0,0,255)" stroke="lime" stroke-width="2"/></svg>)svg");
        check(im.ok() && im.width == 40 && im.height == 20, "size from width/height");
        check(near(at(im, 10, 10), 255, 0, 0, 255), "rect interior red");
        check(near(at(im, 30, 10), 0, 0, 255, 255), "circle centre blue");
        check(near(at(im, 30, 1), 0, 255, 0, 255, 60), "circle stroke green at the top");
        check(at(im, 21, 1).a == 0, "outside both: transparent");
    }
    std::printf("svg: viewBox fits the image; paths, arcs, transforms, opacity\n");
    {
        const auto im = imageio::render_svg(R"svg(<svg viewBox="0 0 10 10">
            <g transform="translate(5 5) rotate(45)"><rect x="-2" y="-2" width="4" height="4" fill="black" opacity="0.5"/></g>
            <path d="M0 0 h3 v3 z" fill="#00f"/>
            <path d="M7 10 a3 3 0 0 1 3 -3 V10 Z" fill="red"/></svg>)svg", 100, 100);
        check(im.ok() && im.width == 100, "rendered at the size asked");
        check(near(at(im, 50, 50), 0, 0, 0, 128, 8), "rotated half-transparent square at the centre");
        check(near(at(im, 25, 5), 0, 0, 255, 255), "relative path: blue triangle");
        check(at(im, 5, 25).a == 0, "the triangle's other side is empty");
        check(near(at(im, 90, 95), 255, 0, 0, 255), "inside the arc: red");
        check(at(im, 72, 72).a == 0, "outside the arc");
    }
    std::printf("svg: gradients, use/symbol, even-odd, dashes\n");
    {
        const auto im = imageio::render_svg(R"svg(<svg width="100" height="20" xmlns:xlink="http://www.w3.org/1999/xlink">
            <defs><linearGradient id="g"><stop offset="0" stop-color="#000"/><stop offset="1" stop-color="#fff"/></linearGradient>
                  <symbol id="s" viewBox="0 0 2 2"><rect width="2" height="2" fill="#0f0"/></symbol></defs>
            <rect width="100" height="10" fill="url(#g)"/>
            <use xlink:href="#s" x="0" y="10" width="10" height="10"/>
            <path d="M20 10h20v10h-20z M25 12h10v6h-10z" fill="#f0f" fill-rule="evenodd"/>
            <line x1="50" y1="15" x2="100" y2="15" stroke="#00f" stroke-width="2" stroke-dasharray="5 5"/></svg>)svg");
        check(at(im, 2, 5).r < 20 && at(im, 97, 5).r > 235 && std::abs(at(im, 50, 5).r - 128) < 12, "linear gradient black->white");
        check(near(at(im, 5, 15), 0, 255, 0, 255), "use of a symbol");
        check(near(at(im, 21, 11), 255, 0, 255, 255) && at(im, 30, 15).a == 0, "even-odd hole");
        check(near(at(im, 52, 15), 0, 0, 255, 255) && at(im, 57, 15).a == 0, "dash on, gap off");
    }
    std::printf("svg: edge coverage is the exact area (a stroked circle, a capsule)\n");
    {
        // Analytic reference: supersample the ideal shape 16x16 per pixel.
        const auto ring = imageio::render_svg(R"svg(<svg width="64" height="64"><circle cx="32" cy="30" r="20" fill="none" stroke="#000" stroke-width="4"/></svg>)svg");
        const auto cap = imageio::render_svg(R"svg(<svg width="64" height="32"><line x1="12" y1="16" x2="50" y2="16" stroke="#000" stroke-width="7" stroke-linecap="round"/></svg>)svg");
        const auto score = [](const imageio::DecodedImage& im, auto inside) {
            double sum = 0, worst = 0;
            for (int y = 0; y < im.height; ++y)
                for (int x = 0; x < im.width; ++x) {
                    int hit = 0;
                    for (int sy = 0; sy < 16; ++sy)
                        for (int sx = 0; sx < 16; ++sx)
                            hit += inside(x + (sx + 0.5) / 16, y + (sy + 0.5) / 16) ? 1 : 0;
                    const double e = std::abs(at(im, x, y).a - hit * 255.0 / 256.0);
                    sum += e; worst = std::max(worst, e);
                }
            return std::pair{sum / (im.width * im.height), worst};
        };
        const auto [rm, rw] = score(ring, [](double x, double y) { const double r = std::hypot(x - 32, y - 30); return r >= 18 && r <= 22; });
        std::printf("    ring: mean error %.3f, worst %.1f (of 255)\n", rm, rw);
        check(ring.ok() && rm < 0.25 && rw < 14, "a stroked circle's coverage is within 14/255 of the exact area");
        const auto [cm, cw] = score(cap, [](double x, double y) {
            const double dx = std::max({12 - x, 0.0, x - 50});
            return std::hypot(dx, y - 16) <= 3.5;
        });
        std::printf("    round-capped line: mean error %.3f, worst %.1f\n", cm, cw);
        check(cap.ok() && cm < 0.25 && cw < 14, "a round-capped line is a capsule");
    }
    std::printf("svg: clip-path and mask\n");
    {
        const auto im = imageio::render_svg(R"svg(<svg width="40" height="40"><defs>
            <clipPath id="c"><circle cx="20" cy="20" r="12"/></clipPath>
            <clipPath id="h"><path clip-rule="evenodd" d="M0 0h40v40h-40zM15 15h10v10h-10z"/></clipPath>
            <mask id="m"><rect width="40" height="20" fill="#fff"/><rect y="20" width="40" height="20" fill="#808080"/></mask></defs>
            <rect width="40" height="40" fill="#f00" clip-path="url(#c)"/></svg>)svg");
        check(near(at(im, 20, 20), 255, 0, 0, 255) && at(im, 2, 2).a == 0 && at(im, 37, 37).a == 0, "clipPath keeps the inside of a circle");
        const auto im2 = imageio::render_svg(R"svg(<svg width="40" height="40"><defs>
            <clipPath id="h"><path clip-rule="evenodd" d="M0 0h40v40h-40zM15 15h10v10h-10z"/></clipPath></defs>
            <g clip-path="url(#h)"><rect width="40" height="40" fill="#00f"/></g></svg>)svg");
        check(near(at(im2, 5, 5), 0, 0, 255, 255) && at(im2, 20, 20).a == 0, "clip-rule evenodd cuts a hole, on a group");
        const auto im3 = imageio::render_svg(R"svg(<svg width="40" height="40"><defs>
            <clipPath id="a"><rect width="30" height="40"/></clipPath><clipPath id="b"><rect width="40" height="30"/></clipPath></defs>
            <g clip-path="url(#a)"><rect width="40" height="40" fill="#0a0" clip-path="url(#b)"/></g></svg>)svg");
        check(near(at(im3, 10, 10), 0, 170, 0, 255) && at(im3, 35, 10).a == 0 && at(im3, 10, 35).a == 0, "nested clips intersect");
        const auto im4 = imageio::render_svg(R"svg(<svg width="40" height="40"><defs>
            <mask id="m"><rect width="40" height="20" fill="#fff"/><rect y="20" width="40" height="20" fill="#808080"/></mask></defs>
            <rect width="40" height="40" fill="#000" mask="url(#m)"/></svg>)svg");
        check(at(im4, 20, 10).a > 250 && std::abs(at(im4, 20, 30).a - 128) < 6, "mask: luminance becomes opacity");
        // a mask whose content names the mask itself is an invalid reference, not a stack of 2^48 layers
        const auto im5 = imageio::render_svg(R"svg(<svg width="40" height="40"><defs>
            <mask id="m"><rect width="40" height="40" fill="#fff" mask="url(#m)"/><rect width="40" height="40" fill="#fff" mask="url(#m)"/></mask></defs>
            <rect width="40" height="40" fill="#000" mask="url(#m)"/></svg>)svg");
        check(im5.ok() && at(im5, 20, 20).a == 0, "a self-referencing mask terminates and draws nothing");
    }
    std::printf("svg: <style> sheets\n");
    {
        const auto im = imageio::render_svg(R"svg(<svg width="40" height="10"><style><![CDATA[
            /* comment */ rect { fill: #00f } .a, .b { fill: #f00 }
            #x { fill: #0f0 } @media print { rect { fill: #000 } }
            ]]></style>
            <rect class="a" width="10" height="10" fill="#fff"/>
            <rect class="b" id="x" x="10" width="10" height="10"/>
            <rect x="20" width="10" height="10"/>
            <rect class="a" x="30" width="10" height="10" style="fill:#ff0"/></svg>)svg");
        check(near(at(im, 5, 5), 255, 0, 0, 255), "class rule beats a presentation attribute and a type rule");
        check(near(at(im, 15, 5), 0, 255, 0, 255), "id beats class");
        check(near(at(im, 25, 5), 0, 0, 255, 255), "type selector");
        check(near(at(im, 35, 5), 255, 255, 0, 255), "the element's own style wins");
    }
    std::printf("svg: exact coverage where edges share a pixel, group opacity, filters, markers\n");
    {
        // an even-odd ring 0.39px wide, its hole edge and outline in one pixel: area 0.39, not the 0.61 a mean winding folds to
        const auto ring = imageio::render_svg(R"svg(<svg width="20" height="20"><path fill-rule="evenodd" fill="#000"
            d="M24.6094 0.390625H12.8906V12.1094H24.6094V0.390625ZM12.5 0V12.5H25V0H12.5Z"/></svg>)svg");
        check(std::abs(at(ring, 12, 6).a - 100) <= 3, "even-odd ring in one pixel: coverage is the exact 0.39");
        // opacity: the last `opacity` declaration, not fill-opacity's; and a group is one layer
        const auto op = imageio::render_svg(R"svg(<svg width="20" height="20">
            <g opacity="0.5"><rect width="20" height="20" fill="#000"/><rect width="20" height="20" fill="#000"/></g></svg>)svg");
        check(std::abs(at(op, 10, 10).a - 128) <= 2, "group opacity composites the group once (not 0.75)");
        const auto op2 = imageio::render_svg(R"svg(<svg width="20" height="20"><rect width="20" height="20" style="fill-opacity:1.0;opacity:0.5"/></svg>)svg");
        check(std::abs(at(op2, 10, 10).a - 128) <= 2, "opacity after fill-opacity in style=\"\"");
        const auto both = imageio::render_svg(R"svg(<svg width="20" height="20"><rect x="5" y="5" width="10" height="10" fill="#000" stroke="#000" stroke-width="4" opacity="0.5"/></svg>)svg");
        check(std::abs(at(both, 5, 5).a - 128) <= 2, "fill and stroke overlap inside one opacity layer");
        // filters
        const auto blur = imageio::render_svg(R"svg(<svg width="40" height="40"><defs><filter id="f" x="-1" y="-1" width="3" height="3"><feGaussianBlur stdDeviation="4"/></filter></defs>
            <rect x="15" y="15" width="10" height="10" fill="#000" filter="url(#f)"/></svg>)svg");
        check(at(blur, 20, 20).a > 100 && at(blur, 20, 20).a < 200 && at(blur, 8, 20).a > 0 && at(blur, 1, 1).a < 4, "feGaussianBlur spreads and fades a square");
        const auto off = imageio::render_svg(R"svg(<svg width="40" height="20"><defs><filter id="f" x="0" y="0" width="1" height="1" filterUnits="objectBoundingBox"><feFlood flood-color="#0f0" result="g"/><feComposite in="g" in2="SourceAlpha" operator="in"/></filter></defs>
            <rect x="10" y="5" width="10" height="10" fill="#f00" filter="url(#f)"/></svg>)svg");
        check(near(at(off, 15, 10), 0, 255, 0, 255), "feFlood in SourceAlpha recolours the element");
        // markers
        const auto mk = imageio::render_svg(R"svg(<svg width="60" height="30"><defs><marker id="m" markerWidth="6" markerHeight="6" refX="3" refY="3" orient="auto"><rect width="6" height="6" fill="#f00"/></marker></defs>
            <path d="M5 15H55" stroke="#000" stroke-width="2" marker-start="url(#m)" marker-end="url(#m)"/></svg>)svg");
        check(near(at(mk, 5, 15), 255, 0, 0, 255) && near(at(mk, 55, 15), 255, 0, 0, 255) && near(at(mk, 30, 15), 0, 0, 0, 255), "marker-start and marker-end draw at the path's ends");
    }
    std::printf("svg: patterns\n");
    {
        const auto im = imageio::render_svg(R"svg(<svg width="40" height="20"><defs><pattern id="p" width="10" height="10" patternUnits="userSpaceOnUse"><rect width="5" height="10" fill="#f00"/></pattern>
            <pattern id="q" href="#p" x="2"/></defs><rect width="20" height="20" fill="url(#p)"/><rect x="20" width="20" height="20" fill="url(#q)"/></svg>)svg");
        check(near(at(im, 2, 5), 255, 0, 0, 255) && at(im, 7, 5).a == 0 && near(at(im, 12, 5), 255, 0, 0, 255), "a pattern tiles across the shape");
        check(near(at(im, 23, 5), 255, 0, 0, 255) && at(im, 21, 5).a == 0, "a pattern inherits its content through href");
    }
    std::printf("svg: text\n");
    {
        // a stand-in font: every character is a 10px-advance, 8x8 box sitting on the baseline
        imageio::set_svg_text_shaper([](std::string_view run, const imageio::SvgFont& f) {
            std::vector<imageio::SvgGlyph> out;
            for (std::size_t i = 0; i < run.size(); ++i) out.push_back({10.0f, run[i] == ' ' ? std::string() : "M0 0H8V-8H0Z"});
            (void)f;
            return out;
        });
        const auto im = imageio::render_svg(R"svg(<svg width="100" height="40">
            <text x="10" y="20" fill="#f00">ab</text>
            <text x="90" y="40" text-anchor="end" fill="#00f">a<tspan fill="#0f0" dx="5">b</tspan></text></svg>)svg");
        check(near(at(im, 14, 16), 255, 0, 0, 255) && near(at(im, 24, 16), 255, 0, 0, 255) && at(im, 19, 16).a == 0, "text: glyphs at the pen, advancing");
        check(at(im, 14, 24).a == 0, "text: the baseline is y, glyphs sit above it");
        // end-anchored: the run's right edge (a + dx 5 + b = 25) lands on x=90
        check(near(at(im, 69, 36), 0, 0, 255, 255) && near(at(im, 84, 36), 0, 255, 0, 255), "text-anchor end with a tspan and dx");
        imageio::set_svg_text_shaper(nullptr);
        const auto none = imageio::render_svg(R"svg(<svg width="10" height="10"><text x="0" y="8">a</text></svg>)svg");
        check(none.ok() && at(none, 4, 4).a == 0, "no shaper installed: text is skipped, not an error");
    }
    std::printf("svg: CSS combinators\n");
    {
        const auto im = imageio::render_svg(R"svg(<svg width="50" height="10"><style>
            g rect { fill: #f00 } g > .k { fill: #0f0 } rect[data-x] { fill: #00f } .f > rect:first-child { fill: #ff0 } g:hover rect { fill: #000 }
            </style><rect width="10" height="10"/>
            <g class="f"><rect x="40" width="10" height="10"/></g><g><rect x="10" width="10" height="10"/><g><rect class="k" x="20" width="10" height="10"/><rect data-x="1" x="30" width="10" height="10"/></g></g></svg>)svg");
        check(near(at(im, 45, 5), 255, 255, 0, 255), ":first-child");
        check(near(at(im, 15, 5), 255, 0, 0, 255), "descendant combinator");
        check(near(at(im, 25, 5), 0, 255, 0, 255), "child combinator, and the more specific rule wins");
        check(near(at(im, 35, 5), 0, 0, 255, 255), "attribute selector");
    }
    std::printf("svg: Emacs's own images render\n");
    {
        int rendered = 0, files = 0;
        const std::filesystem::path dir = "/usr/share/emacs/31.1/etc/images";
        std::error_code ec;
        for (const auto& f : std::filesystem::recursive_directory_iterator(dir, ec)) {
            if (f.path().extension() != ".svg") continue;
            ++files;
            const auto im = imageio::render_svg(slurp(f.path()), 64, 0);
            bool any = false;
            for (std::size_t i = 3; im.ok() && i < im.rgba.size(); i += 4) any |= im.rgba[i] != 0;
            rendered += any;
        }
        std::printf("    %d of %d etc/images SVGs drew something\n", rendered, files);
        check(files == 0 || rendered * 10 >= files * 9, "90% of Emacs's SVGs draw");
    }
    std::printf("svg: hostile input renders or rejects, never crashes\n");
    {
        check(imageio::svg_detail::colour("red", {}).has_value() && imageio::svg_detail::colour("red", {})->g == 0 &&
              imageio::svg_detail::colour("Tan", {})->r > 0.8f && !imageio::svg_detail::colour("nosuch", {}),
              "named colours: red is not darkred's tail");
        check(!imageio::render_svg("").ok() && !imageio::render_svg("<html/>").ok(), "not SVG: rejected");
        std::mt19937 rng(7);
        const std::string base = R"svg(<svg viewBox="0 0 10 10"><path d="M1 1 C 2 9 9 2 9 9 A 3 4 30 1 0 2 5 Z" fill="url(#g)" stroke="red" stroke-dasharray="1 2"/><linearGradient id="g" href="#g"><stop offset="0.5" stop-color="red"/></linearGradient><use href="#u" id="u"/></svg>)svg";
        for (int i = 0; i < 400; ++i) {
            std::string s = base;
            for (int k = 0; k < 6; ++k) s[rng() % s.size()] = static_cast<char>(rng() % 128);
            if (i % 3 == 0) s.resize(rng() % s.size());
            (void)imageio::render_svg(s, 32, 32);
        }
        check(true, "400 corrupted documents survived");
        const std::string rich = R"svg(<svg viewBox="0 0 20 20"><style>.a{fill:red;opacity:.5} #p{stroke:blue}</style><defs>
            <filter id="f"><feGaussianBlur stdDeviation="2"/><feOffset dx="1"/><feColorMatrix type="saturate" values="0"/><feMorphology radius="1"/><feComposite operator="arithmetic" k1="1"/></filter>
            <marker id="m" markerWidth="3" markerHeight="3" orient="auto"><path d="M0 0L3 1.5L0 3z"/></marker>
            <pattern id="t" width="4" height="4" patternUnits="userSpaceOnUse"><circle r="1" cx="2" cy="2"/></pattern></defs>
            <g filter="url(#f)" class="a"><path id="p" d="M2 2 L10 3 A4 4 0 0 1 15 15" marker-mid="url(#m)" marker-end="url(#m)" fill="url(#t)"/></g>
            <text x="1 2 3" y="9" dx="1" text-anchor="middle">hi <tspan>there</tspan></text></svg>)svg";
        imageio::set_svg_text_shaper([](std::string_view run, const imageio::SvgFont&) {
            std::vector<imageio::SvgGlyph> out;
            for (std::size_t i = 0; i < run.size(); ++i) out.push_back({5.0f, "M0 0H4V-4H0Z"});
            return out;
        });
        for (int i = 0; i < 600; ++i) {
            std::string s = rich;
            for (int k = 0; k < 8; ++k) s[rng() % s.size()] = static_cast<char>(32 + rng() % 95);
            if (i % 4 == 0) s.resize(rng() % s.size());
            (void)imageio::render_svg(s, 40, 40);
        }
        imageio::set_svg_text_shaper(nullptr);
        check(imageio::render_svg(rich, 40, 40).ok(), "600 corrupted filter / marker / pattern / text documents survived");
    }
    std::printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
