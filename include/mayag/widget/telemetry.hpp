#pragma once
// mayag::widget telemetry -- instruments for live data
//
//   area_chart(t, {.series = {{cpu, t.accent}}, .capacity = 120})
//                         a time series, newest sample at the right edge
//   sparkline(t, values, t.accent)            the same chart in a row's height
//   ring_gauge(t, 0.62f, {.value = "62%", .label = "CPU"})
//                         a 270-degree dial, open at the bottom
//   meter(t, 0.4f)                            a horizontal level
//   stacked_meter(t, {{0.4f, a}, {0.2f, b}})  parts of a whole, on one track
//   heat_cells(t, loads, {.columns = 8})      one cell per core / disk / queue
//   heat(t, v)                                the 0..1 -> colour ramp they share
//
// Every one is draw-only and a pure function of its props. The chart, the
// dial and the cells are ONE canvas node each -- a 120-sample series is a few
// hundred instances in one batch, not 120 nodes -- and they fill whatever box
// layout gives them, so a card decides their width.
//
// How they look the way they do, with the shapes the kernel has:
//   * an area is a run of quads in an OPAQUE colour (the series mixed into
//     the surface), each overlapping the next by a hair, so the seams between
//     them can't show. A gradient of the surface colour over it, clear at the
//     top and nearly solid at the baseline, makes the area fade toward the
//     axis -- the area reads as volume, the line stays the data.
//   * the line is capsules (exact round caps), so its joints are smooth at
//     any angle, drawn after the fade so it stays crisp.
//   * a dial is capsules along the arc, its colour walking from a quiet tint
//     at the start to the full tone at the needle, with a lit cap on the end.

#include "../dsl/dsl.hpp"
#include "../render/draw_list.hpp"
#include "../render/painter.hpp"
#include "../style/theme.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace mayag::dsl {

// ── the shared colour ramp ──────────────────────────────────────────────────────

/// A load (0..1) as a colour: the accent while there is headroom, through the
/// warning colour, to danger as it saturates. One ramp for every instrument,
/// so 90% means the same red on a dial, a core cell and a meter.
[[nodiscard]] inline Color<Srgb> heat(const Theme& t, float v) {
    v = num::saturate(v);
    if (v <= 0.55f) return t.accent;
    if (v <= 0.80f) return mix(t.accent, t.warning, (v - 0.55f) / 0.25f);
    return mix(t.warning, t.danger, num::min((v - 0.80f) / 0.15f, 1.0f));
}

namespace telemetry_detail {

/// The device scale of the canvas being painted (1 outside a paint).
[[nodiscard]] inline float dpi_of(const DrawList& dl) {
    const auto* cx = static_cast<const render::CanvasContext*>(dl.canvas_context());
    return cx != nullptr && cx->dpi > 0.0f ? cx->dpi : 1.0f;
}

/// A canvas node that owns its payload and fills its parent.
template <class P>
[[nodiscard]] inline Node fill_canvas(CanvasFn fn, std::shared_ptr<const P> payload) {
    Style s;
    s.layout.width = pct(100.0f);
    s.layout.height = pct(100.0f);
    return Node::make_canvas(fn, std::shared_ptr<const void>(std::move(payload)), std::move(s));
}

/// A vertical fade of `c`: clear at the top of `r`, `alpha` at the bottom
/// (or the other way up when `down` is false).
inline void fade(DrawList& dl, const Rect& r, Color<Srgb> c, float alpha, bool down) {
    if (r.size.x <= 0.0f || r.size.y <= 0.0f) return;
    Fill f;
    f.kind = FillKind::linear_gradient;
    f.stops[0] = {0.0f, c.fade(down ? 0.0f : alpha)};
    f.stops[1] = {1.0f, c.fade(down ? alpha : 0.0f)};
    f.stop_count = 2;
    f.from = {0.0f, 0.0f};
    f.to = {0.0f, 1.0f};
    // one colour fading in alpha: a perceptual interpolation would pass the
    // premultiplied ends through a darker middle, a band across the chart
    f.interpolate_srgb = true;
    dl.fill_gradient(r, f);
}

}  // namespace telemetry_detail

// ── area chart ──────────────────────────────────────────────────────────────────

/// One line on a chart. `values` run oldest first, in the chart's units.
struct ChartSeries {
    std::vector<float> values;
    Color<Srgb> color{};
    bool fill = true;     ///< shade the area under it
    bool below = false;   ///< mirrored: drawn downward from the centre line
};

struct AreaChartProps {
    std::vector<ChartSeries> series;   ///< drawn in order: later ones on top
    std::size_t capacity = 0;          ///< samples across the width (0: the longest series)
    float max = 0.0f;                  ///< top of the scale (0: fit the data)
    float min_max = 0.0f;              ///< with max 0: never zoom in past this
    int grid = 3;                      ///< horizontal guides between baseline and top
    float height = 120.0f;             ///< logical px; 0: grow to fill the parent's height
    float line = 1.75f;                ///< stroke, logical px
    float area = 0.42f;                ///< how strongly an area is tinted (0..1)
    float gamma = 1.0f;                ///< <1 lifts small values (0.5: square root, for bursty rates)
    bool head = true;                  ///< a lit dot on each series' newest sample
    std::optional<Color<Srgb>> surface;   ///< what the chart sits on (default: t.surface)
};

namespace telemetry_detail {

struct AreaPaint {
    AreaChartProps p;
    Color<Srgb> surface{}, guide{}, axis{};
    float max = 1.0f;
    bool mirrored = false;
};

inline void paint_area(DrawList& dl, const Rect& f, const void* user) {
    const auto& a = *static_cast<const AreaPaint*>(user);
    const AreaChartProps& p = a.p;
    const float dpi = dpi_of(dl);
    const float W = f.size.x, H = f.size.y;
    if (W <= 1.0f || H <= 1.0f) return;

    std::size_t cap = p.capacity;
    for (const auto& s : p.series) cap = std::max(cap, s.values.size());
    if (cap < 2) cap = 2;
    const float dx = W / static_cast<float>(cap - 1);
    const float lw = p.line * dpi;
    const float headroom = lw * 0.5f + (p.head ? 3.5f * dpi : 0.0f);

    const float base = a.mirrored ? f.origin.y + H * 0.5f : f.origin.y + H;
    const float span = a.mirrored ? H * 0.5f - headroom : H - headroom;
    const auto at = [&](const ChartSeries& s, std::size_t k) {
        const std::size_t n = s.values.size();
        const float x = f.origin.x + W - static_cast<float>(n - 1 - k) * dx;
        float v = num::saturate(s.values[k] / a.max);
        if (p.gamma != 1.0f && v > 0.0f) v = std::pow(v, p.gamma);
        v *= span;
        return Vec2{x, s.below ? base + v : base - v};
    };

    // areas: opaque, overlapping a hair so no seam shows between quads
    const float lap = 0.6f;
    for (const auto& s : p.series) {
        if (!s.fill || s.values.size() < 2) continue;
        const Color<Srgb> c = mix(a.surface, s.color, p.area);
        for (std::size_t k = 1; k < s.values.size(); ++k) {
            const Vec2 l = at(s, k - 1), r = at(s, k);
            dl.quad(Vec2{l.x - lap, l.y}, Vec2{r.x + lap, r.y}, Vec2{r.x + lap, base}, Vec2{l.x - lap, base}, c);
        }
    }
    // the fade toward the axis
    if (a.mirrored) {
        fade(dl, Rect{f.origin.x, f.origin.y, W, H * 0.5f}, a.surface, 0.8f, true);
        fade(dl, Rect{f.origin.x, base, W, H * 0.5f}, a.surface, 0.8f, false);
    } else {
        fade(dl, Rect{f.origin.x, f.origin.y, W, H}, a.surface, 0.8f, true);
    }
    // guides
    const float hair = std::max(1.0f, dpi);
    for (int i = 1; i <= p.grid; ++i) {
        const float k = static_cast<float>(i) / static_cast<float>(p.grid + 1);
        if (a.mirrored) {
            dl.fill_rect(Rect{f.origin.x, base - k * (H * 0.5f), W, hair}, a.guide);
            dl.fill_rect(Rect{f.origin.x, base + k * (H * 0.5f), W, hair}, a.guide);
        } else {
            dl.fill_rect(Rect{f.origin.x, base - k * H, W, hair}, a.guide);
        }
    }
    dl.fill_rect(Rect{f.origin.x, a.mirrored ? base - hair * 0.5f : base - hair, W, hair}, a.axis);
    // lines, then the heads on top of every line
    for (const auto& s : p.series) {
        for (std::size_t k = 1; k < s.values.size(); ++k) dl.line(at(s, k - 1), at(s, k), lw, s.color);
    }
    if (p.head) {
        for (const auto& s : p.series) {
            if (s.values.empty()) continue;
            const Vec2 e = at(s, s.values.size() - 1);
            dl.circle(e, 7.0f * dpi, s.color.fade(0.18f));
            dl.circle(e, 3.5f * dpi, s.color);
            dl.circle(e, 1.5f * dpi, mix(s.color, colors::white, 0.7f));
        }
    }
}

}  // namespace telemetry_detail

/// A live time series. Fills the width it is given; `p.height` tall.
[[nodiscard]] inline Node area_chart(const Theme& t, AreaChartProps p) {
    auto d = std::make_shared<telemetry_detail::AreaPaint>();
    d->surface = p.surface.value_or(t.surface);
    d->guide = mix(d->surface, t.text_primary, 0.06f);
    d->axis = mix(d->surface, t.text_primary, 0.14f);
    float top = p.max;
    if (top <= 0.0f) {
        for (const auto& s : p.series)
            for (const float v : s.values) top = num::max(top, v);
        top = num::max(top * 1.15f, p.min_max);
    }
    d->max = top > 0.0f ? top : 1.0f;
    for (const auto& s : p.series) d->mirrored = d->mirrored || s.below;
    const float h = p.height;
    d->p = std::move(p);
    auto chart = z(telemetry_detail::fill_canvas<telemetry_detail::AreaPaint>(&telemetry_detail::paint_area, d))
               | width(pct(100));
    if (h > 0.0f) return (std::move(chart) | height(h)).build();
    return (std::move(chart) | grow(1) | min_size(0.0f, 48.0f)).build();
}

struct SparklineProps {
    float height = 28.0f;
    std::size_t capacity = 0;
    float max = 0.0f;
    std::optional<Color<Srgb>> surface;
};

/// A chart with no guides: a trend in a row's height.
[[nodiscard]] inline Node sparkline(const Theme& t, std::vector<float> values, Color<Srgb> tone,
                                    const SparklineProps& p = {}) {
    AreaChartProps a;
    a.series.push_back(ChartSeries{std::move(values), tone});
    a.capacity = p.capacity;
    a.max = p.max;
    a.grid = 0;
    a.height = p.height;
    a.line = 1.5f;
    a.head = false;
    a.surface = p.surface;
    return area_chart(t, std::move(a));
}

// ── ring gauge ──────────────────────────────────────────────────────────────────

struct RingGaugeProps {
    float size = 120.0f;                 ///< diameter, logical px
    float thickness = 9.0f;
    std::string value;                   ///< the big figure in the middle ("62%")
    std::string label;                   ///< under it, small ("CPU")
    std::string note;                    ///< under the label, quieter ("3.4 GHz")
    std::optional<Color<Srgb>> tone;     ///< default: heat(t, fraction)
    std::optional<Color<Srgb>> surface;
};

namespace telemetry_detail {

struct RingPaint {
    float fraction = 0.0f, thickness = 9.0f;
    Color<Srgb> tone{}, track{}, quiet{};
};

inline void paint_ring(DrawList& dl, const Rect& f, const void* user) {
    const auto& r = *static_cast<const RingPaint*>(user);
    const float dpi = dpi_of(dl);
    const Vec2 c = f.center();
    const float th = r.thickness * dpi;
    const float rad = num::min(f.size.x, f.size.y) * 0.5f - th * 0.5f - dpi;
    if (rad <= th) return;

    // 270 degrees, open at the bottom: from 135 deg (down-left) clockwise to 45.
    constexpr float start = num::pi * 0.75f, sweep = num::pi * 1.5f;
    const auto on = [&](float a) { return Vec2{c.x + rad * num::cos(a), c.y + rad * num::sin(a)}; };
    const int steps = 72;

    // an aura of the tone behind the dial, strongest at the centre
    Fill g;
    g.kind = FillKind::radial_gradient;
    g.stops[0] = {0.0f, r.tone.fade(0.10f * num::saturate(r.fraction * 1.5f))};
    g.stops[1] = {1.0f, r.tone.fade(0.0f)};
    g.stop_count = 2;
    g.from = {0.5f, 0.5f};
    g.radius = 0.5f;
    dl.fill_gradient(Rect::centered(c, Vec2{rad * 2.0f, rad * 2.0f}), g, Corners{rad});

    for (int i = 0; i < steps; ++i) {
        const float a0 = start + sweep * static_cast<float>(i) / static_cast<float>(steps);
        const float a1 = start + sweep * static_cast<float>(i + 1) / static_cast<float>(steps);
        dl.line(on(a0), on(a1), th, r.track);
    }
    const float f01 = num::saturate(r.fraction);
    if (f01 <= 0.0f) return;
    const int lit = std::max(1, static_cast<int>(std::ceil(f01 * steps)));
    const float end = start + sweep * f01;
    for (int i = 0; i < lit; ++i) {
        const float a0 = start + (end - start) * static_cast<float>(i) / static_cast<float>(lit);
        const float a1 = start + (end - start) * static_cast<float>(i + 1) / static_cast<float>(lit);
        const float k = static_cast<float>(i + 1) / static_cast<float>(lit);
        dl.line(on(a0), on(a1), th, mix(r.quiet, r.tone, k));
    }
    const Vec2 e = on(end);
    if (f01 < 0.015f) return;
    dl.circle(e, th * 0.95f, r.tone.fade(0.22f));
    dl.circle(e, th * 0.5f, r.tone);
    dl.circle(e, th * 0.22f, mix(r.tone, colors::white, 0.75f));
}

}  // namespace telemetry_detail

/// A dial for one load. The figure, label and note sit in its middle.
[[nodiscard]] inline Node ring_gauge(const Theme& t, float fraction, const RingGaugeProps& p = {}) {
    auto d = std::make_shared<telemetry_detail::RingPaint>();
    const Color<Srgb> surface = p.surface.value_or(t.surface);
    d->fraction = fraction;
    d->thickness = p.thickness;
    d->tone = p.tone.value_or(heat(t, fraction));
    d->track = mix(surface, t.text_primary, 0.08f);
    d->quiet = mix(surface, d->tone, 0.35f);

    std::vector<Node> mid;
    mid.push_back((text_owned(p.value) | font(t.type(Tier::title)) | bold | fg(t.text_primary)).build());
    if (!p.label.empty())
        mid.push_back((text_owned(p.label) | font(t.type(Tier::fine)) | semibold | tracking(1.2f)
                       | fg(t.text_secondary)).build());
    if (!p.note.empty())
        mid.push_back((text_owned(p.note) | font(t.type(Tier::fine)) | fg(t.text_disabled)).build());

    return (z(telemetry_detail::fill_canvas<telemetry_detail::RingPaint>(&telemetry_detail::paint_ring, d),
              v(std::move(mid)) | gap(1) | center | width(pct(100)) | height(pct(100)))
            | size(p.size, p.size)).build();
}

// ── meters ──────────────────────────────────────────────────────────────────────

struct MeterProps {
    float height = 6.0f;
    std::optional<Color<Srgb>> tone;     ///< default: heat(t, fraction)
    bool glow = true;
    /// Colour by POSITION instead of one tone: each part of the fill wears the
    /// colour of the level it stands for (green where 30% would be, red near
    /// full), so a bar's colour says how far it got before you read its end.
    std::vector<GradientStop> ramp;
    bool groove = true;                  ///< draw the empty track
};

/// The colour a ramp gives level `v` (0..1), interpolated between its stops.
[[nodiscard]] inline Color<Srgb> ramp_at(const std::vector<GradientStop>& ramp, float v) {
    if (ramp.empty()) return {};
    v = num::saturate(v);
    if (v <= ramp.front().position) return ramp.front().color;
    for (std::size_t i = 1; i < ramp.size(); ++i) {
        if (v <= ramp[i].position) {
            const float span = ramp[i].position - ramp[i - 1].position;
            return mix(ramp[i - 1].color, ramp[i].color, span > 0.0f ? (v - ramp[i - 1].position) / span : 1.0f);
        }
    }
    return ramp.back().color;
}

namespace telemetry_detail {

struct RampPaint {
    float fraction = 0.0f;
    std::vector<GradientStop> ramp;
    Color<Srgb> track{};
    bool groove = true;
};

inline void paint_ramp(DrawList& dl, const Rect& f, const void* user) {
    const auto& r = *static_cast<const RampPaint*>(user);
    const float W = f.size.x, H = f.size.y, rad = H * 0.5f;
    if (W <= 0.0f || H <= 0.0f) return;
    if (r.groove) dl.fill_rect(f, r.track, Corners{rad});
    const float fill = W * num::saturate(r.fraction);
    if (fill <= 0.5f) return;
    // the fill, piecewise: one horizontal gradient per pair of stops it
    // reaches, ending in the colour of the level where it stops
    std::vector<GradientStop> pts;
    pts.push_back({0.0f, ramp_at(r.ramp, 0.0f)});
    for (const auto& s : r.ramp)
        if (s.position > 0.0f && s.position * W < fill) pts.push_back(s);
    pts.push_back({fill / W, ramp_at(r.ramp, fill / W)});
    for (std::size_t i = 1; i < pts.size(); ++i) {
        const float x0 = f.origin.x + pts[i - 1].position * W;
        const float x1 = f.origin.x + pts[i].position * W;
        if (x1 - x0 <= 0.01f) continue;
        Fill g;
        g.kind = FillKind::linear_gradient;
        g.stops[0] = {0.0f, pts[i - 1].color};
        g.stops[1] = {1.0f, pts[i].color};
        g.stop_count = 2;
        g.from = {0.0f, 0.5f};
        g.to = {1.0f, 0.5f};
        const bool first = i == 1, last = i + 1 == pts.size();
        const float lap = last ? 0.0f : 0.5f;   // under the next piece: no seam
        dl.fill_gradient(Rect{x0, f.origin.y, x1 - x0 + lap, H}, g,
                         Corners{first ? rad : 0.0f, last ? rad : 0.0f, last ? rad : 0.0f, first ? rad : 0.0f});
    }
    // a lit leading edge
    const Color<Srgb> head = pts.back().color;
    const float hw = num::min(H, fill);
    dl.fill_rect(Rect{f.origin.x + fill - hw, f.origin.y, hw, H}, mix(head, colors::white, 0.35f), Corners{rad});
}

}  // namespace telemetry_detail

/// A level on a recessed track, brightening toward its head.
[[nodiscard]] inline Node meter(const Theme& t, float fraction, const MeterProps& p = {}) {
    const float f = num::saturate(fraction);
    const float h = p.height;
    if (!p.ramp.empty()) {
        auto d = std::make_shared<telemetry_detail::RampPaint>();
        d->fraction = f;
        d->ramp = p.ramp;
        d->track = mix(t.surface, t.text_primary, 0.07f);
        d->groove = p.groove;
        return (z(telemetry_detail::fill_canvas<telemetry_detail::RampPaint>(&telemetry_detail::paint_ramp, d))
                | width(pct(100)) | height(h)).build();
    }
    const Color<Srgb> tone = p.tone.value_or(heat(t, f));
    std::vector<Node> fill;
    if (f > 0.0f)
        fill.push_back((box() | width(pct(f * 100.0f)) | height(h) | radius(t.capsule(h))
                        | linear_gradient(mix(t.surface, tone, 0.45f), tone, {0.0f, 0.5f}, {1.0f, 0.5f})
                        | shadow(p.glow ? h * 1.4f : 0.0f, tone.fade(p.glow ? 0.35f : 0.0f), {0.0f, 0.0f}))
                           .build());
    return (z(std::move(fill)) | width(pct(100)) | height(h) | radius(t.capsule(h))
            | bg(p.groove ? mix(t.surface, t.text_primary, 0.07f) : t.surface.fade(0.0f))).build();
}

/// One part of a stacked meter.
struct MeterPart {
    float fraction = 0.0f;
    Color<Srgb> color{};
};

/// Parts of a whole on one track, in order from the left.
[[nodiscard]] inline Node stacked_meter(const Theme& t, const std::vector<MeterPart>& parts, float h = 8.0f) {
    std::vector<Node> segs;
    float used = 0.0f;
    for (const auto& part : parts) {
        const float f = num::min(num::saturate(part.fraction), 1.0f - used);
        if (f <= 0.0f) continue;
        used += f;
        segs.push_back((box() | width(pct(f * 100.0f)) | height(h) | bg(part.color)).build());
    }
    return (h_list(std::move(segs)) | width(pct(100)) | height(h) | radius(t.capsule(h)) | clip
            | bg(mix(t.surface, t.text_primary, 0.07f))).build();
}

// ── heat cells ──────────────────────────────────────────────────────────────────

struct HeatCellsProps {
    int columns = 8;
    float cell_height = 22.0f;
    float gap = 4.0f;
    std::optional<Color<Srgb>> surface;
};

namespace telemetry_detail {

struct CellsPaint {
    std::vector<float> values;
    std::vector<Color<Srgb>> tones;
    int columns = 8;
    float cell_h = 22.0f, gap = 4.0f, radius = 4.0f;
    Color<Srgb> empty{};
};

inline void paint_cells(DrawList& dl, const Rect& f, const void* user) {
    const auto& c = *static_cast<const CellsPaint*>(user);
    const float dpi = dpi_of(dl);
    const int cols = std::max(1, c.columns);
    const float g = c.gap * dpi, ch = c.cell_h * dpi, rr = c.radius * dpi;
    const float cw = (f.size.x - g * static_cast<float>(cols - 1)) / static_cast<float>(cols);
    if (cw <= 0.0f) return;
    for (std::size_t i = 0; i < c.values.size(); ++i) {
        const int col = static_cast<int>(i) % cols, row = static_cast<int>(i) / cols;
        const Rect cell{f.origin.x + static_cast<float>(col) * (cw + g), f.origin.y + static_cast<float>(row) * (ch + g), cw, ch};
        dl.fill_rect(cell, c.empty, Corners{rr});
        const float v = num::saturate(c.values[i]);
        if (v <= 0.0f) continue;
        const float fh = num::max(ch * v, rr * 2.0f);
        dl.fill_rect(Rect{cell.origin.x, cell.origin.y + ch - fh, cw, fh}, c.tones[i], Corners{rr});
    }
}

}  // namespace telemetry_detail

/// One cell per value (0..1), `columns` to a row, each filled from the bottom
/// in its heat colour.
[[nodiscard]] inline Node heat_cells(const Theme& t, std::vector<float> values, const HeatCellsProps& p = {}) {
    auto d = std::make_shared<telemetry_detail::CellsPaint>();
    const Color<Srgb> surface = p.surface.value_or(t.surface);
    d->columns = std::max(1, p.columns);
    d->cell_h = p.cell_height;
    d->gap = p.gap;
    d->radius = t.rounded(4.0f);
    d->empty = mix(surface, t.text_primary, 0.06f);
    d->tones.reserve(values.size());
    for (const float v : values) d->tones.push_back(mix(surface, heat(t, v), 0.85f));
    const int rows = static_cast<int>((values.size() + static_cast<std::size_t>(d->columns) - 1) / static_cast<std::size_t>(d->columns));
    d->values = std::move(values);
    const float h = rows > 0 ? static_cast<float>(rows) * p.cell_height + static_cast<float>(rows - 1) * p.gap : 0.0f;
    return (z(telemetry_detail::fill_canvas<telemetry_detail::CellsPaint>(&telemetry_detail::paint_cells, d))
            | width(pct(100)) | height(h)).build();
}

}  // namespace mayag::dsl
