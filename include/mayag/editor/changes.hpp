#pragma once
// mayag::editor changes — what an open file changed against a base text (the
// git gutter): each line added or modified, and where lines were deleted.
//
//   std::vector<GitMark> m = editor::change_marks(base_lines, ed.lines_view());
//
// Built for every keystroke on files of tens of thousands of lines: the
// common head and tail are trimmed first (an edit touches a few lines in the
// middle), and only that middle is diffed -- by Myers' O(ND) algorithm on
// hashed lines, which costs ~nothing while the change is small. A middle so
// different that D passes kLimit falls back to "all modified": the gutter is
// an at-a-glance hint, never worth a frame.

#include "buffer.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace mayag::editor {

namespace changes_detail {
[[nodiscard]] inline std::uint64_t h(std::string_view s) noexcept {
    std::uint64_t x = 1469598103934665603ull;   // FNV-1a
    for (unsigned char c : s) { x ^= c; x *= 1099511628211ull; }
    return x;
}
}  // namespace changes_detail

/// Marks for two texts given as one hash per line (changes_detail::h). The
/// whole diff runs on these integers: the common ends are trimmed, the middle
/// goes through Myers. Lines are 0-based in `now`; a deletion is marked on
/// the line after it (the line now standing where the removed ones were), or
/// the last line at the end.
[[nodiscard]] inline std::vector<GitMark> change_marks_hashed(const std::vector<std::uint64_t>& A, const std::vector<std::uint64_t>& B, int limit = 1000) {
    using K = GitMark::Kind;
    std::vector<GitMark> out;
    const int n = static_cast<int>(A.size()), m = static_cast<int>(B.size());
    int lo = 0;
    while (lo < n && lo < m && A[static_cast<std::size_t>(lo)] == B[static_cast<std::size_t>(lo)]) ++lo;
    int hb = n, hn = m;
    while (hb > lo && hn > lo && A[static_cast<std::size_t>(hb - 1)] == B[static_cast<std::size_t>(hn - 1)]) { --hb; --hn; }
    const int N = hb - lo, M = hn - lo;
    if (N == 0 && M == 0) return out;
    const auto del_at = [&](int line) { out.push_back({std::min(std::max(line, 0), std::max(m - 1, 0)), K::deleted}); };
    if (N == 0) { for (int j = lo; j < hn; ++j) out.push_back({j, K::added}); return out; }
    if (M == 0) { del_at(lo); return out; }
    const std::uint64_t* a = A.data() + lo;
    const std::uint64_t* b = B.data() + lo;
    // Myers: V[k] = furthest x on diagonal k; keep each round's V to walk back
    const int max_d = std::min(N + M, limit);
    const int off = max_d + 1;
    std::vector<int> v(static_cast<std::size_t>(2 * off + 1), 0);
    std::vector<std::vector<int>> trace;   // round d keeps v[-d..d] only: O(D^2) total, ~4 MB at the limit
    int found = -1;
    for (int d = 0; d <= max_d && found < 0; ++d) {
        trace.emplace_back(v.begin() + (off - d), v.begin() + (off + d + 1));
        for (int k = -d; k <= d; k += 2) {
            const std::size_t ki = static_cast<std::size_t>(k + off);
            int x = (k == -d || (k != d && v[ki - 1] < v[ki + 1])) ? v[ki + 1] : v[ki - 1] + 1;
            int y = x - k;
            while (x < N && y < M && a[static_cast<std::size_t>(x)] == b[static_cast<std::size_t>(y)]) { ++x; ++y; }
            v[ki] = x;
            if (x >= N && y >= M) { found = d; break; }
        }
    }
    if (found < 0) {   // too different to be worth diffing: the whole middle reads as changed
        for (int j = lo; j < hn; ++j) out.push_back({j, K::modified});
        return out;
    }
    // walk back: each step is a delete (a line of base) or an insert (a line of now)
    std::vector<char> inserted(static_cast<std::size_t>(M), 0);
    std::vector<int> dels_at(static_cast<std::size_t>(M) + 1, 0);   // deletions just before now-line y
    int x = N, y = M;
    for (int d = found; d > 0; --d) {
        const auto& pv = trace[static_cast<std::size_t>(d)];   // v[-d..d] as round d began
        const auto at = [&](int kk) { return pv[static_cast<std::size_t>(kk + d)]; };
        const int k = x - y;
        const bool down = k == -d || (k != d && at(k - 1) < at(k + 1));
        const int pk = down ? k + 1 : k - 1;
        const int px = at(pk), py = px - pk;
        if (down) inserted[static_cast<std::size_t>(py)] = 1;   // now[py] is new
        else ++dels_at[static_cast<std::size_t>(py)];            // base[px] went, before now[py]
        x = px; y = py;
    }
    // hunks: a run of inserted lines with the deletions around it; as many as
    // were deleted read as modified, the rest added; deletions left over mark
    // the line after
    for (int j = 0; j <= M;) {
        if (j < M && !inserted[static_cast<std::size_t>(j)] && dels_at[static_cast<std::size_t>(j)] == 0) { ++j; continue; }
        if (j == M && dels_at[static_cast<std::size_t>(M)] == 0) break;
        int dels = dels_at[static_cast<std::size_t>(j)], e = j;
        while (e < M && inserted[static_cast<std::size_t>(e)]) { ++e; dels += dels_at[static_cast<std::size_t>(e)]; }
        const int ins = e - j;
        for (int q = 0; q < ins; ++q) out.push_back({lo + j + q, q < dels ? K::modified : K::added});
        if (dels > ins) del_at(lo + e);
        j = e + 1;
    }
    std::sort(out.begin(), out.end(), [](const GitMark& p, const GitMark& q) { return p.line < q.line; });
    out.erase(std::unique(out.begin(), out.end(), [](const GitMark& p, const GitMark& q) { return p.line == q.line && p.kind == q.kind; }), out.end());
    return out;
}

/// One hash per line of `lines`.
template <class Lines>
[[nodiscard]] inline std::vector<std::uint64_t> line_hashes(const Lines& lines) {
    std::vector<std::uint64_t> h;
    h.reserve(lines.size());
    for (const auto& l : lines) h.push_back(changes_detail::h(l));
    return h;
}

/// Marks for `now` against `base` (lines without their newlines).
template <class BaseLines, class NowLines>
[[nodiscard]] inline std::vector<GitMark> change_marks(const BaseLines& base, const NowLines& now, int limit = 1000) {
    return change_marks_hashed(line_hashes(base), line_hashes(now), limit);
}

/// The git gutter of an open file, kept across keystrokes: the line hashes of
/// the base (once per base) and of the text (only the lines an edit touched
/// are hashed again), so a key in a 100k-line file diffs integers, not 4 MB
/// of text -- ~3 ms a key before, against a base changed at both ends.
struct ChangeCache {
    std::vector<std::uint64_t> base, now;
    std::vector<GitMark>       marks;

    /// `head`/`tail`: how many lines at the top / bottom of `lines` are
    /// unchanged since the hashes in `now` were taken (the editor's
    /// lines_untouched_since); 0, 0 hashes everything.
    template <class Lines>
    void update_now(const Lines& lines, int head, int tail) {
        const int m = static_cast<int>(lines.size()), had = static_cast<int>(now.size());
        head = std::clamp(head, 0, std::min(m, had));
        tail = std::clamp(tail, 0, std::min(m, had) - head);
        if (head == 0 && tail == 0) { now = line_hashes(lines); return; }
        std::vector<std::uint64_t> h(static_cast<std::size_t>(m));
        std::copy(now.begin(), now.begin() + head, h.begin());
        std::copy(now.end() - tail, now.end(), h.end() - tail);
        for (int i = head; i < m - tail; ++i) h[static_cast<std::size_t>(i)] = changes_detail::h(lines[static_cast<std::size_t>(i)]);
        now = std::move(h);
    }
};

/// Split text into lines (no newlines; \r\n and \n both end a line).
[[nodiscard]] inline std::vector<std::string> split_lines(std::string_view s) {
    std::vector<std::string> out;
    std::size_t a = 0;
    for (std::size_t i = 0; i <= s.size(); ++i)
        if (i == s.size() || s[i] == '\n') {
            std::size_t e = i;
            if (e > a && s[e - 1] == '\r') --e;
            if (i < s.size() || e > a) out.emplace_back(s.substr(a, e - a));
            a = i + 1;
        }
    if (out.empty()) out.emplace_back();
    return out;
}

}  // namespace mayag::editor
