#pragma once
// mayag::widget file_icon — a small coloured glyph for a file type
//
// In the language's conventional colour, which is what makes a tab bar or a
// file tree scannable at a glance. The GLYPH follows `Theme::icons`: a
// letter mark by default (no font needed), or the Nerd Font devicon when
// the app's stack carries one -- what terminal users expect to see.

#include "../dsl/dsl.hpp"
#include "../style/theme.hpp"

#include <string>
#include <string_view>

namespace mayag::dsl {

struct FileKind { const char* mark; std::uint32_t colour; const char* nerd = "\uF15B"; };

namespace detail {

/// One kind of file: the endings that are it (lower case, space-separated;
/// "/name" is a whole file name, "/name*" one that begins so), its letter
/// mark, its conventional colour, its Nerd Font glyph.
struct FileKindRow { std::string_view files; FileKind kind; };

inline constexpr FileKindRow kFileKinds[] = {
    {"/cmakelists.txt cmake", {"\u25B3", 0x6D8086, "\uE794"}},
    {"/makefile* /gnumakefile mk mak", {"M", 0x6D8086, "\uE779"}},
    {"/.gitignore /.gitmodules /.gitattributes /.gitconfig /.mailmap", {"G", 0xF14E32, "\uE702"}},
    {"/dockerfile* /containerfile* /.dockerignore dockerfile", {"D", 0x458EE6, "\uE7B0"}},
    {"/license* /copying* /notice", {"\u00A7", 0xD0BF41, "\uF0E3"}},
    {"/gemfile /rakefile /vagrantfile /podfile /brewfile /fastfile rb erb gemspec rake ru", {"Rb", 0xE0453A, "\uE739"}},
    {"/jenkinsfile groovy gradle", {"Gr", 0x4298B8, "\uE660"}},
    {"/go.mod /go.sum /go.work go", {"Go", 0x00ADD8, "\uE627"}},
    {"/justfile /.justfile just", {"J", 0x89B4FA}},
    {"/.env* env", {"\u2699", 0xECD53F, "\uE615"}},
    {"cpp cc cxx c++ cppm ixx ccm cxxm cu", {"C+", 0x659AD2, "\uE61D"}},
    {"hpp hh h hxx inl ipp tpp txx cuh", {"H", 0xA074C4, "\uF0FD"}},
    {"c", {"C", 0x659AD2, "\uE61E"}},
    {"m mm", {"Oc", 0x438EFF, "\uE61E"}},
    {"rs ron", {"Rs", 0xDEA584, "\uE7A8"}},
    {"py pyi pyw pyx pxd", {"Py", 0xF7CA3F, "\uE606"}},
    {"ipynb", {"Nb", 0xF37626, "\uE606"}},
    {"ts mts cts", {"TS", 0x3178C6, "\uE628"}},
    {"tsx", {"TS", 0x3178C6, "\uE7BA"}},
    {"js mjs cjs es6", {"JS", 0xF1E05A, "\uE60C"}},
    {"jsx", {"JS", 0xF1E05A, "\uE7BA"}},
    {"lua luau", {"L", 0x51A0CF, "\uE620"}},
    {"zig zon", {"Z", 0xF69A1B, "\uE6A9"}},
    {"sh bash zsh fish ksh bats", {"$", 0x89E051, "\uF489"}},
    {"ps1 psm1 psd1", {"PS", 0x5391FE, "\uF489"}},
    {"bat cmd", {"$", 0xC1F12E, "\uF489"}},
    {"html htm xhtml", {"<>", 0xE44D26, "\uE736"}},
    {"vue", {"V", 0x41B883, "\uE6A0"}},
    {"svelte", {"S", 0xFF3E00, "\uE697"}},
    {"astro", {"A", 0xFF5A03}},
    {"css", {"#", 0x7C5FC9, "\uE749"}},
    {"scss sass", {"#", 0xCF649A, "\uE74B"}},
    {"less styl", {"#", 0x4A74B5, "\uE758"}},
    {"json jsonc json5 jsonl ndjson geojson webmanifest", {"{}", 0xCBCB41, "\uE60B"}},
    {"xml xsd xsl xslt plist csproj vbproj fsproj vcxproj props targets xaml ui qrc", {"<>", 0xE37933, "\U000F05C0"}},
    {"toml yml yaml ini conf cfg properties editorconfig", {"\u2699", 0x9CA3AF, "\uE615"}},
    {"md markdown mdx", {"M\u2193", 0x519ABA, "\uE609"}},
    {"tex sty cls bib ltx", {"Tx", 0x6A9A2A, "\uE69B"}},
    {"typ", {"Ty", 0x239DAD}},
    {"org", {"Or", 0x77AA99}},
    {"kt kts", {"Kt", 0xA97BFF, "\uE634"}},
    {"java", {"Jv", 0xE76F00, "\uE738"}},
    {"scala sc sbt", {"Sc", 0xDC322F, "\uE737"}},
    {"cs csx", {"C#", 0x9B4F96, "\U000F031B"}},
    {"fs fsx fsi", {"F#", 0xB845FC, "\uE7A7"}},
    {"swift", {"Sw", 0xF05138, "\uE755"}},
    {"dart", {"Da", 0x00B4AB, "\uE798"}},
    {"php phtml", {"Ph", 0x8892BF, "\uE73D"}},
    {"pl pm raku", {"Pl", 0x0298C3, "\uE769"}},
    {"r", {"R", 0x198CE7, "\uE68A"}},
    {"jl", {"Jl", 0xA270BA, "\uE624"}},
    {"hs lhs purs idr agda", {"Hs", 0x8F6FBD, "\uE777"}},
    {"elm", {"Em", 0x60B5CC, "\uE62C"}},
    {"lean", {"Le", 0x8FB4D9}},
    {"ex exs heex", {"Ex", 0x9B6BCF, "\uE62D"}},
    {"erl hrl", {"Er", 0xB83998, "\uE7B1"}},
    {"gleam", {"Gm", 0xFFAFF3}},
    {"clj cljs cljc edn", {"Cj", 0x63B132, "\uE768"}},
    {"el", {"\u03BB", 0x9B7FD9, "\uE632"}},
    {"scm ss rkt lisp cl fnl", {"\u03BB", 0x3FB68B, "\uE6B1"}},
    {"ml mli sml", {"Ml", 0xEF7A08, "\uE67A"}},
    {"nim nims nimble", {"Nm", 0xFFE953, "\uE677"}},
    {"cr", {"Cr", 0xC8C8C8, "\uE62F"}},
    {"d di", {"D", 0xBA595E}},
    {"odin", {"Od", 0x60AFFE}},
    {"sol", {"So", 0xAA6746}},
    {"proto", {"Pb", 0x5C9AD6}},
    {"graphql gql", {"Gq", 0xE10098, "\uE662"}},
    {"sql psql pgsql ddl", {"Sq", 0xE38C00, "\uE706"}},
    {"db sqlite sqlite3", {"Db", 0xE38C00, "\uE706"}},
    {"tf tfvars hcl", {"Tf", 0x844FBA}},
    {"nix", {"N", 0x7EBAE4, "\uF313"}},
    {"gd", {"Gd", 0x478CBF, "\uE65F"}},
    {"glsl vert frag comp wgsl hlsl", {"Gl", 0x5686A5}},
    {"asm s nasm", {"As", 0xA8843A, "\uE637"}},
    {"wat wasm", {"Wa", 0x654FF0, "\uE6A1"}},
    {"vim", {"V", 0x019833, "\uE62B"}},
    {"diff patch", {"\u00B1", 0x41B883}},
    {"png apng jpg jpeg jfif gif webp svg bmp ico avif heic heif jxl tif tiff xpm xbm pnm ppm pgm pbm", {"\u25A3", 0xA074C4, "\uF1C5"}},
    {"mp4 mkv webm mov avi", {"\u25B6", 0xF05138, "\uF1C8"}},
    {"mp3 wav flac ogg opus m4a", {"\u266A", 0x9B6BCF, "\uF1C7"}},
    {"csv tsv xlsx xls ods", {"\u229E", 0x33A06F, "\uF0CE"}},
    {"mmd mermaid dot", {"\u25C7", 0xFF3670, "\uF0E8"}},
    {"pdf", {"Pd", 0xE5252A, "\uF1C1"}},
    {"zip tar gz tgz xz bz2 zst 7z rar", {"Zp", 0xD0BF41, "\uF1C6"}},
    {"ttf otf woff woff2", {"Aa", 0x9CA3AF}},
    {"lock", {"L", 0x8B95A7, "\uF023"}},
};

}  // namespace detail

[[nodiscard]] inline FileKind file_kind(std::string_view name, bool dir = false, bool open = false) {
    if (dir) return {open ? "\u25BE" : "\u25B8", 0x7AA2F7, open ? "\uF07C" : "\uF07B"};
    // lower case, on the stack: README.MD, Makefile.inc (of a very long name, its end)
    char low[64];
    if (name.size() > sizeof low) name.remove_prefix(name.size() - sizeof low);
    const std::size_t n = name.size();
    for (std::size_t i = 0; i < n; ++i) low[i] = (name[i] >= 'A' && name[i] <= 'Z') ? static_cast<char>(name[i] + 32) : name[i];
    const std::string_view base{low, n};
    const auto dot = base.rfind('.');
    const std::string_view e = dot == std::string_view::npos ? std::string_view{} : base.substr(dot + 1);
    const FileKind* by_ending = nullptr;
    for (const auto& row : detail::kFileKinds) {
        for (std::size_t i = 0; i < row.files.size();) {
            std::size_t j = row.files.find(' ', i);
            if (j == std::string_view::npos) j = row.files.size();
            const std::string_view f = row.files.substr(i, j - i);
            i = j + 1;
            if (f.front() != '/') { if (!by_ending && f == e) by_ending = &row.kind; }
            else if (f.back() == '*' ? base.starts_with(f.substr(1, f.size() - 2)) : base == f.substr(1)) return row.kind;   // a whole name wins
        }
    }
    if (by_ending) return *by_ending;
    return {"\u2261", 0x8B95A7, "\uF15C"};
}

[[nodiscard]] inline auto file_icon(const Theme& t, std::string_view name, float px = 0.0f,
                                    bool dir = false, bool open = false) {
    const FileKind k = file_kind(name, dir, open);
    const float s = px > 0.0f ? px : 12.0f;
    const auto col = rgb8(static_cast<std::uint8_t>(k.colour >> 16), static_cast<std::uint8_t>(k.colour >> 8),
                          static_cast<std::uint8_t>(k.colour));
    const bool nerd = t.icons == IconSet::nerd;
    // A devicon is a full-size glyph; a letter mark is set small and bold. A
    // two-glyph mark ("C+", "M\u2193") is set smaller still: the box is
    // 1.35 em, and a symbol from a fallback font can run 1.85 em wide at
    // full mark size (DejaVu's arrow beside a bold M).
    std::size_t glyphs = 0;
    for (const char* p = k.mark; *p; ++p) glyphs += (static_cast<unsigned char>(*p) & 0xC0) != 0x80;
    const float mark = glyphs > 1 ? 0.68f : 0.78f;
    return h(text_owned(nerd ? k.nerd : k.mark) | glyph_size(nerd ? s * 1.05f : s * mark)
             | weight(nerd ? FontWeight::regular : FontWeight::bold) | fg(col))
         | size(s * 1.35f, s * 1.35f) | center;
}

}  // namespace mayag::dsl
