#pragma once
// mayag::imageio — SVG, rendered by mayag itself.
//
// No librsvg, no cairo: an SVG document is parsed here and its shapes go
// through the same analytic coverage rasteriser that draws every glyph
// (image/coverage.hpp), so icons, svg.el drawings and splash images look as
// crisp as text and cost no dependency.
//
// Supported (what icons, Emacs's etc/images and svg.el produce):
//   * elements: svg (nested), g, path, rect (rx/ry), circle, ellipse, line,
//     polyline, polygon, use / symbol (href, xlink:href), defs, image
//     (data: PNG), linearGradient, radialGradient, stop
//   * path data: every command (M L H V C S Q T A Z, absolute and relative)
//   * transforms: matrix translate scale rotate skewX skewY, nested
//   * viewBox + preserveAspectRatio (align, meet / slice / none)
//   * paint: fill / stroke colours (#rgb #rgba #rrggbb #rrggbbaa rgb() rgba()
//     hsl() the CSS names, currentColor, none), url(#gradient) with
//     objectBoundingBox / userSpaceOnUse units, gradientTransform, href'd
//     stops, pad / reflect / repeat spread
//   * fill-rule, opacity / fill-opacity / stroke-opacity, stroke-width,
//     -linecap, -linejoin, -miterlimit, -dasharray, -dashoffset, display /
//     visibility, presentation attributes and style="" (inherited as CSS),
//     <style> rules (type / .class / #id / [attr] / :first-child, descendant and child combinators)
//     opacity / filters on the element as a whole (feGaussianBlur, feOffset, feFlood,
//     feBlend, feComposite, feMerge, feColorMatrix, feComponentTransfer, feMorphology,
//     feDropShadow, feTurbulence), <pattern> paint, markers
//     <text> / <tspan> through set_svg_text_shaper (font/svg_text.hpp: the system fonts)
// Not yet: textPath, lighting / feImage / feTile / feConvolveMatrix / feDisplacementMap, adjacent-sibling CSS selectors.
// Malformed input renders what it can; nothing throws.

#include "../core/geometry.hpp"
#include "coverage.hpp"
#include "png_decode.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace mayag::imageio {

/// What <text> needs from a font engine. `shape` lays out one run of UTF-8 for `font` and
/// returns its glyphs: each with its advance in pixels (kerning included) and its outline as
/// SVG path data in pixels, origin at the pen, y down. Left empty, text is not drawn (see
/// font/svg_text.hpp for one backed by the system fonts).
struct SvgFont { std::string family; float size = 16; int weight = 400; bool italic = false; };
struct SvgGlyph { float advance = 0; std::string d; };
using SvgTextShaper = std::function<std::vector<SvgGlyph>(std::string_view utf8, const SvgFont&)>;
[[nodiscard]] inline SvgTextShaper& svg_text_shaper() { static SvgTextShaper s; return s; }
inline void set_svg_text_shaper(SvgTextShaper f) { svg_text_shaper() = std::move(f); }

namespace svg_detail {

// ── XML ─────────────────────────────────────────────────────────────────────
struct Element {
    std::string name;
    std::vector<std::pair<std::string, std::string>> attrs;
    std::vector<std::unique_ptr<Element>> kids;
    [[nodiscard]] const std::string* attr(std::string_view k) const noexcept {
        for (const auto& [n, v] : attrs)
            if (n == k) return &v;
        return nullptr;
    }
};

inline std::string unescape(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') { out += s[i]; continue; }
        const auto semi = s.find(';', i);
        if (semi == std::string_view::npos) { out += s[i]; continue; }
        const auto e = s.substr(i + 1, semi - i - 1);
        if (e == "amp") out += '&';
        else if (e == "lt") out += '<';
        else if (e == "gt") out += '>';
        else if (e == "quot") out += '"';
        else if (e == "apos") out += '\'';
        else if (!e.empty() && e[0] == '#') {
            unsigned long cp = 0;
            const bool hex = e.size() > 1 && (e[1] == 'x' || e[1] == 'X');
            const auto digits = e.substr(hex ? 2 : 1);
            std::from_chars(digits.data(), digits.data() + digits.size(), cp, hex ? 16 : 10);
            if (cp < 0x80) out += static_cast<char>(cp);
            else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
            else { out += static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                   out += static_cast<char>(0x80 | (cp & 0x3F)); }
        } else {
            out.append(s.substr(i, semi - i + 1));
        }
        i = semi;
    }
    return out;
}

/// A small CSS pass: <style> rules are folded into each matching element's style="" —
/// after presentation attributes, before its own style text — in specificity then source
/// order. Selectors: type, `*`, `.class`, `#id`, `[attr]` / `[attr=value]`, `:first-child`,
/// with descendant (space) and child (>) combinators, in comma lists. Other pseudo-classes
/// (`:hover` ...) and @-rules never match.
struct CssCompound {
    std::string tag;                       // empty = any
    std::string id;
    std::vector<std::string> classes;
    std::vector<std::tuple<std::string, std::string, bool>> attrs;   // name, value, has a value
    bool first_child = false;
};

struct CssRule {
    std::vector<CssCompound> chain;        // leftmost first
    std::vector<char> comb;                // comb[i] joins chain[i] and chain[i+1]: ' ' or '>'
    int spec = 0;
    std::size_t order = 0;
    std::string body;
};

[[nodiscard]] inline bool css_parse_selector(std::string_view one, CssRule& r) {
    std::size_t i = 0;
    const auto ws = [&] { while (i < one.size() && std::isspace(static_cast<unsigned char>(one[i]))) ++i; };
    const auto ident = [&] {
        const std::size_t a = i;
        while (i < one.size() && !std::isspace(static_cast<unsigned char>(one[i])) && std::string_view(".#[]:>+~,").find(one[i]) == std::string_view::npos) ++i;
        return std::string(one.substr(a, i - a));
    };
    ws();
    char pending = 0;
    while (i < one.size()) {
        CssCompound c;
        if (one[i] == '*') { ++i; } else if (one[i] != '.' && one[i] != '#' && one[i] != '[' && one[i] != ':') { c.tag = ident(); r.spec += 1; }
        while (i < one.size() && !std::isspace(static_cast<unsigned char>(one[i])) && one[i] != '>') {
            const char k = one[i];
            if (k == '.') { ++i; c.classes.push_back(ident()); r.spec += 10; }
            else if (k == '#') { ++i; c.id = ident(); r.spec += 100; }
            else if (k == '[') {
                const auto close = one.find(']', i);
                if (close == std::string_view::npos) return false;
                std::string_view in = one.substr(i + 1, close - i - 1);
                i = close + 1;
                const auto eq = in.find('=');
                const auto strip = [](std::string_view v) {
                    while (!v.empty() && (v.front() == '"' || v.front() == '\'' || v.front() == ' ')) v.remove_prefix(1);
                    while (!v.empty() && (v.back() == '"' || v.back() == '\'' || v.back() == ' ')) v.remove_suffix(1);
                    return std::string(v);
                };
                c.attrs.emplace_back(strip(in.substr(0, eq)), eq == std::string_view::npos ? std::string() : strip(in.substr(eq + 1)), eq != std::string_view::npos);
                r.spec += 10;
            } else if (k == ':') {
                ++i;
                if (i < one.size() && one[i] == ':') return false;   // pseudo-elements
                const std::string n = ident();
                if (n != "first-child") return false;
                c.first_child = true;
                r.spec += 10;
            } else return false;   // + ~ and the like
        }
        r.chain.push_back(std::move(c));
        ws();
        if (i < one.size() && one[i] == '>') { pending = '>'; ++i; ws(); }
        else if (i < one.size()) pending = ' ';
        if (i < one.size()) r.comb.push_back(pending);
    }
    return !r.chain.empty() && r.comb.size() + 1 == r.chain.size();
}

inline void css_collect(std::string css, std::vector<CssRule>& out) {
    for (auto a = css.find("/*"); a != std::string::npos; a = css.find("/*")) {
        const auto b = css.find("*/", a + 2);
        css.erase(a, b == std::string::npos ? std::string::npos : b + 2 - a);
    }
    std::size_t p = 0;
    while (p < css.size()) {
        const auto ob = css.find('{', p);
        if (ob == std::string::npos) break;
        int depth = 1;
        std::size_t cb = ob + 1;
        for (; cb < css.size() && depth > 0; ++cb) depth += css[cb] == '{' ? 1 : css[cb] == '}' ? -1 : 0;
        const std::string sel = css.substr(p, ob - p);
        const std::string body = css.substr(ob + 1, (cb > ob + 1 ? cb - 1 : cb) - ob - 1);
        p = cb;
        if (sel.find('@') != std::string::npos) continue;
        std::size_t q = 0;
        while (q <= sel.size()) {
            auto c = sel.find(',', q);
            if (c == std::string::npos) c = sel.size();
            const std::string one = sel.substr(q, c - q);
            q = c + 1;
            CssRule r;
            if (!css_parse_selector(one, r)) continue;
            r.body = body;
            r.order = out.size();
            out.push_back(std::move(r));
        }
    }
}

[[nodiscard]] inline bool css_match(const CssCompound& c, const Element& e, const Element* parent) {
    if (!c.tag.empty() && c.tag != e.name) return false;
    if (!c.id.empty()) { const auto* id = e.attr("id"); if (!id || *id != c.id) return false; }
    if (!c.classes.empty()) {
        const auto* cl = e.attr("class");
        if (!cl) return false;
        for (const auto& want : c.classes) {
            bool found = false;
            std::size_t i = 0;
            while (i < cl->size() && !found) {
                while (i < cl->size() && std::isspace(static_cast<unsigned char>((*cl)[i]))) ++i;
                const auto a = i;
                while (i < cl->size() && !std::isspace(static_cast<unsigned char>((*cl)[i]))) ++i;
                found = i > a && cl->compare(a, i - a, want) == 0;
            }
            if (!found) return false;
        }
    }
    for (const auto& [n, v, has] : c.attrs) {
        const auto* a = e.attr(n);
        if (!a || (has && *a != v)) return false;
    }
    if (c.first_child && (!parent || parent->kids.empty() || parent->kids.front().get() != &e)) return false;
    return true;
}

/// Does `chain[0..k]` match `e`, given `anc` (the ancestors, root first)?
[[nodiscard]] inline bool css_chain(const CssRule& r, std::size_t k, const Element& e, const std::vector<const Element*>& anc, std::size_t depth) {
    if (!css_match(r.chain[k], e, depth ? anc[depth - 1] : nullptr)) return false;
    if (k == 0) return true;
    if (r.comb[k - 1] == '>') return depth > 0 && css_chain(r, k - 1, *anc[depth - 1], anc, depth - 1);
    for (std::size_t d = depth; d > 0; --d)
        if (css_chain(r, k - 1, *anc[d - 1], anc, d - 1)) return true;
    return false;
}

inline void css_apply(Element& e, const std::vector<CssRule>& rules, std::vector<const Element*>& anc) {
    std::vector<const CssRule*> hit;
    for (const auto& r : rules)
        if (css_chain(r, r.chain.size() - 1, e, anc, anc.size())) hit.push_back(&r);
    if (!hit.empty()) {
        std::stable_sort(hit.begin(), hit.end(), [](const CssRule* a, const CssRule* b) { return a->spec < b->spec; });
        std::string merged;
        for (const auto* r : hit) merged += r->body + ";";
        for (auto& [k, v] : e.attrs)
            if (k == "style") { merged += v; v = std::move(merged); merged.clear(); break; }
        if (!merged.empty()) e.attrs.emplace_back("style", std::move(merged));
    }
    anc.push_back(&e);
    for (auto& k : e.kids) css_apply(*k, rules, anc);
    anc.pop_back();
}

inline void css_sheets(const Element& e, std::vector<CssRule>& out) {
    if (e.name == "style")
        if (const auto* t = e.attr("#css")) css_collect(*t, out);
    for (const auto& k : e.kids) css_sheets(*k, out);
}

inline void apply_css(Element& root) {
    std::vector<CssRule> rules;
    css_sheets(root, rules);
    if (rules.empty()) return;
    std::vector<const Element*> anc;
    css_apply(root, rules, anc);
}

/// A forgiving XML reader: elements and attributes; text, comments,
/// processing instructions, DOCTYPE and CDATA are skipped. Depth-limited.
class XmlReader {
  public:
    explicit XmlReader(std::string_view s) : s_(s) {}

    std::unique_ptr<Element> root() {
        auto top = std::make_unique<Element>();
        parse_children(*top, 0);
        for (auto& k : top->kids)
            if (k->name == "svg") { apply_css(*k); return std::move(k); }
        return nullptr;
    }

  private:
    std::string_view s_;
    std::size_t p_ = 0;

    bool starts(std::string_view x) const noexcept { return s_.substr(p_, x.size()) == x; }
    void skip_to(std::string_view x) {
        const auto q = s_.find(x, p_);
        p_ = q == std::string_view::npos ? s_.size() : q + x.size();
    }
    static bool space(char c) noexcept { return c == ' ' || c == '\n' || c == '\r' || c == '\t'; }
    void ws() { while (p_ < s_.size() && space(s_[p_])) ++p_; }
    std::string name() {
        const std::size_t a = p_;
        while (p_ < s_.size() && !space(s_[p_]) && s_[p_] != '>' && s_[p_] != '/' && s_[p_] != '=') ++p_;
        return std::string(s_.substr(a, p_ - a));
    }

    // Read children until the matching close tag (or the end).
    void parse_children(Element& parent, int depth) {
        while (p_ < s_.size()) {
            if (s_[p_] != '<') {
                const auto q = s_.find('<', p_);
                const auto end = q == std::string_view::npos ? s_.size() : q;
                if (parent.name == "text" || parent.name == "tspan" || parent.name == "textPath") {
                    auto t = std::make_unique<Element>();
                    t->name = "#text";
                    t->attrs.emplace_back("#t", unescape(s_.substr(p_, end - p_)));
                    parent.kids.push_back(std::move(t));
                }
                p_ = end;
                continue;
            }
            if (starts("<!--")) { skip_to("-->"); continue; }
            if (starts("<![CDATA[")) { skip_to("]]>"); continue; }
            if (starts("<?")) { skip_to("?>"); continue; }
            if (starts("<!")) { skip_to(">"); continue; }
            if (starts("</")) { skip_to(">"); return; }
            ++p_;
            auto el = std::make_unique<Element>();
            el->name = name();
            if (const auto c = el->name.find(':'); c != std::string::npos && el->name.compare(0, c, "svg") == 0)
                el->name.erase(0, c + 1);   // svg:rect
            bool self_close = false;
            for (;;) {
                ws();
                if (p_ >= s_.size()) break;
                if (s_[p_] == '>') { ++p_; break; }
                if (starts("/>")) { p_ += 2; self_close = true; break; }
                std::string k = name();
                ws();
                std::string v;
                if (p_ < s_.size() && s_[p_] == '=') {
                    ++p_;
                    ws();
                    if (p_ < s_.size() && (s_[p_] == '"' || s_[p_] == '\'')) {
                        const char q = s_[p_++];
                        const auto e = s_.find(q, p_);
                        const auto end = e == std::string_view::npos ? s_.size() : e;
                        v = unescape(s_.substr(p_, end - p_));
                        p_ = end + (e == std::string_view::npos ? 0 : 1);
                    }
                }
                if (k.empty()) { ++p_; continue; }
                el->attrs.emplace_back(std::move(k), std::move(v));
            }
            if (!self_close && el->name == "style") {
                // keep the sheet's text (CDATA unwrapped) for the CSS pass
                const auto close = s_.find("</style", p_);
                const auto end = close == std::string_view::npos ? s_.size() : close;
                std::string css(s_.substr(p_, end - p_));
                for (const std::string_view m : {"<![CDATA[", "]]>"})
                    for (auto q = css.find(m); q != std::string::npos; q = css.find(m)) css.erase(q, m.size());
                el->attrs.emplace_back("#css", std::move(css));
                p_ = end;
                skip_to(">");
            } else if (!self_close && depth < 64) parse_children(*el, depth + 1);
            else if (!self_close) { skip_to("</" + el->name); skip_to(">"); }
            parent.kids.push_back(std::move(el));
        }
    }
};

// ── numbers, lengths, lists ─────────────────────────────────────────────────
struct Scanner {
    std::string_view s;
    std::size_t p = 0;
    void sep() { while (p < s.size() && (s[p] == ' ' || s[p] == ',' || s[p] == '\n' || s[p] == '\r' || s[p] == '\t')) ++p; }
    bool at_end() { sep(); return p >= s.size(); }
    std::optional<float> number() {
        sep();
        if (p >= s.size()) return std::nullopt;
        // std::from_chars rejects a leading '+' and ".5": accept both
        std::size_t q = p;
        if (s[q] == '+' || s[q] == '-') ++q;
        bool digits = false, dot = false;
        while (q < s.size() && ((s[q] >= '0' && s[q] <= '9') || (s[q] == '.' && !dot))) {
            if (s[q] == '.') dot = true; else digits = true;
            ++q;
        }
        if (!digits) return std::nullopt;
        if (q < s.size() && (s[q] == 'e' || s[q] == 'E')) {
            std::size_t r = q + 1;
            if (r < s.size() && (s[r] == '+' || s[r] == '-')) ++r;
            if (r < s.size() && s[r] >= '0' && s[r] <= '9') {
                q = r;
                while (q < s.size() && s[q] >= '0' && s[q] <= '9') ++q;
            }
        }
        std::string tmp(s.substr(p, q - p));
        if (!tmp.empty() && tmp[0] == '+') tmp.erase(0, 1);
        if (!tmp.empty() && tmp[0] == '.') tmp.insert(0, "0");
        if (tmp.size() > 1 && tmp[0] == '-' && tmp[1] == '.') tmp.insert(1, "0");
        // strtof, not floating-point from_chars: Apple's libc++ marks that
        // one unavailable below macOS 26. `tmp` was cut to a plain number
        // above, so strtof reads all of it or none.
        char* end = nullptr;
        errno = 0;
        const float v = std::strtof(tmp.c_str(), &end);
        // Out of range is an error, as it was with from_chars: an infinite
        // coordinate must not reach the rasteriser.
        if (end == tmp.c_str() || errno == ERANGE || !std::isfinite(v)) return std::nullopt;
        p = q;
        return v;
    }
    std::optional<bool> flag() {   // arc flags may be written without separators: "a1 1 0 00 1 1"
        sep();
        if (p < s.size() && (s[p] == '0' || s[p] == '1')) return s[p++] == '1';
        return std::nullopt;
    }
};

/// A length in user units; `pct_of` is what 100% means; `em` the font size.
inline float length(std::string_view v, float pct_of = 0, float dflt = 0) {
    Scanner sc{v};
    const auto n = sc.number();
    if (!n) return dflt;
    const auto unit = v.substr(sc.p);
    float x = *n;
    if (unit.starts_with("%")) x = x * pct_of / 100.0f;
    else if (unit.starts_with("pt")) x *= 96.0f / 72.0f;
    else if (unit.starts_with("pc")) x *= 16.0f;
    else if (unit.starts_with("mm")) x *= 96.0f / 25.4f;
    else if (unit.starts_with("cm")) x *= 96.0f / 2.54f;
    else if (unit.starts_with("in")) x *= 96.0f;
    else if (unit.starts_with("em")) x *= 16.0f;
    else if (unit.starts_with("ex")) x *= 8.0f;
    return x;
}

inline std::vector<float> numbers(std::string_view v) {
    std::vector<float> out;
    Scanner sc{v};
    while (auto n = sc.number()) out.push_back(*n);
    return out;
}

// ── colours ─────────────────────────────────────────────────────────────────
struct Rgba { float r = 0, g = 0, b = 0, a = 1; };

inline constexpr std::string_view kNamedColours =
    "aliceblue f0f8ff antiquewhite faebd7 aqua 00ffff aquamarine 7fffd4 azure f0ffff beige f5f5dc bisque ffe4c4 "
    "black 000000 blanchedalmond ffebcd blue 0000ff blueviolet 8a2be2 brown a52a2a burlywood deb887 cadetblue 5f9ea0 "
    "chartreuse 7fff00 chocolate d2691e coral ff7f50 cornflowerblue 6495ed cornsilk fff8dc crimson dc143c cyan 00ffff "
    "darkblue 00008b darkcyan 008b8b darkgoldenrod b8860b darkgray a9a9a9 darkgreen 006400 darkgrey a9a9a9 darkkhaki bdb76b "
    "darkmagenta 8b008b darkolivegreen 556b2f darkorange ff8c00 darkorchid 9932cc darkred 8b0000 darksalmon e9967a "
    "darkseagreen 8fbc8f darkslateblue 483d8b darkslategray 2f4f4f darkslategrey 2f4f4f darkturquoise 00ced1 darkviolet 9400d3 "
    "deeppink ff1493 deepskyblue 00bfff dimgray 696969 dimgrey 696969 dodgerblue 1e90ff firebrick b22222 floralwhite fffaf0 "
    "forestgreen 228b22 fuchsia ff00ff gainsboro dcdcdc ghostwhite f8f8ff gold ffd700 goldenrod daa520 gray 808080 grey 808080 "
    "green 008000 greenyellow adff2f honeydew f0fff0 hotpink ff69b4 indianred cd5c5c indigo 4b0082 ivory fffff0 khaki f0e68c "
    "lavender e6e6fa lavenderblush fff0f5 lawngreen 7cfc00 lemonchiffon fffacd lightblue add8e6 lightcoral f08080 "
    "lightcyan e0ffff lightgoldenrodyellow fafad2 lightgray d3d3d3 lightgreen 90ee90 lightgrey d3d3d3 lightpink ffb6c1 "
    "lightsalmon ffa07a lightseagreen 20b2aa lightskyblue 87cefa lightslategray 778899 lightslategrey 778899 "
    "lightsteelblue b0c4de lightyellow ffffe0 lime 00ff00 limegreen 32cd32 linen faf0e6 magenta ff00ff maroon 800000 "
    "mediumaquamarine 66cdaa mediumblue 0000cd mediumorchid ba55d3 mediumpurple 9370db mediumseagreen 3cb371 "
    "mediumslateblue 7b68ee mediumspringgreen 00fa9a mediumturquoise 48d1cc mediumvioletred c71585 midnightblue 191970 "
    "mintcream f5fffa mistyrose ffe4e1 moccasin ffe4b5 navajowhite ffdead navy 000080 oldlace fdf5e6 olive 808000 "
    "olivedrab 6b8e23 orange ffa500 orangered ff4500 orchid da70d6 palegoldenrod eee8aa palegreen 98fb98 "
    "paleturquoise afeeee palevioletred db7093 papayawhip ffefd5 peachpuff ffdab9 peru cd853f pink ffc0cb plum dda0dd "
    "powderblue b0e0e6 purple 800080 rebeccapurple 663399 red ff0000 rosybrown bc8f8f royalblue 4169e1 saddlebrown 8b4513 "
    "salmon fa8072 sandybrown f4a460 seagreen 2e8b57 seashell fff5ee sienna a0522d silver c0c0c0 skyblue 87ceeb "
    "slateblue 6a5acd slategray 708090 slategrey 708090 snow fffafa springgreen 00ff7f steelblue 4682b4 tan d2b48c "
    "teal 008080 thistle d8bfd8 tomato ff6347 turquoise 40e0d0 violet ee82ee wheat f5deb3 white ffffff whitesmoke f5f5f5 "
    "yellow ffff00 yellowgreen 9acd32 ";

inline int hexval(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

inline std::optional<Rgba> colour(std::string_view v, Rgba current) {
    while (!v.empty() && v.front() == ' ') v.remove_prefix(1);
    while (!v.empty() && v.back() == ' ') v.remove_suffix(1);
    if (v.empty()) return std::nullopt;
    if (v == "currentColor") return current;
    if (v == "transparent") return Rgba{0, 0, 0, 0};
    if (v[0] == '#') {
        const auto h = v.substr(1);
        for (char c : h) if (hexval(c) < 0) return std::nullopt;
        const auto nib = [&](std::size_t i) { return static_cast<float>(hexval(h[i]) * 17) / 255.0f; };
        const auto byte = [&](std::size_t i) { return static_cast<float>(hexval(h[i]) * 16 + hexval(h[i + 1])) / 255.0f; };
        if (h.size() == 3) return Rgba{nib(0), nib(1), nib(2), 1};
        if (h.size() == 4) return Rgba{nib(0), nib(1), nib(2), nib(3)};
        if (h.size() == 6) return Rgba{byte(0), byte(2), byte(4), 1};
        if (h.size() == 8) return Rgba{byte(0), byte(2), byte(4), byte(6)};
        return std::nullopt;
    }
    const auto args = [&](std::string_view fn) -> std::optional<std::vector<std::pair<float, bool>>> {
        if (!v.starts_with(fn) || v.back() != ')') return std::nullopt;
        std::vector<std::pair<float, bool>> out;
        Scanner sc{v.substr(fn.size(), v.size() - fn.size() - 1)};
        while (auto n = sc.number()) {
            bool pct = sc.p < sc.s.size() && sc.s[sc.p] == '%';
            if (pct) ++sc.p;
            out.emplace_back(*n, pct);
            sc.sep();
            if (sc.p < sc.s.size() && sc.s[sc.p] == '/') ++sc.p;
        }
        return out;
    };
    const auto channel = [](std::pair<float, bool> x) { return std::clamp(x.second ? x.first / 100.0f : x.first / 255.0f, 0.0f, 1.0f); };
    const auto alpha = [](std::pair<float, bool> x) { return std::clamp(x.second ? x.first / 100.0f : x.first, 0.0f, 1.0f); };
    for (std::string_view fn : {"rgba(", "rgb("})
        if (auto a = args(fn); a && a->size() >= 3)
            return Rgba{channel((*a)[0]), channel((*a)[1]), channel((*a)[2]), a->size() > 3 ? alpha((*a)[3]) : 1.0f};
    for (std::string_view fn : {"hsla(", "hsl("})
        if (auto a = args(fn); a && a->size() >= 3) {
            const float h = std::fmod(std::fmod((*a)[0].first, 360.0f) + 360.0f, 360.0f) / 60.0f;
            const float s = std::clamp((*a)[1].first / 100.0f, 0.0f, 1.0f), l = std::clamp((*a)[2].first / 100.0f, 0.0f, 1.0f);
            const float c = (1 - std::fabs(2 * l - 1)) * s, x = c * (1 - std::fabs(std::fmod(h, 2.0f) - 1)), m = l - c / 2;
            float r = 0, g = 0, b = 0;
            if (h < 1) r = c, g = x; else if (h < 2) r = x, g = c; else if (h < 3) g = c, b = x;
            else if (h < 4) g = x, b = c; else if (h < 5) r = x, b = c; else r = c, b = x;
            return Rgba{r + m, g + m, b + m, a->size() > 3 ? alpha((*a)[3]) : 1.0f};
        }
    std::string lower(v);
    for (auto& c : lower) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    // " name " on a word boundary ("red" must not stop at "darkred")
    const auto at = (std::string(" ") + std::string(kNamedColours)).find(" " + lower + " ");
    if (at != std::string::npos) {
        const auto hex = kNamedColours.substr(at + lower.size() + 1, 6);
        return colour(std::string("#") + std::string(hex), current);
    }
    return std::nullopt;
}

// ── geometry ────────────────────────────────────────────────────────────────
using Poly = std::vector<Vec2>;   // one flattened subpath, in device pixels
struct Flat {
    std::vector<Poly> polys;
    std::vector<bool> closed;
};

/// Builds device-space polylines from path commands under a transform,
/// flattening curves to `tol` device pixels.
/// A path vertex for markers: where it is and the tangent going in / out, in user space.
struct Mark {
    Vec2 pos{}, in{}, out{};
    bool has_in = false, has_out = false;
};

class PathBuilder {
  public:
    PathBuilder(Affine xf, float tol) : xf_(xf), tol_(tol) {}
    void move(Vec2 p) {
        finish(false); cur_ = start_ = p; out_.polys.push_back({xf_.apply(p)}); open_ = true;
        sub_first_ = marks_.size();
        marks_.push_back(Mark{p, {}, {}, false, false});
    }
    void line(Vec2 p) { ensure(); seg_mark(p - cur_, p - cur_, p); cur_ = p; out_.polys.back().push_back(xf_.apply(p)); }
    void cubic(Vec2 c1, Vec2 c2, Vec2 p) {
        ensure();
        if (rec_) {
            Vec2 t0 = c1 - cur_, t1 = p - c2;
            if (t0 == Vec2{}) t0 = c2 - cur_;
            if (t0 == Vec2{}) t0 = p - cur_;
            if (t1 == Vec2{}) t1 = p - c1;
            if (t1 == Vec2{}) t1 = p - cur_;
            seg_mark(t0, t1, p);
        }
        const Vec2 a = xf_.apply(cur_), b = xf_.apply(c1), c = xf_.apply(c2), d = xf_.apply(p);
        const int n = std::clamp(typo::detail::cubic_steps(a, b, c, d, tol_), 1, 256);
        for (int i = 1; i <= n; ++i) out_.polys.back().push_back(typo::detail::cubic_at(a, b, c, d, static_cast<float>(i) / static_cast<float>(n)));
        cur_ = p;
    }
    void quad(Vec2 c, Vec2 p) { cubic(cur_ + (c - cur_) * (2.0f / 3.0f), p + (c - p) * (2.0f / 3.0f), p); }
    void close() {
        if (open_) {
            if (cur_ != start_) line(start_);
            // the subpath's last and first vertex are the same point: each sees the other's tangent
            if (sub_first_ < marks_.size() && marks_.size() > sub_first_ + 1) {
                Mark& f = marks_[sub_first_];
                Mark& l = marks_.back();
                if (l.has_in) { f.in = l.in; f.has_in = true; }
                if (f.has_out) { l.out = f.out; l.has_out = true; }
            }
            finish(true); cur_ = start_;
        }
    }
    /// SVG elliptical arc (F.6.5 endpoint -> centre parameterization).
    void arc(float rx, float ry, float rot_deg, bool large, bool sweep, Vec2 p) {
        const Vec2 p0 = cur_;
        if (p0 == p) return;
        rx = std::fabs(rx); ry = std::fabs(ry);
        if (rx < 1e-6f || ry < 1e-6f) { line(p); return; }
        const float phi = rot_deg * 3.14159265f / 180.0f, cs = std::cos(phi), sn = std::sin(phi);
        const float dx = (p0.x - p.x) / 2, dy = (p0.y - p.y) / 2;
        const float x1 = cs * dx + sn * dy, y1 = -sn * dx + cs * dy;
        const float lambda = (x1 * x1) / (rx * rx) + (y1 * y1) / (ry * ry);
        if (lambda > 1) { const float k = std::sqrt(lambda); rx *= k; ry *= k; }
        const float num = rx * rx * ry * ry - rx * rx * y1 * y1 - ry * ry * x1 * x1;
        const float den = rx * rx * y1 * y1 + ry * ry * x1 * x1;
        float co = den > 0 ? std::sqrt(std::max(0.0f, num / den)) : 0;
        if (large == sweep) co = -co;
        const float cxp = co * rx * y1 / ry, cyp = -co * ry * x1 / rx;
        const float cx = cs * cxp - sn * cyp + (p0.x + p.x) / 2, cy = sn * cxp + cs * cyp + (p0.y + p.y) / 2;
        const auto angle = [](float ux, float uy, float vx, float vy) {
            const float a = std::atan2(ux * vy - uy * vx, ux * vx + uy * vy);
            return a;
        };
        const float t1 = angle(1, 0, (x1 - cxp) / rx, (y1 - cyp) / ry);
        float dt = angle((x1 - cxp) / rx, (y1 - cyp) / ry, (-x1 - cxp) / rx, (-y1 - cyp) / ry);
        if (!sweep && dt > 0) dt -= 2 * 3.14159265f;
        else if (sweep && dt < 0) dt += 2 * 3.14159265f;
        const int segs = std::max(1, static_cast<int>(std::ceil(std::fabs(dt) / (3.14159265f / 2))));
        const float step = dt / static_cast<float>(segs);
        const float k = 4.0f / 3.0f * std::tan(step / 4);
        float t = t1;
        // one vertex for the whole arc, not one per cubic piece
        Vec2 first_t{}, last_t{};
        rec_ = false;
        for (int i = 0; i < segs; ++i) {
            const float c1 = std::cos(t), s1 = std::sin(t), c2 = std::cos(t + step), s2 = std::sin(t + step);
            const auto pt = [&](float ex, float ey) { return Vec2{cx + rx * ex * cs - ry * ey * sn, cy + rx * ex * sn + ry * ey * cs}; };
            const Vec2 q1 = pt(c1 - k * s1, s1 + k * c1), q2 = pt(c2 + k * s2, s2 - k * c2);
            const Vec2 end = i == segs - 1 ? p : pt(c2, s2);
            if (i == 0) first_t = q1 == p0 ? q2 - p0 : q1 - p0;
            if (i == segs - 1) last_t = end == q2 ? end - q1 : end - q2;
            cubic(q1, q2, end);
            t += step;
        }
        rec_ = true;
        if (first_t == Vec2{}) first_t = p - p0;
        if (last_t == Vec2{}) last_t = p - p0;
        if (!marks_.empty()) {
            // the cubics ran with recording off: add the arc's single vertex
            marks_.back().out = first_t; marks_.back().has_out = true;
            marks_.push_back(Mark{p, last_t, {}, true, false});
        }
    }
    [[nodiscard]] Vec2 cur() const { return cur_; }
    Flat take() { finish(false); return std::move(out_); }
    [[nodiscard]] const std::vector<Mark>& marks() const { return marks_; }

  private:
    void ensure() {
        if (!open_) {
            out_.polys.push_back({xf_.apply(cur_)}); start_ = cur_; open_ = true;
            sub_first_ = marks_.size();
            marks_.push_back(Mark{cur_, {}, {}, false, false});
        }
    }
    void seg_mark(Vec2 t0, Vec2 t1, Vec2 p) {
        if (!marks_.empty()) { marks_.back().out = t0; marks_.back().has_out = true; }
        marks_.push_back(Mark{p, t1, {}, true, false});
    }
    void finish(bool closed) {
        if (open_) { out_.closed.push_back(closed); open_ = false; }
    }
    Affine xf_;
    float tol_;
    Flat out_;
    Vec2 cur_{}, start_{};
    bool open_ = false;
    bool rec_ = true;
    std::size_t sub_first_ = 0;
    std::vector<Mark> marks_;
};

inline void path_data(std::string_view d, PathBuilder& pb) {
    Scanner sc{d};
    char cmd = 0;
    Vec2 last_ctrl{};
    char last_cmd = 0;
    while (true) {
        sc.sep();
        if (sc.p >= sc.s.size()) break;
        const char c = sc.s[sc.p];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) { cmd = c; ++sc.p; }
        else if (!cmd) break;
        const bool rel = cmd >= 'a';
        const Vec2 o = rel ? pb.cur() : Vec2{};
        const auto pt = [&]() -> std::optional<Vec2> {
            const auto x = sc.number(); if (!x) return std::nullopt;
            const auto y = sc.number(); if (!y) return std::nullopt;
            return Vec2{*x, *y} + o;
        };
        bool ok = true;
        switch (cmd | 0x20) {   // lower case
            case 'm': {
                const auto p = pt(); if (!p) { ok = false; break; }
                pb.move(*p);
                cmd = rel ? 'l' : 'L';   // further pairs are line-tos
                break;
            }
            case 'l': { const auto p = pt(); if (!p) { ok = false; break; } pb.line(*p); break; }
            case 'h': { const auto x = sc.number(); if (!x) { ok = false; break; } pb.line({*x + o.x, pb.cur().y}); break; }
            case 'v': { const auto y = sc.number(); if (!y) { ok = false; break; } pb.line({pb.cur().x, *y + o.y}); break; }
            case 'c': {
                const auto a = pt(), b = pt(), p = pt(); if (!a || !b || !p) { ok = false; break; }
                pb.cubic(*a, *b, *p); last_ctrl = *b; break;
            }
            case 's': {
                const Vec2 cur = pb.cur();
                const Vec2 a = (last_cmd | 0x20) == 'c' || (last_cmd | 0x20) == 's' ? cur * 2.0f - last_ctrl : cur;
                const auto b = pt(), p = pt(); if (!b || !p) { ok = false; break; }
                pb.cubic(a, *b, *p); last_ctrl = *b; break;
            }
            case 'q': {
                const auto a = pt(), p = pt(); if (!a || !p) { ok = false; break; }
                pb.quad(*a, *p); last_ctrl = *a; break;
            }
            case 't': {
                const Vec2 cur = pb.cur();
                const Vec2 a = (last_cmd | 0x20) == 'q' || (last_cmd | 0x20) == 't' ? cur * 2.0f - last_ctrl : cur;
                const auto p = pt(); if (!p) { ok = false; break; }
                pb.quad(a, *p); last_ctrl = a; break;
            }
            case 'a': {
                const auto rx = sc.number(), ry = sc.number(), rot = sc.number();
                const auto large = sc.flag(), sweep = sc.flag();
                const auto p = pt();
                if (!rx || !ry || !rot || !large || !sweep || !p) { ok = false; break; }
                pb.arc(*rx, *ry, *rot, *large, *sweep, *p);
                break;
            }
            case 'z': pb.close(); break;
            default: ok = false;
        }
        if (!ok) break;
        last_cmd = cmd;
        if ((cmd | 0x20) == 'z') { cmd = 0; last_cmd = 'z'; }
    }
}

inline Affine transform_attr(std::string_view v) {
    Affine m = Affine::identity();
    std::size_t p = 0;
    while (p < v.size()) {
        const auto open = v.find('(', p);
        if (open == std::string_view::npos) break;
        const auto close = v.find(')', open);
        if (close == std::string_view::npos) break;
        std::string_view fn = v.substr(p, open - p);
        while (!fn.empty() && (fn.front() == ' ' || fn.front() == ',' || fn.front() == '\n' || fn.front() == '\t')) fn.remove_prefix(1);
        while (!fn.empty() && fn.back() == ' ') fn.remove_suffix(1);
        const auto a = numbers(v.substr(open + 1, close - open - 1));
        const auto n = a.size();
        Affine t = Affine::identity();
        constexpr float deg = 3.14159265f / 180.0f;
        if (fn == "matrix" && n == 6) t = Affine{a[0], a[1], a[2], a[3], a[4], a[5]};
        else if (fn == "translate" && n >= 1) t = Affine::translation({a[0], n > 1 ? a[1] : 0.0f});
        else if (fn == "scale" && n >= 1) t = Affine::scaling({a[0], n > 1 ? a[1] : a[0]});
        else if (fn == "rotate" && n >= 1) t = n >= 3 ? Affine::rotation_about(a[0] * deg, {a[1], a[2]}) : Affine::rotation(a[0] * deg);
        else if (fn == "skewX" && n >= 1) t = Affine{1, 0, std::tan(a[0] * deg), 1, 0, 0};
        else if (fn == "skewY" && n >= 1) t = Affine{1, std::tan(a[0] * deg), 0, 1, 0, 0};
        m = m * t;
        p = close + 1;
    }
    return m;
}

// ── style ───────────────────────────────────────────────────────────────────
struct Paint {
    enum class Kind : std::uint8_t { none, colour, ref } kind = Kind::none;
    Rgba        c{};
    std::string ref;   // gradient id
};

struct Style {
    Paint fill{Paint::Kind::colour, Rgba{0, 0, 0, 1}, {}};
    Paint stroke{};
    float fill_opacity = 1, stroke_opacity = 1, opacity = 1;
    float stroke_width = 1, miter_limit = 4;
    bool  even_odd = false;
    enum class Cap : std::uint8_t { butt, round, square } cap = Cap::butt;
    enum class Join : std::uint8_t { miter, round, bevel } join = Join::miter;
    std::vector<float> dashes;
    float dash_offset = 0;
    Rgba  current{0, 0, 0, 1};
    std::string marker_start, marker_mid, marker_end;   ///< url(#marker) values, inherited
    std::string font_family = "sans-serif";
    float font_size = 16;
    int   font_weight = 400;
    bool  italic = false;
    int   anchor = 0;            ///< text-anchor: 0 start, 1 middle, 2 end
    float letter_spacing = 0;
    bool  visible = true;
    bool  display = true;
};

/// One property: presentation attributes and style="" share this.
inline void apply_property(Style& s, std::string_view k, std::string_view v, float pct_of) {
    while (!v.empty() && v.front() == ' ') v.remove_prefix(1);
    while (!v.empty() && (v.back() == ' ' || v.back() == ';')) v.remove_suffix(1);
    if (const auto imp = v.find("!important"); imp != std::string_view::npos) v = v.substr(0, imp);
    if (v == "inherit" || v.empty()) return;
    const auto paint = [&](Paint& p) {
        if (v == "none") { p.kind = Paint::Kind::none; return; }
        if (v.starts_with("url(")) {
            const auto close = v.find(')');
            std::string_view id = v.substr(4, close == std::string_view::npos ? std::string_view::npos : close - 4);
            while (!id.empty() && (id.front() == '#' || id.front() == '\'' || id.front() == '"' || id.front() == ' ')) id.remove_prefix(1);
            while (!id.empty() && (id.back() == '\'' || id.back() == '"' || id.back() == ' ')) id.remove_suffix(1);
            p.kind = Paint::Kind::ref;
            p.ref = std::string(id);
            // a fallback colour after url(...) is used if the reference is missing
            if (close != std::string_view::npos)
                if (auto fc = colour(v.substr(close + 1), s.current)) p.c = *fc;
            return;
        }
        if (auto c = colour(v, s.current)) { p.kind = Paint::Kind::colour; p.c = *c; }
    };
    const auto num = [&](float dflt) { Scanner sc{v}; const auto n = sc.number(); return n ? *n : dflt; };
    if (k == "fill") paint(s.fill);
    else if (k == "stroke") paint(s.stroke);
    else if (k == "color") { if (auto c = colour(v, s.current)) s.current = *c; }
    else if (k == "fill-opacity") s.fill_opacity = std::clamp(num(1), 0.0f, 1.0f);
    else if (k == "stroke-opacity") s.stroke_opacity = std::clamp(num(1), 0.0f, 1.0f);
    else if (k == "opacity") s.opacity *= std::clamp(num(1), 0.0f, 1.0f);
    else if (k == "stroke-width") s.stroke_width = std::max(0.0f, length(v, pct_of, 1));
    else if (k == "stroke-miterlimit") s.miter_limit = std::max(1.0f, num(4));
    else if (k == "fill-rule") s.even_odd = v == "evenodd";
    else if (k == "stroke-linecap") s.cap = v == "round" ? Style::Cap::round : v == "square" ? Style::Cap::square : Style::Cap::butt;
    else if (k == "stroke-linejoin") s.join = v == "round" ? Style::Join::round : v == "bevel" ? Style::Join::bevel : Style::Join::miter;
    else if (k == "stroke-dasharray") { s.dashes = v == "none" ? std::vector<float>{} : numbers(v); }
    else if (k == "stroke-dashoffset") s.dash_offset = length(v, pct_of, 0);
    else if (k == "font-family") s.font_family = std::string(v);
    else if (k == "font-size") {
        Scanner sc{v};
        const auto n = sc.number();
        const auto unit = n ? v.substr(sc.p) : v;
        if (!n) {
            std::string_view t = v;
            while (!t.empty() && t.front() == ' ') t.remove_prefix(1);
            while (!t.empty() && t.back() == ' ') t.remove_suffix(1);
            static constexpr std::pair<std::string_view, float> names[] = {{"xx-small", 9}, {"x-small", 10}, {"small", 13}, {"medium", 16}, {"large", 18}, {"x-large", 24}, {"xx-large", 32}};
            for (const auto& [nm, px] : names) if (t == nm) s.font_size = px;
            if (t == "larger") s.font_size *= 1.2f;
            else if (t == "smaller") s.font_size /= 1.2f;
        } else if (unit.starts_with("%")) s.font_size *= *n / 100.0f;
        else if (unit.starts_with("em")) s.font_size *= *n;
        else if (unit.starts_with("ex")) s.font_size *= *n / 2;
        else s.font_size = length(v, s.font_size, s.font_size);
        s.font_size = std::max(0.0f, s.font_size);
    }
    else if (k == "font-weight") {
        std::string_view t = v;
        while (!t.empty() && t.front() == ' ') t.remove_prefix(1);
        if (t.starts_with("bold")) s.font_weight = t.starts_with("bolder") ? std::min(900, s.font_weight + 300) : 700;
        else if (t.starts_with("normal")) s.font_weight = 400;
        else if (t.starts_with("lighter")) s.font_weight = std::max(100, s.font_weight - 300);
        else { Scanner sc{t}; if (const auto n = sc.number()) s.font_weight = std::clamp(static_cast<int>(*n), 1, 1000); }
    }
    else if (k == "font-style") { std::string_view t = v; while (!t.empty() && t.front() == ' ') t.remove_prefix(1); s.italic = t.starts_with("italic") || t.starts_with("oblique"); }
    else if (k == "text-anchor") { std::string_view t = v; while (!t.empty() && t.front() == ' ') t.remove_prefix(1); s.anchor = t.starts_with("middle") ? 1 : t.starts_with("end") ? 2 : 0; }
    else if (k == "letter-spacing") s.letter_spacing = length(v, s.font_size, 0);
    else if (k == "marker") s.marker_start = s.marker_mid = s.marker_end = std::string(v);
    else if (k == "marker-start") s.marker_start = std::string(v);
    else if (k == "marker-mid") s.marker_mid = std::string(v);
    else if (k == "marker-end") s.marker_end = std::string(v);
    else if (k == "visibility") s.visible = v == "visible";
    else if (k == "display") s.display = v != "none";
}

inline void apply_style(Style& s, const Element& e, float pct_of) {
    // "color" first: currentColor in this element's other properties uses it
    if (const auto* c = e.attr("color")) apply_property(s, "color", *c, pct_of);
    for (const auto& [k, v] : e.attrs) if (k != "style" && k != "color" && k != "opacity") apply_property(s, k, v, pct_of);
    if (const auto* st = e.attr("style")) {
        std::string_view all = *st;
        while (!all.empty()) {
            const auto semi = all.find(';');
            const auto decl = all.substr(0, semi);
            if (const auto colon = decl.find(':'); colon != std::string_view::npos) {
                std::string_view k = decl.substr(0, colon);
                while (!k.empty() && (k.front() == ' ' || k.front() == '\n' || k.front() == '\t')) k.remove_prefix(1);
                while (!k.empty() && k.back() == ' ') k.remove_suffix(1);
                if (k != "opacity") apply_property(s, k, decl.substr(colon + 1), pct_of);
            }
            if (semi == std::string_view::npos) break;
            all.remove_prefix(semi + 1);
        }
    }
}

[[nodiscard]] inline float own_opacity(const Element& e) {
    float o = 1;
    Style tmp;
    if (const auto* a = e.attr("opacity")) { apply_property(tmp, "opacity", *a, 0); o = tmp.opacity; }
    if (const auto* st = e.attr("style")) {   // the last `opacity` declaration wins (not fill-opacity)
        std::string_view all = *st;
        while (!all.empty()) {
            const auto semi = all.find(';');
            const auto decl = all.substr(0, semi);
            if (const auto colon = decl.find(':'); colon != std::string_view::npos) {
                std::string_view k = decl.substr(0, colon);
                while (!k.empty() && std::isspace(static_cast<unsigned char>(k.front()))) k.remove_prefix(1);
                while (!k.empty() && std::isspace(static_cast<unsigned char>(k.back()))) k.remove_suffix(1);
                if (k == "opacity") {
                    Style t2;
                    apply_property(t2, "opacity", decl.substr(colon + 1), 0);
                    o = t2.opacity;
                }
            }
            if (semi == std::string_view::npos) break;
            all.remove_prefix(semi + 1);
        }
    }
    return o;
}

// ── stroking ────────────────────────────────────────────────────────────────
/// Split polylines into dashes (lengths in device pixels).
inline Flat dash(const Flat& in, const std::vector<float>& pattern, float offset) {
    float total = 0;
    for (float d : pattern) total += std::max(0.0f, d);
    if (pattern.empty() || total <= 0) return in;
    std::vector<float> pat = pattern;
    if (pat.size() % 2) pat.insert(pat.end(), pattern.begin(), pattern.end());
    Flat out;
    for (std::size_t k = 0; k < in.polys.size(); ++k) {
        Poly poly = in.polys[k];
        if (in.closed[k] && !poly.empty()) poly.push_back(poly.front());
        std::size_t idx = 0;
        float left = 0;
        float off = std::fmod(offset, total);
        if (off < 0) off += total;
        // skip `off` into the pattern
        while (true) { const float d = std::max(0.0f, pat[idx]); if (off < d) { left = d - off; break; } off -= d; idx = (idx + 1) % pat.size(); }
        bool on = idx % 2 == 0;
        Poly cur;
        if (on && !poly.empty()) cur.push_back(poly[0]);
        for (std::size_t i = 1; i < poly.size(); ++i) {
            Vec2 a = poly[i - 1];
            const Vec2 b = poly[i];
            float seg = distance(a, b);
            while (seg > 0) {
                if (left >= seg) {
                    left -= seg;
                    if (on) cur.push_back(b);
                    seg = 0;
                } else {
                    const Vec2 m = a + (b - a) * (left / seg);
                    if (on) { cur.push_back(m); out.polys.push_back(std::move(cur)); out.closed.push_back(false); cur.clear(); }
                    else cur = {m};
                    seg -= left;
                    a = m;
                    on = !on;
                    idx = (idx + 1) % pat.size();
                    left = std::max(1e-3f, pat[idx]);
                }
            }
        }
        if (on && cur.size() > 1) { out.polys.push_back(std::move(cur)); out.closed.push_back(false); }
    }
    return out;
}

/// The outline of a stroke as polygons: ONE contour per open subpath (left
/// side forward, end cap, right side back, start cap) and two per closed one,
/// the way a real stroker builds it. The rasteriser sums signed area, so the
/// old "a quad per segment plus a disc per join" overlapped itself along every
/// curve and over-counted the edge pixels where the pieces met (up to 46%
/// coverage error on a plain stroked ellipse). One contour per side puts every
/// boundary pixel under exactly one edge.
inline void stroke_polys(const Flat& f, float w, const Style& st, std::vector<Poly>& out, float tol = 0.02f) {
    constexpr float pi = 3.14159265f;
    const float hw = w / 2;
    // angular step of an arc of radius hw whose chords sag at most `tol`
    const float arc_step = hw > tol ? std::max(0.05f, 2.0f * std::acos(1.0f - tol / hw)) : pi;
    const auto rot = [](Vec2 v, float a) { const float c = std::cos(a), s = std::sin(a); return Vec2{v.x * c - v.y * s, v.x * s + v.y * c}; };
    const auto left = [](Vec2 d) { return Vec2{-d.y, d.x}; };
    const auto signed_area = [](const Poly& p) {
        float area = 0;
        for (std::size_t i = 0; i < p.size(); ++i) area += cross(p[i], p[(i + 1) % p.size()]);
        return area;
    };
    const auto oriented = [&](Poly p) {
        if (signed_area(p) < 0) std::reverse(p.begin(), p.end());
        out.push_back(std::move(p));
    };
    const auto disc = [&](Vec2 c) {
        const int n = std::clamp(static_cast<int>(std::ceil(2 * pi / arc_step)), 8, 256);
        Poly p;
        for (int i = 0; i < n; ++i) {
            const float t = 2 * pi * static_cast<float>(i) / static_cast<float>(n);
            p.push_back({c.x + hw * std::cos(t), c.y + hw * std::sin(t)});
        }
        oriented(std::move(p));
    };

    // One side of the stroke: the offset (to the LEFT of travel) of `pts`, with
    // the joins. Right side = the same call on the reversed points.
    const auto side = [&](const Poly& pts, bool closed, Poly& o) {
        const std::size_t n = pts.size();
        const std::size_t segs = closed ? n : n - 1;
        std::vector<Vec2> dir(segs);
        std::vector<float> len(segs);
        for (std::size_t i = 0; i < segs; ++i) {
            const Vec2 v = pts[(i + 1) % n] - pts[i];
            len[i] = v.length();
            dir[i] = v * (1.0f / len[i]);
        }
        if (!closed) o.push_back(pts[0] + left(dir[0]) * hw);
        for (std::size_t i = closed ? 0 : 1; i < (closed ? n : n - 1); ++i) {
            const std::size_t pi_ = (i + segs - 1) % segs, ni = i % segs;   // incoming / outgoing segment
            const Vec2 p = pts[i], d0 = dir[pi_], d1 = dir[ni];
            const Vec2 n0 = left(d0), n1 = left(d1);
            const Vec2 o0 = p + n0 * hw, o1 = p + n1 * hw;
            const float turn = cross(d0, d1), cosd = dot(d0, d1);
            if (std::fabs(turn) < 1e-6f && cosd > 0) { o.push_back(o1); continue; }   // straight on
            if (turn > 0) {
                // inner side: the offset lines cross at a single point when both segments are
                // long enough; otherwise go through the pivot (no holes, no loops)
                const float tan_half = turn / (1.0f + cosd);
                if (hw * tan_half <= std::min(len[pi_], len[ni]))
                    o.push_back(p + (n0 + n1) * (hw / (1.0f + cosd)));
                else { o.push_back(o0); o.push_back(p); o.push_back(o1); }
                continue;
            }
            // outer side
            if (st.join == Style::Join::round) {
                const float theta = std::atan2(std::fabs(turn), cosd);   // 0..pi
                const int steps = std::max(1, static_cast<int>(std::ceil(theta / arc_step)));
                o.push_back(o0);
                for (int k = 1; k < steps; ++k) o.push_back(p + rot(n0 * hw, -theta * static_cast<float>(k) / static_cast<float>(steps)));
                o.push_back(o1);
            } else if (st.join == Style::Join::miter && cosd > -0.9999f) {
                const float cos_half = std::sqrt(std::max(0.0f, (1.0f + cosd) / 2));   // cos(theta/2)
                const float ratio = cos_half > 1e-5f ? 1.0f / cos_half : 1e9f;
                o.push_back(o0);
                if (ratio <= st.miter_limit) o.push_back(p + (n0 + n1).normalized() * (hw * ratio));
                o.push_back(o1);
            } else {
                o.push_back(o0); o.push_back(o1);
            }
        }
        if (!closed) o.push_back(pts[n - 1] + left(dir[segs - 1]) * hw);
    };
    // the cap at `end`, travelling along `d`: from the left offset round to the right one
    const auto cap = [&](Vec2 end, Vec2 d, Poly& o) {
        const Vec2 u = left(d) * hw;
        if (st.cap == Style::Cap::round) {
            const int steps = std::max(2, static_cast<int>(std::ceil(pi / arc_step)));
            for (int k = 1; k < steps; ++k) o.push_back(end + rot(u, -pi * static_cast<float>(k) / static_cast<float>(steps)));
        } else if (st.cap == Style::Cap::square) {
            o.push_back(end + u + d * hw);
            o.push_back(end - u + d * hw);
        }
    };

    for (std::size_t k = 0; k < f.polys.size(); ++k) {
        Poly pts;
        for (const Vec2 p : f.polys[k]) if (pts.empty() || distance(pts.back(), p) > 1e-4f) pts.push_back(p);
        const bool closed = f.closed[k];
        if (closed && pts.size() > 2 && distance(pts.front(), pts.back()) < 1e-4f) pts.pop_back();
        if (pts.size() == 1) {   // a zero-length subpath: a dot with round / square caps
            if (st.cap == Style::Cap::round) disc(pts[0]);
            else if (st.cap == Style::Cap::square)
                oriented({{pts[0].x - hw, pts[0].y - hw}, {pts[0].x + hw, pts[0].y - hw}, {pts[0].x + hw, pts[0].y + hw}, {pts[0].x - hw, pts[0].y + hw}});
            continue;
        }
        if (pts.size() < 2) continue;
        Poly rev(pts.rbegin(), pts.rend());
        if (closed && pts.size() >= 3) {
            Poly l, r;
            side(pts, true, l);
            side(rev, true, r);
            // the ring has winding +1 when the bigger of the two loops runs positive; make
            // that so for every subpath, or overlapping subpaths would cancel
            const float al = signed_area(l), ar = signed_area(r);
            const bool flip = (std::fabs(al) >= std::fabs(ar) ? al : ar) < 0;
            if (flip) { std::reverse(l.begin(), l.end()); std::reverse(r.begin(), r.end()); }
            out.push_back(std::move(l));
            out.push_back(std::move(r));
        } else {
            // open (a closed two-point path strokes as the out-and-back line it is)
            Poly o;
            const std::size_t n = pts.size();
            side(pts, false, o);
            cap(pts[n - 1], (pts[n - 1] - pts[n - 2]).normalized(), o);
            side(rev, false, o);
            cap(pts[0], (pts[0] - pts[1]).normalized(), o);
            oriented(std::move(o));
        }
    }
}

// ── painting ────────────────────────────────────────────────────────────────
struct Stop { float offset; Rgba c; };
struct Gradient {
    bool radial = false, user_space = false;
    float x1 = 0, y1 = 0, x2 = 1, y2 = 0;    // linear (fractions or user units)
    float cx = 0.5f, cy = 0.5f, r = 0.5f, fx = 0.5f, fy = 0.5f;
    bool has_fx = false, has_fy = false;
    Affine xf = Affine::identity();
    enum class Spread : std::uint8_t { pad, reflect, repeat } spread = Spread::pad;
    std::vector<Stop> stops;
};

/// Premultiplied float canvas, y-down.
struct Canvas {
    int w, h;
    std::vector<float> px;
    const std::vector<float>* clip = nullptr;   ///< per-pixel 0..1 multiplier: the active clip-path / mask
    Canvas(int width, int height) : w(width), h(height), px(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4, 0.0f) {}
    void over(int x, int y, float r, float g, float b, float a) {
        if (a <= 0) return;
        const std::size_t at = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x);
        if (clip) {
            const float m = (*clip)[at];
            if (m <= 0) return;
            r *= m; g *= m; b *= m; a *= m;
        }
        float* d = &px[at * 4];
        const float k = 1 - a;
        d[0] = r + d[0] * k; d[1] = g + d[1] * k; d[2] = b + d[2] * k; d[3] = a + d[3] * k;
    }
};


// ── filters ─────────────────────────────────────────────────────────────────
/// A property as CSS would resolve it on this element: the last style="" declaration,
/// else the presentation attribute; empty if neither names it.
[[nodiscard]] inline std::string css_prop(const Element& e, std::string_view key) {
    std::string out;
    if (const auto* a = e.attr(key)) out = *a;
    if (const auto* st = e.attr("style")) {
        std::string_view all = *st;
        while (!all.empty()) {
            const auto semi = all.find(';');
            const auto decl = all.substr(0, semi);
            if (const auto colon = decl.find(':'); colon != std::string_view::npos) {
                std::string_view k = decl.substr(0, colon), v = decl.substr(colon + 1);
                while (!k.empty() && std::isspace(static_cast<unsigned char>(k.front()))) k.remove_prefix(1);
                while (!k.empty() && std::isspace(static_cast<unsigned char>(k.back()))) k.remove_suffix(1);
                while (!v.empty() && std::isspace(static_cast<unsigned char>(v.front()))) v.remove_prefix(1);
                while (!v.empty() && std::isspace(static_cast<unsigned char>(v.back()))) v.remove_suffix(1);
                if (k == key) out = std::string(v);
            }
            if (semi == std::string_view::npos) break;
            all.remove_prefix(semi + 1);
        }
    }
    return out;
}

/// An RGBA float image, premultiplied, in sRGB or linear light.
struct FImage {
    std::vector<float> px;
    bool lin = false;
};

[[nodiscard]] inline float srgb_to_lin(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
[[nodiscard]] inline float lin_to_srgb(float c) { return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f; }

inline void filter_space(FImage& im, bool lin) {
    if (im.lin == lin) return;
    for (std::size_t i = 0; i + 3 < im.px.size(); i += 4) {
        const float a = im.px[i + 3];
        if (a <= 0) continue;
        for (int k = 0; k < 3; ++k) {
            const float c = std::clamp(im.px[i + k] / a, 0.0f, 1.0f);
            im.px[i + k] = (lin ? srgb_to_lin(c) : lin_to_srgb(c)) * a;
        }
    }
    im.lin = lin;
}

/// out[i] = mean of in[i+lo .. i+hi] (zero outside), four channels, one line.
inline void box_line(const std::vector<float>& in, std::vector<float>& out, std::vector<float>& pre, int n, int lo, int hi) {
    pre.assign(static_cast<std::size_t>(n + 1) * 4, 0.0f);
    for (int i = 0; i < n; ++i)
        for (int c = 0; c < 4; ++c) pre[static_cast<std::size_t>(i + 1) * 4 + c] = pre[static_cast<std::size_t>(i) * 4 + c] + in[static_cast<std::size_t>(i) * 4 + c];
    const float inv = 1.0f / static_cast<float>(hi - lo + 1);
    for (int i = 0; i < n; ++i) {
        const int a = std::clamp(i + lo, 0, n), b = std::clamp(i + hi + 1, 0, n);
        for (int c = 0; c < 4; ++c) out[static_cast<std::size_t>(i) * 4 + c] = (pre[static_cast<std::size_t>(b) * 4 + c] - pre[static_cast<std::size_t>(a) * 4 + c]) * inv;
    }
}

/// Gaussian blur along one axis: a true kernel for small sigma, the spec's three box
/// blurs (which approximate it to within a fraction of a level) for large.
inline void blur_axis(std::vector<float>& px, int w, int h, bool horizontal, float sigma) {
    if (!(sigma > 0.0f)) return;
    const int n = horizontal ? w : h, lines = horizontal ? h : w;
    std::vector<float> line(static_cast<std::size_t>(n) * 4), tmp(line.size()), pre;
    std::vector<float> kernel;
    int radius = 0;
    int d = 0;
    if (sigma < 2.0f) {
        radius = static_cast<int>(std::ceil(sigma * 3.0f));
        float sum = 0;
        for (int i = -radius; i <= radius; ++i) { kernel.push_back(std::exp(-static_cast<float>(i * i) / (2 * sigma * sigma))); sum += kernel.back(); }
        for (auto& k : kernel) k /= sum;
    } else {
        d = static_cast<int>(std::floor(sigma * 3.0f * std::sqrt(2.0f * 3.14159265f) / 4.0f + 0.5f));
    }
    for (int l = 0; l < lines; ++l) {
        for (int i = 0; i < n; ++i) {
            const std::size_t at = horizontal ? (static_cast<std::size_t>(l) * w + i) * 4 : (static_cast<std::size_t>(i) * w + l) * 4;
            for (int c = 0; c < 4; ++c) line[static_cast<std::size_t>(i) * 4 + c] = px[at + c];
        }
        if (d == 0) {
            for (int i = 0; i < n; ++i)
                for (int c = 0; c < 4; ++c) {
                    float acc = 0;
                    for (int k = -radius; k <= radius; ++k) {
                        const int j = i + k;
                        if (j >= 0 && j < n) acc += line[static_cast<std::size_t>(j) * 4 + c] * kernel[static_cast<std::size_t>(k + radius)];
                    }
                    tmp[static_cast<std::size_t>(i) * 4 + c] = acc;
                }
            line.swap(tmp);
        } else if (d % 2) {
            for (int pass = 0; pass < 3; ++pass) { box_line(line, tmp, pre, n, -d / 2, d / 2); line.swap(tmp); }
        } else {
            box_line(line, tmp, pre, n, -d / 2, d / 2 - 1); line.swap(tmp);
            box_line(line, tmp, pre, n, -d / 2 + 1, d / 2); line.swap(tmp);
            box_line(line, tmp, pre, n, -d / 2, d / 2); line.swap(tmp);
        }
        for (int i = 0; i < n; ++i) {
            const std::size_t at = horizontal ? (static_cast<std::size_t>(l) * w + i) * 4 : (static_cast<std::size_t>(i) * w + l) * 4;
            for (int c = 0; c < 4; ++c) px[at + c] = line[static_cast<std::size_t>(i) * 4 + c];
        }
    }
}

/// feTurbulence's Perlin noise, as the SVG specification's reference code defines it.
class Turbulence {
  public:
    explicit Turbulence(long seed) {
        constexpr long m = 2147483647, a = 16807, q = 127773, r = 2836;
        if (seed <= 0) seed = -(seed % (m - 1)) + 1;
        if (seed > m - 1) seed = m - 1;
        const auto rnd = [&](long s) { long res = a * (s % q) - r * (s / q); if (res <= 0) res += m; return res; };
        for (int k = 0; k < 4; ++k) {
            for (int i = 0; i < kB; ++i) {
                lattice_[i] = i;
                for (int j = 0; j < 2; ++j) {
                    seed = rnd(seed);
                    grad_[k][i][j] = static_cast<double>((seed % (kB + kB)) - kB) / kB;
                }
                const double len = std::sqrt(grad_[k][i][0] * grad_[k][i][0] + grad_[k][i][1] * grad_[k][i][1]);
                if (len > 0) { grad_[k][i][0] /= len; grad_[k][i][1] /= len; }
            }
        }
        for (int i = kB - 1; i > 0; --i) {
            const int k = lattice_[i];
            seed = rnd(seed);
            const int j = static_cast<int>(seed % kB);
            lattice_[i] = lattice_[j];
            lattice_[j] = k;
        }
        for (int i = 0; i < kB + 2; ++i) {
            lattice_[kB + i] = lattice_[i];
            for (int k = 0; k < 4; ++k) for (int j = 0; j < 2; ++j) grad_[k][kB + i][j] = grad_[k][i][j];
        }
    }

    [[nodiscard]] double sample(int channel, double x, double y, double fx, double fy, int octaves, bool fractal) const {
        double sum = 0, ratio = 1;
        double vx = x * fx, vy = y * fy;
        for (int o = 0; o < octaves; ++o) {
            const double n = noise(channel, vx, vy);
            sum += (fractal ? n : std::fabs(n)) / ratio;
            vx *= 2; vy *= 2; ratio *= 2;
        }
        return sum;
    }

  private:
    static constexpr int kB = 0x100, kBM = 0xff;
    static constexpr double kN = 4096;
    int lattice_[kB + kB + 2]{};
    double grad_[4][kB + kB + 2][2]{};

    static double curve(double t) { return t * t * (3.0 - 2.0 * t); }
    static double lerp(double t, double a, double b) { return a + t * (b - a); }
    [[nodiscard]] double noise(int c, double vx, double vy) const {
        double t = vx + kN;
        const int bx0 = static_cast<int>(static_cast<long>(t)) & kBM, bx1 = (bx0 + 1) & kBM;
        const double rx0 = t - static_cast<double>(static_cast<long>(t)), rx1 = rx0 - 1.0;
        t = vy + kN;
        const int by0 = static_cast<int>(static_cast<long>(t)) & kBM, by1 = (by0 + 1) & kBM;
        const double ry0 = t - static_cast<double>(static_cast<long>(t)), ry1 = ry0 - 1.0;
        const int i = lattice_[bx0], j = lattice_[bx1];
        const int b00 = lattice_[i + by0], b10 = lattice_[j + by0], b01 = lattice_[i + by1], b11 = lattice_[j + by1];
        const double sx = curve(rx0), sy = curve(ry0);
        const auto* q = grad_[c][b00];
        double u = rx0 * q[0] + ry0 * q[1];
        q = grad_[c][b10];
        double v = rx1 * q[0] + ry0 * q[1];
        const double a = lerp(sx, u, v);
        q = grad_[c][b01];
        u = rx0 * q[0] + ry1 * q[1];
        q = grad_[c][b11];
        v = rx1 * q[0] + ry1 * q[1];
        return lerp(sy, a, lerp(sx, u, v));
    }
};

/// Run `f`'s primitives over `layer` (the element drawn on its own, premultiplied sRGB) in place.
/// Geometry is handled in device space: user-space lengths scale by the transform's axis scales.
inline void apply_filter(const Element& f, std::vector<float>& layer, int W, int H, const Affine& xf, float vw, float vh) {
    const std::size_t N = static_cast<std::size_t>(W) * H;
    // device bbox of what was drawn (stands in for the geometry's bounding box)
    int bx0 = W, by0 = H, bx1 = -1, by1 = -1;
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            if (layer[(static_cast<std::size_t>(y) * W + x) * 4 + 3] > 0.002f) { bx0 = std::min(bx0, x); bx1 = std::max(bx1, x); by0 = std::min(by0, y); by1 = std::max(by1, y); }
    const bool has_box = bx1 >= 0;
    const float bbx = has_box ? static_cast<float>(bx0) : 0, bby = has_box ? static_cast<float>(by0) : 0;
    const float bbw = has_box ? static_cast<float>(bx1 + 1 - bx0) : 0, bbh = has_box ? static_cast<float>(by1 + 1 - by0) : 0;
    const float sx = std::hypot(xf.a, xf.b), sy = std::hypot(xf.c, xf.d);

    struct Rect { float x0, y0, x1, y1; };
    const auto frac = [](const std::string* v, float dflt) -> float {
        if (!v) return dflt;
        Scanner sc{*v};
        const auto n = sc.number();
        if (!n) return dflt;
        return v->find('%') != std::string::npos ? *n / 100.0f : *n;
    };
    const bool f_obb = !(f.attr("filterUnits") && *f.attr("filterUnits") == "userSpaceOnUse");
    const bool p_obb = f.attr("primitiveUnits") && *f.attr("primitiveUnits") == "objectBoundingBox";
    const auto user_rect = [&](float x, float y, float w, float h) {
        const Vec2 a = xf.apply({x, y}), b = xf.apply({x + w, y}), c = xf.apply({x, y + h}), d = xf.apply({x + w, y + h});
        return Rect{std::min({a.x, b.x, c.x, d.x}), std::min({a.y, b.y, c.y, d.y}), std::max({a.x, b.x, c.x, d.x}), std::max({a.y, b.y, c.y, d.y})};
    };
    Rect region;
    if (f_obb) {
        const float fx = frac(f.attr("x"), -0.1f), fy = frac(f.attr("y"), -0.1f), fw = frac(f.attr("width"), 1.2f), fh = frac(f.attr("height"), 1.2f);
        region = {bbx + fx * bbw, bby + fy * bbh, bbx + (fx + fw) * bbw, bby + (fy + fh) * bbh};
    } else {
        const auto lenv = [&](const char* k, float pct, float dflt) { const auto* v = f.attr(k); return v ? length(*v, pct, dflt) : dflt; };
        region = user_rect(lenv("x", vw, -0.1f * vw), lenv("y", vh, -0.1f * vh), lenv("width", vw, 1.2f * vw), lenv("height", vh, 1.2f * vh));
    }
    region = {std::max(region.x0, 0.0f), std::max(region.y0, 0.0f), std::min(region.x1, static_cast<float>(W)), std::min(region.y1, static_cast<float>(H))};
    const auto clip_to = [&](FImage& im, const Rect& r) {
        const int x0 = std::clamp(static_cast<int>(std::lround(r.x0)), 0, W), x1 = std::clamp(static_cast<int>(std::lround(r.x1)), 0, W);
        const int y0 = std::clamp(static_cast<int>(std::lround(r.y0)), 0, H), y1 = std::clamp(static_cast<int>(std::lround(r.y1)), 0, H);
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x)
                if (x < x0 || x >= x1 || y < y0 || y >= y1)
                    for (int c = 0; c < 4; ++c) im.px[(static_cast<std::size_t>(y) * W + x) * 4 + c] = 0;
    };

    FImage source;
    source.px = layer;
    std::map<std::string, FImage, std::less<>> results;
    FImage last = source;
    bool have_last = false;
    const std::string f_space = css_prop(f, "color-interpolation-filters");

    const auto fetch = [&](const std::string* name) -> FImage {
        if (name) {
            if (*name == "SourceGraphic") return source;
            if (*name == "SourceAlpha") {
                FImage a = source;
                for (std::size_t i = 0; i < N; ++i) { a.px[i * 4] = a.px[i * 4 + 1] = a.px[i * 4 + 2] = 0; }
                return a;
            }
            if (*name == "BackgroundImage" || *name == "BackgroundAlpha" || *name == "FillPaint" || *name == "StrokePaint") {
                FImage e; e.px.assign(N * 4, 0.0f); return e;
            }
            if (const auto it = results.find(*name); it != results.end()) return it->second;
        }
        return have_last ? last : source;
    };
    const auto blank = [&](bool lin) { FImage e; e.px.assign(N * 4, 0.0f); e.lin = lin; return e; };

    for (const auto& kp : f.kids) {
        const Element& p = *kp;
        if (p.name.compare(0, 2, "fe") != 0) continue;
        std::string sp = css_prop(p, "color-interpolation-filters");
        if (sp.empty() || sp == "auto") sp = f_space;
        const bool lin = sp != "sRGB";
        FImage in1 = fetch(p.attr("in"));
        FImage in2 = fetch(p.attr("in2"));
        const auto want = [&](FImage& im) { filter_space(im, lin); };
        // number lists, in device units
        const auto nums = [&](const char* k) { const auto* v = p.attr(k); return v ? numbers(*v) : std::vector<float>{}; };
        const auto numd = [&](const char* k, float dflt) { const auto* v = p.attr(k); if (!v) return dflt; Scanner sc{*v}; const auto n = sc.number(); return n ? *n : dflt; };
        const auto dev_x = [&](float v) { return p_obb ? v * bbw : v * sx; };
        const auto dev_y = [&](float v) { return p_obb ? v * bbh : v * sy; };
        FImage out;
        const std::string& n = p.name;
        if (n == "feGaussianBlur" || n == "feDropShadow") {
            want(in1);
            auto sd = nums("stdDeviation");
            if (sd.empty()) sd = {n == "feDropShadow" ? 2.0f : 0.0f};
            const float bx = dev_x(std::max(0.0f, sd[0])), by = dev_y(std::max(0.0f, sd.size() > 1 ? sd[1] : sd[0]));
            FImage src = in1;
            if (n == "feDropShadow") for (std::size_t i = 0; i < N; ++i) src.px[i * 4] = src.px[i * 4 + 1] = src.px[i * 4 + 2] = 0;
            if (bx > 0 || by > 0) { blur_axis(src.px, W, H, true, bx); blur_axis(src.px, W, H, false, by); }
            else if (n == "feGaussianBlur") src = blank(lin);   // 0,0 disables the effect
            if (n == "feGaussianBlur") out = std::move(src);
            else {
                const float ox = p_obb ? numd("dx", 2) * bbw : numd("dx", 2) * sx, oy = p_obb ? numd("dy", 2) * bbh : numd("dy", 2) * sy;
                Rgba fc{0, 0, 0, 1};
                const std::string fcs = css_prop(p, "flood-color");
                if (!fcs.empty()) if (auto c = colour(fcs, Rgba{0, 0, 0, 1})) fc = *c;
                const std::string fos = css_prop(p, "flood-opacity");
                float fo = 1;
                if (!fos.empty()) { Scanner sc{fos}; if (auto v = sc.number()) fo = std::clamp(*v, 0.0f, 1.0f); }
                fo *= fc.a;
                const float r = lin ? srgb_to_lin(fc.r) : fc.r, g = lin ? srgb_to_lin(fc.g) : fc.g, b = lin ? srgb_to_lin(fc.b) : fc.b;
                out = blank(lin);
                for (int y = 0; y < H; ++y)
                    for (int x = 0; x < W; ++x) {
                        // shadow alpha sampled bilinearly at (x-ox, y-oy)
                        const float fx = static_cast<float>(x) - ox, fy = static_cast<float>(y) - oy;
                        const int x0 = static_cast<int>(std::floor(fx)), y0 = static_cast<int>(std::floor(fy));
                        const float tx = fx - static_cast<float>(x0), ty = fy - static_cast<float>(y0);
                        const auto at = [&](int xx, int yy) { return xx < 0 || yy < 0 || xx >= W || yy >= H ? 0.0f : src.px[(static_cast<std::size_t>(yy) * W + xx) * 4 + 3]; };
                        const float a = (at(x0, y0) * (1 - tx) + at(x0 + 1, y0) * tx) * (1 - ty) + (at(x0, y0 + 1) * (1 - tx) + at(x0 + 1, y0 + 1) * tx) * ty;
                        const float sa = a * fo;
                        float* o = &out.px[(static_cast<std::size_t>(y) * W + x) * 4];
                        const float* s = &in1.px[(static_cast<std::size_t>(y) * W + x) * 4];
                        const float k = 1 - s[3];
                        o[0] = s[0] + r * sa * k; o[1] = s[1] + g * sa * k; o[2] = s[2] + b * sa * k; o[3] = s[3] + sa * k;
                    }
            }
        } else if (n == "feOffset") {
            want(in1);
            const float ox = p_obb ? numd("dx", 0) * bbw : numd("dx", 0) * sx, oy = p_obb ? numd("dy", 0) * bbh : numd("dy", 0) * sy;
            // (dx,dy) is a user-space vector: rotate it with the transform
            Vec2 v{ox, oy};
            if (!p_obb) v = xf.apply_vector({numd("dx", 0), numd("dy", 0)});
            out = blank(lin);
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    const float fx = static_cast<float>(x) - v.x, fy = static_cast<float>(y) - v.y;
                    const int x0 = static_cast<int>(std::floor(fx)), y0 = static_cast<int>(std::floor(fy));
                    const float tx = fx - static_cast<float>(x0), ty = fy - static_cast<float>(y0);
                    for (int c = 0; c < 4; ++c) {
                        const auto at = [&](int xx, int yy) { return xx < 0 || yy < 0 || xx >= W || yy >= H ? 0.0f : in1.px[(static_cast<std::size_t>(yy) * W + xx) * 4 + c]; };
                        out.px[(static_cast<std::size_t>(y) * W + x) * 4 + c] = (at(x0, y0) * (1 - tx) + at(x0 + 1, y0) * tx) * (1 - ty) + (at(x0, y0 + 1) * (1 - tx) + at(x0 + 1, y0 + 1) * tx) * ty;
                    }
                }
        } else if (n == "feFlood") {
            Rgba fc{0, 0, 0, 1};
            const std::string fcs = css_prop(p, "flood-color");
            if (!fcs.empty()) if (auto c = colour(fcs, Rgba{0, 0, 0, 1})) fc = *c;
            const std::string fos = css_prop(p, "flood-opacity");
            float fo = 1;
            if (!fos.empty()) { Scanner sc{fos}; if (auto v = sc.number()) fo = std::clamp(*v, 0.0f, 1.0f); }
            const float a = fo * fc.a;
            const float r = lin ? srgb_to_lin(fc.r) : fc.r, g = lin ? srgb_to_lin(fc.g) : fc.g, b = lin ? srgb_to_lin(fc.b) : fc.b;
            out = blank(lin);
            for (std::size_t i = 0; i < N; ++i) { out.px[i * 4] = r * a; out.px[i * 4 + 1] = g * a; out.px[i * 4 + 2] = b * a; out.px[i * 4 + 3] = a; }
        } else if (n == "feMerge") {
            out = blank(lin);
            for (const auto& mk : p.kids) {
                if (mk->name != "feMergeNode") continue;
                FImage m = fetch(mk->attr("in"));
                want(m);
                for (std::size_t i = 0; i < N; ++i) {
                    const float k = 1 - m.px[i * 4 + 3];
                    for (int c = 0; c < 4; ++c) out.px[i * 4 + c] = m.px[i * 4 + c] + out.px[i * 4 + c] * k;
                }
            }
        } else if (n == "feBlend") {
            want(in1); want(in2);
            const std::string* mode = p.attr("mode");
            const std::string m = mode ? *mode : "normal";
            out = blank(lin);
            for (std::size_t i = 0; i < N; ++i) {
                const float* a = &in1.px[i * 4];   // top
                const float* b = &in2.px[i * 4];   // bottom
                for (int c = 0; c < 3; ++c) {
                    const float ca = a[c], cb = b[c], qa = a[3], qb = b[3];
                    float r;
                    if (m == "multiply") r = (1 - qa) * cb + (1 - qb) * ca + ca * cb;
                    else if (m == "screen") r = cb + ca - ca * cb;
                    else if (m == "darken") r = std::min((1 - qa) * cb + ca, (1 - qb) * ca + cb);
                    else if (m == "lighten") r = std::max((1 - qa) * cb + ca, (1 - qb) * ca + cb);
                    else r = (1 - qa) * cb + ca;
                    out.px[i * 4 + c] = r;
                }
                out.px[i * 4 + 3] = 1 - (1 - a[3]) * (1 - b[3]);
            }
        } else if (n == "feComposite") {
            want(in1); want(in2);
            const std::string* opv = p.attr("operator");
            const std::string op = opv ? *opv : "over";
            const float k1 = numd("k1", 0), k2 = numd("k2", 0), k3 = numd("k3", 0), k4 = numd("k4", 0);
            out = blank(lin);
            for (std::size_t i = 0; i < N; ++i) {
                const float* a = &in1.px[i * 4];
                const float* b = &in2.px[i * 4];
                float* o = &out.px[i * 4];
                for (int c = 0; c < 4; ++c) {
                    const float qa = a[3], qb = b[3];
                    if (op == "in") o[c] = a[c] * qb;
                    else if (op == "out") o[c] = a[c] * (1 - qb);
                    else if (op == "atop") o[c] = a[c] * qb + b[c] * (1 - qa);
                    else if (op == "xor") o[c] = a[c] * (1 - qb) + b[c] * (1 - qa);
                    else if (op == "arithmetic") o[c] = std::clamp(k1 * a[c] * b[c] + k2 * a[c] + k3 * b[c] + k4, 0.0f, 1.0f);
                    else o[c] = a[c] + b[c] * (1 - qa);
                }
                for (int c = 0; c < 3; ++c) o[c] = std::min(o[c], o[3]);
            }
        } else if (n == "feColorMatrix") {
            want(in1);
            const std::string* tv = p.attr("type");
            const std::string type = tv ? *tv : "matrix";
            auto vals = nums("values");
            std::array<float, 20> m{1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0};
            if (type == "matrix" && vals.size() == 20) std::copy(vals.begin(), vals.end(), m.begin());
            else if (type == "saturate") {
                const float s = vals.empty() ? 1.0f : vals[0];
                m = {0.213f + 0.787f * s, 0.715f - 0.715f * s, 0.072f - 0.072f * s, 0, 0,
                     0.213f - 0.213f * s, 0.715f + 0.285f * s, 0.072f - 0.072f * s, 0, 0,
                     0.213f - 0.213f * s, 0.715f - 0.715f * s, 0.072f + 0.928f * s, 0, 0, 0, 0, 0, 1, 0};
            } else if (type == "hueRotate") {
                const float ang = (vals.empty() ? 0.0f : vals[0]) * 3.14159265f / 180.0f, c = std::cos(ang), sn = std::sin(ang);
                m = {0.213f + c * 0.787f - sn * 0.213f, 0.715f - c * 0.715f - sn * 0.715f, 0.072f - c * 0.072f + sn * 0.928f, 0, 0,
                     0.213f - c * 0.213f + sn * 0.143f, 0.715f + c * 0.285f + sn * 0.140f, 0.072f - c * 0.072f - sn * 0.283f, 0, 0,
                     0.213f - c * 0.213f - sn * 0.787f, 0.715f - c * 0.715f + sn * 0.715f, 0.072f + c * 0.928f + sn * 0.072f, 0, 0, 0, 0, 0, 1, 0};
            } else if (type == "luminanceToAlpha") {
                m = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0.2125f, 0.7154f, 0.0721f, 0, 0};
            }
            out = blank(lin);
            for (std::size_t i = 0; i < N; ++i) {
                const float a = in1.px[i * 4 + 3];
                const float rgba[4] = {a > 0 ? in1.px[i * 4] / a : 0, a > 0 ? in1.px[i * 4 + 1] / a : 0, a > 0 ? in1.px[i * 4 + 2] / a : 0, a};
                float r[4];
                for (int c = 0; c < 4; ++c)
                    r[c] = std::clamp(m[c * 5] * rgba[0] + m[c * 5 + 1] * rgba[1] + m[c * 5 + 2] * rgba[2] + m[c * 5 + 3] * rgba[3] + m[c * 5 + 4], 0.0f, 1.0f);
                out.px[i * 4] = r[0] * r[3]; out.px[i * 4 + 1] = r[1] * r[3]; out.px[i * 4 + 2] = r[2] * r[3]; out.px[i * 4 + 3] = r[3];
            }
        } else if (n == "feComponentTransfer") {
            want(in1);
            out = blank(lin);
            const Element* fn[4] = {nullptr, nullptr, nullptr, nullptr};
            for (const auto& k : p.kids) {
                if (k->name == "feFuncR") fn[0] = k.get();
                else if (k->name == "feFuncG") fn[1] = k.get();
                else if (k->name == "feFuncB") fn[2] = k.get();
                else if (k->name == "feFuncA") fn[3] = k.get();
            }
            const auto transfer = [](const Element* e, float v) {
                if (!e) return v;
                const std::string* t = e->attr("type");
                if (!t) return v;
                const auto num = [&](const char* k, float d) { const auto* a = e->attr(k); if (!a) return d; Scanner sc{*a}; const auto q = sc.number(); return q ? *q : d; };
                if (*t == "linear") return num("slope", 1) * v + num("intercept", 0);
                if (*t == "gamma") return num("amplitude", 1) * std::pow(v, num("exponent", 1)) + num("offset", 0);
                const auto* tv = e->attr("tableValues");
                const auto tab = tv ? numbers(*tv) : std::vector<float>{};
                if (tab.empty()) return v;
                const std::size_t nn = tab.size();
                if (*t == "table") {
                    if (nn == 1) return tab[0];
                    const float pos = v * static_cast<float>(nn - 1);
                    const std::size_t k = std::min(static_cast<std::size_t>(pos), nn - 2);
                    return tab[k] + (pos - static_cast<float>(k)) * (tab[k + 1] - tab[k]);
                }
                if (*t == "discrete") return tab[std::min(static_cast<std::size_t>(v * static_cast<float>(nn)), nn - 1)];
                return v;
            };
            for (std::size_t i = 0; i < N; ++i) {
                const float a = in1.px[i * 4 + 3];
                float c[4] = {a > 0 ? in1.px[i * 4] / a : 0, a > 0 ? in1.px[i * 4 + 1] / a : 0, a > 0 ? in1.px[i * 4 + 2] / a : 0, a};
                for (int k = 0; k < 4; ++k) c[k] = std::clamp(transfer(fn[k], c[k]), 0.0f, 1.0f);
                out.px[i * 4] = c[0] * c[3]; out.px[i * 4 + 1] = c[1] * c[3]; out.px[i * 4 + 2] = c[2] * c[3]; out.px[i * 4 + 3] = c[3];
            }
        } else if (n == "feMorphology") {
            want(in1);
            const auto rv = nums("radius");
            const std::string* ov = p.attr("operator");
            const bool dilate = ov && *ov == "dilate";
            const int rx = static_cast<int>(std::lround(dev_x(rv.empty() ? 0.0f : std::max(0.0f, rv[0])))), ry = static_cast<int>(std::lround(dev_y(rv.empty() ? 0.0f : std::max(0.0f, rv.size() > 1 ? rv[1] : rv[0]))));
            FImage a = in1;
            for (int pass = 0; pass < 2; ++pass) {
                const int r = pass == 0 ? rx : ry;
                FImage b = a;
                for (int y = 0; y < H; ++y)
                    for (int x = 0; x < W; ++x)
                        for (int c = 0; c < 4; ++c) {
                            float v = dilate ? 0.0f : 1.0f;
                            for (int k = -r; k <= r; ++k) {
                                const int xx = pass == 0 ? x + k : x, yy = pass == 0 ? y : y + k;
                                const float q = xx < 0 || yy < 0 || xx >= W || yy >= H ? 0.0f : a.px[(static_cast<std::size_t>(yy) * W + xx) * 4 + c];
                                v = dilate ? std::max(v, q) : std::min(v, q);
                            }
                            b.px[(static_cast<std::size_t>(y) * W + x) * 4 + c] = v;
                        }
                a = std::move(b);
            }
            out = std::move(a);
        } else if (n == "feTurbulence") {
            const auto bf = nums("baseFrequency");
            const double fx = bf.empty() ? 0.0 : static_cast<double>(std::max(0.0f, bf[0])), fy = bf.empty() ? 0.0 : static_cast<double>(std::max(0.0f, bf.size() > 1 ? bf[1] : bf[0]));
            const int octaves = std::clamp(static_cast<int>(numd("numOctaves", 1)), 0, 12);
            const std::string* tp = p.attr("type");
            const bool fractal = tp && *tp == "fractalNoise";
            const Turbulence turb(std::lround(numd("seed", 0)));
            const Affine inv = xf.inverse();
            out = blank(lin);
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    const Vec2 u = inv.apply({static_cast<float>(x), static_cast<float>(y)});
                    float c[4];
                    for (int k = 0; k < 4; ++k) {
                        const double v = turb.sample(k, u.x, u.y, fx, fy, octaves, fractal);
                        c[k] = std::clamp(static_cast<float>(fractal ? (v + 1) / 2 : v), 0.0f, 1.0f);
                    }
                    float* o = &out.px[(static_cast<std::size_t>(y) * W + x) * 4];
                    o[0] = c[0] * c[3]; o[1] = c[1] * c[3]; o[2] = c[2] * c[3]; o[3] = c[3];
                }
        } else {
            out = in1;   // not implemented (lighting, feImage ...): pass the input through
        }
        // the primitive subregion
        if (p.attr("x") || p.attr("y") || p.attr("width") || p.attr("height")) {
            Rect r = region;
            if (p_obb) {
                if (p.attr("x")) r.x0 = bbx + frac(p.attr("x"), 0) * bbw;
                if (p.attr("y")) r.y0 = bby + frac(p.attr("y"), 0) * bbh;
                if (p.attr("width")) r.x1 = (p.attr("x") ? r.x0 : region.x0) + frac(p.attr("width"), 0) * bbw;
                if (p.attr("height")) r.y1 = (p.attr("y") ? r.y0 : region.y0) + frac(p.attr("height"), 0) * bbh;
            } else {
                const auto* ax = p.attr("x"); const auto* ay = p.attr("y"); const auto* aw = p.attr("width"); const auto* ah = p.attr("height");
                const Rect u = user_rect(ax ? length(*ax, vw, 0) : 0, ay ? length(*ay, vh, 0) : 0, aw ? length(*aw, vw, 0) : 0, ah ? length(*ah, vh, 0) : 0);
                if (ax) r.x0 = u.x0;
                if (ay) r.y0 = u.y0;
                if (aw) r.x1 = (ax ? u.x0 : region.x0) + (u.x1 - u.x0);
                if (ah) r.y1 = (ay ? u.y0 : region.y0) + (u.y1 - u.y0);
            }
            clip_to(out, Rect{std::max(r.x0, region.x0), std::max(r.y0, region.y0), std::min(r.x1, region.x1), std::min(r.y1, region.y1)});
        } else {
            clip_to(out, region);
        }
        if (const auto* rn = p.attr("result")) results[*rn] = out;
        last = out;
        have_last = true;
    }
    if (!have_last) { std::fill(layer.begin(), layer.end(), 0.0f); return; }
    filter_space(last, false);
    layer = std::move(last.px);
}

class Renderer {
  public:
    Renderer(const Element& root, Canvas& cv, float tol) : root_(root), cv_(cv), tol_(tol) { index(root_); }

    void draw_svg(const Element& svg, Affine xf, Style st, float vw, float vh, int depth) {
        apply_style(st, svg, vw);
        const float op = own_opacity(svg);
        st.opacity *= op;
        children(svg, xf, st, vw, vh, depth);
    }

  private:
    const Element& root_;
    Canvas& cv_;
    float tol_;
    std::map<std::string, const Element*, std::less<>> ids_;
    std::vector<const Element*> markers_;   ///< markers being drawn now
    int pattern_depth_ = 0;
    const Element* isolated_ = nullptr;   ///< the element being drawn on its own layer (opacity / filter)
    std::vector<const Element*> masks_;   ///< the masks being drawn right now (a self-reference must not recurse)

    void index(const Element& e) {
        if (const auto* id = e.attr("id")) ids_.emplace(*id, &e);
        for (const auto& k : e.kids) index(*k);
    }

    [[nodiscard]] float len(const Element& e, std::string_view k, float pct_of, float dflt = 0) const {
        const auto* v = e.attr(k);
        return v ? length(*v, pct_of, dflt) : dflt;
    }

    void children(const Element& e, Affine xf, const Style& st, float vw, float vh, int depth) {
        for (const auto& k : e.kids) node(*k, xf, st, vw, vh, depth + 1);
    }

    /// Add the geometry of a basic shape or path element to `pb`; false if `e` is not one.
    [[nodiscard]] bool build_shape(const Element& e, PathBuilder& pb, float vw, float vh) const {
        const std::string& n = e.name;
        if (n == "path") {
            if (const auto* d = e.attr("d")) path_data(*d, pb);
        } else if (n == "rect") {
            const float x = len(e, "x", vw), y = len(e, "y", vh), w = len(e, "width", vw), h = len(e, "height", vh);
            if (w <= 0 || h <= 0) return false;
            float rx = len(e, "rx", vw, -1), ry = len(e, "ry", vh, -1);
            if (rx < 0) rx = ry;
            if (ry < 0) ry = rx;
            rx = std::clamp(rx, 0.0f, w / 2); ry = std::clamp(ry, 0.0f, h / 2);
            if (rx <= 0 || ry <= 0) {
                pb.move({x, y}); pb.line({x + w, y}); pb.line({x + w, y + h}); pb.line({x, y + h}); pb.close();
            } else {
                pb.move({x + rx, y}); pb.line({x + w - rx, y}); pb.arc(rx, ry, 0, false, true, {x + w, y + ry});
                pb.line({x + w, y + h - ry}); pb.arc(rx, ry, 0, false, true, {x + w - rx, y + h});
                pb.line({x + rx, y + h}); pb.arc(rx, ry, 0, false, true, {x, y + h - ry});
                pb.line({x, y + ry}); pb.arc(rx, ry, 0, false, true, {x + rx, y}); pb.close();
            }
        } else if (n == "circle" || n == "ellipse") {
            const float cx = len(e, "cx", vw), cy = len(e, "cy", vh);
            const float rx = n == "circle" ? len(e, "r", std::sqrt((vw * vw + vh * vh) / 2)) : len(e, "rx", vw);
            const float ry = n == "circle" ? rx : len(e, "ry", vh);
            if (rx <= 0 || ry <= 0) return false;
            pb.move({cx + rx, cy}); pb.arc(rx, ry, 0, false, true, {cx - rx, cy}); pb.arc(rx, ry, 0, false, true, {cx + rx, cy}); pb.close();
        } else if (n == "line") {
            pb.move({len(e, "x1", vw), len(e, "y1", vh)}); pb.line({len(e, "x2", vw), len(e, "y2", vh)});
        } else if (n == "polyline" || n == "polygon") {
            const auto* pts = e.attr("points");
            if (!pts) return false;
            const auto v = numbers(*pts);
            for (std::size_t i = 0; i + 1 < v.size(); i += 2) {
                if (i == 0) pb.move({v[0], v[1]}); else pb.line({v[i], v[i + 1]});
            }
            if (n == "polygon") pb.close();
        } else {
            return false;
        }
        return true;
    }

    /// The element a `url(#id)` attribute value names, if it is one of `kind`.
    [[nodiscard]] const Element* ref_element(const std::string* v, std::string_view kind) const {
        if (!v) return nullptr;
        const auto open = v->find("url(");
        if (open == std::string::npos) return nullptr;
        auto a = v->find('#', open);
        const auto close = v->find(')', open);
        if (a == std::string::npos || close == std::string::npos || a > close) return nullptr;
        std::string id = v->substr(a + 1, close - a - 1);
        while (!id.empty() && (id.back() == '"' || id.back() == '\'' || id.back() == ' ')) id.pop_back();
        const auto it = ids_.find(id);
        return it != ids_.end() && it->second->name == kind ? it->second : nullptr;
    }

    /// clip-path and mask: the element is drawn through a per-pixel multiplier built from
    /// the clipPath's shapes (coverage) or the mask's rendering (luminance x alpha).
    void node(const Element& e, Affine xf, Style st, float vw, float vh, int depth) {
        if (depth > 48) return;
        const Element* cp = ref_element(e.attr("clip-path"), "clipPath");
        const Element* mk = ref_element(e.attr("mask"), "mask");
        if (!cp && !mk) { node_inner(e, xf, std::move(st), vw, vh, depth); return; }
        // a mask that (through its own content) names itself is an invalid reference: draw nothing
        if (mk && std::find(masks_.begin(), masks_.end(), mk) != masks_.end()) return;
        Affine here = xf;   // the clip lives in the user space of the clipped element, its own transform included
        if (const auto* t = e.attr("transform")) here = xf * transform_attr(*t);
        std::vector<float> combined;
        const auto fold = [&](std::vector<float> m) {
            if (combined.empty()) combined = std::move(m);
            else for (std::size_t i = 0; i < combined.size(); ++i) combined[i] *= m[i];
        };
        if (cp) fold(clip_mask(*cp, here, vw, vh, depth));
        if (mk) fold(luminance_mask(*mk, here, vw, vh, depth));
        if (cv_.clip) for (std::size_t i = 0; i < combined.size(); ++i) combined[i] *= (*cv_.clip)[i];   // nested clips intersect
        const std::vector<float>* saved = cv_.clip;
        cv_.clip = &combined;
        node_inner(e, xf, std::move(st), vw, vh, depth);
        cv_.clip = saved;
    }

    /// Union of a clipPath's shapes as coverage, one float per canvas pixel.
    [[nodiscard]] std::vector<float> clip_mask(const Element& cp, Affine xf, float vw, float vh, int depth) {
        std::vector<float> m(static_cast<std::size_t>(cv_.w) * static_cast<std::size_t>(cv_.h), 0.0f);
        if (const auto* t = cp.attr("transform")) xf = xf * transform_attr(*t);
        for (const auto& k : cp.kids) {
            const Element& c = *k;
            Style cs;
            apply_style(cs, c, std::sqrt((vw * vw + vh * vh) / 2));
            if (!cs.display) continue;
            Affine cx = xf;
            if (const auto* t = c.attr("transform")) cx = cx * transform_attr(*t);
            PathBuilder pb(cx, tol_);
            if (!build_shape(c, pb, vw, vh)) continue;
            const Flat flat = pb.take();
            typo::Rasterizer ras(cv_.w, cv_.h, true);
            for (const auto& p : flat.polys)
                if (p.size() >= 2)
                    for (std::size_t i = 0; i < p.size(); ++i) ras.add_edge(p[i], p[(i + 1) % p.size()]);
            const auto* rule = c.attr("clip-rule");
            const typo::Bitmap cov = ras.resolve(rule && *rule == "evenodd");
            for (std::size_t i = 0; i < m.size(); ++i) {
                const float a = static_cast<float>(cov.pixels[i]) / 255.0f;
                m[i] = m[i] + a - m[i] * a;
            }
        }
        (void)depth;
        return m;
    }

    /// A mask's own rendering, as luminance x alpha per pixel (sRGB coefficients, the
    /// default colour-interpolation). Drawn by a second renderer into its own layer.
    [[nodiscard]] std::vector<float> luminance_mask(const Element& mk, Affine xf, float vw, float vh, int depth) {
        Canvas layer(cv_.w, cv_.h);
        Renderer sub(root_, layer, tol_);
        sub.masks_ = masks_;
        sub.markers_ = markers_;
        sub.masks_.push_back(&mk);
        sub.children(mk, xf, Style{}, vw, vh, depth + 1);
        std::vector<float> m(static_cast<std::size_t>(cv_.w) * static_cast<std::size_t>(cv_.h));
        for (std::size_t i = 0; i < m.size(); ++i) {
            const float* p = &layer.px[i * 4];   // premultiplied, so this is luminance x alpha already
            m[i] = std::clamp(0.2125f * p[0] + 0.7154f * p[1] + 0.0721f * p[2], 0.0f, 1.0f);
        }
        return m;
    }

    void node_inner(const Element& e, Affine xf, Style st, float vw, float vh, int depth) {
        if (depth > 48) return;
        const std::string& n = e.name;
        if (n == "defs" || n == "linearGradient" || n == "radialGradient" || n == "symbol" || n == "clipPath" ||
            n == "mask" || n == "pattern" || n == "style" || n == "title" || n == "desc" || n == "metadata" ||
            n == "marker" || n == "filter")
            return;
        const bool inside_layer = isolated_ == &e;   // we are the layer pass of this very element
        if (inside_layer) isolated_ = nullptr;
        const Affine xf0 = xf;
        const Style st0 = st;
        if (const auto* t = e.attr("transform")) xf = xf * transform_attr(*t);
        const float diag = std::sqrt((vw * vw + vh * vh) / 2);
        apply_style(st, e, diag);
        if (!st.display) return;
        const float op = inside_layer ? 1.0f : own_opacity(e);
        // opacity and filters act on the element as a whole: draw it alone, then composite
        const std::string fval = inside_layer ? std::string() : css_prop(e, "filter");
        const Element* flt = fval.empty() ? nullptr : ref_element(&fval, "filter");
        const bool container = n == "g" || n == "svg" || n == "use" || n == "a" || n == "switch";
        const bool both = !container && st.fill.kind != Paint::Kind::none && st.stroke.kind != Paint::Kind::none && st.stroke_width > 0;
        if (flt || (op < 0.999f && (container || both))) {
            Canvas layer(cv_.w, cv_.h);
            Renderer sub(root_, layer, tol_);
            sub.masks_ = masks_;
        sub.markers_ = markers_;
            sub.isolated_ = &e;
            sub.node_inner(e, xf0, st0, vw, vh, depth);
            if (flt) apply_filter(*flt, layer.px, layer.w, layer.h, xf, vw, vh);
            for (int y = 0; y < layer.h; ++y)
                for (int x = 0; x < layer.w; ++x) {
                    const float* q = &layer.px[(static_cast<std::size_t>(y) * layer.w + x) * 4];
                    if (q[3] > 0) cv_.over(x, y, q[0] * op, q[1] * op, q[2] * op, q[3] * op);
                }
            return;
        }
        st.opacity *= op;
        if (n == "g" || n == "a" || n == "switch") { children(e, xf, st, vw, vh, depth); return; }
        if (n == "svg") {   // nested viewport
            const float x = len(e, "x", vw), y = len(e, "y", vh);
            const float w = len(e, "width", vw, vw), h = len(e, "height", vh, vh);
            Affine inner = xf * Affine::translation({x, y});
            float nvw = w, nvh = h;
            if (const auto* vb = e.attr("viewBox")) {
                const auto b = numbers(*vb);
                if (b.size() == 4 && b[2] > 0 && b[3] > 0) {
                    inner = inner * fit_view(b, w, h, e.attr("preserveAspectRatio"));
                    nvw = b[2]; nvh = b[3];
                }
            }
            children(e, inner, st, nvw, nvh, depth);
            return;
        }
        if (n == "use") {
            const auto* href = e.attr("href");
            if (!href) href = e.attr("xlink:href");
            if (!href || href->empty() || (*href)[0] != '#') return;
            const auto it = ids_.find(std::string_view(*href).substr(1));
            if (it == ids_.end()) return;
            const Element& tgt = *it->second;
            const Affine at = xf * Affine::translation({len(e, "x", vw), len(e, "y", vh)});
            if (tgt.name == "symbol") {
                Affine inner = at;
                float nvw = vw, nvh = vh;
                if (const auto* vb = tgt.attr("viewBox")) {
                    const auto b = numbers(*vb);
                    if (b.size() == 4 && b[2] > 0 && b[3] > 0) {
                        inner = inner * fit_view(b, len(e, "width", vw, b[2]), len(e, "height", vh, b[3]), tgt.attr("preserveAspectRatio"));
                        nvw = b[2]; nvh = b[3];
                    }
                }
                Style s2 = st;
                apply_style(s2, tgt, diag);
                children(tgt, inner, s2, nvw, nvh, depth + 1);
            } else if (&tgt != &e) {
                node(tgt, at, st, vw, vh, depth + 1);
            }
            return;
        }
        if (n == "image") { image(e, xf, st, vw, vh); return; }
        if (n == "text") { if (st.visible) draw_text(e, xf, st, vw, vh); return; }
        if (!st.visible) return;

        // shapes: geometry in user space, flattened in device space
        PathBuilder pb(xf, tol_);
        if (!build_shape(e, pb, vw, vh)) return;
        Flat flat = pb.take();
        if (flat.polys.empty()) return;
        const bool markable = n == "path" || n == "line" || n == "polyline" || n == "polygon";
        paint_flat(flat, st, xf);
        if (markable && (!st.marker_start.empty() || !st.marker_mid.empty() || !st.marker_end.empty()))
            markers(pb.marks(), st, xf, vw, vh, depth);
    }

    // ── text ────────────────────────────────────────────────────────────────
    struct TFrame { std::size_t base; std::vector<float> x, y, dx, dy; bool has_x = false, has_y = false; };
    struct TPlaced { std::string d; Vec2 pos; Style st; };
    struct TChunk { std::size_t first = 0, last = 0; float x0 = 0, x1 = 0; int anchor = 0; };
    struct TState {
        float x = 0, y = 0;
        std::size_t idx = 0;           ///< characters consumed so far (the index per-character lists use)
        bool started = false, prev_space = false;
        std::vector<TFrame> frames;
        std::vector<TPlaced> out;
        std::vector<TChunk> chunks;
    };

    [[nodiscard]] static std::vector<float> text_list(const Element& e, const char* k, float em) {
        std::vector<float> out;
        const auto* v = e.attr(k);
        if (!v) return out;
        std::size_t i = 0;
        while (i < v->size()) {
            while (i < v->size() && ((*v)[i] == ' ' || (*v)[i] == ',' || (*v)[i] == '\n' || (*v)[i] == '\t')) ++i;
            const std::size_t a = i;
            while (i < v->size() && (*v)[i] != ' ' && (*v)[i] != ',' && (*v)[i] != '\n' && (*v)[i] != '\t') ++i;
            if (i > a) {
                const std::string_view tok = std::string_view(*v).substr(a, i - a);
                Scanner sc{tok};
                const auto n = sc.number();
                const auto unit = n ? tok.substr(sc.p) : tok;
                out.push_back(!n ? 0.0f : unit.starts_with("em") ? *n * em : unit.starts_with("ex") ? *n * em / 2 : length(tok, 0, 0));
            }
        }
        return out;
    }

    /// Position-list lookup for the character `idx`: the innermost element that gives one wins.
    [[nodiscard]] static std::optional<float> text_pos(const std::vector<TFrame>& fr, std::size_t idx, std::vector<float> TFrame::*list) {
        for (auto it = fr.rbegin(); it != fr.rend(); ++it) {
            const auto& l = (*it).*list;
            if (idx >= it->base && idx - it->base < l.size()) return l[idx - it->base];
        }
        return std::nullopt;
    }

    void text_flush(TState& ts, std::string& run, const Style& st) {
        if (run.empty()) return;
        const auto& shaper = svg_text_shaper();
        if (shaper && st.font_size > 0) {
            const auto glyphs = shaper(run, SvgFont{st.font_family, st.font_size, st.font_weight, st.italic});
            for (const auto& g : glyphs) {
                if (!g.d.empty()) ts.out.push_back(TPlaced{g.d, Vec2{ts.x, ts.y}, st});
                ts.x += g.advance + st.letter_spacing;
            }
        }
        run.clear();
    }

    void text_walk(const Element& e, Style st, TState& ts, float vw, float vh, int depth) {
        if (depth > 16) return;
        apply_style(st, e, std::sqrt((vw * vw + vh * vh) / 2));
        if (!st.display) return;
        TFrame fr{ts.idx, text_list(e, "x", st.font_size), text_list(e, "y", st.font_size), text_list(e, "dx", st.font_size), text_list(e, "dy", st.font_size)};
        ts.frames.push_back(std::move(fr));
        std::string run;
        for (const auto& kp : e.kids) {
            const Element& k = *kp;
            if (k.name == "tspan" || k.name == "a") {
                text_flush(ts, run, st);
                text_walk(k, st, ts, vw, vh, depth + 1);
                continue;
            }
            if (k.name != "#text") continue;
            const std::string* rawp = k.attr("#t");
            if (!rawp) continue;
            const std::string& raw = *rawp;
            for (std::size_t i = 0; i < raw.size();) {
                // one code point
                const unsigned char c0 = static_cast<unsigned char>(raw[i]);
                const std::size_t len = c0 < 0x80 ? 1 : c0 >= 0xF0 ? 4 : c0 >= 0xE0 ? 3 : c0 >= 0xC0 ? 2 : 1;
                const std::string ch = raw.substr(i, len);
                i += len;
                if (ch == " " || ch == "\n" || ch == "\t" || ch == "\r") {
                    if (ts.prev_space || !ts.started) continue;   // collapsed
                    ts.prev_space = true;
                } else {
                    ts.prev_space = false;
                    ts.started = true;
                }
                const std::string put = ch == "\n" || ch == "\t" || ch == "\r" ? std::string(" ") : ch;
                const auto ax = text_pos(ts.frames, ts.idx, &TFrame::x), ay = text_pos(ts.frames, ts.idx, &TFrame::y);
                const auto dx = text_pos(ts.frames, ts.idx, &TFrame::dx), dy = text_pos(ts.frames, ts.idx, &TFrame::dy);
                if (ax || ay || dx || dy || ts.chunks.empty()) {
                    text_flush(ts, run, st);   // a character with its own position starts a new run
                    if (ax || ay || ts.chunks.empty()) {
                        if (!ts.chunks.empty()) ts.chunks.back().x1 = ts.x;
                        if (ax) ts.x = *ax;
                        if (ay) ts.y = *ay;
                        TChunk ch2;
                        ch2.first = ts.out.size();
                        ch2.x0 = ts.x;
                        ch2.anchor = st.anchor;
                        ts.chunks.push_back(ch2);
                    }
                    if (dx) ts.x += *dx;
                    if (dy) ts.y += *dy;
                }
                run += put;
                ++ts.idx;
                // keep a char-by-char pace only where lists exist; otherwise the run keeps growing
                if (text_pos(ts.frames, ts.idx, &TFrame::x) || text_pos(ts.frames, ts.idx, &TFrame::y) || text_pos(ts.frames, ts.idx, &TFrame::dx) || text_pos(ts.frames, ts.idx, &TFrame::dy))
                    text_flush(ts, run, st);
            }
        }
        text_flush(ts, run, st);
        ts.frames.pop_back();
    }

    /// <text>: laid out in user space (chunks anchored per text-anchor), each glyph filled
    /// and stroked like a path. Needs set_svg_text_shaper; without one nothing is drawn.
    void draw_text(const Element& e, const Affine& xf, const Style& st, float vw, float vh) {
        if (!svg_text_shaper()) return;
        TState ts;
        text_walk(e, st, ts, vw, vh, 0);
        if (ts.chunks.empty()) return;
        ts.chunks.back().x1 = ts.x;
        for (std::size_t c = 0; c < ts.chunks.size(); ++c) {
            ts.chunks[c].last = c + 1 < ts.chunks.size() ? ts.chunks[c + 1].first : ts.out.size();
            const float w = ts.chunks[c].x1 - ts.chunks[c].x0;
            const float shift = ts.chunks[c].anchor == 1 ? -w / 2 : ts.chunks[c].anchor == 2 ? -w : 0;
            for (std::size_t i = ts.chunks[c].first; i < ts.chunks[c].last; ++i) ts.out[i].pos.x += shift;
        }
        for (const auto& g : ts.out) {
            PathBuilder pb(xf * Affine::translation(g.pos), tol_);
            path_data(g.d, pb);
            paint_flat(pb.take(), g.st, xf * Affine::translation(g.pos));
        }
    }

    /// Fill and stroke geometry already flattened to device space, per `st`.
    void paint_flat(const Flat& flat, const Style& st, const Affine& xf) {
        if (flat.polys.empty()) return;
        Rect ub{};   // the user-space bounding box (gradients in objectBoundingBox units)
        // user-space bounds, from the device points mapped back
        {
            const Affine inv = xf.inverse();
            bool first = true;
            float l = 0, t = 0, r = 0, b = 0;
            for (const auto& p : flat.polys)
                for (const Vec2 q : p) {
                    const Vec2 u = inv.apply(q);
                    if (first) { l = r = u.x; t = b = u.y; first = false; }
                    l = std::min(l, u.x); r = std::max(r, u.x); t = std::min(t, u.y); b = std::max(b, u.y);
                }
            ub = Rect{Vec2{l, t}, Vec2{r - l, b - t}};
        }
        if (st.fill.kind != Paint::Kind::none) {
            std::vector<Poly> polys(flat.polys.begin(), flat.polys.end());   // fills close every subpath
            fill(polys, st.even_odd, st.fill, st.fill_opacity * st.opacity, xf, ub);
        }
        if (st.stroke.kind != Paint::Kind::none && st.stroke_width > 0) {
            const float scale = std::sqrt(std::fabs(xf.determinant()));
            const float w = std::max(st.stroke_width * scale, 0.35f);
            std::vector<float> dashes;
            for (float d : st.dashes) dashes.push_back(d * scale);
            const Flat dashed = dash(flat, dashes, st.dash_offset * scale);
            std::vector<Poly> outline;
            stroke_polys(dashed, w, st, outline, tol_);
            // hairlines: fade instead of vanishing
            const float thin = st.stroke_width * scale < 0.35f ? st.stroke_width * scale / 0.35f : 1.0f;
            fill(outline, false, st.stroke, st.stroke_opacity * st.opacity * thin, xf, ub);
        }
    }

    /// marker-start / -mid / -end: the marker's content drawn at the path's vertices,
    /// oriented along the path, scaled by the stroke width, clipped to the marker's viewport.
    void markers(const std::vector<Mark>& marks, const Style& st, const Affine& xf, float vw, float vh, int depth) {
        if (marks.empty() || depth > 40) return;
        const auto one = [&](const std::string& ref, const Mark& m, bool start) {
            if (ref.empty() || ref == "none") return;
            const Element* mk = ref_element(&ref, "marker");
            if (!mk) return;
            if (std::find(markers_.begin(), markers_.end(), mk) != markers_.end()) return;   // a marker drawing itself
            const auto* ou = mk->attr("markerUnits");
            const float unit = ou && *ou == "userSpaceOnUse" ? 1.0f : st.stroke_width;
            const float mw = len(*mk, "markerWidth", vw, 3), mh = len(*mk, "markerHeight", vh, 3);
            if (mw <= 0 || mh <= 0) return;
            float angle = 0;
            if (const auto* o = mk->attr("orient")) {
                const std::string_view ov = *o;
                if (ov == "auto" || ov == "auto-start-reverse") {
                    const auto ang = [](Vec2 d) { return std::atan2(d.y, d.x); };
                    if (m.has_in && m.has_out) {
                        const float a = ang(m.in), b = ang(m.out);
                        float d = b - a;
                        while (d > 3.14159265f) d -= 2 * 3.14159265f;
                        while (d < -3.14159265f) d += 2 * 3.14159265f;
                        angle = a + d / 2;
                    } else if (m.has_in) angle = ang(m.in);
                    else if (m.has_out) angle = ang(m.out);
                    if (ov == "auto-start-reverse" && start) angle += 3.14159265f;
                } else {
                    Scanner sc{ov};
                    if (const auto n = sc.number()) angle = *n * 3.14159265f / 180.0f;
                }
            }
            const float refx = len(*mk, "refX", vw), refy = len(*mk, "refY", vh);
            Affine vbx;   // marker content -> marker viewport
            const auto vbv = mk->attr("viewBox") ? numbers(*mk->attr("viewBox")) : std::vector<float>{};
            float nvw = vw, nvh = vh;
            if (vbv.size() == 4 && vbv[2] > 0 && vbv[3] > 0) { vbx = fit_view(vbv, mw, mh, mk->attr("preserveAspectRatio")); nvw = vbv[2]; nvh = vbv[3]; }
            const Vec2 rp = vbx.apply({refx, refy});
            const Affine base = xf * Affine::translation(m.pos) * Affine::rotation(angle) * Affine::scaling({unit, unit}) * Affine::translation({-rp.x, -rp.y});
            const std::string ovf = css_prop(*mk, "overflow");
            std::vector<float> clip;
            if (ovf != "visible" && ovf != "auto") {
                // the viewport rectangle (0,0)-(mw,mh), as a coverage mask
                PathBuilder pb(base, tol_);
                pb.move({0, 0}); pb.line({mw, 0}); pb.line({mw, mh}); pb.line({0, mh}); pb.close();
                const Flat flat = pb.take();
                typo::Rasterizer ras(cv_.w, cv_.h, true);
                for (const auto& p : flat.polys)
                    for (std::size_t i = 0; i < p.size(); ++i) ras.add_edge(p[i], p[(i + 1) % p.size()]);
                const typo::Bitmap cov = ras.resolve(false);
                clip.resize(static_cast<std::size_t>(cv_.w) * cv_.h);
                for (std::size_t i = 0; i < clip.size(); ++i) clip[i] = static_cast<float>(cov.pixels[i]) / 255.0f;
                if (cv_.clip) for (std::size_t i = 0; i < clip.size(); ++i) clip[i] *= (*cv_.clip)[i];
            }
            const std::vector<float>* saved = cv_.clip;
            if (!clip.empty()) cv_.clip = &clip;
            Style ms;
            apply_style(ms, *mk, std::sqrt((nvw * nvw + nvh * nvh) / 2));
            markers_.push_back(mk);
            children(*mk, base * vbx, ms, nvw, nvh, depth + 4);
            markers_.pop_back();
            cv_.clip = saved;
        };
        one(st.marker_start, marks.front(), true);
        for (std::size_t i = 1; i + 1 < marks.size(); ++i) one(st.marker_mid, marks[i], false);
        if (marks.size() > 1) one(st.marker_end, marks.back(), false);
    }

    [[nodiscard]] static Affine fit_view(const std::vector<float>& vb, float w, float h, const std::string* par) {
        std::string_view a = par ? std::string_view(*par) : "xMidYMid meet";
        const float sx = w / vb[2], sy = h / vb[3];
        if (a.starts_with("none")) return Affine{sx, 0, 0, sy, -vb[0] * sx, -vb[1] * sy};
        const bool slice = a.find("slice") != std::string_view::npos;
        const float s = slice ? std::max(sx, sy) : std::min(sx, sy);
        const float ex = w - vb[2] * s, ey = h - vb[3] * s;
        const float ax = a.find("xMin") != std::string_view::npos ? 0 : a.find("xMax") != std::string_view::npos ? ex : ex / 2;
        const float ay = a.find("YMin") != std::string_view::npos ? 0 : a.find("YMax") != std::string_view::npos ? ey : ey / 2;
        return Affine{s, 0, 0, s, ax - vb[0] * s, ay - vb[1] * s};
    }

    [[nodiscard]] std::optional<Gradient> gradient(std::string_view id, int depth = 0) const {
        const auto it = ids_.find(id);
        if (it == ids_.end() || depth > 8) return std::nullopt;
        const Element& e = *it->second;
        if (e.name != "linearGradient" && e.name != "radialGradient") return std::nullopt;
        Gradient g;
        // a referenced gradient gives defaults (stops, units, transform)
        const auto* href = e.attr("href");
        if (!href) href = e.attr("xlink:href");
        if (href && !href->empty() && (*href)[0] == '#')
            if (auto base = gradient(std::string_view(*href).substr(1), depth + 1)) g = *base;
        g.radial = e.name == "radialGradient";
        const auto frac = [&](std::string_view k, float& out) {
            if (const auto* v = e.attr(k)) {
                const bool pct = v->find('%') != std::string::npos;
                Scanner sc{*v};
                if (auto n = sc.number()) out = pct ? *n / 100.0f : *n;
            }
        };
        if (const auto* u = e.attr("gradientUnits")) g.user_space = *u == "userSpaceOnUse";
        if (const auto* t = e.attr("gradientTransform")) g.xf = transform_attr(*t);
        if (const auto* s = e.attr("spreadMethod")) g.spread = *s == "reflect" ? Gradient::Spread::reflect : *s == "repeat" ? Gradient::Spread::repeat : Gradient::Spread::pad;
        frac("x1", g.x1); frac("y1", g.y1); frac("x2", g.x2); frac("y2", g.y2);
        frac("cx", g.cx); frac("cy", g.cy); frac("r", g.r);
        if (e.attr("fx")) { frac("fx", g.fx); g.has_fx = true; }
        if (e.attr("fy")) { frac("fy", g.fy); g.has_fy = true; }
        std::vector<Stop> own;
        for (const auto& k : e.kids) {
            if (k->name != "stop") continue;
            Style s;
            s.fill = Paint{Paint::Kind::colour, Rgba{0, 0, 0, 1}, {}};
            float off = 0, op = 1;
            Rgba c{0, 0, 0, 1};
            const auto take = [&](std::string_view key, std::string_view val) {
                if (key == "offset") { Scanner sc{val}; if (auto n = sc.number()) off = val.find('%') != std::string_view::npos ? *n / 100.0f : *n; }
                else if (key == "stop-color") { if (auto cc = colour(val, s.current)) c = *cc; }
                else if (key == "stop-opacity") { Scanner sc{val}; if (auto n = sc.number()) op = std::clamp(*n, 0.0f, 1.0f); }
            };
            for (const auto& [kk, vv] : k->attrs) take(kk, vv);
            if (const auto* st = k->attr("style")) {
                std::string_view all = *st;
                while (!all.empty()) {
                    const auto semi = all.find(';');
                    const auto decl = all.substr(0, semi);
                    if (const auto colon = decl.find(':'); colon != std::string_view::npos) {
                        std::string_view kk = decl.substr(0, colon);
                        while (!kk.empty() && kk.front() == ' ') kk.remove_prefix(1);
                        while (!kk.empty() && kk.back() == ' ') kk.remove_suffix(1);
                        std::string_view vv = decl.substr(colon + 1);
                        while (!vv.empty() && vv.front() == ' ') vv.remove_prefix(1);
                        take(kk, vv);
                    }
                    if (semi == std::string_view::npos) break;
                    all.remove_prefix(semi + 1);
                }
            }
            c.a *= op;
            off = std::clamp(off, own.empty() ? 0.0f : own.back().offset, 1.0f);
            own.push_back({off, c});
        }
        if (!own.empty()) g.stops = std::move(own);
        if (!g.has_fx) g.fx = g.cx;
        if (!g.has_fy) g.fy = g.cy;
        return g;
    }

    [[nodiscard]] static Rgba sample(const Gradient& g, float t) {
        if (g.stops.empty()) return {0, 0, 0, 0};
        if (g.spread == Gradient::Spread::repeat) t -= std::floor(t);
        else if (g.spread == Gradient::Spread::reflect) { t = std::fmod(std::fabs(t), 2.0f); if (t > 1) t = 2 - t; }
        t = std::clamp(t, 0.0f, 1.0f);
        if (t <= g.stops.front().offset) return g.stops.front().c;
        for (std::size_t i = 1; i < g.stops.size(); ++i)
            if (t <= g.stops[i].offset) {
                const Stop& a = g.stops[i - 1];
                const Stop& b = g.stops[i];
                const float k = b.offset > a.offset ? (t - a.offset) / (b.offset - a.offset) : 1.0f;
                return {a.c.r + (b.c.r - a.c.r) * k, a.c.g + (b.c.g - a.c.g) * k, a.c.b + (b.c.b - a.c.b) * k, a.c.a + (b.c.a - a.c.a) * k};
            }
        return g.stops.back().c;
    }

    /// The first of `e` and the patterns it href-chains to that has attribute `k`.
    [[nodiscard]] const std::string* pattern_attr(const Element& e, std::string_view k) const {
        const Element* cur = &e;
        for (int i = 0; cur && i < 8; ++i) {
            if (const auto* a = cur->attr(k)) return a;
            const auto* h = cur->attr("href");
            if (!h) h = cur->attr("xlink:href");
            if (!h || h->empty() || (*h)[0] != '#') break;
            const auto it = ids_.find(std::string_view(*h).substr(1));
            cur = it != ids_.end() && it->second->name == "pattern" ? it->second : nullptr;
        }
        return nullptr;
    }
    [[nodiscard]] const Element* pattern_content(const Element& e) const {
        const Element* cur = &e;
        for (int i = 0; cur && i < 8; ++i) {
            if (!cur->kids.empty()) return cur;
            const auto* h = cur->attr("href");
            if (!h) h = cur->attr("xlink:href");
            if (!h || h->empty() || (*h)[0] != '#') break;
            const auto it = ids_.find(std::string_view(*h).substr(1));
            cur = it != ids_.end() && it->second->name == "pattern" ? it->second : nullptr;
        }
        return nullptr;
    }

    /// Paint through a <pattern>: its tile is drawn once into its own image at device
    /// resolution, then repeated (bilinearly sampled) across the shape.
    void fill_pattern(const Element& pat, const typo::Bitmap& cov, int x0, int y0, int x1, int y1, float alpha, const Affine& xf, const Rect& ub) {
        if (pattern_depth_ > 3) return;
        const auto* pu = pattern_attr(pat, "patternUnits");
        const auto* pc = pattern_attr(pat, "patternContentUnits");
        const bool obb = !(pu && *pu == "userSpaceOnUse");
        const bool content_obb = pc && *pc == "objectBoundingBox";
        const auto num = [&](const char* k, float dim, float dflt) {
            const auto* v = pattern_attr(pat, k);
            if (!v) return dflt;
            if (obb) { Scanner sc{*v}; const auto n = sc.number(); return n ? (v->find('%') != std::string::npos ? *n / 100.0f : *n) : dflt; }
            return length(*v, dim, dflt);
        };
        float px = num("x", ub.size.x, 0), py = num("y", ub.size.y, 0), pw = num("width", ub.size.x, 0), ph = num("height", ub.size.y, 0);
        if (obb) { px = ub.origin.x + px * ub.size.x; py = ub.origin.y + py * ub.size.y; pw *= ub.size.x; ph *= ub.size.y; }
        if (pw <= 0 || ph <= 0) return;
        Affine pt = Affine::identity();
        if (const auto* t = pattern_attr(pat, "patternTransform")) pt = transform_attr(*t);
        const Affine cell = xf * pt * Affine::translation({px, py});   // pattern cell space -> device
        const float sx = std::hypot(cell.a, cell.b), sy = std::hypot(cell.c, cell.d);
        const int tw = std::clamp(static_cast<int>(std::ceil(pw * sx)), 1, 2048), th = std::clamp(static_cast<int>(std::ceil(ph * sy)), 1, 2048);
        const Element* src = pattern_content(pat);
        if (!src) return;
        // content space -> tile pixels
        Affine content = Affine::scaling({static_cast<float>(tw) / pw, static_cast<float>(th) / ph});
        float cvw = pw, cvh = ph;
        if (const auto* vb = pattern_attr(pat, "viewBox")) {
            const auto b = numbers(*vb);
            if (b.size() == 4 && b[2] > 0 && b[3] > 0) { content = content * fit_view(b, pw, ph, pattern_attr(pat, "preserveAspectRatio")); cvw = b[2]; cvh = b[3]; }
        } else if (content_obb) {
            content = content * Affine::scaling({ub.size.x, ub.size.y});
        } else {
            content = content * Affine::translation({-0.0f, -0.0f});
        }
        Canvas tile(tw, th);
        Renderer sub(root_, tile, tol_);
        sub.masks_ = masks_;
        sub.markers_ = markers_;
        sub.pattern_depth_ = pattern_depth_ + 1;
        Style ps;
        apply_style(ps, pat, std::sqrt((cvw * cvw + cvh * cvh) / 2));
        sub.children(*src, content, ps, cvw, cvh, 8);
        const Affine inv = cell.inverse();
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) {
                const std::uint8_t c8 = cov.pixels[static_cast<std::size_t>(y - y0) * static_cast<std::size_t>(x1 - x0) + static_cast<std::size_t>(x - x0)];
                if (!c8) continue;
                const Vec2 q = inv.apply({static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f});
                float u = std::fmod(q.x, pw), v = std::fmod(q.y, ph);
                if (u < 0) u += pw;
                if (v < 0) v += ph;
                const float fx = u / pw * static_cast<float>(tw) - 0.5f, fy = v / ph * static_cast<float>(th) - 0.5f;
                const int ix = static_cast<int>(std::floor(fx)), iy = static_cast<int>(std::floor(fy));
                const float tx = fx - static_cast<float>(ix), ty = fy - static_cast<float>(iy);
                float c[4] = {0, 0, 0, 0};
                for (int k = 0; k < 4; ++k) {
                    const int xx = (ix + (k & 1) + tw) % tw, yy = (iy + (k >> 1) + th) % th;   // wraps: the tile repeats
                    const float wgt = ((k & 1) ? tx : 1 - tx) * ((k >> 1) ? ty : 1 - ty);
                    const float* t = &tile.px[(static_cast<std::size_t>(yy) * tw + xx) * 4];
                    for (int j = 0; j < 4; ++j) c[j] += t[j] * wgt;
                }
                const float m = alpha * static_cast<float>(c8) / 255.0f;
                cv_.over(x, y, c[0] * m, c[1] * m, c[2] * m, c[3] * m);
            }
    }

    void fill(const std::vector<Poly>& polys, bool even_odd, const Paint& paint, float alpha, Affine xf, Rect ub) {
        if (alpha <= 0) return;
        // device bounds of the geometry, clipped to the canvas
        float l = 1e30f, t = 1e30f, r = -1e30f, b = -1e30f;
        for (const auto& p : polys)
            for (const Vec2 q : p) { l = std::min(l, q.x); r = std::max(r, q.x); t = std::min(t, q.y); b = std::max(b, q.y); }
        if (!(l <= r) || !(t <= b)) return;   // no points (or NaN)
        l = std::clamp(l, -1e7f, 1e7f); r = std::clamp(r, -1e7f, 1e7f); t = std::clamp(t, -1e7f, 1e7f); b = std::clamp(b, -1e7f, 1e7f);
        const int x0 = std::max(0, static_cast<int>(std::floor(l))), y0 = std::max(0, static_cast<int>(std::floor(t)));
        const int x1 = std::min(cv_.w, static_cast<int>(std::ceil(r)) + 1), y1 = std::min(cv_.h, static_cast<int>(std::ceil(b)) + 1);
        if (x1 <= x0 || y1 <= y0) return;
        typo::Rasterizer ras(x1 - x0, y1 - y0, true);
        const Vec2 off{static_cast<float>(x0), static_cast<float>(y0)};
        for (const auto& p : polys) {
            if (p.size() < 2) continue;
            for (std::size_t i = 0; i < p.size(); ++i) ras.add_edge(p[i] - off, p[(i + 1) % p.size()] - off);
        }
        const typo::Bitmap cov = ras.resolve(even_odd);
        std::optional<Gradient> g;
        Affine to_grad = Affine::identity();
        Rgba solid{};
        if (paint.kind == Paint::Kind::ref) {
            if (const auto it = ids_.find(paint.ref); it != ids_.end() && it->second->name == "pattern") {
                fill_pattern(*it->second, cov, x0, y0, x1, y1, alpha, xf, ub);
                return;
            }
            g = gradient(paint.ref);
            if (!g || g->stops.empty()) {
                if (paint.c.a > 0) { g.reset(); solid = paint.c; }
                else return;
            } else if (g->stops.size() == 1) {
                solid = g->stops[0].c;
                g.reset();
            } else {
                // device pixel -> gradient space
                Affine m = xf;
                if (!g->user_space) m = m * Affine{ub.size.x, 0, 0, ub.size.y, ub.origin.x, ub.origin.y};
                m = m * g->xf;
                to_grad = m.inverse();
            }
        } else {
            solid = paint.c;
        }
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) {
                const std::uint8_t c8 = cov.pixels[static_cast<std::size_t>(y - y0) * static_cast<std::size_t>(x1 - x0) + static_cast<std::size_t>(x - x0)];
                if (!c8) continue;
                Rgba c = solid;
                if (g) {
                    const Vec2 q = to_grad.apply({static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f});
                    float tt;
                    if (!g->radial) {
                        const Vec2 d{g->x2 - g->x1, g->y2 - g->y1};
                        const float dd = dot(d, d);
                        tt = dd > 0 ? dot(q - Vec2{g->x1, g->y1}, d) / dd : 0;
                    } else {
                        // focal point f, circle (c, r): solve |q - (f + t(p - f))| geometry
                        const Vec2 f{g->fx, g->fy}, cc{g->cx, g->cy};
                        const Vec2 dq = q - f, cf = f - cc;
                        const float a = dot(dq, dq);
                        if (a <= 1e-12f) tt = 0;
                        else {
                            const float bq = 2 * dot(dq, cf), cq = dot(cf, cf) - g->r * g->r;
                            const float disc = bq * bq - 4 * a * cq;
                            const float s = disc >= 0 ? (-bq + std::sqrt(disc)) / (2 * a) : 0;
                            tt = s > 1e-9f ? 1.0f / s : 1.0f;
                        }
                    }
                    c = sample(*g, tt);
                }
                const float a = c.a * alpha * static_cast<float>(c8) / 255.0f;
                cv_.over(x, y, c.r * a, c.g * a, c.b * a, a);
            }
    }

    void image(const Element& e, Affine xf, const Style& st, float vw, float vh) {
        const auto* href = e.attr("href");
        if (!href) href = e.attr("xlink:href");
        if (!href) return;
        const std::string_view h = *href;
        const auto comma = h.find(',');
        if (!h.starts_with("data:image/png;base64") || comma == std::string_view::npos) return;
        std::vector<std::uint8_t> bytes;
        unsigned acc = 0;
        int bits = 0;
        for (char ch : h.substr(comma + 1)) {
            int v = ch >= 'A' && ch <= 'Z' ? ch - 'A' : ch >= 'a' && ch <= 'z' ? ch - 'a' + 26 : ch >= '0' && ch <= '9' ? ch - '0' + 52
                  : ch == '+' ? 62 : ch == '/' ? 63 : -1;
            if (v < 0) continue;
            acc = (acc << 6) | static_cast<unsigned>(v);
            bits += 6;
            if (bits >= 8) { bits -= 8; bytes.push_back(static_cast<std::uint8_t>((acc >> bits) & 0xFF)); }
        }
        const DecodedImage img = decode_png(bytes);
        if (!img.ok()) return;
        const float x = len(e, "x", vw), y = len(e, "y", vh);
        const float w = len(e, "width", vw, static_cast<float>(img.width)), hh = len(e, "height", vh, static_cast<float>(img.height));
        const Affine m = xf * Affine::translation({x, y}) * Affine::scaling({w / static_cast<float>(img.width), hh / static_cast<float>(img.height)});
        const Affine inv = m.inverse();
        const Rect dev = m.apply(Rect{Vec2{0, 0}, Vec2{static_cast<float>(img.width), static_cast<float>(img.height)}});
        const int x0 = std::max(0, static_cast<int>(std::floor(dev.left()))), y0 = std::max(0, static_cast<int>(std::floor(dev.top())));
        const int x1 = std::min(cv_.w, static_cast<int>(std::ceil(dev.right()))), y1 = std::min(cv_.h, static_cast<int>(std::ceil(dev.bottom())));
        for (int py = y0; py < y1; ++py)
            for (int px = x0; px < x1; ++px) {
                const Vec2 s = inv.apply({static_cast<float>(px) + 0.5f, static_cast<float>(py) + 0.5f});
                const int sx = static_cast<int>(std::floor(s.x)), sy = static_cast<int>(std::floor(s.y));
                if (sx < 0 || sy < 0 || sx >= img.width || sy >= img.height) continue;
                const std::uint8_t* p = &img.rgba[(static_cast<std::size_t>(sy) * static_cast<std::size_t>(img.width) + static_cast<std::size_t>(sx)) * 4];
                const float a = static_cast<float>(p[3]) / 255.0f * st.opacity;
                cv_.over(px, py, static_cast<float>(p[0]) / 255.0f * a, static_cast<float>(p[1]) / 255.0f * a, static_cast<float>(p[2]) / 255.0f * a, a);
            }
    }
};

} // namespace svg_detail

/// The document's own size in CSS pixels (width/height, else the viewBox,
/// else 100x100); nullopt if this isn't SVG.
[[nodiscard]] inline std::optional<Vec2> svg_size(std::string_view text) {
    svg_detail::XmlReader xr(text);
    const auto root = xr.root();
    if (!root) return std::nullopt;
    std::vector<float> vb;
    if (const auto* v = root->attr("viewBox")) vb = svg_detail::numbers(*v);
    const bool has_vb = vb.size() == 4 && vb[2] > 0 && vb[3] > 0;
    float w = 0, h = 0;
    if (const auto* a = root->attr("width"); a && a->find('%') == std::string::npos) w = svg_detail::length(*a);
    if (const auto* a = root->attr("height"); a && a->find('%') == std::string::npos) h = svg_detail::length(*a);
    if (w <= 0 && h <= 0) { w = has_vb ? vb[2] : 100; h = has_vb ? vb[3] : 100; }
    else if (w <= 0) w = has_vb ? h * vb[2] / vb[3] : h;
    else if (h <= 0) h = has_vb ? w * vb[3] / vb[2] : w;
    return Vec2{w, h};
}

/// Render `text` into a width x height image (0 for either: its own size,
/// keeping the aspect). The document is fitted to the image as its root's
/// viewBox / preserveAspectRatio say. ok()==false if this isn't SVG.
[[nodiscard]] inline DecodedImage render_svg(std::string_view text, int width = 0, int height = 0) {
    DecodedImage img;
    svg_detail::XmlReader xr(text);
    const auto root = xr.root();
    if (!root) return img;
    const auto own = svg_size(text).value_or(Vec2{100, 100});
    float w = static_cast<float>(width), h = static_cast<float>(height);
    if (w <= 0 && h <= 0) { w = own.x; h = own.y; }
    else if (w <= 0) w = h * own.x / std::max(1e-3f, own.y);
    else if (h <= 0) h = w * own.y / std::max(1e-3f, own.x);
    const int iw = std::clamp(static_cast<int>(std::lround(w)), 1, 8192), ih = std::clamp(static_cast<int>(std::lround(h)), 1, 8192);
    svg_detail::Canvas cv(iw, ih);
    // user space -> image pixels: the root's viewBox fitted to the image,
    // else its own size scaled to it
    Affine xf;
    float vw = own.x, vh = own.y;
    std::vector<float> vb;
    if (const auto* v = root->attr("viewBox")) vb = svg_detail::numbers(*v);
    if (vb.size() == 4 && vb[2] > 0 && vb[3] > 0) {
        const std::string_view par = root->attr("preserveAspectRatio") ? std::string_view(*root->attr("preserveAspectRatio")) : "xMidYMid meet";
        const float sx = static_cast<float>(iw) / vb[2], sy = static_cast<float>(ih) / vb[3];
        if (par.starts_with("none")) xf = Affine{sx, 0, 0, sy, -vb[0] * sx, -vb[1] * sy};
        else {
            const float s = par.find("slice") != std::string_view::npos ? std::max(sx, sy) : std::min(sx, sy);
            const float ex = static_cast<float>(iw) - vb[2] * s, ey = static_cast<float>(ih) - vb[3] * s;
            const float ax = par.find("xMin") != std::string_view::npos ? 0 : par.find("xMax") != std::string_view::npos ? ex : ex / 2;
            const float ay = par.find("YMin") != std::string_view::npos ? 0 : par.find("YMax") != std::string_view::npos ? ey : ey / 2;
            xf = Affine{s, 0, 0, s, ax - vb[0] * s, ay - vb[1] * s};
        }
        vw = vb[2]; vh = vb[3];
    } else {
        xf = Affine::scaling({static_cast<float>(iw) / own.x, static_cast<float>(ih) / own.y});
    }
    // 0.02 px, as for glyph outlines: at 0.2 a circle's chords sagged up to a fifth of a
    // pixel and edge coverage was off by as much (measured against exact area).
    svg_detail::Renderer r(*root, cv, 0.02f);
    r.draw_svg(*root, xf, svg_detail::Style{}, vw, vh, 0);
    img.width = iw;
    img.height = ih;
    img.rgba.resize(static_cast<std::size_t>(iw) * static_cast<std::size_t>(ih) * 4);
    for (std::size_t i = 0; i < static_cast<std::size_t>(iw) * static_cast<std::size_t>(ih); ++i) {
        const float a = cv.px[i * 4 + 3];
        const auto un = [&](float c) { return static_cast<std::uint8_t>(std::clamp(a > 1e-5f ? c / a : 0.0f, 0.0f, 1.0f) * 255.0f + 0.5f); };
        img.rgba[i * 4 + 0] = un(cv.px[i * 4 + 0]);
        img.rgba[i * 4 + 1] = un(cv.px[i * 4 + 1]);
        img.rgba[i * 4 + 2] = un(cv.px[i * 4 + 2]);
        img.rgba[i * 4 + 3] = static_cast<std::uint8_t>(std::clamp(a, 0.0f, 1.0f) * 255.0f + 0.5f);
    }
    return img;
}

} // namespace mayag::imageio
