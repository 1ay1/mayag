// svg_text.hpp — <text> for the SVG renderer, from the installed system fonts.
//
// svg.hpp knows nothing of fonts: it asks a shaper (set_svg_text_shaper) for the
// glyphs of a run. This header supplies one built on the font database and the
// glyph outlines the rest of mayag already reads:
//
//     imageio::use_system_svg_fonts();         // once
//     auto im = imageio::render_svg(text, w);  // <text> now draws
//
// A run is laid out with each face's advances and kerning; a character the
// chosen face lacks falls back to a face that covers it. CSS font-family lists
// (and the generic serif / sans-serif / monospace) resolve against what is
// installed. Complex-script shaping and ligatures are not done here.
#pragma once

#include "svg.hpp"
#include "../font/font.hpp"
#include "../font/system.hpp"

#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace mayag::imageio {

namespace svg_text_detail {

struct Faces {
    std::mutex m;
    std::map<std::string, std::shared_ptr<typo::Face>> by_path;
    std::map<std::string, const typo::system::FontEntry*> by_query;

    std::shared_ptr<typo::Face> open(const typo::system::FontEntry& e) {
        const std::string key = e.path + "#" + std::to_string(e.face_index);
        std::lock_guard lock(m);
        auto& slot = by_path[key];
        if (!slot) slot = typo::Face::from_file(e.path, e.face_index);
        return slot;
    }
};

inline Faces& faces() { static Faces f; return f; }

[[nodiscard]] inline std::string trim_name(std::string_view v) {
    while (!v.empty() && (v.front() == ' ' || v.front() == '"' || v.front() == '\'')) v.remove_prefix(1);
    while (!v.empty() && (v.back() == ' ' || v.back() == '"' || v.back() == '\'')) v.remove_suffix(1);
    return std::string(v);
}

/// The first installed family of a CSS font-family list (generics mapped to
/// the platform's usual families), at the nearest weight and slant.
[[nodiscard]] inline const typo::system::FontEntry* resolve(const std::string& list, int weight, bool italic) {
    const auto& db = typo::system::Database::instance();
    const auto w = static_cast<std::uint16_t>(std::clamp(weight, 1, 1000));
    const auto try_names = [&](std::initializer_list<std::string_view> names) -> const typo::system::FontEntry* {
        for (const auto n : names)
            if (const auto* e = db.find(n, w, italic)) return e;
        return nullptr;
    };
    std::size_t i = 0;
    while (i <= list.size()) {
        auto c = list.find(',', i);
        if (c == std::string::npos) c = list.size();
        const std::string name = trim_name(std::string_view(list).substr(i, c - i));
        i = c + 1;
        if (name.empty()) continue;
        const typo::system::FontEntry* e = nullptr;
        if (name == "sans-serif" || name == "system-ui" || name == "ui-sans-serif")
            e = try_names({"Helvetica Neue", "Helvetica", "Arial", "Segoe UI", "DejaVu Sans", "Liberation Sans", "Noto Sans", "SF Pro", "San Francisco"});
        else if (name == "serif" || name == "ui-serif")
            e = try_names({"Times New Roman", "Times", "Georgia", "DejaVu Serif", "Liberation Serif", "Noto Serif"});
        else if (name == "monospace" || name == "ui-monospace")
            e = try_names({"Menlo", "SF Mono", "Consolas", "DejaVu Sans Mono", "Liberation Mono", "Courier New", "Courier"});
        else
            e = db.find(name, w, italic);
        if (e && e->outlines) return e;
    }
    return try_names({"Helvetica Neue", "Helvetica", "Arial", "DejaVu Sans", "Liberation Sans", "Noto Sans"});
}

inline void number(std::string& out, float v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.3f", static_cast<double>(v));
    out += buf;
}

/// A glyph's outline as path data, scaled to `size_px`, y flipped to point down.
[[nodiscard]] inline std::string outline_path(const typo::Outline& o, float scale) {
    std::string d;
    const auto pt = [&](Vec2 p) { number(d, p.x * scale); d += ' '; number(d, -p.y * scale); d += ' '; };
    for (const auto& c : o.contours) {
        if (c.segments.empty()) continue;
        d += 'M'; pt(c.start);
        for (const auto& s : c.segments) {
            switch (s.kind) {
                case typo::Segment::Kind::line: d += 'L'; pt(s.to); break;
                case typo::Segment::Kind::quad: d += 'Q'; pt(s.c0); pt(s.to); break;
                case typo::Segment::Kind::cubic: d += 'C'; pt(s.c0); pt(s.c1); pt(s.to); break;
            }
        }
        d += 'Z';
    }
    return d;
}

[[nodiscard]] inline std::vector<std::uint32_t> decode(std::string_view s) {
    std::vector<std::uint32_t> out;
    for (std::size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        std::uint32_t cp = c;
        std::size_t n = 1;
        if (c >= 0xF0) { cp = c & 0x07; n = 4; }
        else if (c >= 0xE0) { cp = c & 0x0F; n = 3; }
        else if (c >= 0xC0) { cp = c & 0x1F; n = 2; }
        if (n > 1) {
            if (i + n > s.size()) break;
            for (std::size_t k = 1; k < n; ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
        }
        out.push_back(cp);
        i += n;
    }
    return out;
}

[[nodiscard]] inline std::vector<SvgGlyph> shape(std::string_view utf8, const SvgFont& font) {
    std::vector<SvgGlyph> out;
    const auto* entry = resolve(font.family, font.weight, font.italic);
    if (!entry) return out;
    auto face = faces().open(*entry);
    if (!face) return out;
    const auto& db = typo::system::Database::instance();
    const auto cps = decode(utf8);
    std::uint16_t prev = 0;
    std::shared_ptr<typo::Face> prev_face;
    for (const auto cp : cps) {
        std::shared_ptr<typo::Face> f = face;
        std::uint16_t gid = f->glyph_for(cp);
        if (gid == 0 && cp != ' ' && cp != 0xA0) {
            if (const auto* fb = db.covering(cp)) {
                if (auto alt = faces().open(*fb)) { const auto g2 = alt->glyph_for(cp); if (g2) { f = alt; gid = g2; } }
            }
        }
        SvgGlyph g;
        g.advance = f->advance(gid, font.size);
        if (!out.empty() && prev_face == f && f->has_kerning()) out.back().advance += f->kern(prev, gid, font.size);
        const auto o = f->outline(gid);
        if (!o.empty()) g.d = outline_path(o, f->scale_for(font.size));
        out.push_back(std::move(g));
        prev = gid;
        prev_face = f;
    }
    return out;
}

} // namespace svg_text_detail

/// Make <text> draw, with the installed system fonts.
inline void use_system_svg_fonts() { set_svg_text_shaper(svg_text_detail::shape); }

} // namespace mayag::imageio
