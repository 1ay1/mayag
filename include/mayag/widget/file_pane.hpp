#pragma once
// mayag::widget file_pane — the files beside a terminal, local or remote
//
//   ┌────────────────────────────────── ⟳ × ┐
//   │ ⌂ hand                                 │
//   │   ~ / src / hand                       │   crumbs: click one to go there
//   │                         ⇅ name ⌕ ⇡ >_ ◉ │
//   │ ▾ src                           ●      │   git: something inside changed
//   │   ▸ app                     >_        │   >_ : the terminal is in this folder
//   │   CMakeLists.txt        M   2h  3.1 KB │
//   │   ▔▔▔▔▔▔▔▔▔▔                           │   size: its share of the folder
//   │   README.md                 5d  8.5 KB │
//   │ ◉ README.md ───────────────── 8.5 KB   │   preview: the selection's head
//   │  1 # hand                              │
//   │ ⏎ open  / filter  s sort  ⇥ cd         │
//   └────────────────────────────────────────┘
//
// A terminal's workspace as a tree: rooted where the shell began, it opens
// folders in place and marks the one the shell is in now (OSC 7) -- a cd
// reveals it, never re-roots. It hands a path to the shell
// (cd there, or paste it at the prompt), and for a remote machine moves
// files over SFTP. `/` narrows the list as you type (fuzzy, matches lit);
// `s` cycles the order. Entries may carry git status, an age, and a `fresh`
// glow the app sets when a re-read finds them new or changed.
//
// Data in, ops out: the app lists directories (here or over ssh), reads the
// preview, and runs every FilePaneAction it finds in `state.out`.

#include "control.hpp"
#include "fuzzy.hpp"
#include "icons.hpp"
#include "context_menu.hpp"
#include "tab_strip.hpp"   // window_controls, for a panel that holds the window's corner
#include "side_panel.hpp"  // the sidebar's frame and its view switch
#include "scroll_view.hpp"
#include "text_field.hpp"
#include "virtual_list.hpp"
#include "../app/handlers.hpp"
#include "../core/text_edit.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <map>
#include <numeric>
#include <optional>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace mayag::dsl {

struct FileEntry {
    std::string   name;
    bool          dir = false, link = false;
    std::uint64_t size = 0;
    std::string   when;        ///< as the source tells it ("Nov 18 22:01", "2024-11-19 03:00")
    std::string   target;      ///< a link's target
    std::int64_t  mtime = 0;   ///< unix seconds (0 = unknown): sorting by age, the age column
    char          git = 0;     ///< 'M' 'A' 'D' 'R' 'U'(conflict) '?'(untracked); a folder: what is inside; 0 = clean
    float         fresh = 0.0f;   ///< 0..1: it just appeared or changed (a glow the app fades out)
};

enum class FileSort : std::uint8_t { name, modified, size, type };
inline constexpr const char* file_sort_names[] = {"name", "modified", "size", "type"};

struct FilePaneAction {
    enum class Kind : std::uint8_t {
        list,        ///< show `path` (a folder)
        open,        ///< open a file: locally, in its app; remotely, download it
        cd,          ///< type `cd <path>` into the shell
        paste,       ///< type the path at the prompt
        download, upload, reveal, copy_path,
        follow,      ///< show where the shell is: reveal its folder in the tree
        layout,      ///< files.view: `path` is "tree" or "list"
        close,
        // where you have been
        back, forward,
        expand,        ///< the tree opened folder `path`: list its entries
        // the files themselves
        create,        ///< make `path`: a folder when it ends in the separator; missing parents too
        rename,        ///< `paths[0]` becomes `path`
        trash,         ///< `paths` to the Trash (remote: deleted, after asking)
        duplicate,     ///< `paths`, each beside itself ("name copy.ext")
        copy, cut,     ///< `paths` onto the pane's clipboard
        paste_into,    ///< the clipboard into folder `path`
        move,          ///< `paths` into folder `path` (a drop); copied when `copy`
        drop_shell,    ///< `paths` dropped on the terminal: typed at its prompt
        new_tab,       ///< a terminal tab in folder `path`
        open_external, ///< `path` in the OS's app for it
        search,        ///< `path` is the filter: look for it across the project (⌘P)
        undo,          ///< take back the last change to the files
        view,          ///< the sidebar shows view `path` (an index: side_tabs)
    };
    Kind        kind = Kind::list;
    std::string path;
    std::vector<std::string> paths;
    bool        copy = false;
};

/// One row as shown: which entry, and which of its characters the filter matched.
struct FileShown {
    std::size_t i = 0;
    std::vector<std::uint16_t> hits;
    int score = 0;
};

/// A name being typed in place: a new file / folder, or a rename.
struct FileNaming {
    enum class Kind : std::uint8_t { create, rename } kind = Kind::create;
    std::string   dir;            ///< the folder it goes in
    std::string   from;           ///< rename: the path renamed
    bool          folder = false; ///< create: a folder (a trailing / does the same)
    TextEditState text;
    std::string   error;          ///< why Enter can't take it yet
    std::string   skip;           ///< the text of the key that began it (a, A, r): not typed in
};
/// The right-click menu: on row `row` (-1: the folder shown).
struct FileMenu { int row = -1; int key = -1; bool at_pointer = true; Vec2 at{}; bool has_at = false; };
/// Rows on their way somewhere: pressed, then dragged past the threshold.
struct FileDrag {
    int  from = -1;               ///< the row pressed
    bool on = false;              ///< moved far enough to be a drag
    bool copy = false;            ///< alt held at the press: copy, not move
    std::vector<std::string> paths;
    int  over = -1;               ///< the row under the pointer
    bool shell = false;           ///< over the terminal: paste the paths
    float grab_y = 0.0f;          ///< where in its row the press was
    float row_w = 0.0f;           ///< the row's width (its local x past it: off the pane)
    bool release = false;         ///< let go: the app drops it (file_pane_drop)
};

struct FilePaneState {
    int           sel = 0;
    ScrollState   scroll;
    bool          show_hidden = false;
    bool          focused = false;          ///< has the keyboard
    bool          filtering = false;        ///< typing narrows the list (/)
    std::string   filter;
    FileSort      sort = FileSort::name;
    bool          reverse = false;          ///< the sort turned around (S)
    std::set<std::string> expanded;         ///< folders opened in place (the tree), by path
    std::set<std::string> marked;           ///< a multiple selection, by path (empty: just `sel`)
    int           anchor = -1;              ///< where a shift-extended selection started
    std::optional<FileNaming> naming;
    std::optional<FileMenu>   menu;
    std::optional<FileDrag>   drag;
    std::optional<Vec2>       menu_point;   ///< the last right-click (window px): where a menu opens
    std::string               top;          ///< the folder shown (the app keeps it): never "opened" in its own tree
    std::vector<FilePaneAction> out;

    /// The last file_pane_view answer and what it was computed from: derived
    /// data, like ScrollState's measurements, so `mutable` and never compared.
    /// A scroll, a hover or a selection does not change the order; only the
    /// entries and the four settings do.
    struct ViewMemo {
        std::uint64_t fingerprint = 0;
        std::size_t   size = 0;
        std::string   filter;
        bool          hidden = false, dirs = false, valid = false, reverse = false;
        FileSort      sort = FileSort::name;
        std::shared_ptr<const std::vector<FileShown>> out;
    };
    mutable ViewMemo view_memo;
};
using FilePaneOp = Edit<FilePaneState>;

/// The selected file's head, shown under the list.
struct FilePreview {
    std::string name;
    std::vector<std::string> lines;   ///< its first lines, tabs expanded (empty: binary / unreadable)
    std::string note;                 ///< "8.5 KB", "binary · 3.1 MB"
    bool listing = false;             ///< a folder's entries ("name/" for folders), not lines of text
};

struct FilePaneProps {
    std::string title;           ///< "~/src/hand", "deploy@prod-db:/srv"
    std::string path;            ///< the folder shown (absolute)
    std::string where;           ///< "" local, else the host ("deploy@prod-db")
    bool        where_danger = false;   ///< the host is production: its chip is red, like its tab
    std::string home;            ///< shown as ~ in the crumbs ("" = none)
    std::vector<FileEntry> entries;
    bool        loading = false;
    /// Tree (Zed): a folder opens and closes in place. Off (list): opening a
    /// folder goes into it.
    bool        tree = true;
    /// It shows the shell's place and moves with its cd until you browse
    /// elsewhere (the list goes to its folder, the tree opens down to it); the
    /// chip says which, and brings it back.
    bool        following = true;
    /// The shell's folder: its row (wherever it is in the tree) carries a >_
    /// mark, so you always see where the terminal is. "" = unknown.
    std::string shell_dir;
    std::string error, busy, note;  ///< note: a hint when the shell's directory is unknown
    /// Waiting on something the person does elsewhere (typing a password in the
    /// terminal): its line. Shown calmly, not as an error, and it clears itself.
    std::string waiting;
    char        sep = '/';
    float       width = 300.0f;
    bool        left = false;       ///< docked on the window's left: its edge and grip face right
    std::int64_t now = 0;           ///< unix seconds, for the age column
    bool        dirs_first = true, git = true, size_bars = true, age = true, type_colors = true;
    std::optional<FilePreview> preview;
    /// Density: compact (Zed's: tight rows, a slim toolbar, no key-hint
    /// footer) or comfortable (taller rows with room for size bars, hints).
    bool        compact = true;
    int         preview_lines = 12;
    /// The size of a file name, px (0: 10.5). Everything in the list --
    /// names, sizes, ages, icons, row height, the preview -- scales with it;
    /// the header and toolbar are interface text (the theme's size).
    float       text_size = 0.0f;
    /// The face of names, paths and sizes (an app passes its terminal's or its
    /// interface's role).
    FontFamily  family = FontFamily::mono;
    /// Expanded folders' entries, by the folder's path (the tree).
    std::shared_ptr<const std::map<std::string, std::vector<FileEntry>>> children;
    std::vector<std::string> clip;     ///< the pane's clipboard
    bool        clip_cut = false;      ///< ...cut, not copied: those rows dim
    std::string undo;                  ///< what ⌘Z takes back ("" = nothing)
    bool        can_back = false, can_forward = false;   ///< the history has somewhere to go
    /// The title band's height: the app passes its tab strip's, so the two
    /// sit level and read as one line of chrome (0: its own 30 px).
    float       title_h = 0.0f;
    /// The band's paper and hairline (the strip's: tab_strip_paper); alpha 0 =
    /// the theme's surface and border.
    Color<Srgb> title_bg{}, title_line{};
    /// The window's own − □ × at the band's outer end: a panel docked on
    /// the right of a window with no system title bar holds its corner.
    bool        window_controls = false;
    /// The sidebar's views (Files, Hosts...) and which this is: their switch
    /// leads the title band (side_tabs). Empty: none.
    std::vector<SideTab> views;
    int         view = 0;
    /// Files open in the app's editor tabs (full paths, on this pane's
    /// machine): their rows wear a dot -- hollow open, filled unsaved -- and
    /// `active_file`'s (the editor in front) its edge, so the tree always
    /// says what you are editing.
    std::vector<std::string> open_files, dirty_files;
    std::string active_file;
};

/// One row as shown: a top-level entry, or one inside an expanded folder.
struct FileRow {
    const FileEntry* e = nullptr;     ///< null: the phantom row a new name is typed in
    std::string_view dir;             ///< the folder it is in (a view into the props)
    int         depth = 0;
    bool        open = false;         ///< an expanded folder
    bool        waiting = false;      ///< ...whose entries are still being listed
    bool        phantom = false;
    std::vector<std::uint16_t> hits;  ///< the filter's matched characters
};

namespace file_pane_detail {
inline constexpr float kRow = 26.0f;   ///< a row, at kRefName names
inline constexpr float kRefName = 10.5f;   ///< names when the app gives no text_size
/// The size file names are set in, px.
[[nodiscard]] inline float name_px(const FilePaneProps& p) { return p.text_size > 0.0f ? p.text_size : kRefName; }
/// A row's height for names of `name` px. Comfortable: a name and a size bar
/// with air around them (kRow at the reference size). Compact (Zed's
/// density): the name and a little air -- ~22 px at 13 px names.
[[nodiscard]] inline float row_h(float name, bool compact = false) {
    return compact ? std::max(18.0f, std::round(name * 1.5f + 2.0f)) : std::max(22.0f, std::round(name * 1.9f + 6.0f));
}
[[nodiscard]] inline std::string human(std::uint64_t n) {
    const char* u[] = {"B", "KB", "MB", "GB", "TB"};
    double v = static_cast<double>(n);
    int k = 0;
    while (v >= 1024.0 && k < 4) { v /= 1024.0; ++k; }
    char b[32];
    std::snprintf(b, sizeof b, k == 0 ? "%.0f %s" : v < 10 ? "%.1f %s" : "%.0f %s", v, u[k]);
    return b;
}
[[nodiscard]] inline std::string join(std::string_view dir, std::string_view name, char sep) {
    std::string d{dir};
    if (!d.empty() && d.back() != '/' && d.back() != '\\') d += sep;
    return d + std::string{name};
}
[[nodiscard]] inline std::string parent(std::string_view path) {
    std::string p{path};
    while (p.size() > 1 && (p.back() == '/' || p.back() == '\\')) p.pop_back();
    const auto s = p.find_last_of("/\\");
    if (s == std::string::npos) return p;
    if (s == 0) return "/";
    if (s == 2 && p[1] == ':') return p.substr(0, 3);   // C:/
    return p.substr(0, s);
}
[[nodiscard]] constexpr char lc(char ch) noexcept { return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch; }
[[nodiscard]] inline bool ci_less(std::string_view a, std::string_view b) {
    const std::size_t n = std::min(a.size(), b.size());
    for (std::size_t i = 0; i < n; ++i)
        if (lc(a[i]) != lc(b[i])) return lc(a[i]) < lc(b[i]);
    return a.size() < b.size();
}
[[nodiscard]] inline std::string ext_of(std::string_view name) {
    const auto dot = name.find_last_of('.');
    if (dot == std::string_view::npos || dot == 0) return {};
    std::string e{name.substr(dot + 1)};
    for (char& ch : e) ch = lc(ch);
    return e;
}

enum class Kind : std::uint8_t { dir, code, config, doc, image, archive, exec, other };
[[nodiscard]] inline Kind kind_of(const FileEntry& e) {
    if (e.dir) return Kind::dir;
    std::string low = e.name;
    for (char& ch : low) ch = lc(ch);
    const auto is = [](const std::string& x, std::initializer_list<std::string_view> l) {
        return std::find(l.begin(), l.end(), std::string_view{x}) != l.end();
    };
    if (is(low, {"makefile", "cmakelists.txt", "dockerfile", "justfile", "build.ninja", "meson.build", "cargo.toml", "package.json"}))
        return Kind::config;
    if (is(low, {"license", "readme", "changelog", "authors", "copying"})) return Kind::doc;
    const std::string x = ext_of(low);
    if (is(x, {"c", "h", "cc", "cpp", "cxx", "hpp", "hh", "hxx", "ipp", "inl", "rs", "go", "py", "js", "mjs", "cjs", "ts", "tsx", "jsx",
               "java", "kt", "swift", "m", "mm", "cs", "rb", "lua", "zig", "nim", "hs", "ml", "ex", "exs", "php", "scala", "dart",
               "vue", "svelte", "glsl", "hlsl", "wgsl", "metal", "sql", "el", "clj", "fs", "jl", "r", "pl"}))
        return Kind::code;
    if (is(x, {"json", "jsonc", "toml", "yaml", "yml", "ini", "cfg", "conf", "vibe", "xml", "cmake", "lock", "env", "gitignore",
               "gitmodules", "gitattributes", "editorconfig", "props", "plist", "mk", "ninja", "nix"}))
        return Kind::config;
    if (is(x, {"md", "markdown", "txt", "rst", "adoc", "org", "pdf", "tex", "doc", "docx", "rtf", "log", "csv", "html", "css"}))
        return Kind::doc;
    if (is(x, {"png", "jpg", "jpeg", "gif", "bmp", "svg", "webp", "ico", "tif", "tiff", "psd", "avif", "heic", "ttf", "otf", "woff", "woff2"}))
        return Kind::image;
    if (is(x, {"zip", "tar", "gz", "tgz", "bz2", "xz", "zst", "7z", "rar", "jar", "deb", "rpm", "iso", "dmg", "whl", "nupkg"}))
        return Kind::archive;
    if (is(x, {"exe", "dll", "so", "dylib", "sh", "bash", "zsh", "fish", "ps1", "bat", "cmd", "msi", "bin", "out", "a", "lib", "o", "obj", "pdb"}))
        return Kind::exec;
    return Kind::other;
}

/// "now", "4m", "2h", "5d", "3w", "8mo", "2y".
[[nodiscard]] inline std::string age(std::int64_t now, std::int64_t t) {
    if (t <= 0 || now <= 0) return {};
    const long long s = static_cast<long long>(std::max<std::int64_t>(now - t, 0));
    char b[16];
    if (s < 60) return "now";
    if (s < 3600) std::snprintf(b, sizeof b, "%lldm", s / 60);
    else if (s < 86400) std::snprintf(b, sizeof b, "%lldh", s / 3600);
    else if (s < 86400LL * 14) std::snprintf(b, sizeof b, "%lldd", s / 86400);
    else if (s < 86400LL * 60) std::snprintf(b, sizeof b, "%lldw", s / (86400LL * 7));
    else if (s < 86400LL * 730) std::snprintf(b, sizeof b, "%lldmo", s / (86400LL * 30));
    else std::snprintf(b, sizeof b, "%lldy", s / (86400LL * 365));
    return b;
}

/// The path as clickable steps: {label, the folder it opens}. A home prefix is "~".
[[nodiscard]] inline std::vector<std::pair<std::string, std::string>> crumbs(std::string_view path, std::string_view home, char sep) {
    std::vector<std::pair<std::string, std::string>> out;
    const auto is_sep = [](char ch) { return ch == '/' || ch == '\\'; };
    std::string h{home};
    while (h.size() > 1 && is_sep(h.back())) h.pop_back();
    const auto ci_prefix = [&](std::string_view s, std::string_view pre) {
        if (s.size() < pre.size()) return false;
        for (std::size_t i = 0; i < pre.size(); ++i) {
            const bool both_sep = is_sep(s[i]) && is_sep(pre[i]);
            if (!both_sep && lc(s[i]) != lc(pre[i])) return false;
        }
        return true;
    };
    std::string acc;
    std::string_view rest = path;
    if (!h.empty() && ci_prefix(path, h) && (path.size() == h.size() || is_sep(path[h.size()]))) {
        acc = std::string{path.substr(0, h.size())};
        out.push_back({"~", acc});
        rest = path.substr(h.size());
    } else if (!path.empty() && is_sep(path[0])) {
        acc = std::string(1, path[0]);
        out.push_back({"/", acc});
        rest = path.substr(1);
    } else if (path.size() >= 2 && path[1] == ':') {
        acc = std::string{path.substr(0, 2)} + sep;
        out.push_back({std::string{path.substr(0, 2)}, acc});
        rest = path.substr(2);
    }
    std::size_t i = 0;
    while (i < rest.size()) {
        while (i < rest.size() && is_sep(rest[i])) ++i;
        std::size_t j = i;
        while (j < rest.size() && !is_sep(rest[j])) ++j;
        if (j > i) {
            if (!acc.empty() && !is_sep(acc.back())) acc += sep;
            acc += rest.substr(i, j - i);
            out.push_back({std::string{rest.substr(i, j - i)}, acc});
        }
        i = j;
    }
    return out;
}
}  // namespace file_pane_detail

/// The rows in the order shown: dotfiles hidden unless asked for (or the
/// filter starts with "."), then either the filter's best matches first or
/// the chosen sort (turned around by `reverse`), folders on top when
/// `dirs_first`. Unmemoised: file_pane_view keeps the top level's answer.
[[nodiscard]] inline std::vector<FileShown> file_pane_order(const std::vector<FileEntry>& all, const FilePaneState& st,
                                                            bool dirs_first = true) {
    namespace d = file_pane_detail;
    std::vector<FileShown> v;
    v.reserve(all.size());
    const bool dot_query = !st.filter.empty() && st.filter[0] == '.';
    for (std::size_t i = 0; i < all.size(); ++i) {
        const auto& e = all[i];
        if (!st.show_hidden && !dot_query && !e.name.empty() && e.name[0] == '.') continue;
        if (st.filter.empty()) { v.push_back({i, {}, 0}); continue; }
        auto fm = fuzzy_match(st.filter, e.name);
        if (fm.ok) v.push_back({i, std::move(fm.positions), fm.score});
    }
    if (!st.filter.empty()) {
        std::stable_sort(v.begin(), v.end(), [&](const FileShown& a, const FileShown& b) {
            if (a.score != b.score) return a.score > b.score;
            return d::ci_less(all[a.i].name, all[b.i].name);
        });
        return v;
    }
    // "before" in the chosen order; reversing turns that around but never
    // the folders-first split (folders stay on top, as Finder and VS Code keep them)
    const auto before = [&](const FileEntry& x, const FileEntry& y) {
        switch (st.sort) {
            case FileSort::modified: if (x.mtime != y.mtime) return x.mtime > y.mtime; break;
            case FileSort::size: if (!x.dir && !y.dir && x.size != y.size) return x.size > y.size; break;
            case FileSort::type: {
                const auto ex = d::ext_of(x.name), ey = d::ext_of(y.name);
                if (ex != ey) return ex < ey;
                break;
            }
            case FileSort::name: break;
        }
        return d::ci_less(x.name, y.name);
    };
    std::stable_sort(v.begin(), v.end(), [&](const FileShown& a, const FileShown& b) {
        const auto& x = all[a.i];
        const auto& y = all[b.i];
        if (dirs_first && x.dir != y.dir) return x.dir;
        return st.reverse ? before(y, x) : before(x, y);
    });
    return v;
}

/// file_pane_order of the folder shown, remembered.
[[nodiscard]] inline std::vector<FileShown> file_pane_view(const std::vector<FileEntry>& all, const FilePaneState& st,
                                                           bool dirs_first = true) {
    // The order depends only on the entries and five settings; a scroll, a
    // hover or a selection change does not touch it. So the last answer is
    // kept (per thread) and reused while those are the same -- sorting 3000
    // names case-insensitively every frame was most of a scrolling frame's
    // CPU in a big folder, and the key handler sorts again on every key.
    auto& memo = st.view_memo;
    std::uint64_t fp = 1469598103934665603ull;
    const auto mix = [&](std::uint64_t x) { fp = (fp ^ x) * 1099511628211ull; };
    for (const auto& e : all) {
        mix(std::hash<std::string>{}(e.name));
        mix(static_cast<std::uint64_t>(e.mtime) ^ (e.size << 1) ^ static_cast<std::uint64_t>(e.dir));
    }
    if (memo.valid && memo.out && memo.size == all.size() && memo.fingerprint == fp && memo.filter == st.filter &&
        memo.hidden == st.show_hidden && memo.dirs == dirs_first && memo.sort == st.sort && memo.reverse == st.reverse)
        return *memo.out;
    auto v = file_pane_order(all, st, dirs_first);
    memo = {fp, all.size(), st.filter, st.show_hidden, dirs_first, true, st.reverse, st.sort,
            std::make_shared<const std::vector<FileShown>>(v)};
    return v;
}

/// The whole path of a row.
[[nodiscard]] inline std::string file_row_path(const FileRow& r, char sep) {
    return r.e ? file_pane_detail::join(r.dir, r.e->name, sep) : std::string{r.dir};
}

/// Every row as shown, top to bottom: the folder's entries, each expanded
/// folder's entries under it (indented, in the same order), and the row a
/// new name is being typed into. While a filter narrows the list the tree is
/// flat (the matches are what you are looking for). Cheap: pointers and
/// views into `p` -- valid while `p` is.
[[nodiscard]] inline std::vector<FileRow> file_pane_rows(const FilePaneProps& p, const FilePaneState& st) {
    std::vector<FileRow> rows;
    const auto top = file_pane_view(p.entries, st, p.dirs_first);
    rows.reserve(top.size() + 1);
    const bool tree = p.tree && st.filter.empty() && p.children && !st.expanded.empty();
    const bool creating = st.naming && st.naming->kind == FileNaming::Kind::create;
    const auto phantom = [&](std::string_view dir, int depth) {
        if (creating && st.naming->dir == dir) {
            FileRow r; r.dir = dir; r.depth = depth; r.phantom = true;
            rows.push_back(r);
        }
    };
    // depth-first, bounded: a link loop can't recurse forever
    const auto add = [&](auto&& self, const std::vector<FileEntry>& es, const std::vector<FileShown>& order,
                         std::string_view dir, int depth) -> void {
        for (const auto& s : order) {
            const FileEntry& e = es[s.i];
            FileRow r;
            r.e = &e; r.dir = dir; r.depth = depth; r.hits = s.hits;
            if (tree && e.dir && depth < 24) {
                const std::string path = file_pane_detail::join(dir, e.name, p.sep);
                if (st.expanded.count(path)) {
                    r.open = true;
                    const auto it = p.children->find(path);
                    r.waiting = it == p.children->end();
                    rows.push_back(std::move(r));
                    if (it != p.children->end()) {
                        phantom(it->first, depth + 1);
                        FilePaneState flat = st;   // a child folder: the same order, no filter
                        flat.filter.clear();
                        self(self, it->second, file_pane_order(it->second, flat, p.dirs_first), it->first, depth + 1);
                    }
                    continue;
                }
            }
            rows.push_back(std::move(r));
        }
    };
    phantom(p.path, 0);
    add(add, p.entries, top, p.path, 0);
    return rows;
}
/// The rows point into the props: a temporary would leave them dangling.
std::vector<FileRow> file_pane_rows(const FilePaneProps&&, const FilePaneState&) = delete;

/// The paths a command acts on: the marked rows, else the one selected.
[[nodiscard]] inline std::vector<std::string> file_pane_targets(const std::vector<FileRow>& rows, const FilePaneState& st, char sep) {
    std::vector<std::string> out;
    for (const auto& r : rows)
        if (r.e && st.marked.count(file_row_path(r, sep))) out.push_back(file_row_path(r, sep));
    if (out.empty() && st.sel >= 0 && st.sel < static_cast<int>(rows.size()) && rows[static_cast<std::size_t>(st.sel)].e)
        out.push_back(file_row_path(rows[static_cast<std::size_t>(st.sel)], sep));
    return out;
}

namespace file_pane_detail {
/// Scroll so row `i` is on screen.
inline void reveal_row(FilePaneState& s, int i, float rh) {
    const float y = rh * static_cast<float>(i);
    if (y < s.scroll.offset.y) s.scroll.offset.y = y;
    else if (s.scroll.viewport.y > 0.0f && y + rh > s.scroll.offset.y + s.scroll.viewport.y)
        s.scroll.offset.y = y + rh - s.scroll.viewport.y;
}
/// The part of a name a rename selects first: all but its extension
/// (Finder, VS Code), the whole of a folder or a dotfile.
[[nodiscard]] inline std::size_t stem_end(std::string_view name, bool dir) {
    if (dir) return name.size();
    const auto dot = name.find_last_of('.');
    return dot == std::string_view::npos || dot == 0 ? name.size() : dot;
}
/// The last part of a path.
[[nodiscard]] inline std::string_view leaf_of(std::string_view path) {
    while (path.size() > 1 && (path.back() == '/' || path.back() == '\\')) path.remove_suffix(1);
    const auto s = path.find_last_of("/\\");
    return s == std::string_view::npos ? path : path.substr(s + 1);
}
/// What is wrong with `name` as a new entry of `dir` ("" = fine).
[[nodiscard]] inline bool ci_equal(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return lc(x) == lc(y); });
}
[[nodiscard]] inline std::string name_problem(std::string_view name, bool rename) {
    if (name.empty() || name == "." || name == "..") return "a name, please";
    if (name.find('\0') != std::string_view::npos) return "no NUL in a name";
    if (rename && (name.find('/') != std::string_view::npos || name.find('\\') != std::string_view::npos))
        return "a name, not a path (drag it to move it)";
    if (name.size() > 255) return "too long";
    return {};
}
}  // namespace file_pane_detail

/// One entry of the right-click menu (and its keyboard twin): what it says,
/// and the op it runs.
struct FilePaneMenuEntry {
    MenuItem   item;
    FilePaneOp run;
};

namespace file_pane_detail {
/// Begin typing a name in place: a new entry of `dir`, or `from` renamed
/// (its stem selected, so typing replaces it and the extension stays).
[[nodiscard]] inline FilePaneOp begin_naming(FileNaming::Kind kind, std::string dir, std::string from, std::string name, bool folder,
                                             int sel) {
    return FilePaneOp{[=](FilePaneState& s) {
        FileNaming n;
        n.kind = kind; n.dir = dir; n.from = from; n.folder = folder;
        n.text.set(name);
        n.text.anchor = 0;
        n.text.caret = stem_end(name, folder);
        s.naming = std::move(n);
        s.menu.reset();
        s.filter.clear(); s.filtering = false;
        if (kind == FileNaming::Kind::create) {
            s.sel = sel;
            // a new entry of a folder below: open it (listed, if it never was) so the name shows in place
            if (!dir.empty() && !s.expanded.count(dir) && dir != s.top) {
                s.expanded.insert(dir);
                s.out.push_back({FilePaneAction::Kind::expand, dir});
            }
        }
        s.focused = true;
    }};
}
/// Is a child of `dir` called `name` already? (`dir`'s entries as known)
[[nodiscard]] inline bool name_taken(const FilePaneProps& p, std::string_view dir, std::string_view name) {
    const std::vector<FileEntry>* es = nullptr;
    if (dir == p.path) es = &p.entries;
    else if (p.children)
        if (const auto it = p.children->find(std::string{dir}); it != p.children->end()) es = &it->second;
    if (!es) return false;
    for (const auto& e : *es)
        if (e.name.size() == name.size() && std::equal(e.name.begin(), e.name.end(), name.begin(), [](char a, char b) { return lc(a) == lc(b); }))
            return true;
    return false;
}
}  // namespace file_pane_detail

/// What a right-click on row `row` (-1: the folder itself) offers, in order.
/// The keys are the pane's own, so the menu teaches them.
[[nodiscard]] inline std::vector<FilePaneMenuEntry> file_pane_menu(const FilePaneProps& p, const FilePaneState& st,
                                                                    const std::vector<FileRow>& rows, int row) {
    namespace d = file_pane_detail;
    using A = FilePaneAction;
    using NK = FileNaming::Kind;
    std::vector<FilePaneMenuEntry> out;
    const bool remote = !p.where.empty();
    const auto emit = [](A::Kind kind, std::string path, std::vector<std::string> paths = {}) {
        return FilePaneOp{[kind, path, paths](FilePaneState& s) { s.menu.reset(); s.out.push_back({kind, path, paths}); }};
    };
    const auto add = [&](std::string label, std::string key, FilePaneOp run, bool danger = false, bool enabled = true) {
        MenuItem it; it.label = std::move(label); it.shortcut = std::move(key); it.danger = danger; it.enabled = enabled;
        out.push_back({std::move(it), std::move(run)});
    };
    const auto rule = [&] { MenuItem it; it.separator = true; out.push_back({it, FilePaneOp{[](FilePaneState&) {}}}); };
    const FileRow* r = row >= 0 && row < static_cast<int>(rows.size()) ? &rows[static_cast<std::size_t>(row)] : nullptr;
    if (r && !r->e) r = nullptr;
    const std::vector<std::string> targets = r ? file_pane_targets(rows, st, p.sep) : std::vector<std::string>{};
    const std::size_t n = targets.size();
    const std::string many = n > 1 ? " " + std::to_string(n) + " items" : std::string{};
    const std::string path = r ? file_row_path(*r, p.sep) : p.path;
    const bool dir = r ? r->e->dir || (r->e->link && r->e->target.empty()) : true;
    // where a new entry or a paste lands: an open tree folder, else beside the row
    const std::string into = !r ? p.path : r->e->dir ? path : std::string{r->dir};
    const std::string_view into_dir = into;
    const int sel = st.sel;
    if (r) {
        if (r->e->dir && p.tree && p.children)
            add(r->open ? "Collapse" : "Expand", "\u23CE", FilePaneOp{[path, open = r->open](FilePaneState& s) {
                s.menu.reset();
                if (open) s.expanded.erase(path);
                else { s.expanded.insert(path); s.out.push_back({A::Kind::expand, path}); }
            }});
        else if (r->e->dir) add("Open", "\u23CE", emit(A::Kind::list, path));
        else add(remote ? "Open in an editor tab" : "Open", "\u23CE", emit(A::Kind::open, path));
        if (!remote) add(r->e->dir ? "Open in the file manager" : "Open with its app", "O", emit(A::Kind::open_external, path));
        else if (!r->e->dir) add("Open with its app (fetched)", "O", emit(A::Kind::open_external, path));
        if (r->e->dir) add(remote ? "New terminal here (on " + p.where + ")" : std::string{"New terminal here"}, "t", emit(A::Kind::new_tab, path));
        if (r->e->dir) add("cd here in the shell", "tab", emit(A::Kind::cd, path));
        add("Paste path in the shell", "\u2325\u23CE", emit(A::Kind::drop_shell, {}, targets));
        rule();
    }
    add("New file", "a", d::begin_naming(NK::create, into, {}, {}, false, sel));
    add("New folder", "A", d::begin_naming(NK::create, into, {}, {}, true, sel));
    rule();
    if (r) {
        add("Cut" + many, "x", emit(A::Kind::cut, {}, targets));
        add("Copy" + many, "y", emit(A::Kind::copy, {}, targets));
    }
    add(p.clip.empty() ? std::string{"Paste"} : "Paste " + std::to_string(p.clip.size()) + (p.clip.size() == 1 ? " item" : " items") + " here",
        "p", emit(A::Kind::paste_into, into), false, !p.clip.empty());
    if (r) {
        add("Duplicate" + many, "\u2318D", emit(A::Kind::duplicate, {}, targets));
        rule();
        add("Copy path", "Y", emit(A::Kind::copy_path, path));
        add("Rename\u2026", "r", d::begin_naming(NK::rename, std::string{r->dir}, path, r->e->name, r->e->dir, sel), false, n <= 1);
        add(remote ? "Delete" + many + "\u2026" : "Move" + many + " to the Trash", remote ? "d" : "d", emit(A::Kind::trash, {}, targets), true);
        if (remote) { rule(); add("Download" + many, "g", emit(A::Kind::download, path, targets)); }
        else { rule(); add("Reveal in the file manager", "o", emit(A::Kind::reveal, path)); }
    } else {
        add("Copy path", "Y", emit(A::Kind::copy_path, p.path));
        add(remote ? "New terminal here (on " + p.where + ")" : std::string{"New terminal here"}, "t", emit(A::Kind::new_tab, p.path));
        if (remote) add("Upload here\u2026", "u", emit(A::Kind::upload, p.path));
        else add("Reveal in the file manager", "o", emit(A::Kind::reveal, p.path));
        rule();
        add(st.show_hidden ? "Hide dotfiles" : "Show dotfiles", ".",
            FilePaneOp{[](FilePaneState& s) { s.menu.reset(); s.show_hidden = !s.show_hidden; }});
        add("Refresh", "F5", emit(A::Kind::list, p.path));
    }
    (void)dir; (void)into_dir;
    if (!p.undo.empty()) { rule(); add("Undo " + p.undo, "\u2318Z", emit(A::Kind::undo, {})); }
    return out;
}

/// The keyboard, while the pane has it. nullopt: not the pane's key (while
/// filtering or naming, letters arrive as text: file_pane_text).
///
///   ↑↓ jk  move (⇧ extends)   → l  open a folder in place   ← h  close it / up
///   ⏎      open                ⌫    up a folder              ⌥← ⌥→ [ ]  back, forward
///   space  mark                ⌘A   all                       esc  unmark, unfilter, leave
///   a A    new file, folder    r F2 rename                    d ⌦ ⌘⌫  to the Trash
///   y x p  copy, cut, paste    ⌘C ⌘X ⌘V the same           ⌘D  duplicate   ⌘Z undo
///   Y      copy the path       /    filter                    s S  sort, reverse it
///   t      a terminal here     O    its app                  o    reveal   m  the menu
[[nodiscard]] inline std::optional<FilePaneOp> file_pane_key(const FilePaneState& st, const FilePaneProps& p, Key k, Mods md) {
    namespace d = file_pane_detail;
    using A = FilePaneAction;
    using NK = FileNaming::Kind;
    const auto rows = file_pane_rows(p, st);
    const int n = static_cast<int>(rows.size());
    const int cur = std::clamp(st.sel, 0, std::max(n - 1, 0));
    const FileRow* r = n > 0 && rows[static_cast<std::size_t>(cur)].e ? &rows[static_cast<std::size_t>(cur)] : nullptr;
    const FileEntry* e = r ? r->e : nullptr;
    const std::string sel_path = r ? file_row_path(*r, p.sep) : p.path;
    const bool primary = md.primary();
    const float rh = d::row_h(d::name_px(p), p.compact);
    const auto emit = [](A::Kind kind, std::string path, std::vector<std::string> paths = {}, bool copy = false) {
        return FilePaneOp{[kind, path, paths, copy](FilePaneState& s) { s.out.push_back({kind, path, paths, copy}); }};
    };
    // move to row `to`; `extend`: the marks run from the anchor to it
    const auto go_to = [&](int to, bool extend) {
        to = std::clamp(to, 0, std::max(n - 1, 0));
        std::vector<std::string> span;
        if (extend && n > 0) {
            const int a = st.anchor >= 0 ? std::clamp(st.anchor, 0, n - 1) : cur;
            for (int i = std::min(a, to); i <= std::max(a, to); ++i)
                if (rows[static_cast<std::size_t>(i)].e) span.push_back(file_row_path(rows[static_cast<std::size_t>(i)], p.sep));
        }
        return FilePaneOp{[to, extend, span, cur, rh](FilePaneState& s) {
            if (extend) {
                if (s.anchor < 0) s.anchor = cur;
                s.marked = {span.begin(), span.end()};
            } else {
                s.anchor = to;
                s.marked.clear();
            }
            s.sel = to;
            d::reveal_row(s, to, rh);
        }};
    };
    const auto step = [&](int by) { return go_to(cur + by, md.shift); };
    const std::vector<std::string> targets = file_pane_targets(rows, st, p.sep);
    const auto open_sel = [&]() -> std::optional<FilePaneOp> {
        if (!e) return std::nullopt;
        if (e->dir && p.tree && p.children && st.filter.empty())   // the tree: a folder opens and closes in place
            return FilePaneOp{[sel_path, open = r && r->open](FilePaneState& s) {
                if (open) s.expanded.erase(sel_path);
                else { s.expanded.insert(sel_path); s.out.push_back({A::Kind::expand, sel_path}); }
            }};
        const auto kind = e->dir || e->link ? A::Kind::list : A::Kind::open;
        return FilePaneOp{[kind, sel_path](FilePaneState& s) {
            s.out.push_back({kind, sel_path});
            if (kind == A::Kind::list) { s.filter.clear(); s.filtering = false; }
        }};
    };
    // a new entry goes in the open tree folder selected, else beside the selection
    const std::string into = !r ? p.path : e->dir ? sel_path : std::string{r->dir};

    // ── typing a name in place ──
    if (st.naming) {
        const FileNaming& nm = *st.naming;
        if (k == Key::escape) return FilePaneOp{[](FilePaneState& s) { s.naming.reset(); }};
        if (k == Key::enter || k == Key::tab) {
            std::string name = nm.text.text;
            bool folder = nm.folder;
            while (!name.empty() && (name.back() == '/' || name.back() == '\\')) { name.pop_back(); folder = true; }
            std::string err = d::name_problem(name, nm.kind == NK::rename);
            const bool same = nm.kind == NK::rename && d::join(nm.dir, name, p.sep) == nm.from;
            if (err.empty() && same) return FilePaneOp{[](FilePaneState& s) { s.naming.reset(); }};   // unchanged: nothing to do
            const auto first = name.find_first_of("/\\");
            const std::string head = name.substr(0, first);
            // a case-only rename of itself is no clash
            const bool self = nm.kind == NK::rename && d::ci_equal(d::join(nm.dir, name, p.sep), nm.from);
            if (err.empty() && !self && d::name_taken(p, nm.dir, first == std::string::npos ? name : head) &&
                (first == std::string::npos || nm.kind == NK::rename))
                err = "\u201C" + name + "\u201D is already here";
            if (!err.empty()) return FilePaneOp{[err](FilePaneState& s) { if (s.naming) s.naming->error = err; }};
            const std::string to = d::join(nm.dir, name, p.sep) + (folder && nm.kind == NK::create ? std::string(1, p.sep) : std::string{});
            const auto kind = nm.kind == NK::create ? A::Kind::create : A::Kind::rename;
            const std::vector<std::string> from = nm.kind == NK::rename ? std::vector<std::string>{nm.from} : std::vector<std::string>{};
            return FilePaneOp{[kind, to, from](FilePaneState& s) {
                s.naming.reset();
                s.out.push_back({kind, to, from});
            }};
        }
        if (k == Key::up || k == Key::down || k == Key::page_up || k == Key::page_down) return FilePaneOp{[](FilePaneState&) {}};
        return FilePaneOp{[k, md](FilePaneState& s) {
            if (!s.naming) return;
            if (s.naming->text.handle_key(k, md)) { s.naming->error.clear(); s.naming->skip.clear(); }
        }};
    }

    // ── the menu has the keys ──
    if (st.menu) {
        const auto items = file_pane_menu(p, st, rows, st.menu->row);
        const int m = static_cast<int>(items.size());
        const auto usable = [&](int i) { return items[static_cast<std::size_t>(i)].item.enabled && !items[static_cast<std::size_t>(i)].item.separator; };
        const auto next = [&](int from, int dir) {
            for (int i = 1; i <= m; ++i) {
                const int j = ((from + dir * i) % m + m) % m;
                if (usable(j)) return j;
            }
            return -1;
        };
        switch (k) {
            case Key::escape: return FilePaneOp{[](FilePaneState& s) { s.menu.reset(); }};
            case Key::down: case Key::j: case Key::up: case Key::k: {
                const int to = next(st.menu->key < 0 && (k == Key::up || k == Key::k) ? m : st.menu->key, k == Key::down || k == Key::j ? 1 : -1);
                return FilePaneOp{[to](FilePaneState& s) { if (s.menu) s.menu->key = to; }};
            }
            case Key::enter: case Key::space:
                if (st.menu->key >= 0 && st.menu->key < m && usable(st.menu->key)) return items[static_cast<std::size_t>(st.menu->key)].run;
                return FilePaneOp{[](FilePaneState&) {}};
            default: return FilePaneOp{[](FilePaneState& s) { s.menu.reset(); }};
        }
    }
    const auto menu_at_selection = [&] {
        return FilePaneOp{[row = r ? cur : -1](FilePaneState& s) { s.menu = FileMenu{row, -1, false}; }};
    };
    const auto skipping = [](FilePaneOp begin, std::string ch) {
        return FilePaneOp{[begin = std::move(begin), ch](FilePaneState& s) {
            begin(s);
            if (s.naming) s.naming->skip = ch;
        }};
    };

    // ── the filter field has the keys ──
    if (st.filtering) {
        switch (k) {
            case Key::escape: return FilePaneOp{[](FilePaneState& s) { s.filter.clear(); s.filtering = false; s.sel = 0; }};
            case Key::backspace:
                return FilePaneOp{[](FilePaneState& s) {
                    if (s.filter.empty()) { s.filtering = false; return; }
                    while (!s.filter.empty() && (static_cast<unsigned char>(s.filter.back()) & 0xC0) == 0x80) s.filter.pop_back();
                    if (!s.filter.empty()) s.filter.pop_back();
                    s.sel = 0;
                }};
            case Key::enter:
                if (!e && !st.filter.empty()) return emit(A::Kind::search, st.filter);   // nothing here: look through the project
                if (md.alt && e) return emit(A::Kind::paste, sel_path);
                return open_sel();
            case Key::tab: return emit(A::Kind::cd, e && e->dir ? sel_path : p.path);
            case Key::down: return step(1);
            case Key::up: return step(-1);
            case Key::page_down: return step(10);
            case Key::page_up: return step(-10);
            default: return std::nullopt;
        }
    }

    // ── the primary modifier: the desktop's file-manager keys ──
    if (primary && !md.alt) {
        if (md.shift && k != Key::n) return std::nullopt;   // ctrl+shift+c / v / t...: the terminal's and the app's
        switch (k) {
            case Key::a: {
                std::vector<std::string> all;
                for (const auto& row : rows) if (row.e) all.push_back(file_row_path(row, p.sep));
                return FilePaneOp{[all](FilePaneState& s) { s.marked = {all.begin(), all.end()}; }};
            }
            case Key::c: return emit(A::Kind::copy, {}, targets);
            case Key::x: return emit(A::Kind::cut, {}, targets);
            case Key::v: return emit(A::Kind::paste_into, into);
            case Key::d: if (!targets.empty()) return emit(A::Kind::duplicate, {}, targets); return FilePaneOp{[](FilePaneState&) {}};
            case Key::z: return emit(A::Kind::undo, {});
            case Key::backspace: case Key::del: if (!targets.empty()) return emit(A::Kind::trash, {}, targets); return FilePaneOp{[](FilePaneState&) {}};
            case Key::up: return emit(A::Kind::list, d::parent(p.path));
            case Key::down: return open_sel();
            case Key::enter: return emit(A::Kind::open_external, sel_path);
            case Key::bracket_left: return emit(A::Kind::back, {});
            case Key::bracket_right: return emit(A::Kind::forward, {});
            case Key::n:
                if (md.shift) return d::begin_naming(NK::create, into, {}, {}, true, cur);
                return std::nullopt;
            default: return std::nullopt;   // the app's own shortcut
        }
    }
    if (primary && md.alt && k == Key::c) return emit(A::Kind::copy_path, sel_path);   // VS Code's
    if (md.alt && !primary) {
        if (k == Key::left) return emit(A::Kind::back, {});
        if (k == Key::right) return emit(A::Kind::forward, {});
        if (k == Key::up) return emit(A::Kind::list, d::parent(p.path));
    }

    switch (k) {
        case Key::escape:
            if (!st.marked.empty()) return FilePaneOp{[](FilePaneState& s) { s.marked.clear(); s.anchor = -1; }};
            if (!st.filter.empty()) return FilePaneOp{[](FilePaneState& s) { s.filter.clear(); s.sel = 0; }};
            return FilePaneOp{[](FilePaneState& s) { s.focused = false; }};
        case Key::down: case Key::j: return step(1);
        case Key::up: case Key::k: return step(-1);
        case Key::page_down: return step(10);
        case Key::page_up: return step(-10);
        case Key::home: return go_to(0, md.shift);
        case Key::end: return go_to(n - 1, md.shift);
        case Key::space:   // mark, then on to the next (yazi, nnn)
            if (!e) return FilePaneOp{[](FilePaneState&) {}};
            return FilePaneOp{[sel_path, next = std::min(cur + 1, std::max(n - 1, 0)), rh](FilePaneState& s) {
                if (!s.marked.erase(sel_path)) s.marked.insert(sel_path);
                s.anchor = s.sel;
                s.sel = next;
                d::reveal_row(s, next, rh);
            }};
        case Key::enter:
            if (md.alt && !targets.empty()) return emit(A::Kind::drop_shell, {}, targets);
            return open_sel();
        case Key::right: case Key::l:
            if (e && e->dir && p.tree && p.children && st.filter.empty()) {   // the tree: open it in place, then step in
                if (!r->open) return FilePaneOp{[sel_path](FilePaneState& s) {
                    s.expanded.insert(sel_path);
                    s.out.push_back({A::Kind::expand, sel_path});
                }};
                if (cur + 1 < n && rows[static_cast<std::size_t>(cur + 1)].depth > r->depth) return go_to(cur + 1, false);
                return FilePaneOp{[](FilePaneState&) {}};
            }
            if (e && (e->dir || e->link)) return emit(A::Kind::list, sel_path);
            return FilePaneOp{[](FilePaneState&) {}};
        case Key::left: case Key::h:
            if (p.tree && r && r->open) return FilePaneOp{[sel_path](FilePaneState& s) { s.expanded.erase(sel_path); }};
            if (p.tree && r && r->depth > 0) {   // to the folder it is in
                for (int i = cur - 1; i >= 0; --i)
                    if (rows[static_cast<std::size_t>(i)].depth < r->depth) return go_to(i, false);
            }
            return emit(A::Kind::list, d::parent(p.path));
        case Key::backspace: return emit(A::Kind::list, d::parent(p.path));
        case Key::bracket_left: return emit(A::Kind::back, {});
        case Key::bracket_right: return emit(A::Kind::forward, {});
        case Key::tab: return emit(A::Kind::cd, e && e->dir ? sel_path : p.path);
        case Key::slash: return FilePaneOp{[](FilePaneState& s) { s.filtering = true; s.sel = 0; s.scroll.offset.y = 0.0f; }};
        case Key::s:
            if (md.shift) return FilePaneOp{[](FilePaneState& s) { s.reverse = !s.reverse; }};
            return FilePaneOp{[](FilePaneState& s) { s.sort = static_cast<FileSort>((static_cast<int>(s.sort) + 1) % 4); s.reverse = false; s.sel = 0; }};
        case Key::period: return FilePaneOp{[](FilePaneState& s) { s.show_hidden = !s.show_hidden; s.sel = 0; }};
        case Key::f5: return emit(A::Kind::list, p.path);
        case Key::r: case Key::f2:
            if (!e || targets.size() > 1) return FilePaneOp{[](FilePaneState&) {}};
            return skipping(d::begin_naming(NK::rename, std::string{r->dir}, sel_path, e->name, e->dir, cur), k == Key::r ? "r" : "");
        case Key::a: return skipping(d::begin_naming(NK::create, into, {}, {}, md.shift, cur), md.shift ? "A" : "a");
        case Key::d: case Key::del:
            if (targets.empty()) return FilePaneOp{[](FilePaneState&) {}};
            return emit(A::Kind::trash, {}, targets);
        case Key::y:
            if (md.shift) return emit(A::Kind::copy_path, sel_path);
            return emit(A::Kind::copy, {}, targets);
        case Key::x: return emit(A::Kind::cut, {}, targets);
        case Key::p: return emit(A::Kind::paste_into, into);
        case Key::f: return emit(A::Kind::follow, {});
        case Key::v: return emit(A::Kind::layout, p.tree ? "list" : "tree");
        case Key::g: if (e && !p.where.empty()) return emit(A::Kind::download, sel_path, targets); return FilePaneOp{[](FilePaneState&) {}};
        case Key::u: if (!p.where.empty()) return emit(A::Kind::upload, p.path); return FilePaneOp{[](FilePaneState&) {}};
        case Key::o:
            if (md.shift) return emit(A::Kind::open_external, sel_path);
            return emit(A::Kind::reveal, sel_path);
        case Key::t: return emit(A::Kind::new_tab, e && e->dir ? sel_path : into);   // remote: a shell on the host, there
        case Key::m: return menu_at_selection();
        case Key::f10: if (md.shift) return menu_at_selection(); return std::nullopt;
        default: break;
    }
    return std::nullopt;
}

/// Typed text, while the pane has the keyboard: the filter's, when filtering.
[[nodiscard]] inline std::optional<FilePaneOp> file_pane_text(const FilePaneState& st, std::string_view text) {
    if (st.naming) {   // typing a name in place
        std::string add{text};
        return FilePaneOp{[add](FilePaneState& s) {
            if (!s.naming) return;
            if (!s.naming->skip.empty()) {   // the key that began it, arriving as text too
                const bool same = add == s.naming->skip;
                s.naming->skip.clear();
                if (same) return;
            }
            s.naming->text.insert(add);
            s.naming->error.clear();
        }};
    }
    if (!st.filtering) return std::nullopt;
    std::string add;
    for (char ch : text)
        if (static_cast<unsigned char>(ch) >= 0x20 && ch != 0x7f) add.push_back(ch);
    if (add.empty() || (st.filter.empty() && add == "/")) return FilePaneOp{[](FilePaneState&) {}};   // the / that began it
    return FilePaneOp{[add](FilePaneState& s) { s.filter += add; s.sel = 0; s.scroll.offset.y = 0.0f; }};
}

/// Resizing by the grip (the sidebar's: side_panel.hpp).
using FilePaneResize = SidePanelResize;

/// `on_resize(FilePaneResize)` (optional): the inner edge is a grip.
template <ControlContext C, class On, class OnResize = std::nullptr_t>
    requires std::invocable<const On&, FilePaneOp>
[[nodiscard]] inline Node file_pane(const C& c, std::string_view id, const FilePaneState& st, const FilePaneProps& p, On on,
                                    OnResize on_resize = nullptr) {
    namespace d = file_pane_detail;
    using A = FilePaneAction;
    const Theme& t = c.theme;
    // Every size is a tier of the theme's type scale (style/type.hpp):
    //
    //   interface face   ui    body    the title, the filter field
    //                    ui2   small   crumbs, chips, counts, notes
    //                    ui3   fine    the key hints: wanted small, and the
    //                                  scale's floor keeps them legible
    //   content face     nf    body    names, the preview's file name
    //   (p.text_size)    nf2   small   ages, sizes, git marks, the preview
    //
    // A size that is none of these is a bug: it reads as a size nobody chose.
    const float ui = t.type(Tier::body), ui2 = t.type(Tier::small), ui3 = t.type(Tier::fine);
    const float nf = t.type_at(d::name_px(p), Tier::body), nf2 = t.type_at(d::name_px(p), Tier::small);
    const float rh = d::row_h(nf, p.compact), ri = std::round(nf * (p.compact ? 1.1f : 1.38f));
    const float bar_h = p.compact ? 24.0f : 32.0f;   // the toolbar / filter field
    const float cgap = p.compact ? 4.0f : 7.0f;       // between a row's icon, name and marks
    const std::string base{id};
    const auto paper = t.background, ink = t.text_primary;
    const auto muted = mix(ink, paper, 0.45f), faint = mix(ink, paper, 0.62f), line = mix(paper, ink, 0.09f);
    const bool remote = !p.where.empty();
    const auto vis = file_pane_view(p.entries, st, p.dirs_first);
    const auto all_rows = file_pane_rows(p, st);
    const auto op = [on](auto f) { return on(FilePaneOp{std::move(f)}); };
    const auto emit = [](A::Kind kind, std::string path, std::vector<std::string> paths = {}) {
        return [kind, path, paths](FilePaneState& s) { s.out.push_back({kind, path, paths}); };
    };
    const auto mono = [&](std::string s, float size, Color<Srgb> col) { return text_owned(std::move(s)) | font(size) | monospace | fg(col); };
    const auto cell = [&](std::string s, float size, Color<Srgb> col) { return text_owned(std::move(s)) | font(size) | family(p.family) | fg(col); };
    const auto icon_btn = [&](std::string_view bid, Icon ic, std::string tip, auto click, bool lit = false, bool enabled = true) {
        const auto nid = node_id(base + "." + std::string{bid});
        const bool hov = enabled && c.hovered(nid);
        return (h(node(icon_node(ic, 13.0f, !enabled ? faint.fade(0.5f) : lit ? t.accent : hov ? ink : muted)))
                | size(24.0f, 24.0f) | center | radius(t.rounded(5.0f)) | bg(hov ? mix(paper, ink, 0.09f) : paper.fade(0.0f))
                | when(enabled, pointer_cursor) | tooltip(std::move(tip)) | id_of_raw(nid)
                | on_click([op, click, enabled]() -> decltype(op(click)) { if (!enabled) return op([](FilePaneState&) {}); return op(click); })).build();
    };
    const auto git_col = [&](char g) -> Color<Srgb> {
        switch (g) {
            case 'M': return t.warning;
            case 'A': return t.success;
            case 'D': case 'U': return t.danger;
            case 'R': return t.info;
            case '?': return mix(t.success, muted, 0.3f);
            default: return muted;
        }
    };
    const auto kind_col = [&](d::Kind k) -> Color<Srgb> {
        if (k == d::Kind::dir) return t.accent;
        if (!p.type_colors) return muted;
        switch (k) {
            case d::Kind::code: return mix(t.info, muted, 0.2f);
            case d::Kind::config: return mix(t.warning, muted, 0.35f);
            case d::Kind::doc: return mix(t.success, muted, 0.35f);
            case d::Kind::image: return mix(mix(t.danger, t.info, 0.5f), muted, 0.2f);
            case d::Kind::archive: return mix(t.danger, muted, 0.35f);
            case d::Kind::exec: return mix(t.success, muted, 0.1f);
            default: return muted;
        }
    };

    // ── head: one title band, level with the tab strip ─────────────────────
    //
    //   ‹ ›  ~ / src / hand                [⇄ prod-db]   +  ⟳  ▯
    //
    // The band IS the path: back / forward, then the crumbs (the last one is
    // the folder, in full ink -- what a separate title used to repeat), the
    // host it lists for an ssh tab, then new / refresh / hide. It wears the
    // strip's paper and hairline, so the window's top is one line of chrome
    // across the panel and the tabs; its empty space moves the window.
    const auto host_tone = p.where_danger ? t.readable(t.danger) : t.info;
    const float band = p.title_h > 0.0f ? p.title_h : 30.0f;
    const Color<Srgb> band_bg = p.title_bg.a > 0.0f ? p.title_bg : t.surface;
    const Color<Srgb> band_line = p.title_line.a > 0.0f ? p.title_line : t.border;
    const float wc_w = p.window_controls ? 3.0f * std::round(band * 1.55f) : 0.0f;
    const float bb = std::min(22.0f, band - 4.0f);   // a band button
    const auto band_btn = [&](std::string_view bid, Icon ic, std::string tip, auto click, bool enabled = true, float isz = 13.0f) {
        const auto nid = node_id(base + "." + std::string{bid});
        const bool hov = enabled && c.hovered(nid);
        return (h(node(icon_node(ic, isz, !enabled ? faint.fade(0.45f) : hov ? ink : muted)))
                | size(bb, bb) | center | radius(t.rounded(5.0f)) | bg(hov ? mix(band_bg, ink, 0.09f) : band_bg.fade(0.0f))
                | when(enabled, pointer_cursor) | tooltip(std::move(tip)) | id_of_raw(nid)
                | on_click([op, click, enabled] { return op([click, enabled](FilePaneState& s) { if (enabled) click(s); }); })).build();
    };
    // the room the crumbs get: the band less its buttons; long paths keep their
    // root, an ellipsis, and as many of their last folders as fit (measured)
    const float views_w = p.views.size() > 1 ? static_cast<float>(p.views.size()) * (bb + 2.0f) + 8.0f : 0.0f;
    const bool band_tools = p.width - wc_w - views_w - 2.0f * (bb + 2.0f) - 3.0f * (bb + 4.0f) >= 120.0f;
    // (the crumbs' room, below, counts back / forward only when they show)
    const float host_w = remote ? detail::text_advance(c, p.where, ui2, FontFamily::mono) + 26.0f : 0.0f;
    const float nav_w = p.width - wc_w - views_w - (bb + 4.0f) >= 2.0f * (bb + 2.0f) + 90.0f ? 2.0f * (bb + 2.0f) : 0.0f;
    const float crumb_room = p.width - wc_w - views_w - nav_w - (band_tools ? 3.0f : 1.0f) * (bb + 4.0f) - host_w - 22.0f;
    std::vector<Node> crumb_nodes;
    {
        const auto cr = d::crumbs(p.path, remote ? std::string_view{} : std::string_view{p.home}, p.sep);
        const float slash_w = detail::text_advance(c, "/", ui2, FontFamily::mono) + 2.0f;
        std::vector<float> wv(cr.size());
        for (std::size_t i = 0; i < cr.size(); ++i)
            wv[i] = detail::text_advance(c, cr[i].first, i + 1 == cr.size() ? ui : ui2, i + 1 == cr.size() ? FontFamily::ui : FontFamily::mono) + 6.0f + slash_w;
        constexpr std::size_t gap_mark = static_cast<std::size_t>(-1);
        std::vector<std::size_t> keep;
        float used = 0.0f;
        for (std::size_t i = 0; i < cr.size(); ++i) used += wv[i];
        if (used <= crumb_room || cr.size() <= 2) {
            for (std::size_t i = 0; i < cr.size(); ++i) keep.push_back(i);
        } else {   // the root, …, and the tail that fits (the folder itself always)
            const float ell = detail::text_advance(c, "\u2026", ui2) + 6.0f + slash_w;
            float room = crumb_room - wv[0] - ell;
            std::vector<std::size_t> tail;
            for (std::size_t i = cr.size(); i-- > 1;) {
                if (!tail.empty() && room < wv[i]) break;
                room -= wv[i];
                tail.push_back(i);
            }
            keep.push_back(0);
            if (tail.back() > 1) keep.push_back(gap_mark);
            for (auto it = tail.rbegin(); it != tail.rend(); ++it) keep.push_back(*it);
        }
        bool after_root = false;
        for (std::size_t n = 0; n < keep.size(); ++n) {
            if (n > 0 && !after_root) crumb_nodes.push_back(mono("/", ui2, faint.fade(0.6f)).build());
            const std::size_t k = keep[n];
            if (k == gap_mark) {   // what the ellipsis hides is a click away
                const auto gid = node_id(base + ".crumb_gap");
                const bool hov = c.hovered(gid);
                const std::string up = keep[n + 1] > 0 ? cr[keep[n + 1] - 1].second : p.path;
                crumb_nodes.push_back((h(mono("\u2026", ui2, hov ? t.accent : faint)) | pad(1.0f, 3.0f) | radius(t.rounded(3.0f))
                                       | bg(hov ? t.accent.fade(0.1f) : band_bg.fade(0.0f)) | pointer_cursor | tooltip(up) | id_of_raw(gid)
                                       | on_click([op, f = emit(A::Kind::list, up)] { return op(f); })).build());
                after_root = false;
                continue;
            }
            const bool last = k + 1 == cr.size();
            const auto cid = part_id(base + ".crumb", k);
            const bool hov = c.hovered(cid);
            Node label = last ? (text_owned(cr[k].first) | font(ui) | semibold | fg(ink) | ellipsis | min_size(0, 0)).build()
                              : mono(cr[k].first, ui2, hov ? t.accent : muted).build();
            crumb_nodes.push_back((h(std::move(label)) | pad(1.0f, 3.0f) | radius(t.rounded(4.0f)) | min_size(0, 0)
                                   | when(last, shrink()) | bg(hov && !last ? t.accent.fade(0.1f) : band_bg.fade(0.0f))
                                   | when(!last, pointer_cursor) | tooltip(cr[k].second) | id_of_raw(cid)
                                   | on_click([op, f = emit(A::Kind::list, cr[k].second)] { return op(f); })).build());
            after_root = cr[k].first == "/";
        }
    }
    std::vector<Node> band_items;
    if (!p.views.empty())
        band_items.push_back(side_tabs(c, base, p.views, p.view, band_bg, bb, [op](int i) {
            return op([i](FilePaneState& s) { s.out.push_back({FilePaneAction::Kind::view, std::to_string(i)}); });
        }));
    // back / forward go first when it is too narrow (\u2325\u2190 \u2325\u2192 still work): the
    // window's buttons and the folder's name are what must never spill
    const bool nav = p.width - wc_w - views_w - (bb + 4.0f) >= 2.0f * (bb + 2.0f) + 90.0f;
    if (nav) {
        band_items.push_back(band_btn("back", Icon::chevron_left, "Back (\u2325\u2190 or [)", emit(A::Kind::back, {}), p.can_back, 12.0f));
        band_items.push_back(band_btn("forward", Icon::chevron_right, "Forward (\u2325\u2192 or ])", emit(A::Kind::forward, {}), p.can_forward, 12.0f));
    }
    band_items.push_back((h_list(std::move(crumb_nodes), 0.0f) | align(Align::center) | width(0) | grow() | shrink() | min_size(0, 0) | clip | margin(0, 0, 0, 4)).build());
    // the machine it lists, in the colour its tab wears: red for production
    if (remote) band_items.push_back((h(node(icon_node(Icon::server, 10.0f, host_tone)), mono(p.where, ui2, host_tone) | ellipsis | min_size(0, 0))
                                      | gap(4.0f) | align(Align::center) | height(18.0f) | pad(0, 6.0f) | radius(t.rounded(4.0f))
                                      | bg(host_tone.fade(p.where_danger ? 0.16f : 0.1f)) | min_size(0, 0) | shrink()).build());
    if (band_tools) {
        band_items.push_back(band_btn("new", Icon::plus, "New file (a) \u00B7 folder (A)",
                                      d::begin_naming(FileNaming::Kind::create, p.path, {}, {}, false, 0)));
        band_items.push_back(band_btn("refresh", Icon::refresh, "Refresh (F5)", emit(A::Kind::list, p.path), true, 12.0f));
    }
    // hiding the panel: its own icon, never an × beside the window's
    band_items.push_back(band_btn("close", p.left ? Icon::panel_left : Icon::panel_right, "Hide files (ctrl+shift+e)", emit(A::Kind::close, {})));
    if (p.window_controls) band_items.push_back((h(window_controls(c, base, band, ui2, band_bg)) | margin(0, 0, 0, 4)).build());
    auto head = h_list(std::move(band_items), 2.0f) | align(Align::center) | height(band) | width(pct(100))
                | pad(0, p.window_controls ? 0.0f : 6.0f, 0, 6.0f) | bg(band_bg)
                | inner_shadow(0.0f, band_line, {0.0f, -1.0f}) | clip | id_of_raw(node_id(base + ".titlebar"));

    // ── toolbar: sort, filter, fold, cd, dotfiles, transfer ───────
    // (the filter field takes its place at exactly its height: the list never jumps)
    Node toolbar;
    if (st.filtering || !st.filter.empty()) {
        const std::string count = vis.empty() ? std::string{"no match"} : std::to_string(vis.size()) + " of " + std::to_string(p.entries.size());
        const auto xid = node_id(base + ".filter_clear");
        const bool xhov = c.hovered(xid);
        toolbar = (h((h(node(icon_node(Icon::search, 12.0f, t.accent)),
                        mono(st.filter.empty() ? std::string{"type to filter"} : st.filter, ui, st.filter.empty() ? faint : ink)
                            | ellipsis | min_size(0, 0),
                        mono(st.filtering ? "\u258F" : "", ui, t.accent),
                        spacer(),
                        mono(count, ui2, vis.empty() ? t.readable(t.warning) : muted),
                        h(node(icon_node(Icon::close, 10.0f, xhov ? ink : faint))) | size(18.0f, 18.0f) | center | radius(t.rounded(4.0f))
                            | bg(xhov ? mix(paper, ink, 0.1f) : paper.fade(0.0f)) | pointer_cursor | tooltip("Clear (esc)") | id_of_raw(xid)
                            | on_click([op] { return op([](FilePaneState& s) { s.filter.clear(); s.filtering = false; s.sel = 0; }); }))
                      | gap(6.0f) | align(Align::center) | height(24.0f) | width(pct(100)) | pad(0, 4.0f, 0, 8.0f) | radius(t.rounded(6.0f))
                      | bg(t.accent.fade(0.07f)) | border(1.0f, t.accent.fade(st.filtering ? 0.45f : 0.2f))))
                   | align(Align::center) | height(bar_h) | width(pct(100)) | pad(0, 8.0f) | inner_shadow(0.0f, line, {0.0f, -1.0f})).build();
    } else {
        std::vector<Node> tools;
        // What fits decides what shows: the five actions are icons (26 px
        // each), and the sort chip drops its word when the pane is too narrow
        // for it -- measured, so nothing ever spills out over the terminal.
        const std::string sort_word = file_sort_names[static_cast<int>(st.sort) & 3];
        // the way it runs: name A→Z, newest, biggest first; S (or a second click) turns it
        const char* arrow = st.reverse ? "\u2191" : "\u2193";
        const float sort_full = 6.0f * 2.0f + 11.0f + 4.0f + detail::text_advance(c, sort_word, ui2);
        const float icons = (st.expanded.empty() ? 4.0f : 5.0f) * 26.0f + 54.0f + 28.0f, room = p.width - 14.0f - 8.0f;   // pads, the switch, the follow chip, the spacer's gap
        const bool sort_words = icons + 26.0f + sort_full <= room;
        {   // tree | list: how the folder is shown (v), right here in the panel
            std::vector<Node> seg;
            for (int k = 0; k < 2; ++k) {
                const bool is_tree = k == 0, on = p.tree == is_tree;
                const auto lid = part_id(base + ".layout", static_cast<std::size_t>(k));
                const bool hov = c.hovered(lid);
                seg.push_back((h(node(icon_node(is_tree ? Icon::list_tree : Icon::menu, 12.0f, on ? t.accent : hov ? ink : muted)))
                               | size(24.0f, 20.0f) | center | radius(t.rounded(4.0f))
                               | bg(on ? mix(paper, t.accent, 0.16f) : hov ? mix(paper, ink, 0.08f) : paper.fade(0.0f))
                               | pointer_cursor
                               | tooltip(is_tree ? "Tree: folders open in place, cd reveals the shell's (v)"
                                                 : "List: one folder at a time, moving with the shell's cd (v)")
                               | id_of_raw(lid)
                               | on_click([op, f = emit(A::Kind::layout, is_tree ? "tree" : "list")] { return op(f); })).build());
            }
            tools.push_back((h_list(std::move(seg), 2.0f) | align(Align::center) | pad(2.0f) | radius(t.rounded(5.0f))
                             | bg(mix(paper, ink, 0.05f)) | border(1.0f, mix(paper, ink, 0.08f))).build());
        }
        {   // does it move with the shell's cd? the list goes there, the tree reveals it (click / f: follow again)
            const auto fid = node_id(base + ".follow");
            const bool hov = c.hovered(fid);
            const bool words = room - icons - 26.0f - sort_full >= 80.0f;
            const Color<Srgb> col = p.following ? t.accent : hov ? ink : muted;
            std::vector<Node> bits;
            // the list follows the shell (it goes where the shell goes); the tree tracks it
            // (its root stays: the shell's folder is kept in view inside it)
            bits.push_back(node(icon_node(Icon::link, 11.0f, col)).build());   // linked to the shell: one icon, the word says how
            if (words) bits.push_back((text_owned(p.tree ? (p.following ? "tracking" : "track") : (p.following ? "following" : "follow")) | font(ui2) | fg(col)).build());
            tools.push_back((h_list(std::move(bits), 4.0f) | align(Align::center) | height(20.0f) | pad(0, words ? 6.0f : 5.0f)
                             | radius(t.rounded(4.0f))
                             | bg(p.following ? t.accent.fade(0.12f) : hov ? mix(paper, ink, 0.08f) : paper.fade(0.0f))
                             | when(!p.following, border(1.0f, mix(paper, ink, 0.12f)))
                             | pointer_cursor
                             | tooltip(p.following ? (p.tree ? "Tracking the shell: each cd opens the tree down to its folder and keeps it in view (move around to stop)"
                                                             : "Follows the shell: the list moves with its cd (browse away to stop)")
                                                   : (p.tree ? "Track the shell again: open the tree down to its folder and keep it in view (f)"
                                                             : "Follow the shell again: back to its folder, and move with its cd (f)"))
                             | id_of_raw(fid) | on_click([op, f = emit(A::Kind::follow, {})] { return op(f); })).build());
        }
        tools.push_back(spacer().build());
        {
            const auto sid = node_id(base + ".sort");
            const bool hov = c.hovered(sid);
            std::vector<Node> bits;
            bits.push_back(node(icon_node(Icon::filter, sort_words ? 11.0f : 13.0f, hov ? ink : muted)).build());
            if (sort_words) bits.push_back((text_owned(sort_word) | font(ui2) | fg(hov ? ink : muted)).build());
            bits.push_back(mono(arrow, ui2, st.reverse ? t.accent : hov ? ink : faint).build());
            tools.push_back((h_list(std::move(bits), 4.0f) | align(Align::center) | height(24.0f)
                             | pad(0, sort_words ? 6.0f : 5.5f)
                             | radius(t.rounded(5.0f))
                             | bg(hov ? mix(paper, ink, 0.09f) : paper.fade(0.0f)) | pointer_cursor
                             | tooltip("Sorted by " + sort_word + (st.reverse ? ", reversed" : "") +
                                       " \u2014 click: the other way \u00B7 right-click or s: the next order") | id_of_raw(sid)
                             | on_click([op](const Clicked& ck) {
                                   const bool next = ck.button == MouseButton::right;
                                   return op([next](FilePaneState& s) {
                                       if (next) { s.sort = static_cast<FileSort>((static_cast<int>(s.sort) + 1) % 4); s.reverse = false; }
                                       else s.reverse = !s.reverse;
                                   });
                               })).build());
        }
        tools.push_back(icon_btn("find", Icon::search, "Filter as you type (/)",
                                 [](FilePaneState& s) { s.filtering = true; s.focused = true; s.sel = 0; }));
        // the crumbs and back already go up; what the tree needs is a way to fold it all
        if (p.tree && !st.expanded.empty())
            tools.push_back(icon_btn("collapse", Icon::minus_square, "Close every open folder",
                                     [](FilePaneState& s) { s.expanded.clear(); s.sel = 0; s.scroll.offset.y = 0.0f; }));
        tools.push_back(icon_btn("cd", Icon::terminal, "cd here in the shell (tab)", emit(A::Kind::cd, p.path)));
        tools.push_back(icon_btn("hidden", Icon::eye, st.show_hidden ? "Hide dotfiles (.)" : "Show dotfiles (.)",
                                 [](FilePaneState& s) { s.show_hidden = !s.show_hidden; s.sel = 0; }, st.show_hidden));
        if (remote) tools.push_back(icon_btn("upload", Icon::git_push, "Upload here (u)", emit(A::Kind::upload, p.path)));
        else tools.push_back(icon_btn("reveal", Icon::external, "Show in the file manager (o)", emit(A::Kind::reveal, p.path)));
        toolbar = (h_list(std::move(tools), 2.0f) | align(Align::center) | height(bar_h) | width(pct(100)) | pad(0, 6.0f, 0, 8.0f) | clip
                   | inner_shadow(0.0f, line, {0.0f, -1.0f})).build();
    }

    // ── the list ───────────────────────────────────────────────────────────
    std::vector<Node> rows;
    // a state the list can be in, with what to do about it as buttons (never a dead end)
    struct NoteAction { std::string label, key; std::function<void(FilePaneState&)> run; };
    const auto note_row = [&](Icon ic, Color<Srgb> col, std::string title, std::string body, std::vector<NoteAction> acts = {}) {
        std::vector<Node> btns;
        for (std::size_t k = 0; k < acts.size(); ++k) {
            const auto bid = part_id(base + ".note", k);
            const bool hov = c.hovered(bid);
            btns.push_back((h(text_owned(acts[k].label) | font(ui2) | fg(hov ? ink : t.text_secondary),
                              mono(acts[k].key, ui3, faint))
                            | gap(6.0f) | align(Align::center) | height(24.0f) | pad(0, 9.0f) | radius(t.rounded(5.0f))
                            | bg(hov ? mix(paper, ink, 0.1f) : mix(paper, ink, 0.05f)) | border(1.0f, mix(paper, ink, 0.1f))
                            | pointer_cursor | id_of_raw(bid) | on_click([op, f = acts[k].run] { return op(f); })).build());
        }
        return (v(h(node(icon_node(ic, 14.0f, col)), text_owned(std::move(title)) | font(ui) | semibold | fg(col) | wrap_text | grow())
                      | gap(7.0f) | align(Align::center),
                  when(!body.empty(), text_owned(body) | font(ui2) | fg(t.text_secondary) | wrap_text | width(pct(100))),
                  when(!btns.empty(), h_list(std::move(btns), 6.0f) | wrap | margin(4, 0, 0, 0)))
                | gap(6.0f) | pad(14.0f, 12.0f) | width(pct(100))).build();
    };
    if (!p.waiting.empty())
        rows.push_back(note_row(Icon::key, t.accent, "Waiting for the login", p.waiting));
    else if (!p.error.empty())
        rows.push_back(note_row(Icon::circle_alert, t.danger, "Could not list this folder", p.error,
                                {{"Try again", "F5", emit(A::Kind::list, p.path)},
                                 {"Up a folder", "\u232B", emit(A::Kind::list, d::parent(p.path))}}));
    else if (p.loading && p.entries.empty()) {
        // the shape of a listing while it comes: rows of soft bars, not a spinner on its own
        for (int k = 0; k < 7; ++k) {
            const float w = 0.28f + 0.07f * static_cast<float>((k * 37) % 5);
            rows.push_back((h(box() | size(ri, ri) | radius(3.0f) | bg(mix(paper, ink, 0.08f)),
                              box() | width(pct(w * 100.0f)) | height(std::round(nf * 0.7f)) | radius(3.0f) | bg(mix(paper, ink, 0.07f)))
                            | gap(8.0f) | align(Align::center) | height(rh) | width(pct(100)) | pad(0, 14.0f)).build());
        }
    }
    else if (vis.empty() && !st.filter.empty()) {
        // nothing here: the same query across the whole project is one key away
        rows.push_back(note_row(Icon::search, muted, "No match here", "Nothing in this folder matches \u201C" + st.filter + "\u201D."));
        const auto sid = node_id(base + ".search");
        const bool hov = c.hovered(sid);
        rows.push_back((h(node(icon_node(Icon::search, 12.0f, t.accent)),
                          text_owned("Search below here for \u201C" + st.filter + "\u201D") | font(ui2) | fg(hov ? ink : t.accent) | ellipsis | grow() | min_size(0, 0),
                          mono("\u23CE", ui2, faint))
                        | gap(7.0f) | align(Align::center) | height(28.0f) | pad(0, 10.0f) | margin(0, 6.0f) | radius(t.rounded(6.0f))
                        | bg(t.accent.fade(hov ? 0.14f : 0.08f)) | pointer_cursor | id_of_raw(sid)
                        | on_click([op, f = emit(A::Kind::search, st.filter)] { return op(f); })).build());
    } else if (all_rows.empty()) {
        if (p.entries.empty())
            rows.push_back(note_row(Icon::folder, muted, "Empty folder", "",
                                    {{"New file", "a", d::begin_naming(FileNaming::Kind::create, p.path, {}, {}, false, 0)},
                                     {"New folder", "A", d::begin_naming(FileNaming::Kind::create, p.path, {}, {}, true, 0)}}));
        else
            rows.push_back(note_row(Icon::eye, muted, "Only dotfiles here", "",
                                    {{"Show them", ".", [](FilePaneState& s) { s.show_hidden = true; }}}));
    }
    std::uint64_t biggest = 0;
    for (const auto& s : vis)
        if (!p.entries[s.i].dir) biggest = std::max(biggest, p.entries[s.i].size);
    // Only the rows on screen are built (virtual_list.hpp: visible_rows, the
    // one virtualisation rule in mayag; lint one_list). Every row is exactly
    // `rh`, so the rest are two spacers: same scroll extent, same positions,
    // same part ids. Building every row made a frame O(folder): 21 ms a
    // scroll step in a 3000-file folder. A screen of overscan each side, so a
    // fling never shows an unbuilt row; before the first layout the viewport
    // is unknown, so assume a tall one rather than build three rows.
    ScrollState window = st.scroll;
    if (window.viewport.y <= 0.0f) window.viewport.y = 2000.0f;
    const VisibleRange vr = visible_rows(window, static_cast<int>(all_rows.size()), rh, 0.0f,
                                         static_cast<int>(window.viewport.y / rh) + 1);
    const auto first_row = static_cast<std::size_t>(vr.first);
    const auto last_row = static_cast<std::size_t>(vr.last);
    const auto skipped_rows = [](float hpx) { return (box() | height(hpx) | width(pct(100))).build(); };
    const std::set<std::string> clipped{p.clip.begin(), p.clip.end()};
    // every row's path, shared by the rows' shift-click handlers (one list, not one per row)
    auto row_paths = std::make_shared<std::vector<std::string>>();
    row_paths->reserve(all_rows.size());
    for (const auto& rr : all_rows) row_paths->push_back(rr.e ? file_row_path(rr, p.sep) : std::string{});
    const float indent = std::round(nf * (p.compact ? 0.85f : 1.25f));   // a tree level
    // tree mode shows itself from the first frame: every folder has its chevron,
    // and everything sits one level in, under the workspace's root row
    const bool tree_mode = p.tree && st.filter.empty() && p.children;
    const int base_level = tree_mode ? 1 : 0;
    const bool dragging = st.drag && st.drag->on;
    if (vr.pad_before > 0.0f) rows.push_back(skipped_rows(vr.pad_before));
    for (std::size_t q = first_row; q < last_row; ++q) {
        const FileRow& r = all_rows[q];
        const auto rid = part_id(base + ".row", q);
        const float lead = static_cast<float>(r.depth + base_level) * indent;
        // ── the row a name is typed into (a new entry, or a rename) ──
        const bool renaming = r.e && st.naming && st.naming->kind == FileNaming::Kind::rename &&
                              st.naming->from == file_row_path(r, p.sep);
        if (r.phantom || renaming) {
            const FileNaming& nm = *st.naming;
            const bool folder = nm.folder || (!nm.text.text.empty() && nm.text.text.back() == '/');
            const Icon ic = folder ? Icon::folder : Icon::file;
            const auto fid = part_id(base + ".name", 0);
            Node field = (text_field(t, nm.text, true, fid,
                                     nm.kind == FileNaming::Kind::create ? (folder ? "folder name" : "file name \u2014 a/b.txt makes a/") : "",
                                     nf, [&](std::string_view s) { return detail::text_advance(c, s, nf, p.family); })
                          | family(p.family) | grow() | min_size(0, 0) | height(rh - 4.0f) | pad(0, 6.0f)
                          | border(1.0f, nm.error.empty() ? t.accent : t.danger)).build();
            rows.push_back((h(box() | width(lead) | height(1.0f),
                              node(icon_node(ic, ri, folder ? t.accent : muted)), std::move(field))
                            | gap(7.0f) | align(Align::center) | height(rh) | width(pct(100)) | pad(0, 8.0f) | id_of_raw(rid)).build());
            if (!nm.error.empty())
                c.overlay(Overlay{
                    .content = (h(node(icon_node(Icon::circle_alert, 11.0f, t.danger)), text_owned(nm.error) | font(ui2) | fg(ink))
                                | gap(5.0f) | align(Align::center) | pad(4.0f, 8.0f) | radius(t.rounded(5.0f))
                                | bg(mix(paper, t.danger, 0.18f)) | border(1.0f, t.danger.fade(0.6f)) | elevation(t.lift(8))).build(),
                    .id = part_id(base + ".name_err", 0), .anchor_id = rid, .placement = Placement::below_start,
                    .dismiss = Dismiss::never, .offset = 1.0f, .layer = 31, .passthrough = true});
            continue;
        }
        const auto& e = *r.e;
        const auto kind = d::kind_of(e);
        const std::string full = file_row_path(r, p.sep);
        const bool sel = static_cast<int>(q) == st.sel, hov = c.hovered(rid);
        const bool marked = st.marked.count(full) > 0;
        const bool cut_out = p.clip_cut && clipped.count(full) > 0;
        // a drop target: a folder under the dragged rows, not one of them
        const bool drop_here = dragging && st.drag->over == static_cast<int>(q) && e.dir &&
                               std::find(st.drag->paths.begin(), st.drag->paths.end(), full) == st.drag->paths.end();
        const auto lit = sel && st.focused;
        // open in an editor tab: a dot after the name (filled while unsaved);
        // the file in front also gets the row's edge, so you see where you are
        const bool in_editor = !e.dir && std::find(p.open_files.begin(), p.open_files.end(), full) != p.open_files.end();
        const bool unsaved = in_editor && std::find(p.dirty_files.begin(), p.dirty_files.end(), full) != p.dirty_files.end();
        const bool front = !e.dir && !p.active_file.empty() && full == p.active_file;
        const bool shell_here = e.dir && !p.shell_dir.empty() && full == p.shell_dir;   // the terminal is in this folder
        Color<Srgb> name_col = e.dir ? ink : t.text_secondary;
        if (p.git && e.git) name_col = mix(name_col, git_col(e.git), e.git == '?' ? 0.4f : 0.55f);
        const Icon ic = e.dir ? (r.open ? Icon::folder_open : Icon::folder) : e.link ? Icon::link : kind == d::Kind::code ? Icon::file_code : Icon::file;

        // the cells right of the name: measured, so the name gets exactly the rest
        const std::string age_full = p.age && e.mtime > 0 ? d::age(p.now, e.mtime) : std::string{};
        const std::string size_full = e.dir ? std::string{} : d::human(e.size);
        const std::string git_s = p.git && e.git && !e.dir ? std::string(1, e.git == '?' ? 'U' : e.git == 'U' ? '!' : e.git) : std::string{};
        const float git_w = p.git && e.git ? (e.dir ? 5.0f : detail::text_advance(c, git_s, nf2, p.family)) + 7.0f : 0.0f;
        const float dot_w = (in_editor ? 6.0f + 7.0f : 0.0f) + (shell_here ? 14.0f + 7.0f : 0.0f) + (!tree_mode && e.dir ? 10.0f + 7.0f : 0.0f);
        const float age_w = age_full.empty() ? 0.0f : detail::text_advance(c, age_full, nf2, p.family) + 7.0f;
        const float size_w = size_full.empty() ? 0.0f : detail::text_advance(c, size_full, nf2, p.family) + 7.0f;
        // the tree's chevron: a lane every row keeps, so names line up and folders read as openable
        const bool tree = tree_mode;
        const float chev_w = tree ? (p.compact ? 10.0f : 12.0f) : 0.0f;
        // the row's inner width: the pane, less the list's and the row's padding and the scrollbar's lane
        const float inner = p.width - 12.0f - 16.0f - 10.0f - ri - 7.0f - lead - chev_w - dot_w;
        const float name_w = detail::text_advance(c, e.name, nf, p.family);
        // The name is what the row is for: when it doesn't fit, the age goes
        // first, then the size (the hover peek still shows both), and only
        // then is the name shortened.
        const bool keep_age = name_w <= inner - git_w - age_w - size_w;
        const bool keep_size = keep_age || name_w <= inner - git_w - size_w;
        const std::string age_s = keep_age ? age_full : std::string{};
        const std::string size_s = keep_size ? size_full : std::string{};
        const float meta = git_w + (keep_age ? age_w : 0.0f) + (keep_size ? size_w : 0.0f);
        const float meta_full = git_w + age_w + size_w;
        const float name_room = std::max(inner - meta, 24.0f);
        const bool cut = name_w > name_room + 0.5f;
        const bool hidden_meta = (!keep_age && age_w > 0.0f) || (!keep_size && size_w > 0.0f);
        const auto row_cells = [&](std::string shown, bool fuzzy, bool whole = false) {
            const std::string& ag = whole ? age_full : age_s;
            const std::string& sz = whole ? size_full : size_s;
            std::vector<Node> cells;
            if (lead > 0.0f) {   // indent guides: one hairline per level
                std::vector<Node> guides;
                for (int k = 0; k < r.depth + base_level; ++k)
                    guides.push_back((box() | width(indent) | height(rh) | inner_shadow(0.0f, line, {1.0f, 0.0f})).build());
                cells.push_back((h_list(std::move(guides), 0.0f) | height(rh)).build());
            }
            if (chev_w > 0.0f) {
                if (e.dir) {   // the chevron opens it in place (the row's click still selects)
                    const auto cid = part_id(base + ".chev", q);
                    const bool ch_hov = c.hovered(cid);
                    cells.push_back((h(node(icon_node(r.open ? Icon::chevron_down : Icon::chevron_right, p.compact ? 8.0f : 10.0f,
                                                      r.waiting ? t.accent : ch_hov ? ink : faint)))
                                     | size(chev_w, rh) | center | pointer_cursor | id_of_raw(cid)
                                     | on_click([op, full, open = r.open] {
                                           return op([full, open](FilePaneState& s) {
                                               if (open) s.expanded.erase(full);
                                               else { s.expanded.insert(full); s.out.push_back({FilePaneAction::Kind::expand, full}); }
                                           });
                                       })).build());
                } else {
                    cells.push_back((box() | size(chev_w, rh)).build());
                }
            }
            cells.push_back(node(icon_node(ic, ri, e.link && !e.dir ? t.info : kind_col(kind))).build());
            cells.push_back((h(fuzzy ? (fuzzy_text(e.name, r.hits, nf, name_col, t.accent) | family(p.family) | min_size(0, 0)).build()
                                     : (cell(std::move(shown), nf, name_col) | ellipsis | min_size(0, 0)).build())
                             | grow() | min_size(0, 0) | clip).build());
            if (in_editor)   // open in an editor tab: hollow, or filled while unsaved
                cells.push_back((box() | size(6.0f, 6.0f) | radius(3.0f) | bg(unsaved ? t.accent : paper.fade(0.0f))
                                 | border(1.2f, front || unsaved ? t.accent : mix(t.accent, faint, 0.35f))
                                 | tooltip(unsaved ? "open, unsaved" : "open in a tab")).build());
            if (shell_here)   // the terminal's folder: you are here
                cells.push_back((h(node(icon_node(Icon::terminal, 12.0f, t.accent))) | size(14.0f, rh) | center
                                 | tooltip("The terminal is here")).build());
            if (!tree_mode && e.dir)   // the list: a folder is a place to go into
                cells.push_back((h(node(icon_node(Icon::chevron_right, 10.0f, faint))) | size(10.0f, rh) | center).build());
            if (p.git && e.git) {
                const auto gc = git_col(e.git);
                if (e.dir) cells.push_back((box() | size(5.0f, 5.0f) | radius(2.5f) | bg(gc)).build());
                else cells.push_back(cell(git_s, nf2, gc).build());
            }
            if (!ag.empty()) {
                const bool recent = p.now - e.mtime < 3600;
                cells.push_back(cell(ag, nf2, recent ? mix(t.accent, faint, 0.25f) : faint).build());
            }
            if (!sz.empty()) cells.push_back(cell(sz, nf2, faint).build());
            return cells;
        };
        // a name that doesn't fit is shortened in the middle -- "compile_comm…ands.json":
        // what it is and its extension both stay readable (a filter's highlighted
        // letters keep the plain end-ellipsis, so they stay where they match)
        std::vector<Node> cells = row_cells(cut && r.hits.empty() ? detail::fit_middle(c, e.name, name_room, nf, p.family) : e.name,
                                            !r.hits.empty());
        const bool bar = p.size_bars && !p.compact && !e.dir && biggest > 0 && e.size > 0 && r.depth == 0;
        auto row_line = h_list(std::move(cells), cgap) | align(Align::center) | width(pct(100)) | height(bar ? rh - 3.0f : rh);
        Node content;
        if (bar) {
            const float f = std::sqrt(static_cast<float>(static_cast<double>(e.size) / static_cast<double>(biggest)));
            content = (v(std::move(row_line),
                         h(box() | width(ri + 7.0f + chev_w) | height(2.0f),
                           box() | width(pct(std::max(f, 0.02f) * 80.0f)) | height(2.0f) | radius(1.0f) | bg(kind_col(kind).fade(sel || hov ? 0.45f : 0.24f)))
                             | height(3.0f) | width(pct(100)))
                       | width(pct(100))).build();
        } else {
            content = std::move(row_line).build();
        }
        // marked rows wear the accent (a selection of several); the cursor row's
        // edge says where the keys act; a folder about to take a drop glows
        const auto row_bg = drop_here ? t.accent.fade(0.28f)
                          : marked ? t.accent.fade(lit ? 0.26f : 0.17f)
                          : lit ? mix(paper, ink, 0.1f) : sel ? mix(paper, ink, 0.06f) : hov ? mix(paper, ink, 0.04f)
                          : e.fresh > 0.0f ? t.accent.fade(0.22f * e.fresh) : paper.fade(0.0f);
        // Hovering a shortened row lifts it out whole, in place: the same row,
        // its full name, grown past the pane's edge over the terminal (VS Code's
        // tree does this). It never takes the pointer -- clicks, the drag, the
        // wheel all still land on the row under it.
        if (hov && !dragging && (cut || hidden_meta) && r.hits.empty()) {
            const float need = 16.0f + ri + 7.0f + name_w + 7.0f + meta_full + 2.0f + lead + chev_w;
            c.overlay(Overlay{
                .content = (h_list(row_cells(e.name, false, true), 7.0f) | align(Align::center) | height(rh) | width(std::max(need, p.width - 22.0f))
                            | pad(0, 8.0f) | radius(t.rounded(5.0f))
                            | bg(mix(paper, ink, lit ? 0.1f : sel ? 0.07f : 0.05f))
                            | border(t.stroke(1), mix(paper, ink, 0.14f)) | elevation(t.lift(8))
                            | when(lit, inner_shadow(0.0f, t.accent, {2.0f, 0.0f}))).build(),
                .id = part_id(base + ".peek", q),
                .anchor_id = rid,
                .placement = Placement::over_start,
                .dismiss = Dismiss::never,
                .offset = 0.0f,
                .layer = 30,
                .passthrough = true});
        }
        // the paths a press would carry: the marks when it is one of them, else itself
        std::vector<std::string> carry;
        if (marked) carry = file_pane_targets(all_rows, st, p.sep);
        else carry = {full};
        rows.push_back((v(std::move(content)) | height(rh) | width(pct(100)) | pad(0, p.compact ? 6.0f : 8.0f)
                        | radius(p.compact ? 0.0f : t.rounded(5.0f))
                        | bg(row_bg) | when(cut_out, opacity(0.45f))
                        | when(drop_here, border(1.0f, t.accent.fade(0.7f)))
                        | when(p.compact && lit, border(1.0f, t.accent.fade(0.65f)))                       // compact: a flat ring
                        | when(!p.compact && lit, inner_shadow(0.0f, t.accent, {2.0f, 0.0f}))
                        | when(!lit && front, inner_shadow(0.0f, t.accent.fade(0.55f), {p.compact ? 1.0f : 2.0f, 0.0f}))
                        | when(!lit && e.fresh > 0.0f, inner_shadow(0.0f, t.accent.fade(e.fresh), {p.compact ? 1.0f : 2.0f, 0.0f}))
                        | pointer_cursor
                        | when(!dragging && (!p.compact || (e.link && !e.target.empty())), tooltip(e.link && !e.target.empty() ? e.name + " \u2192 " + e.target : e.when)) | id_of_raw(rid)
                        // a press may begin a drag: remember what it would carry
                        | on_press([op, q, carry, row_w = p.width - 12.0f](const Pressed& pr) {
                              return op([q, carry, row_w, alt = pr.mods.alt, left = pr.button == MouseButton::left, y = pr.local.y](FilePaneState& s) {
                                  if (!left) return;
                                  FileDrag dr; dr.from = static_cast<int>(q); dr.copy = alt; dr.paths = carry; dr.grab_y = y; dr.row_w = row_w;
                                  s.drag = std::move(dr);
                              });
                          })
                        // the drag itself, by travel from the press (exact however moves coalesce):
                        // the row under the pointer, or past the pane's inner edge, the terminal
                        | on_drag([op, rh, left = p.left, n = static_cast<int>(all_rows.size())](const Dragged& dg) {
                              return op([dg, rh, left, n](FilePaneState& s) {
                                  if (!s.drag) return;
                                  auto& dr = *s.drag;
                                  if (!dr.on && std::hypot(dg.travel.x(), dg.travel.y()) < 4.0f) return;
                                  dr.on = true;
                                  // the row spans the pane: off its inner edge is the terminal
                                  dr.shell = left ? dg.local.x > dr.row_w + 6.0f : dg.local.x < -6.0f;
                                  const int over = dr.from + static_cast<int>(std::floor((dr.grab_y + dg.travel.y()) / rh));
                                  dr.over = dr.shell || over < 0 || over >= n ? -1 : over;
                              });
                          })
                        | on_release([op](const Released&) { return op([](FilePaneState& s) { if (s.drag) s.drag->release = true; }); })
                        | on_click([op, q, full, dir = e.dir || e.link, folder = e.dir && p.tree && p.children != nullptr && st.filter.empty(),
                                    open = r.open, span = row_paths](const Clicked& ck) {
                              // click selects and takes the keyboard; double opens;
                              // ⌘click marks one more, ⇧click a run; alt-click or
                              // middle-click hands the path to the shell; right-click the menu
                              return op([q, full, dir, folder, open, span = ck.mods.shift ? span : std::shared_ptr<const std::vector<std::string>>{},
                                         twice = ck.count >= 2, alt = ck.mods.alt, toggle = ck.mods.primary(),
                                         shift = ck.mods.shift, mid = ck.button == MouseButton::middle,
                                         right = ck.button == MouseButton::right](FilePaneState& s) {
                                  s.drag.reset();
                                  s.focused = true;
                                  s.naming.reset();
                                  const int i = static_cast<int>(q);
                                  if (right) {   // the menu acts on the marks when it is one of them
                                      if (!s.marked.count(full)) { s.marked.clear(); s.sel = i; s.anchor = i; }
                                      s.menu = FileMenu{i, -1, true, s.menu_point.value_or(Vec2{}), s.menu_point.has_value()};
                                      return;
                                  }
                                  s.menu.reset();
                                  if (alt || mid) { s.out.push_back({FilePaneAction::Kind::paste, full}); return; }
                                  if (toggle) {
                                      if (!s.marked.erase(full)) s.marked.insert(full);
                                      s.sel = i; s.anchor = i;
                                      return;
                                  }
                                  if (shift && span) {
                                      const int a = s.anchor >= 0 ? s.anchor : s.sel;
                                      s.marked.clear();
                                      for (int k = std::min(a, i); k <= std::max(a, i) && k < static_cast<int>(span->size()); ++k)
                                          if (!(*span)[static_cast<std::size_t>(k)].empty()) s.marked.insert((*span)[static_cast<std::size_t>(k)]);
                                      s.sel = i;
                                      return;
                                  }
                                  s.marked.clear();
                                  s.sel = i; s.anchor = i;
                                  if (folder) {   // the tree: one click opens or closes it in place (a double's second click is the same gesture)
                                      if (twice) return;
                                      if (open) s.expanded.erase(full);
                                      else { s.expanded.insert(full); s.out.push_back({FilePaneAction::Kind::expand, full}); }
                                      return;
                                  }
                                  if (twice) {
                                      s.out.push_back({dir ? FilePaneAction::Kind::list : FilePaneAction::Kind::open, full});
                                      if (dir) { s.filter.clear(); s.filtering = false; }
                                  }
                              });
                          })).build());
    }
    if (vr.pad_after > 0.0f) rows.push_back(skipped_rows(vr.pad_after));
    // the empty space under the rows: a right-click there is the folder's menu
    rows.push_back((box() | height(std::max(rh * 2.0f, 40.0f)) | width(pct(100)) | id_of_raw(node_id(base + ".blank"))
                    | on_click([op](const Clicked& ck) {
                          return op([right = ck.button == MouseButton::right](FilePaneState& s) {
                              s.focused = true; s.naming.reset();
                              if (right) { s.marked.clear(); s.menu = FileMenu{-1, -1, true, s.menu_point.value_or(Vec2{}), s.menu_point.has_value()}; }
                              else { s.menu.reset(); s.marked.clear(); }
                          });
                      })).build());
    Node list = scroll_view(c, base + ".list", st.scroll, v(std::move(rows)) | width(pct(100)) | pad(p.compact ? 2.0f : 4.0f, p.compact ? 0.0f : 6.0f),
                            [op](ScrollOp so) { return op([so](FilePaneState& s) { so(s.scroll); }); });
    // the tree's root: the workspace itself, open, everything nested under it.
    // Fixed above the scroll (it is what the rows belong to); a click folds the tree.
    Node root_row;
    if (tree_mode && !p.path.empty()) {
        const auto rid = node_id(base + ".root");
        const bool hov = c.hovered(rid);
        const std::string name{d::leaf_of(p.path).empty() ? std::string_view{p.path} : d::leaf_of(p.path)};
        const bool shell_top = !p.shell_dir.empty() && p.shell_dir == p.path;
        std::vector<Node> cells;
        cells.push_back((h(node(icon_node(Icon::chevron_down, 10.0f, hov ? ink : muted))) | size(12.0f, rh) | center).build());
        cells.push_back(node(icon_node(Icon::folder_open, std::round(nf * 1.38f), t.accent)).build());
        cells.push_back((text_owned(name) | font(nf) | family(p.family) | semibold | fg(ink) | ellipsis | min_size(0, 0) | grow()).build());
        if (shell_top) cells.push_back((h(node(icon_node(Icon::terminal, 12.0f, t.accent))) | size(14.0f, rh) | center | tooltip("The terminal is here")).build());
        if (!st.expanded.empty())
            cells.push_back((text_owned(std::to_string(st.expanded.size()) + " open") | font(nf2) | fg(faint)).build());
        root_row = (h_list(std::move(cells), cgap) | align(Align::center) | height(rh) | width(pct(100)) | pad(0, 6.0f, 0, p.compact ? 8.0f : 12.0f)
                    | bg(hov ? mix(paper, ink, 0.05f) : paper) | inner_shadow(0.0f, line, {0.0f, -1.0f})
                    | pointer_cursor | tooltip(p.path + (st.expanded.empty() ? std::string{} : " \u2014 click to close every open folder"))
                    | id_of_raw(rid)
                    | on_click([op] { return op([](FilePaneState& s) { s.expanded.clear(); s.sel = 0; s.scroll.offset.y = 0.0f; }); })).build();
    }

    // ── the menu (right-click, m, shift+F10) ──
    if (st.menu) {
        const auto entries = file_pane_menu(p, st, all_rows, st.menu->row);
        std::vector<MenuItem> items;
        for (const auto& en : entries) items.push_back(en.item);
        const std::uint64_t anchor = st.menu->row >= 0 ? part_id(base + ".row", static_cast<std::size_t>(st.menu->row)) : node_id(base + ".list");
        context_menu(c, base + ".menu", items, st.menu->at_pointer && st.menu->has_at ? std::optional<Vec2>{st.menu->at} : std::nullopt,
                     anchor, st.menu->key, Placement::below_start);
    }
    // ── rows on their way somewhere: a card under the pointer says what and where ──
    if (dragging) {
        const auto& dr = *st.drag;
        const std::size_t k = dr.paths.size();
        const std::string what = k == 1 ? std::string{d::leaf_of(dr.paths[0])} : std::to_string(k) + " items";
        std::string where;
        if (dr.shell) where = "paste in the shell";
        else if (dr.over >= 0 && dr.over < static_cast<int>(all_rows.size()) && all_rows[static_cast<std::size_t>(dr.over)].e &&
                 all_rows[static_cast<std::size_t>(dr.over)].e->dir)
            where = std::string{dr.copy ? "copy into " : "move into "} + all_rows[static_cast<std::size_t>(dr.over)].e->name;
        c.overlay(Overlay{
            .content = (h(node(icon_node(k == 1 ? Icon::file : Icon::files, 12.0f, t.accent)),
                          cell(what, nf2, ink) | ellipsis | min_size(0, 0),
                          when(!where.empty(), text_owned(where.empty() ? std::string{} : "\u2192 " + where) | font(ui3) | fg(t.accent)))
                        | gap(6.0f) | align(Align::center) | pad(5.0f, 9.0f) | radius(t.rounded(6.0f))
                        | bg(mix(paper, ink, 0.1f)) | border(1.0f, t.accent.fade(0.5f)) | elevation(t.lift(12))).build(),
            .id = part_id(base + ".dragging", 0), .placement = Placement::cursor, .dismiss = Dismiss::never,
            .shift = Vec2{14.0f, 10.0f}, .layer = 40, .passthrough = true});
    }

    // ── preview: the selected file's first lines ──────────────────────────
    Node preview;
    if (p.preview) {
        const auto& pv = *p.preview;
        // the body is file content one step down; its line numbers the same
        // size, just fainter (a size of their own was a fourth size)
        const float lh = std::round(nf2 * 1.55f);
        const int n = std::min(static_cast<int>(pv.lines.size()), std::max(p.preview_lines, 0));
        std::vector<Node> ls;
        for (int i = 0; i < n; ++i) {
            const std::string& ln = pv.lines[static_cast<std::size_t>(i)];
            // a folder's entries: no line numbers (they are not lines), folders in the folder colour
            const bool sub = pv.listing && !ln.empty() && ln.back() == '/';
            Node lead = pv.listing ? node(icon_node(sub ? Icon::folder : Icon::file, std::round(nf2 * 0.95f), sub ? t.accent.fade(0.7f) : faint.fade(0.7f)))
                                   : (cell(std::to_string(i + 1), nf2, faint.fade(0.55f)) | width(std::round(nf2 * 2.4f))).build();
            ls.push_back((h(std::move(lead),
                            cell(ln.empty() ? std::string{" "} : sub ? ln.substr(0, ln.size() - 1) : ln, nf2, sub ? t.text_secondary : muted)
                                | ellipsis | grow() | min_size(0, 0))
                          | gap(pv.listing ? 7.0f : 4.0f) | align(Align::center) | height(lh) | width(pct(100)) | clip).build());
        }
        const float body_h = pv.lines.empty() ? 0.0f : lh * static_cast<float>(std::max(p.preview_lines, 1));
        preview = (v(h(node(icon_node(Icon::eye, 11.0f, t.accent.fade(0.8f))),
                       cell(pv.name, nf, t.text_secondary) | ellipsis | grow() | min_size(0, 0),
                       cell(pv.note, nf2, faint))
                         | gap(6.0f) | align(Align::center) | width(pct(100)) | height(22.0f),
                     v(std::move(ls)) | width(pct(100)) | height(body_h) | clip)
                   | width(pct(100)) | pad(4.0f, 10.0f, 6.0f, 10.0f) | bg(mix(paper, ink, 0.045f))
                   | inner_shadow(0.0f, line, {0.0f, 1.0f}) | clip).build();
    }

    // ── foot: busy / note, then the keys ──────────────────────────────────
    std::vector<Node> foot;
    if (!p.busy.empty())
        foot.push_back((h(node(icon_node(Icon::refresh, 12.0f, t.accent)), text_owned(p.busy) | font(ui2) | fg(t.accent) | ellipsis | grow() | min_size(0, 0))
                        | gap(6.0f) | align(Align::center) | width(pct(100)) | pad(6.0f, 10.0f) | bg(t.accent.fade(0.08f))).build());
    if (!p.note.empty())
        foot.push_back((text_owned(p.note) | font(ui2) | fg(muted) | wrap_text | width(pct(100)) | pad(6.0f, 10.0f)).build());
    const auto key = [&](std::string k, std::string what) {
        // one size for key and label (the fine tier); the key reads by colour
        return (h(mono(std::move(k), ui3, t.text_secondary), text_owned(std::move(what)) | font(ui3) | fg(faint))
                | gap(4.0f) | align(Align::center)).build();
    };
    std::vector<Node> keys;
    if (st.naming) {
        keys.push_back(key("\u23CE", st.naming->kind == FileNaming::Kind::create ? "create" : "rename"));
        keys.push_back(key("esc", "cancel"));
        if (st.naming->kind == FileNaming::Kind::create) keys.push_back(key("/", "ends a folder"));
    } else if (st.filtering) {
        keys.push_back(key("\u23CE", vis.empty() ? "search below here" : "open"));
        keys.push_back(key("\u2191\u2193", "move"));
        keys.push_back(key("esc", "clear"));
    } else if (st.drag && st.drag->on) {
        keys.push_back(key("drop", st.drag->copy ? "copy" : "move"));
        keys.push_back(key("\u2325", "copy instead"));
        keys.push_back(key("on the terminal", "paste"));
    } else if (!st.marked.empty()) {
        keys.push_back(key(std::to_string(st.marked.size()), "marked"));
        keys.push_back(key("y x", "copy cut"));
        keys.push_back(key("d", remote ? "delete" : "trash"));
        keys.push_back(key("esc", "unmark"));
    } else if (st.focused) {
        if (tree_mode) { keys.push_back(key("\u2190\u2192", "fold")); keys.push_back(key("\u23CE", "open")); }
        else { keys.push_back(key("\u23CE", "open")); keys.push_back(key("\u232B", "up")); }
        keys.push_back(key("a", "new"));
        keys.push_back(key("m", "menu"));
        if (!p.clip.empty()) keys.push_back(key("p", "paste " + std::to_string(p.clip.size())));
        else keys.push_back(key("v", p.tree ? "list" : "tree"));
    } else {
        keys.push_back(key("click", tree_mode ? "open / fold" : "select"));
        keys.push_back(key("right-click", "actions"));
        keys.push_back(key("drag", "move"));
    }
    // compact: no key-hint footer (Zed's) -- the menu and tooltips still say every key;
    // a drag, marks, a name being typed or a filter still get their line: they are modes
    const bool hint_mode = st.naming || st.filtering || (st.drag && st.drag->on) || !st.marked.empty();
    if (!p.compact || hint_mode)
        foot.push_back((h_list(std::move(keys), 12.0f) | align(Align::center) | width(pct(100)) | pad(p.compact ? 5.0f : 7.0f, 10.0f)
                        | inner_shadow(0.0f, line, {0.0f, 1.0f})).build());

    std::vector<Node> parts;
    parts.push_back(std::move(head).build());
    parts.push_back(std::move(toolbar));
    if (tree_mode && !p.path.empty()) parts.push_back(std::move(root_row));
    parts.push_back((node(std::move(list)) | grow() | min_size(0, 0) | width(pct(100))).build());
    if (p.preview) parts.push_back(std::move(preview));
    parts.push_back((v(std::move(foot)) | width(pct(100))).build());
    // who has the keys reads from across the room: the panel's inner edge is
    // the accent while it does (the sidebar's frame, shared by every view)
    if constexpr (std::is_same_v<OnResize, std::nullptr_t>)
        return side_panel_frame(c, base, std::move(parts), p.width, p.left, st.focused, "Files");
    else
        return side_panel_frame(c, base, std::move(parts), p.width, p.left, st.focused, "Files", on_resize);
}

/// A click on the pane's menu (an overlay: outside the row handlers). The app
/// routes Clicked here; nullopt when the click was not on the menu.
[[nodiscard]] inline std::optional<FilePaneOp> file_pane_menu_clicked(const FilePaneState& st, const FilePaneProps& p,
                                                                       std::string_view id, std::uint64_t node) {
    if (!st.menu) return std::nullopt;
    const auto rows = file_pane_rows(p, st);
    auto entries = file_pane_menu(p, st, rows, st.menu->row);
    const std::string base = std::string{id} + ".menu";
    for (std::size_t i = 0; i < entries.size(); ++i)
        if (node == part_id(base, i)) {
            if (!entries[i].item.enabled || entries[i].item.separator) return FilePaneOp{[](FilePaneState&) {}};
            return std::move(entries[i].run);
        }
    return std::nullopt;
}
/// The menu's dismissal (Left on its part_menu: a click outside).
[[nodiscard]] inline bool file_pane_menu_left(std::string_view id, std::uint64_t node) {
    return node == part_id(std::string{id} + ".menu", part_menu);
}

/// The drag's end: where the rows go. A folder under the pointer takes them
/// (moved, or copied when alt was held); the terminal gets them typed; the
/// pane's own folder when dropped on its empty space. Nothing when dropped
/// back on themselves.
[[nodiscard]] inline FilePaneOp file_pane_drop(const FilePaneState& st, const FilePaneProps& p) {
    using A = FilePaneAction;
    if (!st.drag || !st.drag->on) return FilePaneOp{[](FilePaneState& s) { s.drag.reset(); }};
    const FileDrag dr = *st.drag;
    if (dr.shell) return FilePaneOp{[dr](FilePaneState& s) { s.drag.reset(); s.out.push_back({A::Kind::drop_shell, {}, dr.paths}); }};
    const auto rows = file_pane_rows(p, st);
    std::string into;
    if (dr.over >= 0 && dr.over < static_cast<int>(rows.size()) && rows[static_cast<std::size_t>(dr.over)].e) {
        const FileRow& r = rows[static_cast<std::size_t>(dr.over)];
        into = r.e->dir ? file_row_path(r, p.sep) : std::string{r.dir};   // on a file: its folder
    }
    if (into.empty()) return FilePaneOp{[](FilePaneState& s) { s.drag.reset(); }};
    // nothing moves into itself, or to where it already is
    bool pointless = true;
    for (const auto& src : dr.paths) {
        const std::string parent = file_pane_detail::parent(src);
        const bool inside = into == src || into.rfind(src + std::string(1, p.sep), 0) == 0;
        if (inside) return FilePaneOp{[](FilePaneState& s) { s.drag.reset(); }};
        if (parent != into || dr.copy) pointless = false;
    }
    if (pointless) return FilePaneOp{[](FilePaneState& s) { s.drag.reset(); }};
    return FilePaneOp{[dr, into](FilePaneState& s) {
        s.drag.reset();
        s.marked.clear();
        s.out.push_back({A::Kind::move, into, dr.paths, dr.copy});
    }};
}

}  // namespace mayag::dsl
