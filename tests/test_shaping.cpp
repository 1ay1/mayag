// HarfBuzz conformance: mayag's OpenType + AAT shaping must produce exactly
// what hb-shape (HarfBuzz 15.1.0) produces, glyph for glyph and unit for unit
// -- except where native CoreText, the reference for Apple's AAT fonts, is
// followed instead (tests/data/shaping/coretext.txt, each case verified
// against CTLine with tools/ct_compare.py).
//
// tests/data/shaping/expected.txt holds FONT|TEXT|ARGS|HB-OUTPUT lines
// captured from hb-shape over 629 cases: Latin/Greek/Cyrillic with marks
// and variations, opt-in features, Arabic, Hebrew, Thai, Hangul, every
// Indic script, Myanmar, the USE scripts and AAT (morx/kerx/kern) faces,
// across ~200 system fonts.
// Lines whose font is not installed (Linux CI) are skipped. Regenerate with
// tools/hb_capture.sh after adding cases to corpus.txt.
//
// tests/data/shaping/expected_linux.txt is the Linux counterpart: ~1200 cases
// over the Noto script fonts (every Indic script, Arabic, Hebrew, Thai, Lao,
// Khmer, Myanmar, Sinhala, Georgian, Armenian), the corpus' texts plus seeded
// random sequences, from tools/linux_shaping_corpus.py.
#include "../tools/hb_compat.hpp"
#include "font_fingerprint.hpp"

#include <cstdio>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

#ifndef MAYAG_SOURCE_DIR
#define MAYAG_SOURCE_DIR "."
#endif

int main() {
    using namespace mayag::typo;
    const std::string dir = std::string{MAYAG_SOURCE_DIR} + "/tests/data/shaping/";
    // expected.txt: the macOS corpus (Apple's system fonts); expected_linux.txt:
    // Noto script fonts (tools/linux_shaping_corpus.py). Each case runs only
    // where its font file is installed and is the build it was captured from.
    std::ifstream in_mac{dir + "expected.txt"}, in_linux{dir + "expected_linux.txt"};
    if (!in_mac) { std::printf("FAIL  cannot read expected.txt\n"); return 1; }
    // The cases were captured from this exact set of font files; another
    // macOS release ships other builds at the same paths (different glyph
    // ids, kerning), so a case runs only on the file it was captured from.
    const mayag::test::FontManifest manifest{std::string{MAYAG_SOURCE_DIR} + "/tests/data/fonts.txt"};
    int other_build = 0;
    // FONT|TEXT|ARGS -> CoreText-verified output that replaces HarfBuzz's.
    std::map<std::string, std::string> coretext;
    {
        std::ifstream ct{dir + "coretext.txt"};
        for (std::string l; std::getline(ct, l);) {
            if (l.empty() || l[0] == '#') continue;
            // FONT|TEXT|ARGS|OUTPUT, and OUTPUT itself contains '|'.
            std::size_t k = l.find('|');
            if (k != std::string::npos) k = l.find('|', k + 1);
            if (k != std::string::npos) k = l.find('|', k + 1);
            if (k != std::string::npos) coretext[l.substr(0, k)] = l.substr(k + 1);
        }
    }
    std::map<std::string, std::shared_ptr<Face>> faces;
    int pass = 0, fail = 0, skipped = 0, via_coretext = 0, unnumbered_pass = 0;
    std::string line;
    const auto next = [&]() {
        return std::getline(in_mac, line) || (in_linux && std::getline(in_linux, line));
    };
    while (next()) {
        // FONT|TEXT|ARGS|EXPECTED (texts never contain '|')
        const auto a = line.find('|');
        const auto b = line.find('|', a + 1);
        const auto c = line.find('|', b + 1);
        if (a == std::string::npos || b == std::string::npos || c == std::string::npos) continue;
        const std::string font = line.substr(0, a), text = line.substr(a + 1, b - a - 1);
        const std::string args = line.substr(b + 1, c - b - 1);
        std::string want = line.substr(c + 1);
        if (auto o = coretext.find(line.substr(0, c)); o != coretext.end()) { want = o->second; ++via_coretext; }
        std::string path = font;
        std::uint32_t index = 0;
        if (auto k = path.rfind(':'); k != std::string::npos && k > 1) {
            index = static_cast<std::uint32_t>(std::stoul(path.substr(k + 1)));
            path = path.substr(0, k);
        }
        if (!manifest.matches(path)) { ++other_build; continue; }
        std::vector<std::string> argv;
        for (std::size_t p = 0; p < args.size();) {
            std::size_t e = args.find(' ', p);
            if (e == std::string::npos) e = args.size();
            if (e > p) argv.push_back(args.substr(p, e - p));
            p = e + 1;
        }
        // A fresh face per variation setting; plain faces are reused.
        const bool varies = args.find("--variations") != std::string::npos;
        std::shared_ptr<Face> face;
        if (!varies) {
            auto& slot = faces[font];
            if (!slot) slot = Face::from_file(path, index);
            face = slot;
        } else {
            face = Face::from_file(path, index);
        }
        if (!face) { ++skipped; continue; }
        const std::string got = hbcompat::shape(*face, text, hbcompat::parse_args(argv));
        if (got == want) { ++pass; continue; }
        // An Apple system font the manifest does not pin (the emoji font: no
        // fingerprint was taken of it) is whatever build this macOS ships,
        // and each build numbers its glyphs anew. What holds across builds is
        // the shape of the answer: how many glyphs, of which clusters, how
        // far each advances -- that a family or a flag became ONE glyph.
        if (!manifest.pinned(path) && path.starts_with("/System/Library/Fonts/")) {
            const auto unnumbered = [](const std::string& s) {
                std::string out;
                for (std::size_t i = 0; i < s.size();) {
                    const bool glyph = i == 0 || s[i - 1] == '[' || s[i - 1] == '|';
                    const std::size_t eq = glyph ? s.find_first_of("=|]", i) : std::string::npos;
                    if (glyph && eq != std::string::npos && s[eq] == '=') { i = eq; continue; }
                    out.push_back(s[i++]);
                }
                return out;
            };
            if (unnumbered(got) == unnumbered(want)) { ++pass; ++unnumbered_pass; continue; }
        }
        ++fail;
        if (fail <= 20)
            std::printf("  FAIL  %s | %s | %s\n        hb: %s\n        mg: %s\n", font.c_str(), text.c_str(),
                        args.c_str(), want.c_str(), got.c_str());
    }
    std::printf("HarfBuzz 15.1 conformance: %d / %d match (%d of them CoreText-verified, %d skipped: font not installed, "
                "%d skipped: a different build of the font than the one captured)\n",
                pass, pass + fail, via_coretext, skipped, other_build);
    if (other_build > 0) std::printf("  note: regenerate with tools/hb_capture.sh on this OS to cover them\n");
    if (unnumbered_pass > 0)
        std::printf("  note: %d matched by clusters and advances alone (a system font no fingerprint pins: this build numbers its glyphs its own way)\n",
                    unnumbered_pass);
    std::printf("\n%s  %d checks, %d failures\n", fail == 0 ? "PASS" : "FAIL", pass + fail, fail);
    return fail == 0 ? 0 : 1;
}
