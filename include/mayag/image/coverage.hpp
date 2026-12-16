#pragma once
// mayag::typo — exact analytic coverage: an 8-bit Bitmap, curve flattening
// and the signed-area scanline Rasterizer.
//
// Pure geometry with no font knowledge, so it lives in the image layer: the
// glyph rasteriser (font/raster.hpp) and the SVG renderer (image/svg.hpp)
// both draw through it. The names stay in mayag::typo, where they started.
//
// The coverage rasteriser is a signed-area accumulator (the approach FreeType
// and font-rs use): walk each edge once, deposit its exact area contribution
// into a scanline accumulator, then prefix-sum. It is O(edges + pixels), has
// no sorting, no active-edge list, and no per-scanline allocation.

#include "../core/geometry.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace mayag::typo {

// ════════════════════════════════════════════════════════════════════════
// Bitmap
// ════════════════════════════════════════════════════════════════════════

/// An 8-bit single-channel image. Coverage bitmaps and SDFs both live here.
struct Bitmap {
    std::vector<std::uint8_t> pixels;
    int width  = 0;
    int height = 0;

    Bitmap() = default;
    Bitmap(int w, int h) : pixels(static_cast<std::size_t>(std::max(w, 0)) * std::max(h, 0), 0),
                           width{std::max(w, 0)}, height{std::max(h, 0)} {}

    [[nodiscard]] bool empty() const noexcept { return width <= 0 || height <= 0; }

    [[nodiscard]] std::uint8_t at(int x, int y) const noexcept {
        if (x < 0 || y < 0 || x >= width || y >= height) return 0;
        return pixels[static_cast<std::size_t>(y) * width + x];
    }
    void set(int x, int y, std::uint8_t v) noexcept {
        if (x < 0 || y < 0 || x >= width || y >= height) return;
        pixels[static_cast<std::size_t>(y) * width + x] = v;
    }

    /// Bilinear sample in normalised [0,1] coordinates — how the atlas is
    /// read back during rendering.
    [[nodiscard]] float sample(float u, float v) const noexcept {
        if (empty()) return 0.0f;
        const float fx = num::clamp(u * static_cast<float>(width)  - 0.5f, 0.0f,
                                    static_cast<float>(width  - 1));
        const float fy = num::clamp(v * static_cast<float>(height) - 0.5f, 0.0f,
                                    static_cast<float>(height - 1));
        const int x0 = static_cast<int>(fx), y0 = static_cast<int>(fy);
        const int x1 = std::min(x0 + 1, width - 1), y1 = std::min(y0 + 1, height - 1);
        const float tx = fx - static_cast<float>(x0), ty = fy - static_cast<float>(y0);

        const float a = num::lerp(at(x0, y0) / 255.0f, at(x1, y0) / 255.0f, tx);
        const float b = num::lerp(at(x0, y1) / 255.0f, at(x1, y1) / 255.0f, tx);
        return num::lerp(a, b, ty);
    }
};

// ════════════════════════════════════════════════════════════════════════
// Curve flattening
// ════════════════════════════════════════════════════════════════════════

namespace detail {

/// Subdivision count for a quadratic, from its flatness. Using the control
/// polygon's deviation rather than a fixed count means a nearly-straight
/// curve costs 1 segment and a tight bowl costs as many as it needs.
[[nodiscard]] inline int quad_steps(Vec2 p0, Vec2 c, Vec2 p1, float tolerance) {
    const Vec2 d = p0 - c * 2.0f + p1;          // second difference
    const float dev = d.length();
    if (dev <= tolerance * 4.0f) return 1;
    // Error of n-segment approximation ~ dev / (8 n^2)
    const int n = static_cast<int>(std::ceil(std::sqrt(dev / (8.0f * tolerance))));
    return num::clamp(n, 1, 64);
}

[[nodiscard]] inline int cubic_steps(Vec2 p0, Vec2 c0, Vec2 c1, Vec2 p1, float tolerance) {
    const Vec2 d0 = p0 - c0 * 2.0f + c1;
    const Vec2 d1 = c0 - c1 * 2.0f + p1;
    const float dev = std::max(d0.length(), d1.length());
    if (dev <= tolerance * 4.0f) return 1;
    const int n = static_cast<int>(std::ceil(std::sqrt(dev * 3.0f / (4.0f * tolerance))));
    return num::clamp(n, 1, 96);
}

[[nodiscard]] constexpr Vec2 quad_at(Vec2 p0, Vec2 c, Vec2 p1, float t) noexcept {
    const float mt = 1.0f - t;
    return p0 * (mt * mt) + c * (2.0f * mt * t) + p1 * (t * t);
}

[[nodiscard]] constexpr Vec2 cubic_at(Vec2 p0, Vec2 c0, Vec2 c1, Vec2 p1, float t) noexcept {
    const float mt = 1.0f - t;
    return p0 * (mt * mt * mt) + c0 * (3.0f * mt * mt * t) +
           c1 * (3.0f * mt * t * t) + p1 * (t * t * t);
}

}  // namespace detail

// ════════════════════════════════════════════════════════════════════════
// Analytic coverage rasteriser
// ════════════════════════════════════════════════════════════════════════

/// Exact-area scanline fill.
///
/// The idea: for each edge, walk the pixels it crosses and accumulate two
/// quantities per pixel — the signed AREA it covers within that pixel, and
/// the signed HEIGHT it contributes to everything to its right. A prefix sum
/// along each scanline then turns those into exact coverage, because the
/// winding contribution of an edge to all pixels right of it is constant.
///
/// This yields the true analytic area, not an approximation, and touches each
/// pixel a bounded number of times.
///
/// One caveat: the prefix sum is the AVERAGE winding over a pixel, and the
/// fill rule is not linear — where several edges cross a single pixel
/// (an even-odd hole 0.4px inside its outline, stroke joins overlapping,
/// self-intersections) the average folds to the wrong coverage. With
/// `exact` set the rasteriser keeps its edges, flags those pixels, and
/// re-solves them from 16 sub-scanlines (each solved exactly across x, with
/// the fill rule applied to the real winding), which is exact for straight
/// edges. Glyphs leave it off; they never need it.
class Rasterizer {
  public:
    Rasterizer(int width, int height, bool exact = false)
        : w_{std::max(width, 0)}, h_{std::max(height, 0)},
          acc_(static_cast<std::size_t>(w_ + 1) * std::max(h_, 0), 0.0f), exact_{exact} {
        if (exact_) {
            cnt_.assign(static_cast<std::size_t>(w_) * h_, 0);
            abs_.assign(static_cast<std::size_t>(w_) * h_, 0.0f);
        }
    }

    /// Deposit one line segment. Coordinates are in pixel space with the
    /// origin at the bitmap's top-left, y increasing downward.
    void add_edge(Vec2 p0, Vec2 p1) {
        if (p0.y == p1.y) return;                 // horizontal edges contribute nothing

        float dir = 1.0f;
        if (p0.y > p1.y) { std::swap(p0, p1); dir = -1.0f; }
        if (exact_) edges_.push_back({p0.x, p0.y, p1.x, p1.y, dir});

        // Clip vertically to the bitmap. Edges above the top still matter for
        // winding, so we clamp rather than discard, preserving the crossing.
        const float y_top = std::max(p0.y, 0.0f);
        const float y_bot = std::min(p1.y, static_cast<float>(h_));
        if (y_top >= y_bot) return;

        const float dxdy = (p1.x - p0.x) / (p1.y - p0.y);

        int y = static_cast<int>(std::floor(y_top));
        float y_cursor = y_top;
        float x_cursor = p0.x + (y_top - p0.y) * dxdy;

        while (y_cursor < y_bot && y < h_) {
            const float y_next = std::min(static_cast<float>(y + 1), y_bot);
            const float dy     = y_next - y_cursor;
            if (dy <= 0.0f) { ++y; y_cursor = static_cast<float>(y); continue; }

            const float x_next = x_cursor + dy * dxdy;
            scanline_span(y, x_cursor, x_next, dy * dir);

            x_cursor = x_next;
            y_cursor = y_next;
            ++y;
        }
    }

    void add_edges(const std::vector<std::pair<Vec2, Vec2>>& edges) {
        for (const auto& [a, b] : edges) add_edge(a, b);
    }

    /// Resolve accumulated area into a coverage bitmap using the NON-ZERO
    /// winding rule (what TrueType and CFF both specify), or with `even_odd`
    /// the EVEN-ODD rule (SVG and PostScript's eofill): winding folded mod 2.
    [[nodiscard]] Bitmap resolve(bool even_odd = false) const {
        Bitmap bmp = resolve_fast(even_odd);
        if (exact_) refine(bmp, even_odd);
        return bmp;
    }

  private:
    struct Edge { float x0, y0, x1, y1, dir; };   // y0 < y1

    void touch(int ix, int y, float height) {
        if (!exact_ || ix < 0 || ix >= w_) return;
        const std::size_t i = static_cast<std::size_t>(y) * w_ + ix;
        if (cnt_[i] < 255) ++cnt_[i];
        abs_[i] += std::fabs(height);
    }

    /// Re-solve every pixel where more than a full row-height of edge crosses
    /// it (so the winding can take several values inside it).
    void refine(Bitmap& bmp, bool even_odd) const {
        constexpr int S = 16;
        std::vector<char> flagged(static_cast<std::size_t>(h_), 0);
        bool any = false;
        for (int y = 0; y < h_; ++y)
            for (int x = 0; x < w_; ++x) {
                const std::size_t i = static_cast<std::size_t>(y) * w_ + x;
                if (cnt_[i] >= 2 && abs_[i] > 1.001f) { flagged[y] = 1; any = true; break; }
            }
        if (!any) return;
        std::vector<std::vector<int>> rows(static_cast<std::size_t>(h_));
        for (std::size_t e = 0; e < edges_.size(); ++e) {
            const int a = std::max(0, static_cast<int>(std::floor(edges_[e].y0)));
            const int b = std::min(h_ - 1, static_cast<int>(std::floor(edges_[e].y1)));
            for (int y = a; y <= b; ++y)
                if (flagged[y]) rows[y].push_back(static_cast<int>(e));
        }
        std::vector<float> cov(static_cast<std::size_t>(w_ + 2)), dif(static_cast<std::size_t>(w_ + 2));
        std::vector<std::pair<float, float>> xs;
        for (int y = 0; y < h_; ++y) {
            if (!flagged[y]) continue;
            std::fill(cov.begin(), cov.end(), 0.0f);
            std::fill(dif.begin(), dif.end(), 0.0f);
            for (int j = 0; j < S; ++j) {
                const float sy = static_cast<float>(y) + (static_cast<float>(j) + 0.5f) / S;
                xs.clear();
                for (const int e : rows[y]) {
                    const Edge& d = edges_[e];
                    if (sy < d.y0 || sy >= d.y1) continue;
                    xs.emplace_back(d.x0 + (sy - d.y0) * (d.x1 - d.x0) / (d.y1 - d.y0), d.dir);
                }
                std::sort(xs.begin(), xs.end());
                int wind = 0;
                for (std::size_t k = 0; k + 1 < xs.size(); ++k) {
                    wind += xs[k].second > 0 ? 1 : -1;
                    if (even_odd ? (wind & 1) == 0 : wind == 0) continue;
                    const float a = std::clamp(xs[k].first, 0.0f, static_cast<float>(w_));
                    const float b = std::clamp(xs[k + 1].first, 0.0f, static_cast<float>(w_));
                    if (b <= a) continue;
                    const int ia = static_cast<int>(a), ib = static_cast<int>(b);
                    if (ia == ib) cov[ia] += b - a;
                    else {
                        cov[ia] += static_cast<float>(ia + 1) - a;
                        cov[ib] += b - static_cast<float>(ib);
                        dif[ia + 1] += 1.0f;
                        dif[ib] -= 1.0f;
                    }
                }
            }
            float run = 0.0f;
            for (int x = 0; x < w_; ++x) {
                run += dif[x];
                const std::size_t i = static_cast<std::size_t>(y) * w_ + x;
                if (!(cnt_[i] >= 2 && abs_[i] > 1.001f)) continue;
                const float c = num::saturate((cov[x] + run) / S);
                bmp.pixels[i] = static_cast<std::uint8_t>(c * 255.0f + 0.5f);
            }
        }
    }

  public:
    [[nodiscard]] Bitmap resolve_fast(bool even_odd) const {
        Bitmap bmp{w_, h_};
        for (int y = 0; y < h_; ++y) {
            const float* row = &acc_[static_cast<std::size_t>(y) * (w_ + 1)];
            float running = 0.0f;
            for (int x = 0; x < w_; ++x) {
                running += row[x];
                // |winding| clamped to 1 is the non-zero rule; overlapping
                // contours of the same direction do not double-darken.
                float cov;
                if (even_odd) {
                    const float f = std::fmod(std::fabs(running), 2.0f);
                    cov = f > 1.0f ? 2.0f - f : f;
                } else {
                    cov = num::saturate(std::fabs(running));
                }
                bmp.pixels[static_cast<std::size_t>(y) * w_ + x] =
                    static_cast<std::uint8_t>(cov * 255.0f + 0.5f);
            }
        }
        return bmp;
    }

  private:
    /// Distribute one edge's contribution across the pixels it crosses within
    /// a single scanline. `height` is the signed vertical extent covered.
    void scanline_span(int y, float x0, float x1, float height) {
        if (height == 0.0f) return;
        if (x1 < x0) std::swap(x0, x1);

        float* row = &acc_[static_cast<std::size_t>(y) * (w_ + 1)];

        // Fully left of the bitmap: the whole height applies to every pixel.
        if (x1 <= 0.0f) { row[0] += height; return; }
        // Fully right: contributes nothing visible.
        if (x0 >= static_cast<float>(w_)) return;

        x0 = std::max(x0, 0.0f);
        x1 = std::min(x1, static_cast<float>(w_));

        const int ix0 = static_cast<int>(x0);
        const int ix1 = static_cast<int>(std::min(x1, static_cast<float>(w_ - 1)));

        if (ix0 == ix1) {
            // The span stays inside one pixel: split the height between this
            // pixel (by the area to its right) and the next.
            const float mid = (x0 + x1) * 0.5f;
            const float right_frac = static_cast<float>(ix0 + 1) - mid;
            touch(ix0, y, height);
            row[ix0]     += height * right_frac;
            row[ix0 + 1] += height * (1.0f - right_frac);
            return;
        }

        // The span crosses pixel boundaries: distribute proportionally to the
        // horizontal extent within each pixel.
        const float inv_dx = 1.0f / (x1 - x0);

        // First (partial) pixel.
        const float first_edge = static_cast<float>(ix0 + 1);
        const float first_frac = (first_edge - x0) * inv_dx;
        const float first_mid  = (x0 + first_edge) * 0.5f;
        float carried = height * first_frac;
        touch(ix0, y, carried);
        row[ix0]     += carried * (first_edge - first_mid);
        row[ix0 + 1] += carried * (1.0f - (first_edge - first_mid));

        // Interior pixels, each fully spanned.
        for (int x = ix0 + 1; x < ix1; ++x) {
            const float frac = inv_dx;   // exactly one pixel of width
            carried = height * frac;
            touch(x, y, carried);
            row[x]     += carried * 0.5f;
            row[x + 1] += carried * 0.5f;
        }

        // Last (partial) pixel.
        const float last_edge = static_cast<float>(ix1);
        const float last_frac = (x1 - last_edge) * inv_dx;
        const float last_mid  = (last_edge + x1) * 0.5f;
        carried = height * last_frac;
        touch(ix1, y, carried);
        const float right_frac = static_cast<float>(ix1 + 1) - last_mid;
        row[ix1]     += carried * right_frac;
        row[ix1 + 1] += carried * (1.0f - right_frac);
    }

    int                w_ = 0;
    int                h_ = 0;
    std::vector<float> acc_;   ///< (w+1) per row: the extra column absorbs spill
    bool               exact_ = false;
    std::vector<std::uint8_t> cnt_;   ///< edge spans per pixel (exact mode)
    std::vector<float> abs_;          ///< their summed |height| per pixel
    std::vector<Edge>  edges_;
};

}  // namespace mayag::typo
