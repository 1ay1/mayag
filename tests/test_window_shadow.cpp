// tests/test_window_shadow.cpp -- our window shadow is the system's
//
// platform/window_shadow.hpp stands in for the shadow macOS works out anew
// on every frame. What it must keep: the profile measured on the system's
// (alpha of black, going out from the middle of each edge), nothing under the
// window, nothing left at the picture's own border, and one middle pixel that
// can be stretched to any window size.

#include <mayag/platform/window_shadow.hpp>

#include <cmath>
#include <cstdio>
#include <string>

namespace {
int fails = 0;
void ok(bool c, const std::string& what) {
    std::printf("  %s  %s\n", c ? "ok  " : "FAIL", what.c_str());
    if (!c) ++fails;
}
}  // namespace

int main() {
    using mayag::platform::WindowShadow;
    for (const float scale : {1.0f, 2.0f})
        for (const float radius : {0.0f, 14.0f}) {
            const auto img = WindowShadow::image(radius, scale);
            const int n = img.side, mid = n / 2, m = static_cast<int>(std::lround(WindowShadow::margin * scale));
            const auto alpha = [&](int x, int y) { return static_cast<float>(img.rgba[(static_cast<std::size_t>(y) * static_cast<std::size_t>(n) + static_cast<std::size_t>(x)) * 4 + 3]) / 255.0f; };
            const std::string at = " (radius " + std::to_string(static_cast<int>(radius)) + ", " + std::to_string(static_cast<int>(scale)) + "x)";
            ok(n % 2 == 1 && img.rgba.size() == static_cast<std::size_t>(n) * static_cast<std::size_t>(n) * 4, "one middle pixel to stretch" + at);

            // the system's, read off a 2x capture over white: pt out from the edge, then top, side, bottom
            constexpr float seen[][4] = {{1.75f, 0.071f, 0.125f, 0.184f}, {4.75f, 0.039f, 0.082f, 0.137f}, {7.75f, 0.020f, 0.047f, 0.094f},
                                         {10.75f, 0.008f, 0.024f, 0.059f}, {13.75f, 0.004f, 0.012f, 0.031f}};
            float worst = 0.0f;
            for (const auto& s : seen) {
                const int out = static_cast<int>(std::floor(s[0] * scale));
                worst = std::max({worst, std::abs(alpha(mid, m - 1 - out) - s[1]), std::abs(alpha(m - 1 - out, mid) - s[2]),
                                  std::abs(alpha(n - m + out, mid) - s[2]), std::abs(alpha(mid, n - m + out) - s[3])});
            }
            ok(worst < 0.02f, "the system's falloff on all four sides, within " + std::to_string(worst) + at);

            float inside = 0.0f, border = 0.0f;
            const int r = static_cast<int>(std::ceil(radius * scale));
            for (int y = 0; y < n; ++y)
                for (int x = 0; x < n; ++x) {
                    const bool in = x >= m && x < n - m && y >= m && y < n - m;
                    const bool corner = (x < m + r || x >= n - m - r) && (y < m + r || y >= n - m - r);
                    if (in && !corner) inside = std::max(inside, alpha(x, y));
                    if (x == 0 || y == 0 || x == n - 1 || y == n - 1) border = std::max(border, alpha(x, y));
                }
            ok(inside == 0.0f, "nothing under the window" + at);
            ok(border <= 1.0f / 255.0f, "faded out by the picture's border" + at);
        }
    std::printf(fails ? "FAIL\n" : "PASS\n");
    return fails ? 1 : 0;
}
