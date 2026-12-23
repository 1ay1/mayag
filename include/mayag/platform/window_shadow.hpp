#pragma once
// mayag/platform/window_shadow.hpp
//
// The shadow macOS puts around a borderless window, drawn by us.
//
// The system derives a see-through window's shadow from its pixels, again on
// every frame presented. On an M1 that was the dearest part of a 960x600 pt
// window with one cell changing 60 times a second: 860 mW of GPU with the
// system's shadow, 320 with the same shadow drawn once into a still window
// underneath (macos_window.hpp puts it there).
//
// Measured on macOS 27 (the same for a key window and any other): a gaussian
// of 8 pt sigma, 29% black, 4 pt down; outside the edge a dark rim, one pixel
// and a trace of a second; inside it a light one, 1 pt.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace mayag::platform {

struct WindowShadow {
    static constexpr float sigma   = 8.0f;    ///< pt
    static constexpr float opacity = 0.29f;
    static constexpr float drop    = 4.0f;    ///< pt, downwards
    static constexpr float margin  = 32.0f;   ///< pt past the window on every side: past there it is nothing
    static constexpr float rim[2]  = {0.85f, 0.178f};   ///< black, the first pixel past the edge and the second
    static constexpr float glint   = 0.098f;            ///< white, the 1 pt inside it

    /// The soft part: a square of premultiplied RGBA8 (black: only alpha is
    /// set), top row first, to be stretched about its middle pixel: whatever
    /// the window's size, its corners and edges are these. The rims are thin
    /// enough to show a corner cut a hair differently, so the layers that
    /// cut the window's draw those.
    struct Image { int side = 0; std::vector<std::uint8_t> rgba; };

    /// `radius`: the window's corners, pt. `scale`: pixels to a point.
    [[nodiscard]] static Image image(float radius, float scale) {
        const float r = std::max(radius, 0.0f) * scale, s = sigma * scale;
        const int m = static_cast<int>(std::lround(margin * scale));
        const int down = static_cast<int>(std::lround(drop * scale));
        const int reach = static_cast<int>(std::ceil(3.5f * s));
        // from the edge in, until neither corner nor blur is felt
        const int n = 2 * (m + static_cast<int>(std::ceil(r)) + reach + down) + 1;
        const auto at = [n](int x, int y) { return static_cast<std::size_t>(y) * static_cast<std::size_t>(n) + static_cast<std::size_t>(x); };
        // how much of a pixel the window covers
        const float mid = static_cast<float>(n) * 0.5f, half = mid - static_cast<float>(m);
        const auto cover = [&](int x, int y) {
            const float qx = std::abs(static_cast<float>(x) + 0.5f - mid) - half + r, qy = std::abs(static_cast<float>(y) + 0.5f - mid) - half + r;
            const float d = std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - r;
            return std::clamp(0.5f - d, 0.0f, 1.0f);
        };
        std::vector<float> a(static_cast<std::size_t>(n) * static_cast<std::size_t>(n)), b(a.size());
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) a[at(x, y)] = cover(x, y - down);
        // the gaussian, one axis and then the other
        std::vector<float> k(static_cast<std::size_t>(reach) + 1);
        float sum = 0.0f;
        for (int i = 0; i <= reach; ++i) {
            k[static_cast<std::size_t>(i)] = std::exp(-0.5f * static_cast<float>(i * i) / (s * s));
            sum += (i == 0 ? 1.0f : 2.0f) * k[static_cast<std::size_t>(i)];
        }
        for (float& v : k) v /= sum;
        // left and right are the same, so half of each row is enough; and
        // before the first pass most rows are the one above them
        const auto pass = [&](const std::vector<float>& from, std::vector<float>& to, bool across) {
            for (int y = 0; y < n; ++y) {
                const auto row = [&](auto& v, int i) { return v.begin() + static_cast<std::ptrdiff_t>(at(0, i)); };
                if (across && y > 0 && std::equal(row(from, y), row(from, y) + n, row(from, y - 1))) {
                    std::copy_n(row(to, y - 1), n, row(to, y));
                    continue;
                }
                for (int x = 0; x <= n / 2; ++x) {
                    const int here = across ? x : y;
                    float v = 0.0f;
                    for (int p = std::max(here - reach, 0); p <= std::min(here + reach, n - 1); ++p)
                        v += k[static_cast<std::size_t>(std::abs(p - here))] * from[across ? at(p, y) : at(x, p)];
                    to[at(x, y)] = to[at(n - 1 - x, y)] = v;
                }
            }
        };
        pass(a, b, true);
        pass(b, a, false);
        Image out{n, std::vector<std::uint8_t>(a.size() * 4, 0)};
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x)   // nothing under the window itself: it is see-through
                out.rgba[at(x, y) * 4 + 3] = static_cast<std::uint8_t>(std::lround(std::clamp(opacity * a[at(x, y)] * (1.0f - cover(x, y)), 0.0f, 1.0f) * 255.0f));
        return out;
    }
};

}  // namespace mayag::platform
