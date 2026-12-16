// ft_compare FONT [sizes...] -- mayag's glyph coverage against FreeType's.
//
// Renders every cmap glyph of Basic Latin, Latin-1 and the box/block ranges
// that the font covers with mayag's rasteriser and with FreeType's smooth
// rasteriser (FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP, outline at the same
// ppem), places both on the glyph's pen origin, and prints the error:
// mean / worst absolute coverage difference (0-255) and the share of glyphs
// whose worst pixel differs by more than 2/255.
//
// Both are exact-area unhinted rasterisers, so they should agree to rounding;
// a larger difference is a real defect in one of them (an outline decoder, a
// composite transform, a winding rule), not a matter of taste.
//
//   clang++ -std=gnu++26 -O2 -Iinclude -Ithird_party/jaal/include \
//       $(pkg-config --cflags --libs freetype2) tools/ft_compare.cpp -o /tmp/ft_compare
#include <mayag/font/font.hpp>
#include <mayag/font/raster.hpp>

#include <ft2build.h>
#include FT_FREETYPE_H

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    using namespace mayag::typo;
    if (argc < 2) { std::fprintf(stderr, "usage: ft_compare FONT [size...]\n"); return 2; }
    std::vector<float> sizes;
    for (int i = 2; i < argc; ++i) sizes.push_back(static_cast<float>(std::atof(argv[i])));
    if (sizes.empty()) sizes = {9, 12, 13, 16, 24, 48};

    const float tol = std::getenv("FT_TOL") ? static_cast<float>(std::atof(std::getenv("FT_TOL"))) : 0.02f;   // mayag's flattening, px (font.hpp)
    auto face = Face::from_file(argv[1], 0);
    if (!face) { std::fprintf(stderr, "mayag cannot open %s\n", argv[1]); return 1; }
    FT_Library lib{};
    FT_Face ft{};
    if (FT_Init_FreeType(&lib) || FT_New_Face(lib, argv[1], 0, &ft)) {
        std::fprintf(stderr, "FreeType cannot open %s\n", argv[1]);
        return 1;
    }

    std::vector<char32_t> cps;
    for (char32_t c = 0x21; c < 0x7f; ++c) cps.push_back(c);
    for (char32_t c = 0xa1; c < 0x100; ++c) cps.push_back(c);
    for (char32_t c = 0x2500; c < 0x2600; ++c) cps.push_back(c);

    std::printf("%-8s %7s %9s %9s %9s\n", "size", "glyphs", "mean", "worst", ">2/255");
    int bad_total = 0;
    for (const float size : sizes) {
        FT_Set_Char_Size(ft, 0, static_cast<FT_F26Dot6>(size * 64.0f), 72, 72);   // ppem == size
        double sum = 0;
        long px = 0;
        int n = 0, over = 0, worst_all = 0;
        char32_t worst_cp = 0;
        double ink_worst = 0, ink_sum = 0;
        for (const char32_t cp : cps) {
            const std::uint16_t gid = face->glyph_for(cp);
            if (gid == 0) continue;
            if (FT_Load_Glyph(ft, FT_Get_Char_Index(ft, cp), FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP)) continue;
            if (FT_Render_Glyph(ft->glyph, FT_RENDER_MODE_NORMAL)) continue;
            const FT_Bitmap& fb = ft->glyph->bitmap;
            const auto mine = mayag::typo::rasterize(face->outline(gid), face->scale_for(size), 0, tol);
            if (fb.width == 0 && mine.bitmap.empty()) continue;

            // Both on a canvas anchored at the pen origin (x right, y DOWN).
            const int fx = ft->glyph->bitmap_left, fy = -ft->glyph->bitmap_top;
            const int mx = static_cast<int>(mine.offset.x), my = static_cast<int>(mine.offset.y);
            const int x0 = std::min(fx, mx), y0 = std::min(fy, my);
            const int x1 = std::max(fx + static_cast<int>(fb.width), mx + mine.bitmap.width);
            const int y1 = std::max(fy + static_cast<int>(fb.rows), my + mine.bitmap.height);
            int worst = 0;
            double ink_a = 0, ink_b = 0;
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x) {
                    int a = 0;
                    if (x >= fx && x < fx + static_cast<int>(fb.width) && y >= fy && y < fy + static_cast<int>(fb.rows))
                        a = fb.buffer[static_cast<std::size_t>(y - fy) * static_cast<std::size_t>(fb.pitch) + static_cast<std::size_t>(x - fx)];
                    const int b = mine.bitmap.at(x - mx, y - my);
                    const int d = std::abs(a - b);
                    ink_a += a; ink_b += b;
                    sum += d;
                    ++px;
                    worst = std::max(worst, d);
                }
            if (const char* dump = std::getenv("FT_DUMP"); dump && static_cast<char32_t>(std::strtoul(dump, nullptr, 16)) == cp) {
                std::printf("U+%04X size %g  ft offset %d,%d (%ux%u)  mayag offset %d,%d (%dx%d)\n", static_cast<unsigned>(cp), static_cast<double>(size),
                            fx, fy, fb.width, fb.rows, mx, my, mine.bitmap.width, mine.bitmap.height);
                for (int y = y0; y < y1; ++y) {
                    for (int x = x0; x < x1; ++x) {
                        int a = 0;
                        if (x >= fx && x < fx + static_cast<int>(fb.width) && y >= fy && y < fy + static_cast<int>(fb.rows))
                            a = fb.buffer[static_cast<std::size_t>(y - fy) * static_cast<std::size_t>(fb.pitch) + static_cast<std::size_t>(x - fx)];
                        std::printf(" %3d/%-3d", a, static_cast<int>(mine.bitmap.at(x - mx, y - my)));
                    }
                    std::printf("\n");
                }
            }
            ++n;
            if (ink_a > 0) { const double e = std::fabs(ink_a - ink_b) / ink_a * 100.0; if (std::getenv("FT_LIST") && e > 3.0) std::printf("   U+%04X ink %.1f%% (ft %.0f mayag %.0f)\n", static_cast<unsigned>(cp), e, ink_a, ink_b); ink_worst = std::max(ink_worst, e); ink_sum += e; }
            if (worst > 2) ++over;
            if (worst > worst_all) { worst_all = worst; worst_cp = cp; }
        }
        std::printf("%-8g %7d %9.4f %9d %9d   ink error mean %.3f%% worst %.2f%%   (worst pixel at U+%04X)\n", static_cast<double>(size), n,
                    px ? sum / static_cast<double>(px) : 0.0, worst_all, over, n ? ink_sum / n : 0.0, ink_worst, static_cast<unsigned>(worst_cp));
        bad_total += over;
    }
    FT_Done_Face(ft);
    FT_Done_FreeType(lib);
    return bad_total == 0 ? 0 : 3;
}
