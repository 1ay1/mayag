// tests/test_svg.cpp — mayag's SVG renderer: known pixels, then real files,
// then hostile input (it must render what it can and never crash).

#include <mayag/image/svg.hpp>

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
    }
    std::printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
