#pragma once
// mayag::typo -- OpenType feature settings as people write them.
//
//   "ss01 cv05=2 zero -calt"      kitty's font_features, Ghostty's font-feature,
//   "+liga, calt=0, ss02 = on"    CSS font-feature-settings in spirit
//
// Dependency-free (no font tables), so a config layer can validate a
// setting without pulling the shaper in. FontStack::set_features takes them.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mayag::typo {

struct FeatureSetting {
    std::uint32_t tag = 0;     ///< big-endian 4CC ('ss01')
    std::uint32_t value = 1;   ///< 0 off, 1 on, n: the nth alternate
    friend constexpr bool operator==(const FeatureSetting&, const FeatureSetting&) = default;
};

/// One feature: "ss01", "+ss01", "-calt", "cv05=2", "calt=0", "zero=on" /
/// "=off". nullopt for anything else.
[[nodiscard]] inline std::optional<FeatureSetting> parse_feature(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    std::uint32_t value = 1;
    if (!s.empty() && (s.front() == '+' || s.front() == '-')) { value = s.front() == '-' ? 0u : 1u; s.remove_prefix(1); }
    std::string_view tag = s;
    if (const auto eq = s.find('='); eq != std::string_view::npos) {
        tag = s.substr(0, eq);
        std::string_view v = s.substr(eq + 1);
        while (!tag.empty() && tag.back() == ' ') tag.remove_suffix(1);
        while (!v.empty() && v.front() == ' ') v.remove_prefix(1);
        if (v == "on" || v == "true") value = 1;
        else if (v == "off" || v == "false") value = 0;
        else {
            if (v.empty() || v.size() > 5) return std::nullopt;
            value = 0;
            for (const char c : v) {
                if (c < '0' || c > '9') return std::nullopt;
                value = value * 10 + static_cast<std::uint32_t>(c - '0');
            }
        }
    }
    if (tag.empty() || tag.size() > 4) return std::nullopt;
    for (const char c : tag)
        if (static_cast<unsigned char>(c) <= 0x20 || static_cast<unsigned char>(c) > 0x7E) return std::nullopt;
    char t[4] = {' ', ' ', ' ', ' '};   // a short tag is space-padded, as OpenType pads it
    for (std::size_t i = 0; i < tag.size(); ++i) t[i] = tag[i];
    const auto u = [](char c) { return static_cast<std::uint32_t>(static_cast<unsigned char>(c)); };
    return FeatureSetting{u(t[0]) << 24 | u(t[1]) << 16 | u(t[2]) << 8 | u(t[3]), value};
}

/// A list of them, separated by commas or blanks; what isn't a feature is
/// named in `bad` (comma-separated) and skipped. A later setting of the same
/// tag replaces an earlier one.
[[nodiscard]] inline std::vector<FeatureSetting> parse_features(std::string_view s, std::string* bad = nullptr) {
    std::string norm;   // "cv05 = 2" is one item: drop the blanks around '='
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == ' ' || s[i] == '\t') {
            std::size_t k = i;
            while (k < s.size() && (s[k] == ' ' || s[k] == '\t')) ++k;
            if ((k < s.size() && s[k] == '=') || (!norm.empty() && norm.back() == '=')) { i = k - 1; continue; }
        }
        norm += s[i];
    }
    std::vector<FeatureSetting> out;
    std::size_t i = 0;
    while (i < norm.size()) {
        while (i < norm.size() && (norm[i] == ',' || norm[i] == ' ' || norm[i] == '\t')) ++i;
        std::size_t j = i;
        while (j < norm.size() && norm[j] != ',' && norm[j] != ' ' && norm[j] != '\t') ++j;
        if (j > i) {
            const std::string_view item{norm.data() + i, j - i};
            if (auto f = parse_feature(item)) {
                std::erase_if(out, [&](const FeatureSetting& o) { return o.tag == f->tag; });
                out.push_back(*f);
            } else if (bad) {
                if (!bad->empty()) *bad += ", ";
                *bad += std::string{item};
            }
        }
        i = j;
    }
    return out;
}

}  // namespace mayag::typo
